// ng2 - Ninja Gaiden II static recompilation
//
// Phase 3: Deterministic state snapshot bridge & geometry-preserving
// skeletal/pose interpolation.

#include "high_fps/state_bridge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>
#include <rex/types.h>

#include "gpu/guest.h"
#include "high_fps/high_fps.h"

namespace ng2::high_fps::state_bridge {
namespace {

constexpr uint32_t kStaticImageBegin = 0x82000000u;
constexpr uint32_t kStaticImageEnd = 0x85A90000u;

std::atomic<uint64_t> g_readableEpoch{1};

inline bool IsGuestReadable(uint32_t addr, uint32_t size) {
  // Fast path: static loaded XEX image (covers kRenderObjectTable & static pose pools).
  if (addr >= kStaticImageBegin && uint64_t(addr) + size <= kStaticImageEnd) {
    return true;
  }
  if (addr < 0x80000000u || uint64_t(addr) + size > 0x100000000ULL) {
    return false;
  }
  const uint32_t page0 = addr >> 12;
  const uint32_t page1 = (size > 1) ? ((addr + size - 1) >> 12) : page0;
  thread_local uint64_t t_epoch = 0;
  thread_local uint32_t t_validPages[1024] = {};
  const uint64_t curEpoch = g_readableEpoch.load(std::memory_order_relaxed);
  if (t_epoch != curEpoch) {
    std::memset(t_validPages, 0, sizeof(t_validPages));
    t_epoch = curEpoch;
  }
  const uint32_t slot0 = (page0 ^ (page0 >> 10)) & 1023u;
  const uint32_t slot1 = (page1 ^ (page1 >> 10)) & 1023u;
  if (t_validPages[slot0] == page0 &&
      (page1 == page0 || t_validPages[slot1] == page1)) {
    return true;
  }

  auto* rt = rex::Runtime::instance();
  auto* mem = rt ? rt->memory() : nullptr;
  if (!mem) {
    return false;
  }
  auto* heap = mem->LookupHeap(addr);
  uint32_t protect = 0;
  if (!heap || !heap->QueryProtect(addr, &protect) ||
      !(protect & rex::memory::kMemoryProtectRead)) {
    return false;
  }
  if (size > 1) {
    uint32_t endAddr = addr + size - 1;
    auto* heapEnd = mem->LookupHeap(endAddr);
    uint32_t protEnd = 0;
    if (!heapEnd || !heapEnd->QueryProtect(endAddr, &protEnd) ||
        !(protEnd & rex::memory::kMemoryProtectRead)) {
      return false;
    }
  }
  t_validPages[slot0] = page0;
  if (page1 != page0) {
    t_validPages[slot1] = page1;
  }
  return true;
}

// Guest globals (TU3).
constexpr uint32_t kPoseTablesBase = 0x83AA56C8;
constexpr uint32_t kPoseTable980Offset = 704;   // 0x2C0
constexpr uint32_t kModelTable976Offset = 976;  // 0x3D0 (used by sub_8371EE68)
constexpr uint32_t kPoseTableE00Offset = 1104;  // 0x450
constexpr uint32_t kPoseTable1152Offset = 1152; // 0x480
constexpr uint32_t kPoseTableAD0Offset = 1216;  // 0x4C0
constexpr uint32_t kActiveRenderBufIdx = 0x84C3DA38;

constexpr uint32_t kRenderObjectTable = 0x84C3DC60;
constexpr uint32_t kRenderObjectStride = 24;
constexpr uint32_t kRenderObjectCount = 160;

constexpr uint32_t kCharSlotsBase = 0x8565B4F0;
constexpr uint32_t kCharSlotStride = 0x5B10;
constexpr uint32_t kCharSlotCount = 16;
constexpr uint32_t kCharPosXOffset = 0x270;
constexpr uint32_t kCharHealthOffset = 0x591E;

// Any displacement above this threshold in a single logic frame is treated as
// a teleport / camera-cut staging jump / pool reuse and snaps to Curr.
constexpr float kTeleportThreshold = 4.0f;
constexpr float kTeleportThresholdSq = kTeleportThreshold * kTeleportThreshold;

// Orthogonality / scale bounds outside which affine decomposition falls back
// cleanly to Curr (prevents shear distortion and dismemberment spikes).
constexpr float kMinBoneScale = 1e-4f;
constexpr float kMaxAxisDot = 0.08f;
constexpr float kMinDet = 1e-4f;
constexpr float kMaxScaleJumpRatio = 2.5f;

struct Vec3 {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
};

struct Quat {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
  float w = 1.0f;
};

struct DecomposedPose {
  bool validAffine = false;
  bool mirrored = false;
  Quat rot{};
  Vec3 trans{};
  Vec3 scale{1.0f, 1.0f, 1.0f};
  float raw[4][4] = {};
};

inline float Dot3(const Vec3& a, const Vec3& b) {
  return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline Vec3 Cross3(const Vec3& a, const Vec3& b) {
  return {
      a.y * b.z - a.z * b.y,
      a.z * b.x - a.x * b.z,
      a.x * b.y - a.y * b.x,
  };
}

inline float LengthSq3(const Vec3& a) { return Dot3(a, a); }
inline float Length3(const Vec3& a) { return std::sqrt(LengthSq3(a)); }

inline Vec3 Normalize3(const Vec3& a) {
  float len = Length3(a);
  if (len <= 1e-12f) return {0.0f, 0.0f, 0.0f};
  float inv = 1.0f / len;
  return {a.x * inv, a.y * inv, a.z * inv};
}

inline Quat NormalizeQuat(const Quat& q) {
  float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
  if (n2 <= 1e-12f || !std::isfinite(n2)) return {0.0f, 0.0f, 0.0f, 1.0f};
  float inv = 1.0f / std::sqrt(n2);
  return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

// Converts a 3x3 orthonormal rotation matrix M[row][col] into a unit quaternion.
// Matches Mat3FromQuat() below so Quat(M) -> Mat3(q) is exact.
Quat Mat3ToQuat(const float m[3][3]) {
  float trace = m[0][0] + m[1][1] + m[2][2];
  Quat q;
  if (trace > 0.0f) {
    float s = std::sqrt(trace + 1.0f) * 2.0f;
    q.w = 0.25f * s;
    q.x = (m[2][1] - m[1][2]) / s;
    q.y = (m[0][2] - m[2][0]) / s;
    q.z = (m[1][0] - m[0][1]) / s;
  } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
    float s = std::sqrt(std::max(1.0f + m[0][0] - m[1][1] - m[2][2], 1e-8f)) * 2.0f;
    q.w = (m[2][1] - m[1][2]) / s;
    q.x = 0.25f * s;
    q.y = (m[0][1] + m[1][0]) / s;
    q.z = (m[0][2] + m[2][0]) / s;
  } else if (m[1][1] > m[2][2]) {
    float s = std::sqrt(std::max(1.0f + m[1][1] - m[0][0] - m[2][2], 1e-8f)) * 2.0f;
    q.w = (m[0][2] - m[2][0]) / s;
    q.x = (m[0][1] + m[1][0]) / s;
    q.y = 0.25f * s;
    q.z = (m[1][2] + m[2][1]) / s;
  } else {
    float s = std::sqrt(std::max(1.0f + m[2][2] - m[0][0] - m[1][1], 1e-8f)) * 2.0f;
    q.w = (m[1][0] - m[0][1]) / s;
    q.x = (m[0][2] + m[2][0]) / s;
    q.y = (m[1][2] + m[2][1]) / s;
    q.z = 0.25f * s;
  }
  return NormalizeQuat(q);
}

void QuatToMat3Scaled(const Quat& q, float s, float out[3][3]) {
  float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
  float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
  float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;

  out[0][0] = s * (1.0f - 2.0f * (yy + zz));
  out[0][1] = s * (2.0f * (xy - wz));
  out[0][2] = s * (2.0f * (xz + wy));

  out[1][0] = s * (2.0f * (xy + wz));
  out[1][1] = s * (1.0f - 2.0f * (xx + zz));
  out[1][2] = s * (2.0f * (yz - wx));

  out[2][0] = s * (2.0f * (xz - wy));
  out[2][1] = s * (2.0f * (yz + wx));
  out[2][2] = s * (1.0f - 2.0f * (xx + yy));
}

// Shortest-path normalized linear interpolation (NLERP).
// Over 60 Hz logic intervals, per-frame bone/part angular deltas are small
// enough that NLERP matches SLERP visually while avoiding acos/sin overhead.
inline Quat SlerpQuat(Quat a, Quat b, float t) {
  float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
  if (dot < 0.0f) {
    b = {-b.x, -b.y, -b.z, -b.w};
  }
  return NormalizeQuat({
      a.x + (b.x - a.x) * t,
      a.y + (b.y - a.y) * t,
      a.z + (b.z - a.z) * t,
      a.w + (b.w - a.w) * t,
  });
}

inline void LoadMat4BE(const uint8_t* srcBE, float out[4][4]) {
#if defined(__SSSE3__) || defined(__AVX2__)
  const __m128i shuf = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  for (int r = 0; r < 4; r++) {
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(srcBE + r * 16));
    v = _mm_shuffle_epi8(v, shuf);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out[r]), v);
  }
#else
  const uint32_t* u = reinterpret_cast<const uint32_t*>(srcBE);
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 4; c++) {
      uint32_t bits = rex::byte_swap(u[r * 4 + c]);
      float val;
      std::memcpy(&val, &bits, sizeof(val));
      out[r][c] = val;
    }
  }
