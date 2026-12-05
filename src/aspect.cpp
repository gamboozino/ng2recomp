// ng2 - Ninja Gaiden II static recompilation
//
// Aspect Ratio (Display page of RECOMP SETTINGS): the game draws for 16:9.
//
// 3D: the game's only 16:9 float (0x8228EBFC) is the aspect its projections
// are built with (the camera update sub_822FA8C8 builds them from the field
// of view at camera +176). It is set to the chosen aspect: wider screens see
// more at the sides; narrower ones (16:10, 4:3) keep the sides and get a taller
// field of view (Vert+), set around that update.
//
// The picture is still drawn into the game's 16:9 targets, and the
// presenter stretches it to the chosen aspect (src/gpu/video.cpp), so 2D is
// drawn squeezed by the inverse, around the centre of the game's 1280x720
// space, to look right once stretched: sprites and gauges (their four
// pixel-space vertices, 24 bytes apart, at the quad draw sub_8368EFF8),
// text (the 4x4 transform the text pass hands sub_8370DD70 by value in
// r4..r10, a row-vector matrix: column 0 the high words of r4/r6/r8/r10,
// column 1 their low words) and movies (sub_83660FC8 builds a movie's quad
// in clip space: four vertices 16 bytes apart).

#include "aspect.h"
#include "menu_mouse.h"

#include <cmath>
#include <cstdint>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <fmt/format.h>
#include <rex/logging.h>

#include <rex/cvar.h>
#include <rex/hook.h>

#include "gpu/guest.h"
#include "gpu/video.h"
#include "high_fps/camera_120hz.h"
#include "high_fps/high_fps.h"
#include "overlay.h"

REXCVAR_DEFINE_INT32(aspect_ratio, 0, "Display", "0: 16:9, 1: 16:10, 2: 21:9, 3: 32:9, 4: 4:3");

namespace {

using ng2::guest::Load32;
using ng2::guest::Virtual;

constexpr float kNative = 16.0f / 9.0f;
constexpr uint32_t kAspectConstant = ng2::aspect::kConstantAddress;
constexpr uint32_t kCameraFov = 176;

float LoadFloat(uint32_t address) {
  uint32_t bits = Load32(address);
  float value;
  std::memcpy(&value, &bits, 4);
  return value;
}

void StoreFloat(uint32_t address, float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, 4);
  uint8_t* p = Virtual(address);
  p[0] = uint8_t(bits >> 24), p[1] = uint8_t(bits >> 16), p[2] = uint8_t(bits >> 8),
  p[3] = uint8_t(bits);
}

// How much 2D is squeezed along each axis.
struct Squeeze {
  float x = 1.0f, y = 1.0f;
  bool active() const { return x != 1.0f || y != 1.0f; }
};

Squeeze CurrentSqueeze() {
  float aspect = ng2::aspect::Aspect();
  Squeeze s;
  if (aspect > kNative) {
    s.x = kNative / aspect;
  } else if (aspect < kNative) {
    s.y = aspect / kNative;
  }
  return s;
}


// The 2D pass (sub_8368E2E8) draws 91 buckets in order; bucket i's items
// are a list (item +4: next) from [kBuckets + parity * 728 + 4 * i],
// parity = [kBuckets + 1456] ^ 1, each drawn by its vtable +4 method. Every
// bucket also holds a placeholder (draw method 0x83705CE8). The bucket of
// the item being drawn says what it is (the HUD's pieces have their own).
constexpr uint32_t kBuckets = 0x85325ED8;
constexpr int kBucketCount = 91;
constexpr uint32_t kPlaceholderDraw = 0x83705CE8;

std::unordered_map<uint32_t, int> g_itemBucket;  // render pass thread
int g_drawBucket = -1;
bool g_in2DPass = false;  // render thread: in the 2D pass (HUD, menus)
uint32_t g_drawItem = 0;

// Where a HUD item stays when the screen is wider (or taller): -1 at the
// left (top) edge, 1 at the right (bottom), 0 the centre. Decided by the
// first piece it draws.
struct Anchor {
  int x = 0, y = 0;
  // Placed by the game's projection (already where the widened 3D picture
  // has it): kept at its own centre (cx, cy) and shifted by (dx, dy) when
  // 120 Hz camera steps ahead of 60 Hz logic, its shape squeezed about that.
  bool projected = false;
  float cx = 0.0f, cy = 0.0f;
  float dx = 0.0f, dy = 0.0f;
};