#endif
}

inline void StoreMat4BE(const float in[4][4], uint8_t* dstBE) {
#if defined(__SSSE3__) || defined(__AVX2__)
  const __m128i shuf = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  for (int r = 0; r < 4; r++) {
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in[r]));
    v = _mm_shuffle_epi8(v, shuf);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dstBE + r * 16), v);
  }
#else
  uint32_t* u = reinterpret_cast<uint32_t*>(dstBE);
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 4; c++) {
      uint32_t bits;
      std::memcpy(&bits, &in[r][c], sizeof(bits));
      u[r * 4 + c] = rex::byte_swap(bits);
    }
  }
#endif
}

// Decomposes a big-endian 64B row-major 4x4 affine matrix into rotation quat,
// per-axis scale, handedness (mirrored), and translation. Marks
// validAffine=false for degenerate, collapsed (zero-scale dismemberment), or
// sheared matrices.
DecomposedPose DecomposeFromBE64(const uint8_t* srcBE) {
  DecomposedPose out{};
  LoadMat4BE(srcBE, out.raw);

  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 4; c++) {
      if (!std::isfinite(out.raw[r][c])) {
        return out;
      }
    }
  }
  if (std::abs(out.raw[0][3]) > 1e-3f || std::abs(out.raw[1][3]) > 1e-3f ||
      std::abs(out.raw[2][3]) > 1e-3f) {
    return out;
  }

  Vec3 r0{out.raw[0][0], out.raw[0][1], out.raw[0][2]};
  Vec3 r1{out.raw[1][0], out.raw[1][1], out.raw[1][2]};
  Vec3 r2{out.raw[2][0], out.raw[2][1], out.raw[2][2]};

  float s0 = Length3(r0);
  float s1 = Length3(r1);
  float s2 = Length3(r2);
  float minS = std::min({s0, s1, s2});
  if (minS <= kMinBoneScale) {
    return out;
  }

  Vec3 u0{r0.x / s0, r0.y / s0, r0.z / s0};
  Vec3 u1{r1.x / s1, r1.y / s1, r1.z / s1};
  Vec3 u2{r2.x / s2, r2.y / s2, r2.z / s2};

  if (std::abs(Dot3(u0, u1)) > kMaxAxisDot ||
      std::abs(Dot3(u0, u2)) > kMaxAxisDot ||
      std::abs(Dot3(u1, u2)) > kMaxAxisDot) {
    return out;
  }

  float det = Dot3(u0, Cross3(u1, u2));
  if (std::abs(det) <= kMinDet) {
    return out;
  }
  const bool mirrored = (det < 0.0f);
  if (mirrored) {
    u2 = {-u2.x, -u2.y, -u2.z};
  }

  // Re-orthonormalize via Gram-Schmidt (u0 is already unit length).
  u2 = Normalize3(Cross3(u0, u1));
  u1 = Cross3(u2, u0);

  float rotM[3][3] = {
      {u0.x, u0.y, u0.z},
      {u1.x, u1.y, u1.z},
      {u2.x, u2.y, u2.z},
  };
  out.rot = Mat3ToQuat(rotM);
  out.scale = {s0, s1, s2};
  out.mirrored = mirrored;
  out.trans = {out.raw[3][0], out.raw[3][1], out.raw[3][2]};
  out.validAffine = true;
  return out;
}

// Synthesizes a row-major 4x4 float matrix between prev and curr at alpha,
// snapping safely to curr on cut flags, invalid/mismatched decompositions,
// sudden scale pops, or displacements above kTeleportThreshold.
void InterpolateDecomposedMat4(const DecomposedPose& prev,
                               const DecomposedPose& curr, float alpha, bool cut,
                               float out[4][4]) {
  if (cut || alpha >= 0.999f || !prev.validAffine || !curr.validAffine ||
      prev.mirrored != curr.mirrored ||
      std::memcmp(prev.raw, curr.raw, sizeof(curr.raw)) == 0) {
    std::memcpy(out, curr.raw, sizeof(curr.raw));
    return;
  }
  auto scaleJump = [](float a, float b) {
    return b > a * kMaxScaleJumpRatio || a > b * kMaxScaleJumpRatio;
  };
  if (scaleJump(prev.scale.x, curr.scale.x) ||
      scaleJump(prev.scale.y, curr.scale.y) ||
      scaleJump(prev.scale.z, curr.scale.z)) {
    std::memcpy(out, curr.raw, sizeof(curr.raw));
    return;
  }
  Vec3 delta{
      curr.trans.x - prev.trans.x,
      curr.trans.y - prev.trans.y,
      curr.trans.z - prev.trans.z,
  };
  if (LengthSq3(delta) > kTeleportThresholdSq) {
    std::memcpy(out, curr.raw, sizeof(curr.raw));
    return;
  }

  Quat q = SlerpQuat(prev.rot, curr.rot, alpha);
  const float sx = prev.scale.x + (curr.scale.x - prev.scale.x) * alpha;
  const float sy = prev.scale.y + (curr.scale.y - prev.scale.y) * alpha;
  const float sz = (prev.scale.z + (curr.scale.z - prev.scale.z) * alpha) *
                   (curr.mirrored ? -1.0f : 1.0f);
  float m3[3][3];
  QuatToMat3Scaled(q, 1.0f, m3);

  const float scales[3] = {sx, sy, sz};
  for (int r = 0; r < 3; r++) {
    out[r][0] = m3[r][0] * scales[r];
    out[r][1] = m3[r][1] * scales[r];
    out[r][2] = m3[r][2] * scales[r];
    out[r][3] = curr.raw[r][3];
  }
  out[3][0] = prev.trans.x + delta.x * alpha;
  out[3][1] = prev.trans.y + delta.y * alpha;
  out[3][2] = prev.trans.z + delta.z * alpha;
  out[3][3] = curr.raw[3][3];
}