// Which 2D draw path asks for an anchor. Only a sprite that is actually the
// bow's aiming reticle may carry a 120 Hz (dx, dy): the game places that one
// from the 60 Hz camera's projection, so it has to follow the sub-frame camera.
// Text (sub_8370DD70), untextured rectangles (sub_8368E500) and scissor boxes
// (sub_8375C550) are screen-space HUD. Re-projecting those would shift them on
// Pass 0 and snap them back on Pass 1, a 60 Hz ghost when the camera turns.
// The kind is part of the cache key so a sprite never lends its (dx, dy) to
// another draw of the same render item.
enum class AnchorKind : uint8_t { kStatic, kSprite };
uint64_t AnchorKey(uint32_t item, AnchorKind kind) {
  return uint64_t(item) | (uint64_t(kind) << 32);
}
std::unordered_map<uint64_t, Anchor> g_itemAnchor;
// Render items already identified as the reticle this frame: a multi-piece
// reticle keeps following the camera even if a later piece's quad is smaller
// than the gate's size window.
std::unordered_set<uint32_t> g_reticleItems;
bool g_hud = false;  // the gameplay HUD is up this frame (health bar buckets 57-59)
std::atomic<bool> g_hudShown{false};  // the same, for other threads

// Diagnostic (NG2_BUCKET_LOG=1): each bucket's 2D box, once a second.
struct Box {
  float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
  int draws = 0;
};
Box g_boxes[kBucketCount];


std::chrono::steady_clock::time_point g_boxesLogged;
bool BucketLog() {
  static const bool on = std::getenv("NG2_BUCKET_LOG") != nullptr;
  return on;
}
void ScanBuckets() {
  g_itemBucket.clear();
  uint32_t parity = Load32(kBuckets + 1456) ^ 1;
  uint32_t heads = kBuckets + parity * 728;
  bool hud = false;
  for (int i = 0; i < kBucketCount; i++) {
    int guard = 0;
    for (uint32_t item = Load32(heads + 4 * i); item && guard < 4096; item = Load32(item + 4), guard++) {
      g_itemBucket[item] = i;
      if (BucketLog()) {
        // Each bucket's draw methods, once (what draws a HUD piece).
        static std::unordered_map<uint64_t, bool> seen;
        uint32_t method = Load32(Load32(item) + 4);
        if (seen.try_emplace(uint64_t(i) << 32 | method, true).second) {
          REXLOG_INFO("2D bucket {} draw method {:08X}", i, method);
        }
      }
      if (i >= 57 && i <= 59 && Load32(Load32(item) + 4) != kPlaceholderDraw) {
        hud = true;
      }
    }
  }
  g_hud = hud;
  g_hudShown.store(hud, std::memory_order_relaxed);
  // Decided again each frame: the items are render copies from a pool, so
  // an address can be another piece the next frame.
  g_itemAnchor.clear();
  g_reticleItems.clear();
}



void NotePoint(float x, float y) {
  if (g_drawBucket < 0) {
    return;
  }
  if (!BucketLog()) {
    return;
  }
  Box& b = g_boxes[g_drawBucket];
  b.x0 = std::min(b.x0, x), b.x1 = std::max(b.x1, x);
  b.y0 = std::min(b.y0, y), b.y1 = std::max(b.y1, y);
}

void NoteQuad(uint32_t vertices, uint32_t stride) {
  if (g_drawBucket < 0) {
    return;
  }
  if (BucketLog()) {
    g_boxes[g_drawBucket].draws++;
  }
  for (uint32_t i = 0; i < 4; i++) {
    NotePoint(LoadFloat(vertices + i * stride), LoadFloat(vertices + i * stride + 4));
  }
}

void LogBoxes() {
  auto now = std::chrono::steady_clock::now();
  if (!BucketLog() || now - g_boxesLogged < std::chrono::seconds(1)) {
    return;
  }
  g_boxesLogged = now;
  std::string line;
  for (int i = 0; i < kBucketCount; i++) {
    Box& b = g_boxes[i];
    if (b.draws) {
      line += fmt::format(" {}:{}[{:.0f},{:.0f}-{:.0f},{:.0f}]", i, b.draws, b.x0, b.y0, b.x1, b.y1);
    }
    b = Box{};
  }
  REXLOG_INFO("2D buckets{}:{}", g_hud ? " (HUD)" : "", line);
}

std::atomic<uint64_t> g_menuDrawnFrame{0};  // (+1: 0 is never)
std::atomic<uint64_t> g_manualDrawnFrame{0};  // bucket 71: the in-game manual's pages (+1)
int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
bool MenuBucket(int bucket);

bool g_toastBoxDrawn = false;  // this 2D pass (its thread)

// Draws an item with its bucket known.
void DrawTagged(PPCContext& ctx, uint8_t* base, void (*draw)(PPCContext&, uint8_t*)) {
  auto it = g_itemBucket.find(ctx.r3.u32);
  int saved = g_drawBucket;
  uint32_t savedItem = g_drawItem;
  g_drawBucket = it == g_itemBucket.end() ? -1 : it->second;
  // (not bucket 20: play draws there too)
  if (g_drawBucket >= 0 && g_drawBucket != 20 && MenuBucket(g_drawBucket)) {
    g_menuDrawnFrame.store(ng2::menu_mouse::Frame() + 1, std::memory_order_relaxed);
    if (g_drawBucket == 71) {
      g_manualDrawnFrame.store(ng2::menu_mouse::Frame() + 1, std::memory_order_relaxed);
    }
  }
  g_drawItem = ctx.r3.u32;
  draw(ctx, base);
  g_drawBucket = saved;
  g_drawItem = savedItem;
}

// Buckets of the HUD's left column (karma panel 39-41, health bar and ki
// 57-61), and menus' (never moved: pause and inventory 49-50, in-game
// options 70-72, loading and title screens 20, 80-86).
constexpr int kKarmaBucket = 40;
bool LeftHud(int bucket) {
  return (bucket >= 39 && bucket <= 41) || (bucket >= 57 && bucket <= 61);
}
// The frame-rate counter's layer (src/perf_overlay.cpp): the top left corner.
constexpr uint32_t kCounterLayer = 0x30;
bool MenuBucket(int bucket) {
  return bucket == 20 || bucket == 49 || bucket == 50 || (bucket >= 70 && bucket <= 72) ||
         (bucket >= 80 && bucket <= 86);
}

// The combo counter ("12 HITS", its number at 210,240 and its word at 340,240,
// and their animated copies) is drawn with the karma panel too: it stays with
// the left column, not where the bow's reticle would be. Its glyphs also sit
// in the 175 < y <= 190 gap just above the number, so the old 190 lower bound
// let them through to the reticle branch (and, on ultrawide, gave them a
// centre anchor instead of the left column's).
bool ComboCounter(float x, float y) {
  return x < 1280.0f / 3.0f && y > 175.0f && y < 290.0f;
}

// Bucket 40 is shared by the karma panel, its bitmap numbers and reward rows,
// the combo, the boss bar, the projectile count AND the bow's aiming reticle
// (first-person aim and third-person auto-lock). Only the last one is placed
// by the game's projection and needs the sub-frame camera; everything else in
// that bucket is a static 2D HUD element.
//
// TU3 (544307D5) evidence: sprite quads reach sub_8368EFF8 from exactly three
// vtable draws - sub_8368EA58 (plain textured sprite, caller lr 0x8368EB88),
// sub_8368F578 (lr 0x8368F75C) and sub_8368FDB0 (lr 0x83690164). The reticle
// is a small, roughly square plain sprite. Neither a dedicated "bow aiming"
// flag nor the third-person auto-lock state could be pinned down from the
// loaded image, so this gate is deliberately narrow: plain-sprite path only,
// small/square quad, centre in the aim band, outside every karma/combo/boss/
// ammo region (karma numbers/icons live in the left column, reward badges in
// wide rows). A wider gate would re-introduce the ghost; a narrower one is
// preferable (at worst the reticle lags a logic frame while turning).
bool BowReticleSprite(uint32_t vertices, uint32_t caller) {
  if (!ng2::high_fps::IsActive() || !g_hud || g_drawBucket != kKarmaBucket ||
      caller != 0x8368EB88u || !vertices || !g_drawItem) {
    return false;  // 60 FPS: never even inspect the quad (zero behaviour change)
  }
  if (g_reticleItems.count(g_drawItem)) {
    return true;  // a previous piece of this reticle already passed the gate
  }
  constexpr uint32_t kStride = 24;
  float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
  for (uint32_t i = 0; i < 4; i++) {
    uint32_t at = vertices + i * kStride;
    x0 = std::min(x0, LoadFloat(at));
    x1 = std::max(x1, LoadFloat(at));
    y0 = std::min(y0, LoadFloat(at + 4));
    y1 = std::max(y1, LoadFloat(at + 4));
  }
  const float w = x1 - x0, h = y1 - y0;
  const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
  // A crosshair (first person) or lock-on bracket (third person) is small and
  // roughly square; a karma reward row or a gauge badge is a wide strip.
  if (w < 4.0f || w > 128.0f || h < 4.0f || h > 128.0f || w / h < 0.5f || w / h > 2.0f) {
    return false;
  }
  // Exclude the left column (karma panel + combo), the top gap and the boss
  // bar at the bottom, and the projectile count at the right.
  if (cx < 1280.0f / 3.0f || cx > 2560.0f / 3.0f || cy <= 190.0f || cy >= 480.0f) {
    return false;
  }
  g_reticleItems.insert(g_drawItem);
  return true;
}