// --- Guest render table / character slot snapshot ---

struct CharSlotSnap {
  bool valid = false;
  uint16_t health = 0;
  Vec3 pos{};
};

struct RenderEntrySnap {
  uint32_t objectPtr = 0;
  uint32_t modelPtr = 0;
  uint16_t typeId = 0;
  uint8_t kind = 0;
  uint8_t groupSlot = 255;
  uint8_t active = 0;
  int8_t charSlot = -1;
};

struct LogicalPoseKey {
  uint8_t readerKind = 0; // 0 = 980, 1 = AD0, 2 = E00
  uint8_t aux = 0;        // 980: (arg3!=0), AD0: 0, E00: arg3 & 0xFF
  uint16_t partIdx = 0;
  uint32_t entryPtr = 0;

  bool operator==(const LogicalPoseKey& o) const {
    return readerKind == o.readerKind && aux == o.aux && partIdx == o.partIdx &&
           entryPtr == o.entryPtr;
  }
};

inline uint64_t PackPoseKey(const LogicalPoseKey& k) {
  return (uint64_t(k.entryPtr) << 32) | (uint64_t(k.partIdx) << 16) |
         (uint64_t(k.readerKind) << 8) | uint64_t(k.aux);
}

inline uint64_t HashPoseKey64(uint64_t k) {
  k ^= k >> 33;
  k *= 0xff51afd7ed558ccdULL;
  k ^= k >> 33;
  return k;
}

struct PoseWantedItem {
  LogicalPoseKey key{};
  uint32_t lastArg3 = 0;
};

struct PoseSnap {
  uint32_t guestAddr = 0;
  uint32_t altGuestAddr = 0;
  uint32_t modelPtr = 0;
  uint16_t typeId = 0;
  bool hasRenderedPose = false;
  DecomposedPose pose{};
  DecomposedPose altPose{};
  DecomposedPose renderedPose{};
  bool hasVec1152 = false;
  bool hasAltVec1152 = false;
  bool hasRenderedVec1152 = false;
  uint32_t guestAddr1152 = 0;
  uint32_t altGuestAddr1152 = 0;
  Vec3 vec1152{};
  Vec3 altVec1152{};
  Vec3 renderedVec1152{};
};

// Cache-friendly open-addressing hash index over a dense value vector.
// Uses a generation counter so Clear() is O(1) with zero heap churn across
// logic frames (key slots are 16 bytes -> 4 slots per 64B cache line).
template <typename Value>
class FlatPoseMap {
 public:
  struct Slot {
    uint64_t key = 0;
    uint32_t gen = 0;
    uint32_t valIdx = 0;
  };

  void Clear() {
    values_.clear();
    if (++gen_ == 0) {
      for (auto& s : slots_) {
        s.gen = 0;
      }
      gen_ = 1;
    }
  }

  void Reserve(size_t count) {
    if (count > values_.capacity()) {
      values_.reserve(count);
    }
    size_t needed = 64;
    while (needed < count * 2) {
      needed <<= 1;
    }
    if (needed > slots_.size()) {
      Rehash(needed);
    }
  }

  Value* Find(uint64_t key) {
    if (slots_.empty()) {
      return nullptr;
    }
    const size_t mask = slots_.size() - 1;
    size_t idx = size_t(HashPoseKey64(key)) & mask;
    for (;;) {
      const Slot& s = slots_[idx];
      if (s.gen != gen_) {
        return nullptr;
      }
      if (s.key == key) {
        return &values_[s.valIdx];
      }
      idx = (idx + 1) & mask;
    }
  }

  const Value* Find(uint64_t key) const {
    return const_cast<FlatPoseMap*>(this)->Find(key);
  }

  // Returns pointer to existing or newly inserted value; sets *inserted if new.
  Value& EmplaceOrGet(uint64_t key, bool* inserted = nullptr) {
    if (slots_.empty() || (values_.size() + 1) * 2 > slots_.size()) {
      size_t nextCap = slots_.empty() ? 256 : slots_.size() * 2;
      Rehash(nextCap);
    }
    const size_t mask = slots_.size() - 1;
    size_t idx = size_t(HashPoseKey64(key)) & mask;
    for (;;) {
      Slot& s = slots_[idx];
      if (s.gen != gen_) {
        s.key = key;
        s.gen = gen_;
        s.valIdx = uint32_t(values_.size());
        values_.emplace_back();
        if (inserted) *inserted = true;
        return values_.back();
      }
      if (s.key == key) {
        if (inserted) *inserted = false;
        return values_[s.valIdx];
      }
      idx = (idx + 1) & mask;
    }
  }

  std::vector<Value>& Values() { return values_; }
  const std::vector<Value>& Values() const { return values_; }

 private:
  void Rehash(size_t newCap) {
    std::vector<Slot> next(newCap);
    const size_t mask = newCap - 1;
    for (const Slot& old : slots_) {
      if (old.gen != gen_) {
        continue;
      }
      size_t idx = size_t(HashPoseKey64(old.key)) & mask;
      while (next[idx].gen == 1) {
        idx = (idx + 1) & mask;
      }
      next[idx] = {old.key, 1u, old.valIdx};
    }
    slots_.swap(next);
    gen_ = 1;
  }

  std::vector<Slot> slots_;
  std::vector<Value> values_;
  uint32_t gen_ = 1;
};

struct FrameSnapshot {
  uint64_t logicFrameId = 0;
  std::array<CharSlotSnap, kCharSlotCount> chars{};
  std::array<RenderEntrySnap, kRenderObjectCount> entries{};
  FlatPoseMap<PoseSnap> poses;

  void Clear() {
    logicFrameId = 0;
    poses.Clear();
  }
};

// Cross-thread bridge (main logic thread at sub_822F0CA8 <-> render thread at sub_8247EA10).
std::mutex g_bridgeMutex;
std::vector<PoseWantedItem> g_wantedPoses;
FrameSnapshot g_pendingSnap{};
FrameSnapshot g_scratchSnap{};  // Recycled on main thread to avoid heap churn
bool g_pendingReady = false;

// Render-thread owned active snapshots (S[n-1], S[n]) + continuity table.
FrameSnapshot g_prevFrame{};
FrameSnapshot g_currFrame{};
bool g_hasPrevFrame = false;
bool g_hasCurrFrame = false;
std::array<bool, kRenderObjectCount> g_entryCut{};
uint64_t g_activeRenderLogicFrame = 0;

// Wanted poses collected during the current logic frame on the render thread.
FlatPoseMap<PoseWantedItem> g_renderWantedMap;

// Per-logic-frame caches for direct override part matrices (sub_8247DAC8 when
// bypassing pose readers) and anchor-local cloth matrices (sub_8371A9A0 inside
// sub_82482F80).
struct DirectPoseSnap {
  uint32_t entryPtr = 0;
  uint32_t modelPtr = 0;
  uint16_t typeId = 0;
  DecomposedPose pose{};
};
FlatPoseMap<DirectPoseSnap> g_prevDirectPoses;
FlatPoseMap<DirectPoseSnap> g_currDirectPoses;
uint64_t g_prevDirectLogicFrame = 0;
uint64_t g_currDirectLogicFrame = 0;

FlatPoseMap<DirectPoseSnap> g_prevClothPoses;
FlatPoseMap<DirectPoseSnap> g_currClothPoses;
uint64_t g_prevClothLogicFrame = 0;
uint64_t g_currClothLogicFrame = 0;