// The anchor of the item being drawn, from a point of its first piece.
// allowReproject is true only for a sprite identified as the bow reticle.
Anchor ItemAnchor(float x, float y, bool allowReproject = false) {
  // The counter's words (copies of its text item, which keep its layer at
  // +8; the game files them in another bucket) are at the top.
  if (g_drawItem && Load32(g_drawItem + 8) == kCounterLayer && y < 48.0f) {
    return {-1, -1};
  }
  // The achievements' toast (the same layer, lower): about the centre, as
  // its box and icon (UI images, video.cpp) are, so they stay together.
  if (g_drawItem && Load32(g_drawItem + 8) == kCounterLayer) {
    return {};
  }
  if (!g_hud || g_drawBucket < 0 || MenuBucket(g_drawBucket)) {
    return {};
  }
  const AnchorKind kind = allowReproject ? AnchorKind::kSprite : AnchorKind::kStatic;
  auto [it, added] = g_itemAnchor.try_emplace(AnchorKey(g_drawItem, kind));
  if (added) {
    Anchor& a = it->second;
    if (g_drawBucket == kKarmaBucket && y >= 480.0f) {
      a = {0, 1};  // the boss's health bar, drawn with the karma panel: bottom centre
    } else if (g_drawBucket == kKarmaBucket && x > 2560.0f / 3.0f) {
      a = {1, -1};  // the projectile count, top right
    } else if (g_drawBucket == kKarmaBucket && y > 175.0f && !ComboCounter(x, y)) {
      float x120 = x, y120 = y;
      float dx = 0.0f, dy = 0.0f;
      // Only the reticle's sprite path may move with the camera. Text, rects
      // and scissor boxes take this branch too (wide karma strings land here),
      // but their offset must stay (0, 0): keep a.projected so the ultrawide
      // squeeze still happens about their own centre, as before.
      if (allowReproject && ng2::high_fps::IsActive() &&
          ng2::high_fps::camera::ReprojectScreenPoint(x, y, &x120, &y120)) {
        dx = x120 - x;
        dy = y120 - y;
      }
      a = {0, 0, true, x120, y120, dx, dy};  // the bow's aiming reticle, where the aim points
    } else if (LeftHud(g_drawBucket)) {
      a = {-1, -1};
    } else {
      a.x = x < 1280.0f / 3.0f ? -1 : x > 2560.0f / 3.0f ? 1 : 0;
      a.y = y < 720.0f / 3.0f ? -1 : y > 1440.0f / 3.0f ? 1 : 0;
    }
  }
  return it->second;
}

// v squeezed by k (the presenter stretches it back), kept at its edge.
float Map(float v, float k, int anchor, float size) {
  if (anchor < 0) {
    return v * k;
  }
  if (anchor > 0) {
    return size - (size - v) * k;
  }
  return size * 0.5f + (v - size * 0.5f) * k;
}
// The same as an affine map v * k + offset.
float MapOffset(float k, int anchor, float size) {
  return anchor < 0 ? 0.0f : anchor > 0 ? size * (1.0f - k) : size * 0.5f * (1.0f - k);
}

// Squeezes and/or 120 Hz re-projects a quad (4 vertices, x and y first) in place.
// Returns true if any vertex coordinates were modified. allowReproject is set
// only for a sprite identified as the bow reticle; rectangles never set it.
bool TransformQuad(uint32_t vertices, uint32_t stride, Squeeze s, bool allowReproject) {
  float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
  for (uint32_t i = 0; i < 4; i++) {
    float x = LoadFloat(vertices + i * stride), y = LoadFloat(vertices + i * stride + 4);
    x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
  }
  float kx = s.x, ky = s.y;
  if (x0 <= 1.0f && x1 >= 1279.0f && y0 <= 1.0f && y1 >= 719.0f) {
    if (!s.active()) {
      return false;
    }
    float cover = 1.0f / std::min(s.x, s.y);
    kx = cover * s.x, ky = cover * s.y;
    for (uint32_t i = 0; i < 4; i++) {
      uint32_t at = vertices + i * stride;
      StoreFloat(at, Map(LoadFloat(at), kx, 0, 1280.0f));
      StoreFloat(at + 4, Map(LoadFloat(at + 4), ky, 0, 720.0f));
    }
    return true;
  }
  Anchor a = ItemAnchor((x0 + x1) * 0.5f, (y0 + y1) * 0.5f, allowReproject);
  const bool shifted = a.projected && (a.dx != 0.0f || a.dy != 0.0f);
  if (!s.active() && !shifted) {
    return false;
  }
  for (uint32_t i = 0; i < 4; i++) {
    uint32_t at = vertices + i * stride;
    float x = LoadFloat(at) + (a.projected ? a.dx : 0.0f);
    float y = LoadFloat(at + 4) + (a.projected ? a.dy : 0.0f);
    if (s.active()) {
      if (a.projected) {
        x = a.cx + (x - a.cx) * kx;
        y = a.cy + (y - a.cy) * ky;
      } else {
        x = Map(x, kx, a.x, 1280.0f);
        y = Map(y, ky, a.y, 720.0f);
      }
    }
    StoreFloat(at, x);
    StoreFloat(at + 4, y);
  }
  return true;
}