thread_local uint32_t t_activeClothEntryPtr = 0;
thread_local bool t_inClothBuildScope = false;

int EntryIndexFromPtr(uint32_t entryPtr) {
  if (entryPtr < kRenderObjectTable) return -1;
  uint32_t off = entryPtr - kRenderObjectTable;
  if (off >= kRenderObjectCount * kRenderObjectStride ||
      (off % kRenderObjectStride) != 0) {
    return -1;
  }
  return int(off / kRenderObjectStride);
}

int CharSlotFromObjectPtr(uint32_t objPtr) {
  if (objPtr < kCharSlotsBase) return -1;
  uint32_t off = objPtr - kCharSlotsBase;
  if (off >= kCharSlotCount * kCharSlotStride ||
      (off % kCharSlotStride) != 0) {
    return -1;
  }
  return int(off / kCharSlotStride);
}

// Resolves a 64B pose matrix guest virtual address matching sub_83751980,
// sub_83751AD0, or sub_83751E00. Returns 0 when the entry's buffer byte is 255
// (identity sentinel) or pointer chain is null.
// When verifyTargetReadable is false (TryReadInterpolatedPose64 hit check,
// which never dereferences the returned address), avoids QueryProtect locks.
uint32_t ResolvePoseGuestAddr(uint8_t readerKind, uint32_t entryPtr,
                              uint32_t partIdx, uint32_t arg3,
                              int activeIdxOverride = -1,
                              bool verifyTargetReadable = true) {
  if (!IsGuestReadable(entryPtr, 24)) return 0;
  uint32_t modelOff = ng2::guest::Load32(entryPtr);

  if (readerKind == 0) {
    uint8_t buf = 255;
    if (arg3 != 0) {
      buf = *ng2::guest::Virtual(entryPtr + 10);
    } else {
      uint32_t activeIdx = (activeIdxOverride >= 0)
                               ? uint32_t(activeIdxOverride)
                               : ng2::guest::Load32(kActiveRenderBufIdx);
      if (activeIdx > 4) return 0;
      buf = *ng2::guest::Virtual(entryPtr + activeIdx + 17);
    }
    if (buf >= 8) return 0;
    uint32_t pool = ng2::guest::Load32(kPoseTablesBase + kPoseTable980Offset +
                                       uint32_t(buf) * 4);
    if (!pool) return 0;
    uint32_t addr = pool + partIdx * 64 + modelOff;
    return (!verifyTargetReadable || IsGuestReadable(addr, 64)) ? addr : 0;
  }

  if (readerKind == 1) {
    if (arg3 > 4) return 0;
    uint8_t buf = *ng2::guest::Virtual(entryPtr + arg3 + 17);
    if (buf >= 16) return 0;
    uint32_t pool = ng2::guest::Load32(kPoseTablesBase + kPoseTableAD0Offset +
                                       uint32_t(buf) * 4);
    if (!pool) return 0;
    uint32_t slot = partIdx * 2 + arg3;
    uint32_t addr = pool + slot * 64 + modelOff;
    return (!verifyTargetReadable || IsGuestReadable(addr, 64)) ? addr : 0;
  }

  // readerKind == 2 (sub_83751E00)
  if (arg3 > 4) return 0;
  uint8_t buf = *ng2::guest::Virtual(entryPtr + arg3 + 17);
  if (buf >= 16) return 0;
  uint32_t pool = ng2::guest::Load32(kPoseTablesBase + kPoseTableE00Offset +
                                     uint32_t(buf) * 4);
  if (!pool) return 0;
  uint32_t addr = pool + arg3 * 64 + modelOff;
  return (!verifyTargetReadable || IsGuestReadable(addr, 64)) ? addr : 0;
}

inline Vec3 LoadVec3BE(const uint8_t* ptr) {
  const auto* be = reinterpret_cast<const uint32_t*>(ptr);
  auto loadF = [&](int idx) {
    uint32_t v = rex::byte_swap(be[idx]);
    float f;
    std::memcpy(&f, &v, sizeof(f));
    return f;
  };
  return {loadF(0), loadF(1), loadF(2)};
}

inline void StoreVec3BE(uint8_t* ptr, const Vec3& v) {
  auto* be = reinterpret_cast<uint32_t*>(ptr);
  auto storeF = [&](int idx, float f) {
    uint32_t u;
    std::memcpy(&u, &f, sizeof(u));
    be[idx] = rex::byte_swap(u);
  };
  storeF(0, v.x);
  storeF(1, v.y);
  storeF(2, v.z);
}

uint32_t ResolvePose1152GuestAddr(uint32_t entryPtr, uint32_t arg3,
                                  bool verifyTargetReadable = true) {
  if (arg3 > 4 || !IsGuestReadable(entryPtr, 24)) return 0;
  uint8_t buf = *ng2::guest::Virtual(entryPtr + arg3 + 17);
  if (buf >= 16) return 0;
  uint32_t pool = ng2::guest::Load32(kPoseTablesBase + kPoseTable1152Offset +
                                     uint32_t(buf) * 4);
  if (!pool) return 0;
  uint32_t modelOff = ng2::guest::Load32(entryPtr);
  uint32_t addr = pool + arg3 * 16 + modelOff;
  return (!verifyTargetReadable || IsGuestReadable(addr, 16)) ? addr : 0;
}

void CaptureVec1152IntoSnap(PoseSnap& ps, uint32_t entryPtr, uint32_t arg3,
                            bool captureAlt) {
  ps.hasVec1152 = false;
  ps.hasAltVec1152 = false;
  ps.hasRenderedVec1152 = false;
  ps.guestAddr1152 = 0;
  ps.altGuestAddr1152 = 0;
  uint32_t addr1152 = ResolvePose1152GuestAddr(entryPtr, arg3);
  if (!addr1152) return;
  ps.hasVec1152 = true;
  ps.guestAddr1152 = addr1152;
  ps.vec1152 = LoadVec3BE(ng2::guest::Virtual(addr1152));
  if (captureAlt && arg3 <= 1) {
    uint32_t altAddr1152 = ResolvePose1152GuestAddr(entryPtr, arg3 ^ 1u);
    if (altAddr1152 && altAddr1152 != addr1152) {
      ps.hasAltVec1152 = true;
      ps.altGuestAddr1152 = altAddr1152;
      ps.altVec1152 = LoadVec3BE(ng2::guest::Virtual(altAddr1152));
    }
  }
}

// Re-evaluates arg3 at handoff:
// - rk==0 (980) encodes (arg3!=0) in key.aux; aux==0 uses activeIdx.
// - rk==1 (AD0) and rk==2 (E00, when arg3<=1) alternate arg3 (0/1) with the
//   active render buffer index (0x84C3DA38).
uint32_t ComputeCurrentArg3ForWanted(const PoseWantedItem& item) {
  if (item.key.readerKind == 0 || (item.key.readerKind == 2 && item.key.aux != 0)) {
    return item.key.aux;
  }
  uint32_t activeIdx = ng2::guest::Load32(kActiveRenderBufIdx);
  if (activeIdx <= 4) {
    return activeIdx;
  }
  return item.lastArg3;
}

LogicalPoseKey MakePoseKey(uint8_t readerKind, uint32_t entryPtr,
                           uint32_t partIdx, uint32_t arg3) {
  LogicalPoseKey k{};
  k.readerKind = readerKind;
  k.entryPtr = entryPtr;
  k.partIdx = uint16_t(partIdx & 0xFFFFu);
  if (readerKind == 0) {
    k.aux = arg3 != 0 ? 1 : 0;
  } else if (readerKind == 1) {
    k.aux = 0; // AD0 toggles arg3 (0/1) per buffer parity; group same part across frames.
  } else {
    // E00 also toggles arg3 (0/1) per buffer parity via 0x84C3DA38 in sub_823FD810.
    k.aux = (arg3 <= 1) ? 0 : uint8_t(arg3 & 0xFFu);
  }
  return k;
}

bool IsEntryCut(uint32_t entryPtr) {
  int idx = EntryIndexFromPtr(entryPtr);
  if (idx >= 0) {
    return g_entryCut[size_t(idx)];
  }
  return !g_hasPrevFrame || !g_hasCurrFrame ||
         g_currFrame.logicFrameId > g_prevFrame.logicFrameId + 1;
}

void RecomputeEntryContinuity() {
  const bool globalCut =
      !g_hasPrevFrame || !g_hasCurrFrame ||
      g_currFrame.logicFrameId > g_prevFrame.logicFrameId + 1;

  for (uint32_t i = 0; i < kRenderObjectCount; i++) {
    if (globalCut) {
      g_entryCut[i] = true;
      continue;
    }
    const RenderEntrySnap& p = g_prevFrame.entries[i];
    const RenderEntrySnap& c = g_currFrame.entries[i];
    if (p.active == 0 || c.active == 0 || p.objectPtr == 0 || c.objectPtr == 0) {
      g_entryCut[i] = true;
      continue;
    }
    if (p.objectPtr != c.objectPtr || p.modelPtr != c.modelPtr ||
        p.typeId != c.typeId || p.kind != c.kind) {
      g_entryCut[i] = true;
      continue;
    }
    if (c.charSlot >= 0) {
      const CharSlotSnap& pc = g_prevFrame.chars[size_t(c.charSlot)];
      const CharSlotSnap& cc = g_currFrame.chars[size_t(c.charSlot)];
      if (!pc.valid || !cc.valid) {
        g_entryCut[i] = true;
        continue;
      }
      Vec3 d{cc.pos.x - pc.pos.x, cc.pos.y - pc.pos.y, cc.pos.z - pc.pos.z};
      if (LengthSq3(d) > kTeleportThresholdSq) {
        g_entryCut[i] = true;
        continue;
      }
    }
    g_entryCut[i] = false;
  }
}

void RotateAuxPoseCachesForNewFrame() {
  if (g_currDirectLogicFrame != 0 &&
      g_currDirectLogicFrame + 1 == g_activeRenderLogicFrame) {
    std::swap(g_prevDirectPoses, g_currDirectPoses);
    g_prevDirectLogicFrame = g_currDirectLogicFrame;
  } else {
    g_prevDirectPoses.Clear();
    g_prevDirectLogicFrame = 0;
  }
  g_currDirectPoses.Clear();
  g_currDirectLogicFrame = g_activeRenderLogicFrame;

  if (g_currClothLogicFrame != 0 &&
      g_currClothLogicFrame + 1 == g_activeRenderLogicFrame) {
    std::swap(g_prevClothPoses, g_currClothPoses);
    g_prevClothLogicFrame = g_currClothLogicFrame;
  } else {
    g_prevClothPoses.Clear();
    g_prevClothLogicFrame = 0;
  }
  g_currClothPoses.Clear();
  g_currClothLogicFrame = g_activeRenderLogicFrame;
}

}  // namespace

void Reset() {
  {
    std::lock_guard lock(g_bridgeMutex);
    g_wantedPoses.clear();
    g_pendingSnap.Clear();
    g_scratchSnap.Clear();
    g_pendingReady = false;
  }
  g_readableEpoch.fetch_add(1, std::memory_order_release);
  g_prevFrame.Clear();
  g_currFrame.Clear();
  g_hasPrevFrame = false;
  g_hasCurrFrame = false;
  g_entryCut.fill(true);
  g_activeRenderLogicFrame = 0;
  g_renderWantedMap.Clear();
  g_prevDirectPoses.Clear();
  g_currDirectPoses.Clear();
  g_prevDirectLogicFrame = 0;
  g_currDirectLogicFrame = 0;
  g_prevClothPoses.Clear();
  g_currClothPoses.Clear();
  g_prevClothLogicFrame = 0;
  g_currClothLogicFrame = 0;
}

void OnLogicHandoff() {
  if (!ng2::high_fps::IsLogicActive()) {
    return;
  }
  g_readableEpoch.fetch_add(1, std::memory_order_release);

  FrameSnapshot& snap = g_scratchSnap;
  snap.Clear();
  // LogicFrameId() has not yet been incremented for this render pass; +1 gives
  // the exact id OnRenderSubFrameBegin() assigns when render wakes up.
  snap.logicFrameId = ng2::high_fps::LogicFrameId() + 1;

  for (uint32_t i = 0; i < kCharSlotCount; i++) {
    uint32_t base = kCharSlotsBase + i * kCharSlotStride;
    float px = ng2::guest::LoadFloat(base + kCharPosXOffset + 0);
    float py = ng2::guest::LoadFloat(base + kCharPosXOffset + 4);
    float pz = ng2::guest::LoadFloat(base + kCharPosXOffset + 8);
    uint16_t hp = ng2::guest::Load16(base + kCharHealthOffset);
    CharSlotSnap& cs = snap.chars[i];
    cs.health = hp;
    cs.pos = {px, py, pz};
    cs.valid = std::isfinite(px) && std::isfinite(py) && std::isfinite(pz);
  }

  for (uint32_t i = 0; i < kRenderObjectCount; i++) {
    uint32_t ptr = kRenderObjectTable + i * kRenderObjectStride;
    RenderEntrySnap& re = snap.entries[i];
    re.active = *ng2::guest::Virtual(ptr + 16);
    re.kind = *ng2::guest::Virtual(ptr + 10);
    re.groupSlot = *ng2::guest::Virtual(ptr + 15);
    re.typeId = ng2::guest::Load16(ptr + 4);
    re.objectPtr = ng2::guest::Load32(ptr + 0);
    re.modelPtr = re.objectPtr;
    re.charSlot = int8_t(CharSlotFromObjectPtr(re.objectPtr));
  }

  std::lock_guard lock(g_bridgeMutex);
  snap.poses.Reserve(g_wantedPoses.size());
  for (const PoseWantedItem& item : g_wantedPoses) {
    uint32_t arg3 = ComputeCurrentArg3ForWanted(item);
    uint32_t addr = ResolvePoseGuestAddr(item.key.readerKind, item.key.entryPtr,
                                         item.key.partIdx, arg3);
    if (!addr) {
      continue;
    }
    PoseSnap& ps = snap.poses.EmplaceOrGet(PackPoseKey(item.key));
    ps.guestAddr = addr;
    ps.altGuestAddr = 0;
    ps.modelPtr = ng2::guest::Load32(item.key.entryPtr);
    ps.typeId = ng2::guest::Load16(item.key.entryPtr + 4);
    ps.hasRenderedPose = false;
    ps.pose = DecomposeFromBE64(ng2::guest::Virtual(addr));
    // Also capture the opposite double-buffer slot (activeIdx ^ 1) for
    // active-buffer-dependent readers (980 with aux==0, AD0) so a buffer flip
    // between sub_822F0CA8 and sub_8247EA10 still hits the exact snapshot.
    if (item.key.readerKind == 0 && item.key.aux == 0) {
      uint32_t activeIdx = ng2::guest::Load32(kActiveRenderBufIdx);
      if (activeIdx <= 1) {
        uint32_t altAddr = ResolvePoseGuestAddr(
            0, item.key.entryPtr, item.key.partIdx, 0, int(activeIdx ^ 1u));
        if (altAddr && altAddr != addr) {
          ps.altGuestAddr = altAddr;
          ps.altPose = DecomposeFromBE64(ng2::guest::Virtual(altAddr));
        }
      }
    } else if ((item.key.readerKind == 1 ||
                (item.key.readerKind == 2 && item.key.aux == 0)) &&
               arg3 <= 1) {
      uint32_t altAddr = ResolvePoseGuestAddr(
          item.key.readerKind, item.key.entryPtr, item.key.partIdx, arg3 ^ 1u);
      if (altAddr && altAddr != addr) {
        ps.altGuestAddr = altAddr;
        ps.altPose = DecomposeFromBE64(ng2::guest::Virtual(altAddr));
      }
    }
    if (item.key.readerKind == 2) {
      CaptureVec1152IntoSnap(ps, item.key.entryPtr, arg3,
                            item.key.aux == 0 && arg3 <= 1);
    }
  }

  std::swap(g_pendingSnap, g_scratchSnap);
  g_pendingReady = true;
}