template <size_t MaxQuadBytes>
void DrawQuadTransformed(PPCContext& ctx, uint8_t* base, uint32_t vertices, uint32_t stride,
                         Squeeze s, bool allowReproject, void (*draw)(PPCContext&, uint8_t*)) {
  if (!vertices || (!s.active() && !allowReproject)) {
    draw(ctx, base);
    return;
  }
  uint8_t saved[MaxQuadBytes];
  std::memcpy(saved, Virtual(vertices), stride * 4);
  const bool changed = TransformQuad(vertices, stride, s, allowReproject);
  draw(ctx, base);
  if (changed) {
    std::memcpy(Virtual(vertices), saved, stride * 4);
  }
}

// High and low 32-bit halves of a 64-bit register as floats.
float High(uint64_t value) {
  uint32_t bits = uint32_t(value >> 32);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
float Low(uint64_t value) {
  uint32_t bits = uint32_t(value);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
uint64_t Pair(float high, float low) {
  uint32_t h, l;
  std::memcpy(&h, &high, 4);
  std::memcpy(&l, &low, 4);
  return uint64_t(h) << 32 | l;
}

}  // namespace

namespace ng2::aspect {

bool In2DPass() {
  return g_in2DPass;
}

namespace {
bool g_constantWritable = false;
}  // namespace

bool HudShown() {
  return g_hudShown.load(std::memory_order_relaxed);
}

bool ManualShown() {
  uint64_t at = g_manualDrawnFrame.load(std::memory_order_relaxed);
  return at && ng2::menu_mouse::Frame() + 1 - at <= 2;
}

bool MenuShown() {
  uint64_t at = g_menuDrawnFrame.load(std::memory_order_relaxed);
  return at && ng2::menu_mouse::Frame() + 1 - at <= 2;
}

float SqueezeX() {
  return CurrentSqueeze().x;
}
float SqueezeY() {
  return CurrentSqueeze().y;
}

uint32_t AspectIndex() {
  int32_t index = REXCVAR_GET(aspect_ratio);
  return index >= 0 && index < 5 ? uint32_t(index) : 0;
}

void SetConstantWritable(bool writable) {
  g_constantWritable = writable;
}

// Width / height of the window (0 until the first present).
std::atomic<float> g_windowShape{0.0f};

void SetWindowShape(uint32_t width, uint32_t height) {
  if (height) {
    g_windowShape.store(float(width) / float(height), std::memory_order_relaxed);
  }
}

float Aspect() {
  if (!g_constantWritable) {
    return kNative;  // the 3D would stay 16:9
  }
  switch (AspectIndex()) {
    case 1:
      return 16.0f / 10.0f;
    case 2: {
      // "21:9" monitors are a little wider than 21:9 (2560x1080 2.37, 3440x1440
      // 2.39, 3840x1600 2.4): in a window of about that shape, its own shape,
      // so the picture fills it; else (a 21:9 picture in a 16:9 window) 21:9.
      float window = g_windowShape.load(std::memory_order_relaxed);
      return window >= 2.2f && window <= 2.6f ? window : 21.0f / 9.0f;
    }
    case 3:
      return 32.0f / 9.0f;
    case 4:
      return 4.0f / 3.0f;
    default:
      return kNative;
  }
}

}  // namespace ng2::aspect

// The camera's update (sub_822FA8C8, r3 the camera): its projection
// (sub_822FB378) and right after it its other frustums (camera +688, +752)
// are built from the field of view at +176. A narrower aspect's taller one is
// set from the projection on (the update's only call of it) and the game's
// own value put back once the update is done: earlier in the update some
// cameras ease the field of view toward a target and add an effect's change
// (sub_822FDE08), so it has to be the value they left. The aspect constant is
// set first.
namespace {
// The vertical field of view that keeps 16:9's sides at a narrower aspect.
float TallerFov(float fov, float aspect) {
  return 2.0f * std::atan(std::tan(fov * 0.5f) * kNative / aspect);
}

struct Taller {
  uint32_t address = 0;
  float fov = 0.0f, taller = 0.0f;
};
thread_local Taller g_taller;
}  // namespace

REX_EXTERN(__imp__sub_822FA8C8);
REX_HOOK_RAW(sub_822FA8C8) {
  const uint32_t cam = ctx.r3.u32;
  float aspect = ng2::aspect::Aspect();
  if (LoadFloat(kAspectConstant) != aspect && ng2::aspect::g_constantWritable) {
    StoreFloat(kAspectConstant, aspect);
  }
  Taller outer = g_taller;
  g_taller = {};
  __imp__sub_822FA8C8(ctx, base);
  if (g_taller.address && LoadFloat(g_taller.address) == g_taller.taller) {
    StoreFloat(g_taller.address, g_taller.fov);
  }
  g_taller = outer;
  ng2::high_fps::camera::OnCameraUpdateEnd(cam);
}

REX_EXTERN(__imp__sub_822FB378);
REX_HOOK_RAW(sub_822FB378) {
  float aspect = ng2::aspect::Aspect();
  if (aspect < kNative && ctx.r3.u32) {
    uint32_t address = ctx.r3.u32 + kCameraFov;
    float fov = LoadFloat(address);
    float taller = TallerFov(fov, aspect);
    StoreFloat(address, taller);
    g_taller = {address, fov, taller};
  }
  __imp__sub_822FB378(ctx, base);
}

// The camera manager's copy of a camera after its update (sub_822F8850, r3
// the manager, r4 the camera's index): it keeps the field of view at +176
// next to the projection and frustums (manager +240, with its half angle's
// sines and tangents), and a visibility test (sub_822F9718) uses it, so it
// gets the same taller one as the projection.
REX_EXTERN(__imp__sub_822F8850);
REX_HOOK_RAW(sub_822F8850) {
  float aspect = ng2::aspect::Aspect();
  uint32_t cameras = ctx.r3.u32 ? Load32(ctx.r3.u32 + 1604) : 0;
  if (aspect >= kNative || !cameras || ctx.r4.u32 >= 8) {
    __imp__sub_822F8850(ctx, base);
    return;
  }
  uint32_t address = cameras + ctx.r4.u32 * 5024 + kCameraFov;
  float fov = LoadFloat(address);
  float taller = TallerFov(fov, aspect);
  StoreFloat(address, taller);
  __imp__sub_822F8850(ctx, base);
  if (LoadFloat(address) == taller) {
    StoreFloat(address, fov);
  }
}

// NINJA CINEMA's "Storage Device" hint (the PC has one storage device):
// outside play, in the hints' bucket (40), its label (the hint labels'
// texture's row from v 0.75 to 0.8125, the same row in every language) and
// the button drawn beside it (the X cell of the prompts' atlas, u 0-0.125,
// v 0-0.25) aren't drawn. A vertex: x, y, 0, colour, u, v.
std::atomic<int64_t> g_storageLabelMs{-1000000};
std::atomic<float> g_storageLabelX{0.0f}, g_storageLabelY{0.0f};
bool StorageDeviceHint(uint32_t vertices) {
  constexpr uint32_t kStride = 24, kU = 16, kV = 20;
  if (g_drawBucket != 40 || g_hudShown.load(std::memory_order_relaxed)) {
    return false;
  }
  float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
  for (uint32_t i = 0; i < 4; i++) {
    uint32_t at = vertices + i * kStride;
    float x = LoadFloat(at), y = LoadFloat(at + 4), u = LoadFloat(at + kU), v = LoadFloat(at + kV);
    x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    u0 = std::min(u0, u), u1 = std::max(u1, u), v0 = std::min(v0, v), v1 = std::max(v1, v);
  }
  auto near = [](float a, float b) { return std::abs(a - b) < 0.001f; };
  float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
  // (and where NINJA CINEMA has it: the hint line's right end)
  if (near(u0, 0.0f) && near(u1, 1.0f) && near(v0, 0.75f) && near(v1, 0.8125f) && std::abs(cx - 1007.0f) < 60.0f &&
      std::abs(cy - 586.0f) < 40.0f) {
    g_storageLabelX.store(cx), g_storageLabelY.store(cy), g_storageLabelMs.store(NowMs());
    return true;
  }
  if (near(u0, 0.0f) && near(u1, 0.125f) && near(v0, 0.0f) && near(v1, 0.25f) &&
      NowMs() - g_storageLabelMs.load() < 200 && std::abs(cx - g_storageLabelX.load()) < 80.0f &&
      std::abs(cy - g_storageLabelY.load()) < 40.0f) {
    return true;
  }
  return false;
}

// The menus' arrows, each a quad of the whole of its texture: either side
// of the title's sideways lists (Load Game's slots, the costumes, the New
// Game paths; bucket 85, about 66x57), and the inventory's (bucket 50): its
// tabs' left and right (about 67x92) and its list's up and down (about
// 115x52). Where they are is told to menu_mouse.cpp, which presses that way
// for a click on one, and turns the wheel sideways while only sideways ones
// are up.
void NoteCarouselArrow(uint32_t vertices) {
  constexpr uint32_t kStride = 24, kU = 16, kV = 20;
  if (g_drawBucket != 85 && g_drawBucket != 50) {
    return;
  }
  float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
  for (uint32_t i = 0; i < 4; i++) {
    uint32_t at = vertices + i * kStride;
    float x = LoadFloat(at), y = LoadFloat(at + 4), u = LoadFloat(at + kU), v = LoadFloat(at + kV);
    x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    u0 = std::min(u0, u), u1 = std::max(u1, u), v0 = std::min(v0, v), v1 = std::max(v1, v);
  }
  float w = x1 - x0, h = y1 - y0;
  if (u0 > 0.01f || v0 > 0.01f || u1 < 0.99f || v1 < 0.99f) {
    return;
  }
  using Way = ng2::menu_mouse::Way;
  bool right = (x0 + x1) * 0.5f > 640.0f;
  if (g_drawBucket == 85 && w >= 58.0f && w <= 76.0f && h >= 50.0f && h <= 64.0f) {
    ng2::menu_mouse::NoteArrow(right ? Way::kRight : Way::kLeft, x0, y0, x1, y1);
  } else if (g_drawBucket == 50 && w >= 58.0f && w <= 76.0f && h >= 82.0f && h <= 102.0f) {
    ng2::menu_mouse::NoteArrow(right ? Way::kRight : Way::kLeft, x0, y0, x1, y1);
  } else if (g_drawBucket == 50 && w >= 100.0f && w <= 130.0f && h >= 40.0f && h <= 64.0f) {
    bool down = (y0 + y1) * 0.5f > 450.0f;
    ng2::menu_mouse::NoteArrow(down ? Way::kDown : Way::kUp, x0, y0, x1, y1);
  }
}

// A sprite's or gauge's quad, in 1280x720 pixels.
REX_EXTERN(__imp__sub_8368EFF8);
REX_HOOK_RAW(sub_8368EFF8) {
  Squeeze s = CurrentSqueeze();
  uint32_t vertices = ctx.r4.u32;
  if (vertices && StorageDeviceHint(vertices)) {
    return;  // (not drawn)
  }
  constexpr uint32_t kStride = 24, kCount = 4;
  if (vertices) {
    NoteCarouselArrow(vertices);
    NoteQuad(vertices, kStride);
  }
  // Only the bow's reticle may follow the sub-frame camera; every other
  // sprite in bucket 40 (karma numbers, reward badges, key prompts) is a
  // static 2D HUD element.
  const bool reticle = BowReticleSprite(vertices, uint32_t(ctx.lr));
  DrawQuadTransformed<kStride * kCount>(ctx, base, vertices, kStride, s, reticle,
                                        __imp__sub_8368EFF8);
}

// A string's transform.
REX_EXTERN(__imp__sub_8370DD70);
REX_HOOK_RAW(sub_8370DD70) {
  // The achievements' toast: its box (a UI image under the 2D) before its
  // first string is drawn, so its texts are over it (the 2D lists draw
  // copies of the items, a word each: the toast's are known by their place).
  if (g_in2DPass && !g_toastBoxDrawn && ng2::overlay::IsToastText(High(ctx.r10.u64), Low(ctx.r10.u64))) {
    g_toastBoxDrawn = true;
    ng2::video::UiImagesUnderNow();
  }
  Squeeze s = CurrentSqueeze();
  float tx = High(ctx.r10.u64), ty = Low(ctx.r10.u64);
  NotePoint(tx, ty);
  if (s.active()) {
    // Text is always screen-space HUD: never re-project it (kStatic path).
    Anchor a = ItemAnchor(tx, ty, false);
    if (a.projected) {
      tx += a.dx;
      ty += a.dy;
    }
    if (s.active()) {
      for (PPCRegister* row : {&ctx.r4, &ctx.r6, &ctx.r8}) {
        row->u64 = Pair(High(row->u64) * s.x, Low(row->u64) * s.y);
      }
      // The translation row.
      float offsetX = a.projected ? a.cx * (1.0f - s.x) : MapOffset(s.x, a.x, 1280.0f);
      float offsetY = a.projected ? a.cy * (1.0f - s.y) : MapOffset(s.y, a.y, 720.0f);
      ctx.r10.u64 = Pair(tx * s.x + offsetX, ty * s.y + offsetY);
    }
  }
  __imp__sub_8370DD70(ctx, base);
}

// A movie's quad, in clip space.
REX_EXTERN(__imp__sub_83660FC8);
REX_HOOK_RAW(sub_83660FC8) {
  uint32_t out = ctx.r3.u32;
  __imp__sub_83660FC8(ctx, base);
  Squeeze s = CurrentSqueeze();
  if (!s.active() || !out) {
    return;
  }
  constexpr uint32_t kStride = 16, kCount = 4;
  for (uint32_t i = 0; i < kCount; i++) {
    uint32_t at = out + i * kStride;
    StoreFloat(at, LoadFloat(at) * s.x);
    StoreFloat(at + 4, LoadFloat(at + 4) * s.y);
  }
}

// The 2D pass: its items' buckets first.
REX_EXTERN(__imp__sub_8368E2E8);
REX_HOOK_RAW(sub_8368E2E8) {
  ScanBuckets();
  g_in2DPass = true;
  g_toastBoxDrawn = false;
  __imp__sub_8368E2E8(ctx, base);
  g_in2DPass = false;
  g_drawBucket = -1;
  LogBoxes();
}

// The items' draw methods: sprite, gauge, text, rectangle, and the other.
REX_EXTERN(__imp__sub_8368FDB0);
REX_HOOK_RAW(sub_8368FDB0) {
  DrawTagged(ctx, base, __imp__sub_8368FDB0);
}
REX_EXTERN(__imp__sub_8368F578);
REX_HOOK_RAW(sub_8368F578) {
  DrawTagged(ctx, base, __imp__sub_8368F578);
}
REX_EXTERN(__imp__sub_8370D5C0);
REX_HOOK_RAW(sub_8370D5C0) {
  DrawTagged(ctx, base, __imp__sub_8370D5C0);
}
REX_EXTERN(__imp__sub_8368E888);
REX_HOOK_RAW(sub_8368E888) {
  DrawTagged(ctx, base, __imp__sub_8368E888);
}
REX_EXTERN(__imp__sub_8368EA58);
REX_HOOK_RAW(sub_8368EA58) {
  DrawTagged(ctx, base, __imp__sub_8368EA58);
}

// An untextured rectangle (sub_8368E888 builds it: 4 vertices 16 bytes
// apart, x, y, z, colour), e.g. the health bar's red damage piece.
REX_EXTERN(__imp__sub_8368E500);
REX_HOOK_RAW(sub_8368E500) {
  Squeeze s = CurrentSqueeze();
  uint32_t vertices = ctx.r4.u32;
  constexpr uint32_t kStride = 16, kCount = 4;
  if (vertices) {
    NoteQuad(vertices, kStride);
  }
  // An untextured rectangle is always screen-space HUD (health bar, gauges):
  // never re-project it (kStatic path).
  DrawQuadTransformed<kStride * kCount>(ctx, base, vertices, kStride, s, false,
                                        __imp__sub_8368E500);
}

// A clip item (draw method sub_8369FB08: it saves the device's scissor and
// sets one from the item's x, y, width and height at +16..+28; its partner
// sub_8369FBE8 puts the saved one back). The boss's health bar fill is
// drawn whole and clipped to what is left this way. Its draw is tagged as
// the others, and the rect it sets (D3D's SetScissorRect(device, RECT*),
// in the game's 1280x720 pixels) is mapped as the item's pieces are.
REX_EXTERN(__imp__sub_8369FB08);
bool g_inClipItem = false;
REX_HOOK_RAW(sub_8369FB08) {
  g_inClipItem = true;
  DrawTagged(ctx, base, __imp__sub_8369FB08);
  g_inClipItem = false;
}

REX_EXTERN(__imp__sub_8375C550);
REX_HOOK_RAW(sub_8375C550) {
  Squeeze s = CurrentSqueeze();
  uint32_t rect = ctx.r4.u32;
  if (!s.active() || !g_inClipItem || !g_drawItem || !rect) {
    __imp__sub_8375C550(ctx, base);
    return;
  }
  int32_t r[4];
  for (int i = 0; i < 4; i++) {
    r[i] = int32_t(Load32(rect + 4 * i));
  }
  if (r[0] <= 0 && r[1] <= 0 && r[2] >= 1280 && r[3] >= 720) {
    __imp__sub_8375C550(ctx, base);  // the whole screen: left as it is
    return;
  }
  // A scissor box is screen-space HUD (the boss's health-bar fill): never
  // re-project it (kStatic path).
  Anchor a = ItemAnchor((r[0] + r[2]) * 0.5f, (r[1] + r[3]) * 0.5f, false);
  auto at = [](float v) { return std::max(0, int32_t(std::lround(v))); };
  auto mapX = [&](float v) {
    return a.projected ? a.cx + (v - a.cx) * s.x : Map(v, s.x, a.x, 1280.0f);
  };
  auto mapY = [&](float v) {
    return a.projected ? a.cy + (v - a.cy) * s.y : Map(v, s.y, a.y, 720.0f);
  };
  int32_t mapped[4] = {at(mapX(float(r[0]))), at(mapY(float(r[1]))), at(mapX(float(r[2]))),
                       at(mapY(float(r[3])))};
  auto store = [](uint32_t address, int32_t value) {
    uint8_t* p = Virtual(address);
    uint32_t v = uint32_t(value);
    p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
  };
  for (int i = 0; i < 4; i++) {
    store(rect + 4 * i, mapped[i]);
  }
  __imp__sub_8375C550(ctx, base);
  for (int i = 0; i < 4; i++) {
    store(rect + 4 * i, r[i]);
  }
}