void OnPostRenderCopy() {
  if (!ng2::high_fps::IsLogicActive()) {
    return;
  }
  std::lock_guard lock(g_bridgeMutex);
  if (!g_pendingReady) {
    return;
  }
  // sub_837548F0 copies the staging render entries, flips 0x84C3DA38, and
  // populates the new active side's AD0 (64-part character/object poses),
  // E00 (root matrices), and 1152 (vec4 offsets) after sub_822F0CA8 returns.
  // Refresh ALL wanted poses (980 active-side, AD0, and E00+1152) here so AD0
  // limb/weapon poses stay in exact lockstep with E00 root matrices instead of
  // reading two logic ticks behind from the pre-copy buffer.
  for (uint32_t i = 0; i < kRenderObjectCount; i++) {
    uint32_t ptr = kRenderObjectTable + i * kRenderObjectStride;
    RenderEntrySnap& re = g_pendingSnap.entries[i];
    re.active = *ng2::guest::Virtual(ptr + 16);
    re.kind = *ng2::guest::Virtual(ptr + 10);
    re.groupSlot = *ng2::guest::Virtual(ptr + 15);
    re.typeId = ng2::guest::Load16(ptr + 4);
    re.objectPtr = ng2::guest::Load32(ptr + 0);
    re.modelPtr = re.objectPtr;
    re.charSlot = int8_t(CharSlotFromObjectPtr(re.objectPtr));
  }
  const uint32_t activeIdx = ng2::guest::Load32(kActiveRenderBufIdx);
  for (const PoseWantedItem& item : g_wantedPoses) {
    if (item.key.readerKind == 0 && item.key.aux != 0) {
      continue;
    }
    uint32_t arg3 = ComputeCurrentArg3ForWanted(item);
    uint32_t addr = ResolvePoseGuestAddr(item.key.readerKind, item.key.entryPtr,
                                         item.key.partIdx, arg3);
    if (!addr) {
      continue;
    }
    PoseSnap& ps = g_pendingSnap.poses.EmplaceOrGet(PackPoseKey(item.key));
    ps.guestAddr = addr;
    ps.altGuestAddr = 0;
    ps.modelPtr = ng2::guest::Load32(item.key.entryPtr);
    ps.typeId = ng2::guest::Load16(item.key.entryPtr + 4);
    ps.hasRenderedPose = false;
    ps.pose = DecomposeFromBE64(ng2::guest::Virtual(addr));
    if (item.key.readerKind == 0 && item.key.aux == 0 && activeIdx <= 1) {
      uint32_t altAddr = ResolvePoseGuestAddr(
          0, item.key.entryPtr, item.key.partIdx, 0, int(activeIdx ^ 1u));
      if (altAddr && altAddr != addr) {
        ps.altGuestAddr = altAddr;
        ps.altPose = DecomposeFromBE64(ng2::guest::Virtual(altAddr));
      }
    } else if ((item.key.readerKind == 1 ||
                (item.key.readerKind == 2 && item.key.aux == 0)) &&
               arg3 <= 1) {
      uint32_t altAddr = ResolvePoseGuestAddr(
          item.key.readerKind, item.key.entryPtr, item.key.partIdx, arg3 ^ 1u);
      if (altAddr && altAddr != addr) {
        ps.altGuestAddr = altAddr;
        ps.altPose = DecomposeFromBE64(ng2::guest::Virtual(altAddr));
      }
    }
    if (item.key.readerKind == 2) {
      CaptureVec1152IntoSnap(ps, item.key.entryPtr, arg3,
                            item.key.aux == 0 && arg3 <= 1);
    }
  }
}

void OnRenderFrameBegin() {
  if (!ng2::high_fps::IsActive()) {
    return;
  }

  // Only advance snapshot state once per logic frame (on Sub-Frame 0).
  const uint64_t curLogicId = ng2::high_fps::LogicFrameId();
  if (!ng2::high_fps::IsFirstSubFrame() && curLogicId == g_activeRenderLogicFrame) {
    return;
  }

  g_activeRenderLogicFrame = curLogicId;
  g_readableEpoch.fetch_add(1, std::memory_order_release);
  RotateAuxPoseCachesForNewFrame();

  std::lock_guard lock(g_bridgeMutex);
  if (g_pendingReady) {
    // Rotate buffers in-place (prev <- curr <- pending <- recycled prev) so
    // vector/hash-table capacities stay warm with zero heap allocations.
    if (g_hasCurrFrame) {
      std::swap(g_prevFrame, g_currFrame);
      g_hasPrevFrame = true;
    }
    std::swap(g_currFrame, g_pendingSnap);
    g_pendingReady = false;
    g_hasCurrFrame = true;
    RecomputeEntryContinuity();
  } else if (g_hasCurrFrame && g_currFrame.logicFrameId != curLogicId) {
    // Defensive cut if a logic frame skipped handoff (e.g. pause / loading).
    g_entryCut.fill(true);
  }
  g_wantedPoses.assign(g_renderWantedMap.Values().begin(), g_renderWantedMap.Values().end());
  g_renderWantedMap.Clear();
}

bool TryReadInterpolatedPose64(uint8_t readerKind, uint32_t outGuest,
                               uint32_t entryPtr, uint32_t partIdx,
                               uint32_t arg3) {
  if (!ng2::high_fps::IsActive() || !g_hasCurrFrame) {
    return false;
  }
  const LogicalPoseKey key = MakePoseKey(readerKind, entryPtr, partIdx, arg3);
  const uint64_t packedKey = PackPoseKey(key);
  if (ng2::high_fps::IsFirstSubFrame()) {
    bool inserted = false;
    PoseWantedItem& wanted = g_renderWantedMap.EmplaceOrGet(packedKey, &inserted);
    if (inserted) {
      wanted.key = key;
    }
    wanted.lastArg3 = arg3;
  }

  // Only compute address without QueryProtect: on a snapshot hit we read
  // directly from g_currFrame (already validated at handoff) and never
  // dereference liveAddr.
  uint32_t liveAddr =
      ResolvePoseGuestAddr(readerKind, entryPtr, partIdx, arg3, -1, false);
  if (liveAddr == 0) {
    // Identity sentinel (buf == 255): let original function write identity cleanly.
    return false;
  }

  PoseSnap* currSnapPtr = g_currFrame.poses.Find(packedKey);
  if (!currSnapPtr) {
    return false;
  }
  PoseSnap& currSnap = *currSnapPtr;
  const DecomposedPose* currPosePtr = nullptr;
  if (currSnap.guestAddr == liveAddr) {
    currPosePtr = &currSnap.pose;
  } else if (currSnap.altGuestAddr == liveAddr) {
    currPosePtr = &currSnap.altPose;
  } else {
    // Newly encountered pose (e.g. spawn or buffer slot swap on this frame):
    // return false so SF0 executes original guest reader and RecordFallbackPose64()
    // freezes live Curr for remaining sub-frames.
    return false;
  }
  if (!currSnap.hasRenderedPose) {
    currSnap.renderedPose = *currPosePtr;
    currSnap.hasRenderedPose = true;
  }

  const float alpha = ng2::high_fps::SubFrameAlpha();
  if (alpha >= 0.999f) {
    StoreMat4BE(currPosePtr->raw, ng2::guest::Virtual(outGuest));
    return true;
  }

  const bool entryCut = IsEntryCut(entryPtr);
  if (!entryCut && g_hasPrevFrame) {
    const PoseSnap* prevSnapPtr = g_prevFrame.poses.Find(packedKey);
    if (prevSnapPtr &&
        prevSnapPtr->modelPtr == currSnap.modelPtr &&
        prevSnapPtr->typeId == currSnap.typeId) {
      const DecomposedPose& prevPose = prevSnapPtr->hasRenderedPose
                                           ? prevSnapPtr->renderedPose
                                           : prevSnapPtr->pose;
      float outMat[4][4];
      InterpolateDecomposedMat4(prevPose, *currPosePtr, alpha, false, outMat);
      StoreMat4BE(outMat, ng2::guest::Virtual(outGuest));
      return true;
    }
  }

  StoreMat4BE(currPosePtr->raw, ng2::guest::Virtual(outGuest));
  return true;
}

void RecordFallbackPose64(uint8_t readerKind, uint32_t entryPtr, uint32_t partIdx,
                          uint32_t arg3, const uint8_t* mat64BE) {
  if (!ng2::high_fps::IsActive() || !g_hasCurrFrame) {
    return;
  }
  const LogicalPoseKey key = MakePoseKey(readerKind, entryPtr, partIdx, arg3);
  const uint64_t packedKey = PackPoseKey(key);
  if (ng2::high_fps::IsFirstSubFrame()) {
    bool inserted = false;
    PoseWantedItem& wanted = g_renderWantedMap.EmplaceOrGet(packedKey, &inserted);
    if (inserted) {
      wanted.key = key;
    }
    wanted.lastArg3 = arg3;
  }
  uint32_t liveAddr = ResolvePoseGuestAddr(readerKind, entryPtr, partIdx, arg3);
  if (!liveAddr) {
    return;
  }

  PoseSnap& ps = g_currFrame.poses.EmplaceOrGet(packedKey);
  ps.guestAddr = liveAddr;
  ps.altGuestAddr = 0;
  ps.modelPtr = ng2::guest::Load32(entryPtr);
  ps.typeId = ng2::guest::Load16(entryPtr + 4);
  ps.hasRenderedPose = false;
  ps.pose = DecomposeFromBE64(mat64BE);
  if (readerKind == 2) {
    CaptureVec1152IntoSnap(ps, entryPtr, arg3, false);
  }
  ps.renderedPose = ps.pose;
  ps.hasRenderedPose = true;
}

void RefreshCurrAD0AfterTwist(uint32_t entryPtr) {
  if (!ng2::high_fps::IsActive() || !g_hasCurrFrame || !IsGuestReadable(entryPtr, 24)) {
    return;
  }
  // Mirror sub_8371EE68's part index lookup (entry+10 -> 0x83AA56C8+976 ->
  // model -> sub[10]+28) to refresh the exact AD0 slot mutated in place.
  const uint8_t buf10 = *ng2::guest::Virtual(entryPtr + 10);
  if (buf10 == 255 || buf10 >= 16) {
    return;
  }
  const uint32_t table976 =
      ng2::guest::Load32(kPoseTablesBase + kModelTable976Offset + uint32_t(buf10) * 4);
  if (!table976) {
    return;
  }
  const uint32_t modelOff = ng2::guest::Load32(entryPtr);
  const uint32_t slotAddr = table976 + modelOff;
  if (!IsGuestReadable(slotAddr, 4)) {
    return;
  }
  const uint32_t ptr0 = ng2::guest::Load32(slotAddr);
  if (!ptr0 || !IsGuestReadable(ptr0, 4)) {
    return;
  }
  const uint32_t hdr = ng2::guest::Load32(ptr0);
  if (!hdr || !IsGuestReadable(hdr, 36)) {
    return;
  }
  if (ng2::guest::Load32(hdr + 20) <= 10) {
    return;
  }
  const uint32_t subArr = ng2::guest::Load32(hdr + 32);
  if (!subArr || !IsGuestReadable(subArr + 40, 4)) {
    return;
  }
  const uint32_t sub10 = ng2::guest::Load32(subArr + 40);
  if (!sub10 || !IsGuestReadable(sub10 + 28, 4)) {
    return;
  }
  const uint32_t partIdx = ng2::guest::Load32(sub10 + 28);
  const uint32_t activeIdx = ng2::guest::Load32(kActiveRenderBufIdx);
  const uint32_t liveAddr = ResolvePoseGuestAddr(1, entryPtr, partIdx, activeIdx);
  if (!liveAddr) {
    return;
  }
  const LogicalPoseKey key = MakePoseKey(1, entryPtr, partIdx, activeIdx);
  const uint64_t packedKey = PackPoseKey(key);
  const DecomposedPose twisted = DecomposeFromBE64(ng2::guest::Virtual(liveAddr));
  PoseSnap& ps = g_currFrame.poses.EmplaceOrGet(packedKey);
  if (ps.altGuestAddr == liveAddr) {
    ps.altPose = twisted;
  } else {
    ps.guestAddr = liveAddr;
    ps.pose = twisted;
  }
  ps.modelPtr = modelOff;
  ps.typeId = ng2::guest::Load16(entryPtr + 4);
  ps.renderedPose = twisted;
  ps.hasRenderedPose = true;
}

void InterpolateDirectPartMatrix(uint32_t entryPtr, uint32_t partIdx,
                                 uint32_t matGuestAddr) {
  if (!ng2::high_fps::IsActive() || !entryPtr || !matGuestAddr ||
      !IsGuestReadable(entryPtr, 24) || !IsGuestReadable(matGuestAddr, 64)) {
    return;
  }
  const uint64_t key = (uint64_t(entryPtr) << 16) | uint64_t(partIdx & 0xFFFFu);
  const uint32_t modelPtr = ng2::guest::Load32(entryPtr);
  const uint16_t typeId = ng2::guest::Load16(entryPtr + 4);
  uint8_t* hostPtr = ng2::guest::Virtual(matGuestAddr);

  DirectPoseSnap* currPtr = g_currDirectPoses.Find(key);
  // g_currDirectPoses is cleared at each logic frame's start. On a same-key
  // re-entry inside one pass, the guest matrix may already be our interpolated
  // output; sampling it again would compound the blend.
  if (!currPtr) {
    DirectPoseSnap& snap = g_currDirectPoses.EmplaceOrGet(key);
    snap.entryPtr = entryPtr;
    snap.modelPtr = modelPtr;
    snap.typeId = typeId;
    snap.pose = DecomposeFromBE64(hostPtr);
    currPtr = &snap;
  }

  const float alpha = ng2::high_fps::SubFrameAlpha();
  if (alpha >= 0.999f || IsEntryCut(entryPtr) ||
      g_prevDirectLogicFrame + 1 != g_currDirectLogicFrame) {
    StoreMat4BE(currPtr->pose.raw, hostPtr);
    return;
  }
  const DirectPoseSnap* prevPtr = g_prevDirectPoses.Find(key);
  if (!prevPtr || prevPtr->modelPtr != currPtr->modelPtr ||
      prevPtr->typeId != currPtr->typeId) {
    StoreMat4BE(currPtr->pose.raw, hostPtr);
    return;
  }
  float outMat[4][4];
  InterpolateDecomposedMat4(prevPtr->pose, currPtr->pose, alpha, false, outMat);
  StoreMat4BE(outMat, hostPtr);
}

ClothBuildScope::ClothBuildScope(uint32_t entryPtr)
    : prevEntryPtr_(t_activeClothEntryPtr), prevActive_(t_inClothBuildScope) {
  t_activeClothEntryPtr = entryPtr;
  t_inClothBuildScope = true;
}

ClothBuildScope::~ClothBuildScope() {
  t_activeClothEntryPtr = prevEntryPtr_;
  t_inClothBuildScope = prevActive_;
}

bool InClothBuildScope() { return t_inClothBuildScope; }

void InterpolateClothMatrix(uint32_t outGuest, uint32_t clothObj, uint32_t boneIdx) {
  if (!ng2::high_fps::IsActive() || !outGuest || !clothObj ||
      !IsGuestReadable(outGuest, 64)) {
    return;
  }
  const uint32_t entryPtr = t_activeClothEntryPtr;
  if (!entryPtr || !IsGuestReadable(entryPtr, 24)) {
    return;
  }
  const uint64_t key = (uint64_t(clothObj) << 16) | uint64_t(boneIdx & 0xFFFFu);
  const uint32_t modelPtr = ng2::guest::Load32(entryPtr);
  const uint16_t typeId = ng2::guest::Load16(entryPtr + 4);
  uint8_t* hostPtr = ng2::guest::Virtual(outGuest);

  DirectPoseSnap* currPtr = g_currClothPoses.Find(key);
  // g_currClothPoses is cleared at each logic frame's start; re-entry with the
  // same key in one pass must not sample an already-blended matrix.
  if (!currPtr) {
    DirectPoseSnap& snap = g_currClothPoses.EmplaceOrGet(key);
    snap.entryPtr = entryPtr;
    snap.modelPtr = modelPtr;
    snap.typeId = typeId;
    snap.pose = DecomposeFromBE64(hostPtr);
    currPtr = &snap;
  }

  const float alpha = ng2::high_fps::SubFrameAlpha();
  if (alpha >= 0.999f || IsEntryCut(entryPtr) ||
      g_prevClothLogicFrame + 1 != g_currClothLogicFrame) {
    StoreMat4BE(currPtr->pose.raw, hostPtr);
    return;
  }
  const DirectPoseSnap* prevPtr = g_prevClothPoses.Find(key);
  if (!prevPtr || prevPtr->entryPtr != currPtr->entryPtr ||
      prevPtr->modelPtr != currPtr->modelPtr ||
      prevPtr->typeId != currPtr->typeId) {
    StoreMat4BE(currPtr->pose.raw, hostPtr);
    return;
  }
  float outMat[4][4];
  InterpolateDecomposedMat4(prevPtr->pose, currPtr->pose, alpha, false, outMat);
  StoreMat4BE(outMat, hostPtr);
}

Pose1152Scope::Pose1152Scope(uint32_t entryPtr, bool includeParent,
                             bool enabled) {
  if (!enabled || !ng2::high_fps::IsActive() || !g_hasCurrFrame ||
      !g_hasPrevFrame) {
    return;
  }
  const float alpha = ng2::high_fps::SubFrameAlpha();
  if (alpha >= 0.999f) {
    return;
  }
  const uint32_t activeIdx = ng2::guest::Load32(kActiveRenderBufIdx);
  if (activeIdx > 4) {
    return;
  }
  PatchEntry(entryPtr, activeIdx, alpha);
  if (includeParent && IsGuestReadable(entryPtr, 24)) {
    const uint8_t parent = *ng2::guest::Virtual(entryPtr + 14);
    if (parent < kRenderObjectCount) {
      PatchEntry(kRenderObjectTable + uint32_t(parent) * kRenderObjectStride,
                 activeIdx, alpha);
    }
  }
}

void Pose1152Scope::PatchEntry(uint32_t entryPtr, uint32_t activeIdx,
                               float alpha) {
  if (savedCount_ >= kMaxSavedEntries || !IsGuestReadable(entryPtr, 24)) {
    return;
  }
  const uint32_t liveAddr = ResolvePose1152GuestAddr(entryPtr, activeIdx, true);
  if (!liveAddr) {
    return;
  }
  for (size_t i = 0; i < savedCount_; i++) {
    if (saved_[i].guestAddr == liveAddr) {
      return;
    }
  }
  const LogicalPoseKey key = MakePoseKey(2, entryPtr, 0, activeIdx);
  const uint64_t packedKey = PackPoseKey(key);
  PoseSnap* currSnapPtr = g_currFrame.poses.Find(packedKey);
  if (!currSnapPtr || !currSnapPtr->hasVec1152) {
    return;
  }
  PoseSnap& currSnap = *currSnapPtr;
  const Vec3* currVecPtr = nullptr;
  bool currAffine = false;
  if (currSnap.guestAddr1152 == liveAddr) {
    currVecPtr = &currSnap.vec1152;
    currAffine = currSnap.pose.validAffine;
  } else if (currSnap.hasAltVec1152 && currSnap.altGuestAddr1152 == liveAddr) {
    currVecPtr = &currSnap.altVec1152;
    currAffine = currSnap.altPose.validAffine;
  } else {
    return;
  }
  if (!currSnap.hasRenderedVec1152) {
    currSnap.renderedVec1152 = *currVecPtr;
    currSnap.hasRenderedVec1152 = true;
  }
  if (!currAffine || IsEntryCut(entryPtr)) {
    return;
  }
  const PoseSnap* prevSnapPtr = g_prevFrame.poses.Find(packedKey);
  if (!prevSnapPtr || !prevSnapPtr->hasVec1152 ||
      prevSnapPtr->modelPtr != currSnap.modelPtr ||
      prevSnapPtr->typeId != currSnap.typeId) {
    return;
  }
  const bool prevAffine = prevSnapPtr->hasRenderedPose
                              ? prevSnapPtr->renderedPose.validAffine
                              : prevSnapPtr->pose.validAffine;
  if (!prevAffine) {
    return;
  }
  const Vec3& prevVec = prevSnapPtr->hasRenderedVec1152
                            ? prevSnapPtr->renderedVec1152
                            : prevSnapPtr->vec1152;
  const Vec3& currVec = *currVecPtr;
  const Vec3 d{
      currVec.x - prevVec.x,
      currVec.y - prevVec.y,
      currVec.z - prevVec.z,
  };
  const float distSq = LengthSq3(d);
  if (distSq <= 1e-12f || distSq > kTeleportThresholdSq) {
    return;
  }
  uint8_t* hostPtr = ng2::guest::Virtual(liveAddr);
  SavedVec& sv = saved_[savedCount_++];
  sv.guestAddr = liveAddr;
  std::memcpy(sv.origData, hostPtr, 12);
  const Vec3 interp{
      prevVec.x + d.x * alpha,
      prevVec.y + d.y * alpha,
      prevVec.z + d.z * alpha,
  };
  StoreVec3BE(hostPtr, interp);
}

Pose1152Scope::~Pose1152Scope() {
  for (size_t i = 0; i < savedCount_; i++) {
    std::memcpy(ng2::guest::Virtual(saved_[i].guestAddr),
                saved_[i].origData, 12);
  }
}

}  // namespace ng2::high_fps::state_bridge
