// ng2 - Ninja Gaiden II static recompilation
//
// High FPS state machine and render-thread sub-frame isolation.

#include "high_fps/high_fps.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/types.h>

#include "gpu/guest.h"
#include "gpu/video.h"
#include "gpu/win_display.h"
#include "high_fps/camera_120hz.h"
#include "high_fps/input_120hz.h"
#include "high_fps/state_bridge.h"
#include "high_fps/vfr_predict.h"
#include "movie/movie.h"

REXCVAR_DECLARE(int32_t, present_mode);
REXCVAR_DECLARE(bool, vsync);
REXCVAR_DEFINE_INT32(frame_rate_mode, 0, "Video",
                     "0: 60 FPS (original), 1: 120 FPS (Fixed), 2: Variable (VFR)")
    .range(0, 2);
REXCVAR_DEFINE_INT32(vfr_fps_limit, -2, "Video",
                     "VFR frame rate cap: -2 Match Refresh, 120 fixed FPS "
                     "(older values are migrated at startup; NG2_VFR_CAP remains a test override)");

namespace ng2::high_fps {
namespace {

bool VfrAlphaLogEnabled() {
  static const bool enabled = [] {
#ifdef _WIN32
    char* val = nullptr;
    size_t len = 0;
    const bool on = (_dupenv_s(&val, &len, "NG2_VFR_ALPHA_LOG") == 0 && val && val[0] == '1');
    if (val) std::free(val);
    return on;
#else
    const char* v = std::getenv("NG2_VFR_ALPHA_LOG");
    return v && v[0] == '1';
#endif
  }();
  return enabled;
}

// The number of presentation slots a logic window holds on a step that divides
// it evenly (P = k * step, within 0.4 ms): 2 at 120 Hz, 4 at 240 Hz. 0 when the
// step does not divide the window (117 Hz: 2 * 8.55 = 17.1 > P, so a Pass 1
// raised to alpha 1.0 would sit past T(n) + P and be rejected by the horizon
// check - passes/frame back to 1.00).
int SlotSubdivisions(int64_t periodNs, int64_t stepNs) {
  if (periodNs <= 0 || stepNs <= 0) {
    return 0;
  }
  for (int k = 2; k <= 8; k++) {
    const int64_t span = int64_t(k) * stepNs;
    if (span <= periodNs + 400'000LL && std::llabs(periodNs - span) <= 400'000LL) {
      return k;
    }
  }
  return 0;
}

// How early a pass starts recording before its own presentation slot: the
// measured record+submit cost plus a margin, so a pass is ready just as its
// slot comes up instead of sitting finished for most of a refresh.
int64_t VfrPassLeadNs(const ng2::video::VfrPresentTelemetry& tel) {
  const int64_t workNs =
      std::max<int64_t>(tel.renderActiveWorkNs, tel.drawWorkerWorkNs);
  return std::clamp<int64_t>(workNs + 500'000LL, 1'000'000LL, 4'000'000LL);
}

constexpr uint32_t kQuitFlag = 0x83C07844;
constexpr uint32_t kPostPasses = 0x84C55758;
constexpr uint32_t kSceneActive = 0x859EEB64 + 1324;  // 0x859EF090
constexpr uint32_t kRenderMgrSlotParity = 0x859EEB64 + 1316;
constexpr uint32_t kStagePoseParity = 0x851E2320;
constexpr uint32_t kRenderCounter = 0x84C5572C;
constexpr uint32_t kRenderEndFlagA = 0x84C55B48;
constexpr uint32_t kRenderEndFlagB = 0x84C55B4C;
constexpr uint32_t kSwapCounter = 0x84C55B54;
constexpr uint32_t kVblankInterval = 0x84C5342C;
constexpr uint32_t kCutscene30fpsFlag = 0x84C555D8;
constexpr uint32_t kGammaDirty = 0x83C07820;
constexpr uint32_t kTileResetFlag = 0x859F0518;
constexpr uint32_t kRenderMgr = 0x859EEB64;

struct SubFrameSnapshot {
  uint32_t postPasses = 0;
  uint32_t sceneActive = 0;
  uint32_t renderMgrSlotParity = 0;
  uint32_t stagePoseParity = 0;
  uint32_t renderCounter = 0;
  uint32_t renderEndFlagA = 0;
  uint32_t renderEndFlagB = 0;
  uint32_t swapCounter = 0;
  uint32_t vblankInterval = 0;
  uint32_t gammaDirty = 0;
  uint32_t tileResetFlag = 0;
  uint64_t ring0Count = 0;
  uint64_t ring1Count = 0;
  uint32_t ring0Addr = 0;
  uint32_t ring1Addr = 0;
};

void Store32(uint32_t address, uint32_t value) {
  *reinterpret_cast<uint32_t*>(ng2::guest::Virtual(address)) = rex::byte_swap(value);
}

uint64_t Load64(uint32_t address) {
  return rex::byte_swap(*reinterpret_cast<const uint64_t*>(ng2::guest::Virtual(address)));
}

void Store64(uint32_t address, uint64_t value) {
  *reinterpret_cast<uint64_t*>(ng2::guest::Virtual(address)) = rex::byte_swap(value);
}

std::atomic<bool> g_vblank120Active{false};
std::atomic<bool> g_overloadDegraded{false};
std::atomic<int> g_handoffMode{int(RateMode::kOff60)};
std::atomic<int> g_handoffRawMode{int(RateMode::kOff60)};
std::atomic<uint64_t> g_logicFrameId{0};
std::atomic<int> g_phase{int(Phase::kDisabled)};
std::atomic<int> g_frameMode{int(RateMode::kOff60)};
std::atomic<uint32_t> g_subFrameIndex{0};
std::atomic<uint32_t> g_subFrameCount{1};
std::atomic<float> g_subFrameAlpha{1.0f};
std::atomic<double> g_subFrameDeltaSec{1.0 / 60.0};
std::atomic<bool> g_is30FpsMode{false};
std::atomic<uint32_t> g_d3dPresentInterval{0};
bool g_lastLogged30Fps = false;
RateMode g_lastLoggedRateMode = RateMode::kOff60;
bool g_rateModeLogged = false;

int64_t SteadyNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void VfrSleepUntilNs(int64_t targetNs) {
  int64_t waitNs = targetNs - SteadyNs();
  if (waitNs <= 0) {
    return;
  }
  constexpr int64_t kSpinNs = 300'000;
  if (waitNs > kSpinNs && ng2::video::PreciseSleepAvailable()) {
    ng2::video::PreciseSleepNs(waitNs - kSpinNs);
  } else if (waitNs > 1'500'000) {
    std::this_thread::sleep_for(std::chrono::nanoseconds(waitNs - 1'500'000));
  }
  while (SteadyNs() < targetNs) {
    std::this_thread::yield();
  }
}

// Per-tick Pass-1 overrun guard for 120 FPS (Fixed): keeps 60 Hz logic TPS
// locked without globally degrading to 60 Hz (disabled by NG2_HIGH_FPS_NO_GUARD=1).
constexpr int64_t kFixedOverloadWorkNs = 10'000'000;     // 10.0 ms pure active CPU/GPU work/pass
constexpr int64_t kFixedPass0WindowBudgetNs = 15'200'000; // Pass 0 wall + next Pass 0/1 margin

int64_t g_fixedPass0StartNs = 0;
int64_t g_fixedPassBeginNs = 0;
int64_t g_fixedAvgFrontPassNs = 2'000'000;
uint32_t g_fixedSkipLogCount = 0;
int64_t g_fixedLastSkipLogNs = 0;

bool OverloadGuardEnabled() {
  static const bool on = [] {
    const char* v = std::getenv("NG2_HIGH_FPS_NO_GUARD");
    return !(v && v[0] == '1');
  }();
  return on;
}

void ResetOverloadGuard() {
  g_overloadDegraded.store(false, std::memory_order_release);
  g_fixedPass0StartNs = 0;
  g_fixedPassBeginNs = 0;
  g_fixedAvgFrontPassNs = 2'000'000;
}

// Render-thread local state for multi-pass sub-frame loops inside sub_822F16D0.
thread_local bool t_onRenderThread = false;
bool g_inSubFrameLoop = false;
SubFrameSnapshot g_snapshot{};
std::chrono::steady_clock::time_point g_subFrameStart{};

// VFR 60 Hz / 30 Hz logic window scheduler state (render-thread owned).
// Uses a single phase-preserving exact rational grid (g_windowStartNs +
// g_windowFracNum/3 ns) so 60.000 Hz / 30.000 Hz logic never slips into
// 55-57 TPS slow motion on small handoff/swap overruns.
bool g_vfrWindowInit = false;
bool g_window30Fps = false;
bool g_passDecisionLatched = false;
bool g_passWillLoop = false;
bool g_stateBridgeDirty = false;
float g_maxPassAlpha = 0.0f;
int64_t g_windowStartNs = 0;
int64_t g_windowEndNs = 0;
int64_t g_windowPeriodNs = 16'666'667;
uint32_t g_windowFracNum = 0;
uint32_t g_windowNextFracNum = 0;

// Bounded pipeline-latency offset anchored directly to g_windowStartNs (cannot
// drift into a separate clock) & overload hysteresis state.
bool g_vfrPresentOffsetInit = false;
int64_t g_vfrPresentOffsetNs = 0;
int64_t g_vfrPrevPresentNs = 0;
int64_t g_vfrLastPredictedPresentNs = 0;
float g_vfrPrevFrameFinalAlpha = 1.0f;
int64_t g_vfrPassBeginNs = 0;
int64_t g_vfrAvgFrontPassNs = 2'000'000;
bool g_vfrSinglePassClamp = false;
uint32_t g_vfrOverloadFrames = 0;
// Step 6: consecutive frames whose backend work is under the exit threshold.
uint32_t g_vfrSinglePassLightFrames = 0;
uint32_t g_vfrPassesThisFrame = 0;
int64_t g_vfrFirstPassOffsetNs = 1'000'000;

int64_t AdvanceWindowNs(int64_t startNs, uint32_t fracNum, bool use30Fps,
                        uint32_t* outFracNum) {
  int64_t step = use30Fps ? 33'333'333LL : 16'666'666LL;
  uint32_t frac = fracNum + (use30Fps ? 1u : 2u);
  if (frac >= 3u) {
    step += 1;
    frac -= 3u;
  }
  if (outFracNum) {
    *outFracNum = frac;
  }
  return startNs + step;
}

// Published VFR 60 Hz logic window anchor for VsyncThread soft PLL.
std::mutex g_vfrAnchorMutex;
int64_t g_vfrPublishedWindowStartNs = 0;
int64_t g_vfrPublishedWindowPeriodNs = 16'666'667;
int64_t g_vfrLastSampledFirstPassNs = 0;

// 60 Hz logic vblank translation state (called from DispatchInterrupt).
uint32_t g_lastDevVblank = 0;
uint32_t g_logicVblank = 0;
uint32_t g_vblankSubAccum = 0;
bool g_vblankInit = false;

void ResetVfrWindow() {
  g_vfrWindowInit = false;
  g_window30Fps = false;
  g_passDecisionLatched = false;
  g_passWillLoop = false;
  g_maxPassAlpha = 0.0f;
  g_windowStartNs = 0;
  g_windowEndNs = 0;
  g_windowPeriodNs = 16'666'667;
  g_windowFracNum = 0;
  g_windowNextFracNum = 0;
  g_vfrPresentOffsetInit = false;
  g_vfrPresentOffsetNs = 0;
  g_vfrPrevPresentNs = 0;
  g_vfrLastPredictedPresentNs = 0;
  g_vfrPrevFrameFinalAlpha = 1.0f;
  g_vfrPassBeginNs = 0;
  g_vfrAvgFrontPassNs = 2'000'000;
  g_vfrSinglePassClamp = false;
  g_vfrOverloadFrames = 0;
  g_vfrSinglePassLightFrames = 0;
  g_vfrPassesThisFrame = 0;
  {
    std::lock_guard lock(g_vfrAnchorMutex);
    g_vfrPublishedWindowStartNs = 0;
    g_vfrPublishedWindowPeriodNs = 16'666'667;
    g_vfrFirstPassOffsetNs = 1'000'000;
    g_vfrLastSampledFirstPassNs = 0;
  }
}

bool IsFifo60HzDisplay(const ng2::video::VfrPresentTelemetry& tel) {
  if (!tel.fifoPresent) {
    return false;
  }
  double hz = ng2::video::DisplayModeHz();
  if (hz <= 0.0) {
    if (int64_t modeNs = ng2::video::ModeRefreshNs(); modeNs > 0) {
      hz = 1e9 / double(modeNs);
    }
  }
  return hz > 20.0 && hz <= 63.0;
}

int64_t ResolveVfrDisplayPeriodNs() {
  int64_t dummyRefresh = 0, dispPeriod = 0;
  if (ng2::video::DisplayRefresh(&dummyRefresh, &dispPeriod) &&
      dispPeriod >= 1'000'000LL && dispPeriod <= 50'000'000LL) {
    return dispPeriod;
  }
  if (int64_t modeNs = ng2::video::ModeRefreshNs();
      modeNs >= 1'000'000LL && modeNs <= 50'000'000LL) {
    return modeNs;
  }
  return 0;
}

int64_t ResolveVfrStepNs(const ng2::video::VfrPresentTelemetry& tel) {
  const double capFps = EffectiveVfrFpsLimit();
  const int64_t capNs =
      capFps > 0.0 ? std::max<int64_t>(1'000'000LL, int64_t(1e9 / capFps + 0.5)) : 0;
  const int64_t displayNs = ResolveVfrDisplayPeriodNs();
  const int64_t workNs = std::clamp<int64_t>(
      std::max<int64_t>(tel.renderActiveWorkNs, tel.drawWorkerWorkNs), 0, 50'000'000LL);
  if (capNs > 0 && !tel.fifoCapBypassed) {
    // When PaceVfrPresent() is active, sub-frame cadence is set by capNs unless
    // active GPU/CPU work actually exceeds it.
    return std::max<int64_t>(capNs, workNs);
  }
  if (tel.fifoCapBypassed || (capNs == 0 && tel.fifoPresent)) {
    // Under hardware-FIFO refresh pacing (uncapped 60 Hz FIFO or cap >= displayHz),
    // anchor cadence to the display refresh floor and active work instead of EMA
    // present intervals so a hitch cannot latch VFR at half refresh or 60 FPS.
    const int64_t refreshFloorNs = displayNs > 0 ? displayNs : (capNs > 0 ? capNs : 8'333'333LL);
    return std::max<int64_t>({capNs, refreshFloorNs, workNs});
  }
  // Uncapped non-FIFO (Mailbox / V-Sync Off / Adaptive): never feed back
  // wall-clock renderPresentPeriodNs EMA here (a single long inter-present gap
  // creates a positive-feedback attractor that locks Mailbox to half refresh).
  // Use pure active work with a 2 ms floor.
  return std::max<int64_t>(workNs, 2'000'000LL);
}

int64_t PredictPassPresentNs(int64_t nowNs, const ng2::video::VfrPresentTelemetry& tel,
                             int64_t stepNs) {
  // The slot comes from the pure predictor. The mode and grid inputs come from
  // the present side; no measured present interval is ever used as a step
  // (that feedback locked Mailbox to half refresh).
  using namespace ng2::high_fps::vfr_predict;
  SlotInput in;
  if (tel.nextPaceNs > 0 && !tel.fifoCapBypassed) {
    in.mode = Mode::kPaced;
    in.gridAnchorNs = tel.nextPaceNs;
  } else if (tel.fifoPresent) {
    in.mode = Mode::kFifo;
    in.gridAnchorNs = tel.lastPresentAnchorNs > 0 ? tel.lastPresentAnchorNs : tel.nextPaceNs;
  } else {
    in.mode = Mode::kUnlimited;
  }
  in.nowNs = nowNs;
  in.prevSlotNs = g_vfrPrevPresentNs;
  in.slotPeriodNs = stepNs;
  in.expectedReadyNs = std::clamp<int64_t>(
      std::max<int64_t>(tel.renderActiveWorkNs, tel.drawWorkerWorkNs), 0, 5'000'000LL);
  in.queueAhead = (in.mode == Mode::kPaced)
                      ? int64_t(tel.drawWorkerPendingSwaps) + int64_t(tel.presentsBeforePace)
                      : int64_t(tel.drawWorkerPendingSwaps) + int64_t(tel.inFlightPresents);
  in.minFrontNs = std::clamp<int64_t>(g_vfrAvgFrontPassNs, 500'000LL, 3'000'000LL);
  const SlotResult s = PredictSlot(in);
  return s.slotNs;
}

void CaptureSnapshot() {
  using ng2::guest::Load32;
  g_snapshot.postPasses = Load32(kPostPasses);
  g_snapshot.sceneActive = Load32(kSceneActive);
  g_snapshot.renderMgrSlotParity = Load32(kRenderMgrSlotParity);
  g_snapshot.stagePoseParity = Load32(kStagePoseParity);
  g_snapshot.renderCounter = Load32(kRenderCounter);
  g_snapshot.renderEndFlagA = Load32(kRenderEndFlagA);
  g_snapshot.renderEndFlagB = Load32(kRenderEndFlagB);
  g_snapshot.swapCounter = Load32(kSwapCounter);
  g_snapshot.vblankInterval = Load32(kVblankInterval);
  g_snapshot.gammaDirty = Load32(kGammaDirty);
  g_snapshot.tileResetFlag = Load32(kTileResetFlag);
  g_snapshot.ring0Addr = Load32(kRenderMgr + 1296);
  g_snapshot.ring1Addr = Load32(kRenderMgr + 1300);
  g_snapshot.ring0Count = g_snapshot.ring0Addr ? Load64(g_snapshot.ring0Addr) : 0;
  g_snapshot.ring1Count = g_snapshot.ring1Addr ? Load64(g_snapshot.ring1Addr) : 0;
}

void RestoreSnapshot() {
  // OR back Pass 0's post-pass bits (cleared at sub_822F16D0 tail) without
  // clobbering any bit concurrently set by the main logic thread. Fade words
  // and fade reset flags have external writers outside the render pass and are
  // left untouched.
  Store32(kPostPasses, ng2::guest::Load32(kPostPasses) | g_snapshot.postPasses);
  Store32(kSceneActive, g_snapshot.sceneActive);
  Store32(kRenderMgrSlotParity, g_snapshot.renderMgrSlotParity);
  Store32(kStagePoseParity, g_snapshot.stagePoseParity);
  Store32(kRenderCounter, g_snapshot.renderCounter);
  Store32(kRenderEndFlagA, g_snapshot.renderEndFlagA);
  Store32(kRenderEndFlagB, g_snapshot.renderEndFlagB);
  Store32(kSwapCounter, g_snapshot.swapCounter);
  Store32(kVblankInterval, g_snapshot.vblankInterval);
  // (set by the game when the brightness changes, from any thread: kept
  // when set since Pass 0 began, so a change made during the passes isn't lost)
  Store32(kGammaDirty, ng2::guest::Load32(kGammaDirty) | g_snapshot.gammaDirty);
  Store32(kTileResetFlag, g_snapshot.tileResetFlag);
  if (g_snapshot.ring0Addr) {
    Store64(g_snapshot.ring0Addr, g_snapshot.ring0Count);
  }
  if (g_snapshot.ring1Addr) {
    Store64(g_snapshot.ring1Addr, g_snapshot.ring1Count);
  }
}

}  // namespace

RateMode CurrentRateMode() {
  if (!ng2::video::IsNativeRenderer()) {
    return RateMode::kOff60;
  }
  static const int envMode = []() -> int {
    if (const char* v = std::getenv("NG2_VFR"); v && v[0]) {
      if (v[0] == '1') {
        return int(RateMode::kVariable);
      }
      if (v[0] == '0') {
        return int(RateMode::kOff60);
      }
    }
    if (const char* v = std::getenv("NG2_HIGH_FPS"); v && v[0]) {
      return v[0] == '1' ? int(RateMode::kFixed120) : int(RateMode::kOff60);
    }
    return -1;
  }();
  if (envMode >= 0) {
    return RateMode(envMode);
  }
  return RateMode(std::clamp(REXCVAR_GET(frame_rate_mode), 0, 2));
}

bool CanUseFixed120() {
  static const bool testRefresh120 = [] {
    const char* v = std::getenv("NG2_TEST_REFRESH");
    return v && std::atoi(v) >= 115;
  }();
  if (testRefresh120) {
    return true;
  }
  // (a display that shows 120 pictures a second: below 119 Hz the two
  // passes of a tick took longer than the tick and the game ran at 50-57
  // ticks a second, slow motion, under the overload guard's limit. With
  // V-Sync off the passes aren't held to the display.)
  int32_t presentMode = REXCVAR_GET(present_mode);
  if (!REXCVAR_GET(vsync) || presentMode == 0) {
    return true;
  }
  if (const double hz = ng2::video::DisplayModeHz(); hz > 0.0) {
    return hz >= 119.0;
  }
  int64_t refreshNs = 0, periodNs = 0;
  if (ng2::video::DisplayRefresh(&refreshNs, &periodNs) && periodNs > 0) {
    return periodNs <= 8'403'361;
  }
  if (int64_t modePeriodNs = ng2::video::ModeRefreshNs(); modePeriodNs > 0) {
    return modePeriodNs <= 8'403'361;
  }
  return false;
}

void LatchLogicFrameMode() {
  const RateMode raw = CurrentRateMode();
  const bool fixedCapable = (raw == RateMode::kFixed120) && CanUseFixed120();
  const bool enabled = (raw == RateMode::kVariable) || fixedCapable;
  const bool vfr = (raw == RateMode::kVariable);
  RateMode resolved = RateMode::kOff60;
  if (vfr) {
    resolved = RateMode::kVariable;
  } else if (fixedCapable && Vblank120Active() && !OverloadDegraded()) {
    resolved = RateMode::kFixed120;
  }
  if (!enabled) {
    g_d3dPresentInterval.store(0, std::memory_order_relaxed);
  }
  g_handoffRawMode.store(int(enabled ? raw : RateMode::kOff60), std::memory_order_release);
  g_handoffMode.store(int(resolved), std::memory_order_release);
  detail::g_enabledFast.store(enabled, std::memory_order_release);
  detail::g_vfrFast.store(vfr, std::memory_order_release);
  const bool active = resolved != RateMode::kOff60;
  if (detail::g_logicActiveFast.exchange(active, std::memory_order_acq_rel) && !active) {
    input::DropLatches();
  }
}

bool RefreshVsyncPacingMode(bool* outIsVfr) {
  const RateMode raw = CurrentRateMode();
  const bool vfr = (raw == RateMode::kVariable);
  const bool fixedCapable = (raw == RateMode::kFixed120) && CanUseFixed120();
  const bool enabled = vfr || fixedCapable;
  // (the flags Enabled() and IsVfrActive() read are latched once a logic
  // frame, LatchLogicFrameMode: set here too, from this thread, they changed
  // in the middle of a frame on a settings change, and with them the draw
  // worker, the frame slots and the exclusive mode)
  if (outIsVfr) {
    *outIsVfr = vfr;
  }
  return fixedCapable && !OverloadDegraded();
}

RateMode ActiveFrameMode() {
  return RateMode(g_frameMode.load(std::memory_order_acquire));
}

bool IsActiveFrameVfr() {
  return ActiveFrameMode() == RateMode::kVariable;
}

bool IsRenderThreadFirstPass() {
  return t_onRenderThread && (IsFirstSubFrame() || CurrentPhase() == Phase::kDisabled);
}

void SetVblank120Active(bool active) {
  bool prev = g_vblank120Active.exchange(active, std::memory_order_release);
  if (prev != active) {
    REXLOG_INFO("high_fps: 120 Hz VBlank pacing {}", active ? "active (60 Hz logic)" : "inactive (60 Hz)");
  }
}

bool Vblank120Active() {
  return g_vblank120Active.load(std::memory_order_acquire);
}

void NoteD3dPresentInterval(uint32_t interval) {
  g_d3dPresentInterval.store(interval, std::memory_order_release);
}

bool OverloadDegraded() {
  return g_overloadDegraded.load(std::memory_order_acquire);
}

bool IsOverloadDegraded() {
  return RateMode(g_handoffRawMode.load(std::memory_order_relaxed)) == RateMode::kFixed120 &&
         OverloadDegraded();
}

Phase CurrentPhase() {
  return Phase(g_phase.load(std::memory_order_acquire));
}

bool IsSubFrame0() {
  return IsFirstSubFrame();
}

bool IsSubFrame1() {
  Phase p = CurrentPhase();
  return p == Phase::kSubFrame1;
}

uint32_t SubFrameIndex() {
  return g_subFrameIndex.load(std::memory_order_acquire);
}

uint32_t SubFrameCount() {
  return g_subFrameCount.load(std::memory_order_acquire);
}

bool IsFirstSubFrame() {
  return CurrentPhase() != Phase::kDisabled && SubFrameIndex() == 0;
}

bool ShouldUseR4For30Fps() {
  if (ng2::movie::AnyFullscreenPlaying()) {
    return false;
  }
  return ng2::guest::Load32(kVblankInterval) == 2 ||
         ng2::guest::Load32(kCutscene30fpsFlag) != 0 ||
         g_d3dPresentInterval.load(std::memory_order_acquire) >= 2;
}

bool IsLastSubFrame() {
  Phase p = CurrentPhase();
  if (p == Phase::kDisabled) {
    return false;
  }
  if (g_passDecisionLatched) {
    return !g_passWillLoop;
  }
  if (IsActiveFrameVfr()) {
    return false;
  }
  uint32_t idx = SubFrameIndex();
  uint32_t count = SubFrameCount();
  return count > 0 && idx + 1 >= count;
}

bool IsIntermediateSubFrame() {
  Phase p = CurrentPhase();
  if (p == Phase::kDisabled) {
    return false;
  }
  if (g_passDecisionLatched) {
    return g_passWillLoop;
  }
  if (IsActiveFrameVfr()) {
    // Before OnSwap latches the final window check, treat sub-frames with
    // alpha < 0.999 as intermediate so Phase 1 interpolation stays active.
    return SubFrameAlpha() < 0.999f;
  }
  uint32_t idx = SubFrameIndex();
  uint32_t count = SubFrameCount();
  return idx + 1 < count;
}

bool Is30FpsSubFrameMode() {
  return CurrentPhase() != Phase::kDisabled && g_is30FpsMode.load(std::memory_order_acquire);
}

uint64_t LogicFrameId() {
  return g_logicFrameId.load(std::memory_order_acquire);
}

float SubFrameAlpha() {
  if (CurrentPhase() == Phase::kDisabled) {
    return 1.0f;
  }
  return g_subFrameAlpha.load(std::memory_order_acquire);
}

double SubFrameDeltaSec() {
  return g_subFrameDeltaSec.load(std::memory_order_acquire);
}

int32_t VfrFpsLimitSetting() {
  static const struct EnvCap {
    bool set;
    int32_t value;
  } envCap = []() -> EnvCap {
    if (const char* v = std::getenv("NG2_VFR_CAP"); v && v[0]) {
      return {true, std::atoi(v)};
    }
    return {false, 0};
  }();
  return envCap.set ? envCap.value : REXCVAR_GET(vfr_fps_limit);
}

bool VfrMatchRefresh() {
  // Any negative value: -2 from the menu, or a legacy -1 / Display - 3 config,
  // which the menu now shows and the engine now runs as Match Refresh.
  return VfrFpsLimitSetting() < 0;
}

namespace {

// The nominal display rate, or 0 when it isn't known yet.
double VfrDisplayHz() {
  double hz = ng2::video::DisplayModeHz();
  if (hz <= 0.0) {
    if (int64_t periodNs = ng2::video::ModeRefreshNs(); periodNs > 0) {
      hz = 1e9 / double(periodNs);
    }
  }
  return hz > 0.0 ? hz : 0.0;
}

// The largest whole number (>= 2) of 60 Hz logic windows the display
// can hold, or 0 when none fits (< 120 Hz). 120 Hz -> 120, 144/165 Hz -> 120,
// 180-239 Hz -> 180, 240 Hz -> 240.
double VfrDisplaySubdivisionHz(double hz) {
  const double kRound = std::round(hz / 60.0);
  // A nominal multiple (120.000, 239.94, ...) must not be floored away, and a
  // VRR read of a 120 Hz panel (119.93) must not become 1 * 60 either.
  const double subdiv = (std::fabs(hz - kRound * 60.0) <= 1.0)
                            ? kRound * 60.0
                            : std::floor(hz / 60.0) * 60.0;
  return subdiv >= 120.0 ? subdiv : 0.0;
}

}  // namespace

double EffectiveVfrFpsLimit() {
  const int32_t limit = VfrFpsLimitSetting();
  if (limit < 0) {
    // Match Refresh (and any legacy negative value): pick the highest rate
    // that splits the 60 Hz logic window evenly. Only then does the last pass
    // of a tick land on T(n) + P and render the game's own matrices
    // (alpha 1.00). With a non-integer ratio (117 on 120, 141 on 144, 162 on
    // 165) alpha never reaches 1.0, the pass count alternates and content
    // steps jump periodically. 120 / 180 / 240 Hz panels keep their own rate
    // and stay hardware-FIFO paced; 144 / 165 / 200 Hz panels get 120 / 180
    // and are paced by the software timer. Displays under 120 Hz have no
    // whole split and just match their rate.
    const double hz = VfrDisplayHz();
    if (hz <= 63.0) {
      return hz;  // (0 when unknown: uncapped, the hardware still paces)
    }
    const double subdiv = VfrDisplaySubdivisionHz(hz);
    if (subdiv > 0.0) {
      return subdiv;
    }
    return hz;
  }
  return limit > 0 ? double(limit) : 0.0;
}

bool VfrCapSnappedToDisplay() {
  if (VfrFpsLimitSetting() >= 0) {
    return false;
  }
  const double hz = VfrDisplayHz();
  if (hz <= 63.0) {
    return false;
  }
  const double subdiv = VfrDisplaySubdivisionHz(hz);
  return subdiv > 0.0 && std::fabs(hz - subdiv) > 0.5;
}

bool GetVfrLogicWindowAnchor(int64_t* outWindowStartNs, int64_t* outPeriodNs) {
  if (!IsVfrActive()) {
    return false;
  }
  const ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
  std::lock_guard lock(g_vfrAnchorMutex);
  const int64_t periodNs = g_vfrPublishedWindowPeriodNs;
  if (g_vfrPublishedWindowStartNs <= 0 || periodNs <= 0 || periodNs > 25'000'000LL) {
    return false;
  }
  if (tel.lastFirstPassPresentNs > 0 &&
      tel.lastFirstPassPresentNs != g_vfrLastSampledFirstPassNs &&
      std::llabs(tel.lastFirstPassPresentNs - g_vfrPublishedWindowStartNs) < 100'000'000LL) {
    g_vfrLastSampledFirstPassNs = tel.lastFirstPassPresentNs;
    int64_t rawOff = (tel.lastFirstPassPresentNs - g_vfrPublishedWindowStartNs) % periodNs;
    if (rawOff < 0) {
      rawOff += periodNs;
    }
    int64_t diff = rawOff - (g_vfrFirstPassOffsetNs % periodNs);
    if (diff > periodNs / 2) {
      diff -= periodNs;
    } else if (diff < -periodNs / 2) {
      diff += periodNs;
    }
    g_vfrFirstPassOffsetNs = (g_vfrFirstPassOffsetNs + diff / 16 + periodNs) % periodNs;
  }
  if (outWindowStartNs) {
    *outWindowStartNs = g_vfrPublishedWindowStartNs + g_vfrFirstPassOffsetNs;
  }
  if (outPeriodNs) {
    *outPeriodNs = periodNs;
  }
  return true;
}

bool PrepareVfrSwapContinue() {
  if (!t_onRenderThread || CurrentPhase() == Phase::kDisabled || !IsActiveFrameVfr()) {
    return false;
  }
  if (g_vfrPassBeginNs > 0) {
    const int64_t frontNs = SteadyNs() - g_vfrPassBeginNs;
    if (frontNs > 0 && frontNs < 50'000'000LL) {
      g_vfrAvgFrontPassNs = (g_vfrAvgFrontPassNs * 3 + frontNs) / 4;
    }
  }
  if (SubFrameIndex() <= 1u && !g_window30Fps && ShouldUseR4For30Fps()) {
    g_window30Fps = true;
    g_is30FpsMode.store(true, std::memory_order_release);
    g_windowPeriodNs = 33'333'333LL;
    g_windowEndNs = AdvanceWindowNs(g_windowStartNs, g_windowFracNum, true, &g_windowNextFracNum);
    g_subFrameCount.store(4u, std::memory_order_release);
    g_snapshot.vblankInterval = ng2::guest::Load32(kVblankInterval);
    g_vfrSinglePassClamp = false;
    g_vfrOverloadFrames = 0;
    g_vfrSinglePassLightFrames = 0;
    if (!g_lastLogged30Fps) {
      g_lastLogged30Fps = true;
      REXLOG_INFO("high_fps: promoted VFR window -> 30fps mid-frame (0x84C5342C={}, 0x84C555D8={}, d3d={})",
                  g_snapshot.vblankInterval,
                  ng2::guest::Load32(kCutscene30fpsFlag),
                  g_d3dPresentInterval.load(std::memory_order_acquire));
    }
  }
  if (!g_window30Fps) {
    const double capFps = EffectiveVfrFpsLimit();
    const int64_t capNs =
        capFps > 0.0 ? std::max<int64_t>(1'000'000LL, int64_t(1e9 / capFps + 0.5)) : 0;
    const ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
    const bool capForcesSingle = (capNs >= 15'500'000LL);
    const bool fifo60Hz = IsFifo60HzDisplay(tel);
    if (g_vfrSinglePassClamp || capForcesSingle || fifo60Hz) {
      return false;
    }
  }
  return (SteadyNs() < g_windowEndNs) && (ng2::guest::Load32(kQuitFlag) == 0);
}

bool LatchVfrContinueAfterSwap(bool mightLoop, int64_t queuedSwapWaitNs, bool fifoPresent) {
  if (!t_onRenderThread || CurrentPhase() == Phase::kDisabled || !IsActiveFrameVfr()) {
    g_passWillLoop = false;
    g_passDecisionLatched = true;
    return false;
  }
  if (!mightLoop) {
    g_passWillLoop = false;
    g_passDecisionLatched = true;
    return false;
  }
  const ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
  const bool actualFifo = tel.lastPresentEndNs > 0 ? tel.fifoPresent : fifoPresent;
  // Use actual backend wait+present+GPU work duration (excluding PaceVfrPresent /
  // idle VfrSleepUntilNs intervals) so a transient 1-pass frame or loading hitch
  // never traps renderPresentPeriodNs at 16.67 ms and locks VFR down to 60 FPS.
  const int64_t backendNs =
      std::max({tel.renderActiveWorkNs, tel.drawWorkerWorkNs, queuedSwapWaitNs});
  const int64_t frontNeedNs = std::clamp<int64_t>(g_vfrAvgFrontPassNs, 500'000LL, 8'000'000LL);
  int64_t marginNs = frontNeedNs + 500'000LL;
  if (!tel.drawWorkerActive) {
    // Synchronous Swap path: RunSwap/Present executes directly on the render thread.
    marginNs = actualFifo
                   ? (frontNeedNs + std::clamp<int64_t>(backendNs / 2, 1'000'000LL, 5'000'000LL))
                   : (frontNeedNs + 500'000LL);
  } else if (!g_window30Fps) {
    if (backendNs >= 13'000'000LL) {
      // Approaching the 60 Hz (16.67 ms) cliff: reserve a full backend period so
      // Pass 1 never stalls into the next logic window and causes 30 TPS slow-mo.
      marginNs = std::max<int64_t>(marginNs, backendNs + 300'000LL);
    } else if (actualFifo && backendNs >= 12'000'000LL) {
      marginNs = std::max(marginNs, (backendNs * 2) / 3);
    } else if (!actualFifo && queuedSwapWaitNs > 0) {
      marginNs = std::max<int64_t>(marginNs, queuedSwapWaitNs / 2 + 300'000LL);
    }
    // Under healthy 120+ Hz FIFO (backendNs < 12.0 ms), marginNs stays at frontNeedNs + 0.5 ms
    // (~2.5 ms) so Pass 0 returning slightly past 8.04 ms does not false-kill Pass 1.
  }
  const double capFps = EffectiveVfrFpsLimit();
  const int64_t capNs =
      capFps > 0.0 ? std::max<int64_t>(1'000'000LL, int64_t(1e9 / capFps + 0.5)) : 0;
  const int64_t displayNs = ResolveVfrDisplayPeriodNs();
  const bool displayPaced = tel.fifoCapBypassed;
  const int64_t horizonStepNs =
      (capNs > 0 && !displayPaced)
          ? std::max<int64_t>(capNs, backendNs)
          : ((actualFifo || displayPaced)
                 ? std::max<int64_t>(displayNs > 0 ? displayNs : 8'333'333LL, backendNs)
                 : std::max<int64_t>(backendNs, frontNeedNs));
  const uint32_t queuedTotal = tel.drawWorkerPendingSwaps + tel.inFlightPresents;
  const uint32_t maxQueued = 3u;
  // Only enforce the presentation-domain horizon when presentation is paced by
  // PaceVfrPresent() or hardware FIFO. Under uncapped non-FIFO (Mailbox / V-Sync Off /
  // Adaptive), SteadyNs() + marginNs < g_windowEndNs and shallow maxQueued
  // govern sub-frames directly so no feedback loop locks to half refresh.
  const int64_t horizonEpsNs =
      (displayPaced && displayNs > 0 && !g_window30Fps)
          ? std::max<int64_t>(250'000LL, displayNs / 4)
          : 250'000LL;
  const bool pacedPresent = (capNs > 0) || actualFifo || displayPaced;
  const int64_t winPresentStartNs = g_windowStartNs + g_vfrPresentOffsetNs;
  // The pass count is a pure capacity decision (slot step, queue depth, CPU
  // budget) - never a feedback from measured present intervals. The next slot
  // is the last predicted one advanced by one step: no new prediction here.
  //
  // The horizon is measured against T(n) + P - the end of the *presentation*
  // window - not W(n) + P. The next pass's content lands at alpha <= 1 only
  // against T(n) + P; against W(n) + P the horizon is short by the present
  // offset, which rejects the second pass of a tick whenever the pacing grid
  // sits late in the window.
  const int64_t winPresentEndNs = winPresentStartNs + g_windowPeriodNs;
  const int64_t nextSlotNs =
      g_vfrLastPredictedPresentNs > 0 ? g_vfrLastPredictedPresentNs + horizonStepNs : SteadyNs();
  const vfr_predict::ContinueInput cont{
      SteadyNs(), nextSlotNs, horizonStepNs, winPresentEndNs, g_windowPeriodNs,
      int64_t(queuedTotal), int64_t(maxQueued),
      std::clamp<int64_t>(tel.renderActiveWorkNs, 0, 5'000'000LL), frontNeedNs,
      // One horizon door, with the caller's paced tolerance (displayNs / 4)
      // and the pacedPresent escape hatch; a separate presentFits test used to
      // override both with max(250 us, P/64).
      horizonEpsNs, pacedPresent && g_vfrPresentOffsetInit};
  const vfr_predict::ContinueReason gateReason = vfr_predict::ContinuePassReason(cont);
  const bool marginOk = (SteadyNs() + marginNs < g_windowEndNs);
  const bool running = (ng2::guest::Load32(kQuitFlag) == 0);
  const bool loop = (gateReason == vfr_predict::ContinueReason::kContinue) && marginOk && running;
  g_passWillLoop = loop;
  g_passDecisionLatched = true;
  return loop;
}

bool IsPassDecisionLatched() {
  return g_passDecisionLatched;
}

bool PrepareFixed120SwapContinue() {
  if (!t_onRenderThread || CurrentPhase() == Phase::kDisabled || IsActiveFrameVfr()) {
    return false;
  }
  if (g_fixedPassBeginNs > 0) {
    const int64_t frontNs = SteadyNs() - g_fixedPassBeginNs;
    if (frontNs > 0 && frontNs < 50'000'000LL) {
      g_fixedAvgFrontPassNs = (g_fixedAvgFrontPassNs * 3 + frontNs) / 4;
    }
  }
  uint32_t idx = g_subFrameIndex.load(std::memory_order_acquire);
  uint32_t count = g_subFrameCount.load(std::memory_order_acquire);
  if (idx == 0 && count == 2 && ShouldUseR4For30Fps()) {
    count = 4;
    g_is30FpsMode.store(true, std::memory_order_release);
    g_subFrameCount.store(count, std::memory_order_release);
    g_snapshot.vblankInterval = ng2::guest::Load32(kVblankInterval);
    if (!g_lastLogged30Fps) {
      g_lastLogged30Fps = true;
      REXLOG_INFO("high_fps: promoted sub-frame mode -> R=4 mid-frame (0x84C5342C={})",
                  g_snapshot.vblankInterval);
    }
  }
  if (ng2::guest::Load32(kQuitFlag) != 0) {
    return false;
  }
  return idx + 1 < count;
}

bool LatchFixed120ContinueAfterSwap(bool mightLoop, int64_t queuedSwapWaitNs) {
  if (!t_onRenderThread || CurrentPhase() == Phase::kDisabled || IsActiveFrameVfr()) {
    g_passWillLoop = false;
    g_passDecisionLatched = true;
    return false;
  }
  if (!mightLoop || ng2::guest::Load32(kQuitFlag) != 0) {
    g_passWillLoop = false;
    g_passDecisionLatched = true;
    return false;
  }
  const uint32_t count = g_subFrameCount.load(std::memory_order_acquire);
  if (count != 2 || g_is30FpsMode.load(std::memory_order_acquire) || !OverloadGuardEnabled()) {
    g_passWillLoop = true;
    g_passDecisionLatched = true;
    return true;
  }
  const ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
  const int64_t activeWorkNs =
      std::max({tel.renderActiveWorkNs, tel.drawWorkerWorkNs, queuedSwapWaitNs});
  const int64_t nowNs = SteadyNs();
  const int64_t pass0WallNs =
      g_fixedPass0StartNs > 0 ? std::max<int64_t>(0, nowNs - g_fixedPass0StartNs) : 0;
  const int64_t frontNeedNs = std::clamp<int64_t>(g_fixedAvgFrontPassNs, 500'000LL, 6'000'000LL);
  const bool overrun = (activeWorkNs >= kFixedOverloadWorkNs) ||
                       (pass0WallNs + frontNeedNs >= kFixedPass0WindowBudgetNs);
  if (overrun && g_fixedSkipLogCount < 10 &&
      (g_fixedLastSkipLogNs == 0 || nowNs - g_fixedLastSkipLogNs >= 5'000'000'000LL)) {
    g_fixedSkipLogCount++;
    g_fixedLastSkipLogNs = nowNs;
    REXLOG_INFO(
        "high_fps: skipped Pass 1 on overloaded tick to hold 60 TPS (work={:.2f} ms, pass0={:.2f} ms)",
        double(activeWorkNs) / 1e6, double(pass0WallNs) / 1e6);
  }
  g_passWillLoop = !overrun;
  g_passDecisionLatched = true;
  return g_passWillLoop;
}

bool DecideSubFrameContinue() {
  if (!t_onRenderThread || CurrentPhase() == Phase::kDisabled) {
    return false;
  }
  if (!IsActiveFrameVfr()) {
    return LatchFixed120ContinueAfterSwap(PrepareFixed120SwapContinue());
  }
  return LatchVfrContinueAfterSwap(PrepareVfrSwapContinue());
}

bool PassWillLoop() {
  return g_passDecisionLatched && g_passWillLoop;
}

void OnRenderSubFrameBegin() {
  t_onRenderThread = true;

  if (!g_inSubFrameLoop) {
    const RateMode rawMode = RateMode(g_handoffRawMode.load(std::memory_order_acquire));
    const RateMode latchedMode = RateMode(g_handoffMode.load(std::memory_order_acquire));
    const bool quit = ng2::guest::Load32(kQuitFlag) != 0;
    const RateMode mode = quit ? RateMode::kOff60 : latchedMode;
    detail::g_renderActiveFast.store(mode != RateMode::kOff60, std::memory_order_release);

    if (!g_rateModeLogged || rawMode != g_lastLoggedRateMode) {
      g_rateModeLogged = true;
      g_lastLoggedRateMode = rawMode;
      REXLOG_INFO("high_fps: frame rate mode -> {}",
                  rawMode == RateMode::kVariable ? "Variable (VFR)"
                  : rawMode == RateMode::kFixed120 ? "120 FPS (Fixed)"
                                                   : "60 FPS");
      if (rawMode == RateMode::kVariable) {
        // (the effective cap, so a run can prove NG2_VFR_CAP / vfr_fps_limit
        // reached it: 120 on a 120 Hz display = FIFO, 120 on 144 = software
        // paced, and the suffix marks a whole 60 Hz split that isn't the
        // display's own rate)
        REXLOG_INFO("high_fps: vfr cap {:.2f} fps, display {:.2f} fps{}",
                    EffectiveVfrFpsLimit(), ng2::video::DisplayModeHz(),
                    VfrCapSnappedToDisplay()
                        ? " (Match Refresh snapped to a whole 60 Hz window split)"
                        : "");
      }
    }

    g_logicFrameId.fetch_add(1, std::memory_order_release);
    if (mode == RateMode::kVariable) {
      ng2::video::OnLogicFrameBegin();
      g_frameMode.store(int(RateMode::kVariable), std::memory_order_release);
      ResetOverloadGuard();
      int64_t nowNs = SteadyNs();
      const bool use30Fps = ShouldUseR4For30Fps();
      const int64_t periodNs = use30Fps ? 33'333'333LL : 16'666'667LL;

      ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
      // When VFR is FIFO-refresh paced (uncapped 60 Hz or cap >= displayHz) at an
      // integer divisor of 60 Hz / 30 Hz (e.g. 119.82 Hz = 2 x 8.346 ms), match
      // the logic window period to that exact display-refresh multiple so the
      // 60.000 Hz steady clock never beat-drifts and false-drops Pass 1.
      int64_t fifoMatchedPeriodNs = 0;
      if (tel.fifoCapBypassed) {
        const int64_t dispNs = ResolveVfrDisplayPeriodNs();
        if (dispNs > 0) {
          const int64_t every = std::clamp<int64_t>((periodNs + dispNs / 2) / dispNs, 1, 8);
          const int64_t candNs = every * dispNs;
          if (std::llabs(candNs - periodNs) * 50 < periodNs) {
            fifoMatchedPeriodNs = candNs;
          }
        }
      }

      // Single phase-preserving 60.000 Hz (or 30.000 Hz / FIFO-matched) logic
      // grid: never reset g_windowStartNs forward on small handoff/swap
      // overruns (which stretched ticks to 17.5-18.2 ms = 55-57 TPS slow
      // motion). Only re-anchor after a genuine stall or pause (> 2 periods).
      const int64_t effectivePeriodNs = fifoMatchedPeriodNs > 0 ? fifoMatchedPeriodNs : periodNs;
      if (!g_vfrWindowInit || nowNs > g_windowStartNs + 2 * effectivePeriodNs ||
          g_windowStartNs > nowNs + 2 * effectivePeriodNs) {
        g_windowStartNs = nowNs;
        g_windowFracNum = 0;
        g_vfrWindowInit = true;
        g_vfrPresentOffsetInit = false;
        g_vfrPresentOffsetNs = 0;
      }
      if (fifoMatchedPeriodNs > 0) {
        g_windowEndNs = g_windowStartNs + fifoMatchedPeriodNs;
        g_windowNextFracNum = g_windowFracNum;
      } else {
        g_windowEndNs =
            AdvanceWindowNs(g_windowStartNs, g_windowFracNum, use30Fps, &g_windowNextFracNum);
      }
      g_windowPeriodNs = effectivePeriodNs;
      g_window30Fps = use30Fps;

      // Guardrail against running faster than 60.000 TPS when a tick finishes
      // early: allow Pass 0 CPU recording to overlap at most a short lead when
      // a prior pass is still in flight, otherwise wait cleanly for the exact
      // window boundary without stretching g_windowEndNs.
      if (nowNs < g_windowStartNs) {
        const uint32_t queuedAhead = tel.drawWorkerPendingSwaps + tel.inFlightPresents;
        const int64_t maxEarlyLeadNs =
            (queuedAhead < 2 && !g_vfrSinglePassClamp)
                ? (effectivePeriodNs / 2)
                : ((queuedAhead > 0 && !g_vfrSinglePassClamp)
                       ? std::clamp<int64_t>(g_vfrAvgFrontPassNs, 500'000LL, effectivePeriodNs / 4)
                       : 0LL);
        const int64_t earliestStartNs = g_windowStartNs - maxEarlyLeadNs;
        if (nowNs < earliestStartNs) {
          VfrSleepUntilNs(earliestStartNs);
          nowNs = SteadyNs();
          tel = ng2::video::GetVfrPresentTelemetry();
        }
      }

      int64_t stepNs = ResolveVfrStepNs(tel);
      // Pass 0 pacing: start recording just early enough to be ready for this
      // pass's own presentation slot instead of as early as the previous tick's
      // tail wait allows. The cap is W(n) when the slot step divides the window
      // evenly (2 x 8.33 = 16.67 at 120 Hz), so Pass 1 has the whole window
      // behind it. With a step that doesn't divide the window, Pass 0 may sleep
      // into it, capped so Pass 1 still starts before the window end.
      const int64_t leadNs = VfrPassLeadNs(tel);
      const int64_t probeNs = PredictPassPresentNs(nowNs, tel, stepNs);
      const int64_t wantedNs = probeNs - leadNs;
      const int64_t frontNeedNs =
          std::clamp<int64_t>(g_vfrAvgFrontPassNs, 500'000LL, 3'000'000LL);
      const bool stepDividesWindow = SlotSubdivisions(g_windowPeriodNs, stepNs) > 0;
      const int64_t capNs =
          stepDividesWindow
              ? g_windowStartNs
              : std::max<int64_t>(g_windowStartNs,
                                  g_windowEndNs - frontNeedNs - 500'000LL - stepNs);
      const int64_t targetNs = std::min(wantedNs, capNs);
      if (targetNs > nowNs + 1'000'000LL) {
        VfrSleepUntilNs(targetNs);
        nowNs = SteadyNs();
        tel = ng2::video::GetVfrPresentTelemetry();
        stepNs = ResolveVfrStepNs(tel);
      }
      // T(n) = W(n) + D, and alpha = (pred - T(n)) / P. D is the delay
      // budget from the logic window start to Pass 0's presentation slot, so
      // its target must be derived from the slot itself (pred0 - W - step/2),
      // NOT from the pass's ready time. Setting D = ready + step/2 decouples T
      // from pred: alpha then goes negative, clamps to 0, c_k freezes and |e_k|
      // grows by a whole content step (measured: |e| 0.57 -> 7.4 ms).
      // Pred is computed first (it depends on the grid + queue, not on D).
      const int64_t predNs = PredictPassPresentNs(nowNs, tel, stepNs);
      // Phase of the passes inside the window. D is measured from W(n)
      // backwards to the pass whose content is the window's start, so
      // alpha = (pred - W - D) / P. On a step that divides the window evenly
      // (P = k * step), aiming Pass 0 at 1/k puts the last pass of the tick
      // exactly on T(n) + P, i.e. on the tick's own state: 0.50 -> 1.00 at
      // 120 Hz, 0.25/0.50/0.75/1.00 at 240 Hz. A step that does not divide
      // the window (117 Hz) keeps a half-step quantum: a raised Pass 1 would
      // sit past T(n) + P and be rejected by the horizon check.
      const int slotSubdiv = SlotSubdivisions(g_windowPeriodNs, stepNs);
      const int64_t alphaQuantumNs =
          slotSubdiv > 1 ? g_windowPeriodNs / slotSubdiv : stepNs / 2;
      const int64_t targetOffsetNs = (predNs - g_windowStartNs) - alphaQuantumNs;
      const int64_t rawWorkNs =
          std::max<int64_t>(tel.renderActiveWorkNs, tel.drawWorkerWorkNs);
      // A slot jump (missed slot / stall) changes pred0 by a whole period; the
      // 50 us/tick slider can't follow that without pinning alpha to a clamp
      // for a long time, so re-anchor D on a jump and slide only for the small
      // steady-state drift. The phase rule
      // changing (a mode switch, or the step becoming/ceasing to be a divisor)
      // moves D by up to a quarter window: re-anchor at once rather than slide,
      // or the passes sit on the horizon gate's edge for the whole slide.
      static int s_lastSlotSubdiv = -1;
      const int64_t offsetJumpNs = g_vfrPresentOffsetInit
                                       ? std::llabs(targetOffsetNs - g_vfrPresentOffsetNs)
                                       : 0;
      const bool hardResetOffset = !g_vfrPresentOffsetInit ||
                                   rawWorkNs > 2 * g_windowPeriodNs ||
                                   offsetJumpNs > stepNs / 2 ||
                                   slotSubdiv != s_lastSlotSubdiv;
      s_lastSlotSubdiv = slotSubdiv;
      if (hardResetOffset) {
        g_vfrPresentOffsetNs = targetOffsetNs;
        g_vfrPresentOffsetInit = true;
      } else {
        g_vfrPresentOffsetNs =
            vfr_predict::SlideOffset(g_vfrPresentOffsetNs, targetOffsetNs);
      }
      const int64_t winPresentStartNs = g_windowStartNs + g_vfrPresentOffsetNs;

      g_is30FpsMode.store(use30Fps, std::memory_order_release);
      if (use30Fps != g_lastLogged30Fps) {
        g_lastLogged30Fps = use30Fps;
        REXLOG_INFO("high_fps: VFR logic window -> {} (0x84C5342C={}, 0x84C555D8={}, d3d={}, movie={})",
                    use30Fps ? "30 TPS UI/cutscene" : "60 TPS gameplay",
                    ng2::guest::Load32(kVblankInterval),
                    ng2::guest::Load32(kCutscene30fpsFlag),
                    g_d3dPresentInterval.load(std::memory_order_acquire),
                    ng2::movie::AnyFullscreenPlaying());
      }

      // Publish the 60 Hz logic window boundary so VsyncThread can softly align
      // 0x84C55B50 away from Pass 0 boundaries.
      {
        std::lock_guard lock(g_vfrAnchorMutex);
        g_vfrPublishedWindowStartNs = winPresentStartNs;
        g_vfrPublishedWindowPeriodNs = effectivePeriodNs;
      }
      g_vfrPassBeginNs = nowNs;

      // Step 6: the single-pass clamp is a hysteresis on the CAPACITY estimate,
      // not a frame-count hold. Enter when backend work stays above 14.0 ms
      // (or spikes above 15.2 ms), leave when it stays below 13.0 ms - the 1 ms
      // gap between the enter and exit thresholds is the hysteresis, so the
      // pass count can follow capacity (4 <-> 3 <-> 2 <-> 1) without a 20-frame
      // latch that would keep the frame single-pass long after the load fell.
      constexpr int64_t kSinglePassEnterNs = 14'000'000LL;
      constexpr int64_t kSinglePassEnterFastNs = 15'200'000LL;
      constexpr int64_t kSinglePassExitNs = 13'000'000LL;
      constexpr uint32_t kSinglePassExitFrames = 3;
      if (!use30Fps) {
        const int64_t workNs = std::max<int64_t>(tel.renderActiveWorkNs, tel.drawWorkerWorkNs);
        if (IsFifo60HzDisplay(tel)) {
          // A 60 Hz FIFO display has no second sub-frame to show: always one.
          g_vfrSinglePassClamp = true;
          g_vfrOverloadFrames = 0;
          g_vfrSinglePassLightFrames = 0;
        } else if (g_vfrSinglePassClamp) {
          if (workNs > 0 && workNs <= kSinglePassExitNs) {
            if (++g_vfrSinglePassLightFrames >= kSinglePassExitFrames) {
              g_vfrSinglePassClamp = false;
              g_vfrOverloadFrames = 0;
              g_vfrSinglePassLightFrames = 0;
            }
          } else {
            g_vfrSinglePassLightFrames = 0;
          }
        } else if (workNs > 0) {
          if (workNs >= kSinglePassEnterFastNs) {
            if (++g_vfrOverloadFrames >= 2) {
              g_vfrSinglePassClamp = true;
              g_vfrOverloadFrames = 0;
              g_vfrSinglePassLightFrames = 0;
            }
          } else if (workNs >= kSinglePassEnterNs) {
            if (++g_vfrOverloadFrames >= 3) {
              g_vfrSinglePassClamp = true;
              g_vfrOverloadFrames = 0;
              g_vfrSinglePassLightFrames = 0;
            }
          } else {
            g_vfrOverloadFrames = 0;
          }
        }
      } else {
        g_vfrSinglePassClamp = false;
        g_vfrOverloadFrames = 0;
        g_vfrSinglePassLightFrames = 0;
      }

      const int64_t prevPresentNs = g_vfrPrevPresentNs;
      const double dtSec =
          (prevPresentNs > 0)
              ? std::clamp(double(predNs - prevPresentNs) * 1e-9, 1.0 / 1000.0, 0.05)
              : std::clamp(double(stepNs) * 1e-9, 1.0 / 1000.0, 0.05);
      g_vfrPrevPresentNs = predNs;
      g_vfrLastPredictedPresentNs = predNs;
      const vfr_predict::AlphaResult ar = vfr_predict::ResolveAlpha(
          {predNs, prevPresentNs, winPresentStartNs, g_windowPeriodNs});
      const float alpha = float(ar.alpha);
      g_vfrPassesThisFrame = 1;
      g_maxPassAlpha = alpha;
      g_stateBridgeDirty = true;
      g_subFrameAlpha.store(alpha, std::memory_order_release);
      g_subFrameDeltaSec.store(dtSec, std::memory_order_release);
      g_subFrameCount.store(use30Fps ? 4u : 2u, std::memory_order_release);
      g_subFrameIndex.store(0, std::memory_order_release);
      g_passDecisionLatched = false;
      g_passWillLoop = false;
      CaptureSnapshot();
      g_inSubFrameLoop = true;
      g_phase.store(int(Phase::kSubFrame0), std::memory_order_release);
      input::PollSubFrame(true);
      camera::ApplySubFrameCamera(true, alpha, float(dtSec));
      if (VfrAlphaLogEnabled()) {
        static uint64_t s_count = 0;
        static double s_minAlpha = 1.0, s_maxAlpha = 0.0, s_minDtMs = 1e9, s_maxDtMs = 0.0;
        static uint64_t s_zeroAlpha = 0, s_dupAlpha = 0, s_satAlpha = 0;
        s_minAlpha = std::min(s_minAlpha, double(alpha));
        s_maxAlpha = std::max(s_maxAlpha, double(alpha));
        s_minDtMs = std::min(s_minDtMs, dtSec * 1000.0);
        s_maxDtMs = std::max(s_maxDtMs, dtSec * 1000.0);
        if (alpha <= 0.001f) {
          s_zeroAlpha++;
          if (g_vfrPrevFrameFinalAlpha >= 0.999f) s_dupAlpha++;
        }
        if (alpha >= 0.999f) s_satAlpha++;
        if (++s_count % 120 == 0) {
          REXLOG_INFO("vfr_alpha: p0 alpha={:.3f} dt={:.2f}ms (120p: alpha [{:.3f}..{:.3f}] dt [{:.2f}..{:.2f}]ms zero={} dup={} sat={} 30fps={})",
                      alpha, dtSec * 1000.0, s_minAlpha, s_maxAlpha, s_minDtMs, s_maxDtMs,
                      s_zeroAlpha, s_dupAlpha, s_satAlpha, use30Fps ? 1 : 0);
          s_minAlpha = 1.0; s_maxAlpha = 0.0; s_minDtMs = 1e9; s_maxDtMs = 0.0;
          s_zeroAlpha = 0; s_dupAlpha = 0; s_satAlpha = 0;
        }
      }
    } else if (mode == RateMode::kFixed120) {
      ng2::video::OnLogicFrameBegin();
      g_frameMode.store(int(RateMode::kFixed120), std::memory_order_release);
      ResetVfrWindow();
      g_stateBridgeDirty = true;
      g_subFrameStart = std::chrono::steady_clock::now();
      g_fixedPass0StartNs = SteadyNs();
      g_fixedPassBeginNs = g_fixedPass0StartNs;
      const bool useR4 = ShouldUseR4For30Fps();
      g_is30FpsMode.store(useR4, std::memory_order_release);
      if (useR4 != g_lastLogged30Fps) {
        g_lastLogged30Fps = useR4;
        REXLOG_INFO("high_fps: sub-frame mode -> {} (R={}, 0x84C5342C={}, 0x84C555D8={}, movie={})",
                    useR4 ? "30fps UI/cutscene -> 120fps" : "60fps gameplay -> 120fps",
                    useR4 ? 4 : 2, ng2::guest::Load32(kVblankInterval),
                    ng2::guest::Load32(kCutscene30fpsFlag), ng2::movie::AnyFullscreenPlaying());
      }
      const uint32_t count = useR4 ? 4u : 2u;
      const float alpha = 1.0f / float(count);
      g_subFrameAlpha.store(alpha, std::memory_order_release);
      g_subFrameDeltaSec.store(1.0 / 120.0, std::memory_order_release);
      g_subFrameCount.store(count, std::memory_order_release);
      g_subFrameIndex.store(0, std::memory_order_release);
      g_passDecisionLatched = false;
      g_passWillLoop = false;
      CaptureSnapshot();
      g_inSubFrameLoop = true;
      g_phase.store(int(Phase::kSubFrame0), std::memory_order_release);
      input::PollSubFrame(true);
      camera::ApplySubFrameCamera(true, alpha, 1.0f / 120.0f);
    } else {
      const bool trackDegraded =
          (rawMode == RateMode::kFixed120 &&
           g_overloadDegraded.load(std::memory_order_acquire) && !quit);
      if (g_vfrWindowInit || g_vfrPresentOffsetInit) {
        ResetVfrWindow();
      }
      if (g_stateBridgeDirty) {
        // Advance g_logicFrameCount once on the transition frame exiting
        // high_fps -> 60 FPS so this frame does not share the last high_fps
        // frame's logic count; subsequent 60 FPS frames advance in Present().
        ng2::video::OnLogicFrameBegin();
        g_stateBridgeDirty = false;
        state_bridge::Reset();
      }
      if (rawMode == RateMode::kOff60 && g_overloadDegraded.load(std::memory_order_relaxed)) {
        ResetOverloadGuard();
      }
      const RateMode targetFrameMode = trackDegraded ? RateMode::kFixed120 : RateMode::kOff60;
      if (RateMode(g_frameMode.load(std::memory_order_relaxed)) != targetFrameMode) {
        g_frameMode.store(int(targetFrameMode), std::memory_order_release);
      }
      g_subFrameStart = trackDegraded ? std::chrono::steady_clock::now()
                                      : std::chrono::steady_clock::time_point{};
      g_inSubFrameLoop = false;
      if (Phase(g_phase.load(std::memory_order_relaxed)) != Phase::kDisabled) {
        g_is30FpsMode.store(false, std::memory_order_release);
        g_subFrameAlpha.store(1.0f, std::memory_order_release);
        g_subFrameDeltaSec.store(1.0 / 60.0, std::memory_order_release);
        g_subFrameIndex.store(0, std::memory_order_release);
        g_subFrameCount.store(1, std::memory_order_release);
        g_phase.store(int(Phase::kDisabled), std::memory_order_release);
      }
    }
  } else if (ActiveFrameMode() == RateMode::kVariable) {
    int64_t nowNs = SteadyNs();
    ng2::video::VfrPresentTelemetry tel = ng2::video::GetVfrPresentTelemetry();
    int64_t stepNs = ResolveVfrStepNs(tel);
    // Pass 1+ pacing: record one step after Pass 0, just early enough for this
    // pass's own slot. The target may never run past
    // `windowEnd - frontNeed - 0.5 ms`: at 117 Hz a slot can fall beyond the
    // window, and sleeping there would hold the frame past W(n) + P and drop
    // logic below 60.0 TPS (the next handoff waits for the render thread).
    const int64_t frontNeedNs = std::clamp<int64_t>(g_vfrAvgFrontPassNs, 500'000LL, 3'000'000LL);
    const int64_t windowLimitNs = g_windowEndNs - frontNeedNs - 500'000LL;
    const int64_t leadNs = VfrPassLeadNs(tel);
    const int64_t probeNs = PredictPassPresentNs(nowNs, tel, stepNs);
    const int64_t wantedNs = probeNs - leadNs;
    // Never start later than one slot step after the previous pass of this
    // tick. Pacing to `slot - lead` would record the two passes far apart;
    // recording earlier is free because the swap waits for its own slot.
    const int64_t cadenceCapNs =
        (g_vfrPassesThisFrame > 0 && g_vfrPassBeginNs > 0) ? g_vfrPassBeginNs + stepNs
                                                          : 4'000'000'000'000'000'000LL;
    const int64_t targetNs = std::min({wantedNs, windowLimitNs, cadenceCapNs});
    if (targetNs > nowNs + 1'000'000LL) {
      VfrSleepUntilNs(targetNs);
      nowNs = SteadyNs();
      tel = ng2::video::GetVfrPresentTelemetry();
      stepNs = ResolveVfrStepNs(tel);
    }
    g_vfrPassBeginNs = nowNs;
    const int64_t predNs = PredictPassPresentNs(nowNs, tel, stepNs);
    const int64_t prevPresentNs = g_vfrPrevPresentNs;
    const double dtSec =
        (prevPresentNs > 0)
            ? std::clamp(double(predNs - prevPresentNs) * 1e-9, 1.0 / 1000.0, 0.05)
            : std::clamp(double(stepNs) * 1e-9, 1.0 / 1000.0, 0.05);
    g_vfrPrevPresentNs = predNs;
    g_vfrLastPredictedPresentNs = predNs;
    g_vfrPassesThisFrame++;
    const int64_t winPresentStartNs = g_windowStartNs + g_vfrPresentOffsetNs;
    const vfr_predict::AlphaResult ar = vfr_predict::ResolveAlpha(
        {predNs, prevPresentNs, winPresentStartNs, g_windowPeriodNs});
    float alpha = float(ar.alpha);
    const float prevAlpha = g_maxPassAlpha;
    alpha = std::max(alpha, g_maxPassAlpha);
    g_maxPassAlpha = alpha;
    g_subFrameAlpha.store(alpha, std::memory_order_release);
    g_subFrameDeltaSec.store(dtSec, std::memory_order_release);
    g_subFrameIndex.fetch_add(1, std::memory_order_release);
    g_passDecisionLatched = false;
    g_passWillLoop = false;
    g_phase.store(int(Phase::kSubFrame1), std::memory_order_release);
    input::PollSubFrame(false);
    camera::ApplySubFrameCamera(false, alpha, float(dtSec));
    if (VfrAlphaLogEnabled()) {
      static uint64_t s_p1Count = 0;
      static double s_minDa = 1.0, s_maxDa = 0.0, s_minDtMs = 1e9, s_maxDtMs = 0.0;
      const double dAlpha = double(alpha) - double(prevAlpha);
      s_minDa = std::min(s_minDa, dAlpha);
      s_maxDa = std::max(s_maxDa, dAlpha);
      s_minDtMs = std::min(s_minDtMs, dtSec * 1000.0);
      s_maxDtMs = std::max(s_maxDtMs, dtSec * 1000.0);
      if (++s_p1Count % 120 == 0) {
        REXLOG_INFO("vfr_alpha: p1+ alpha={:.3f} dAlpha={:.3f} dt={:.2f}ms (120p1 dAlpha [{:.3f}..{:.3f}] dt [{:.2f}..{:.2f}]ms)",
                    alpha, dAlpha, dtSec * 1000.0, s_minDa, s_maxDa, s_minDtMs, s_maxDtMs);
        s_minDa = 1.0; s_maxDa = 0.0;
        s_minDtMs = 1e9; s_maxDtMs = 0.0;
      }
    }
  } else {
    g_subFrameStart = std::chrono::steady_clock::now();
    g_fixedPassBeginNs = SteadyNs();
    const uint32_t count = g_subFrameCount.load(std::memory_order_acquire);
    const uint32_t idx = g_subFrameIndex.load(std::memory_order_acquire) + 1;
    const float alpha = float(idx + 1) / float(count);
    g_subFrameAlpha.store(alpha, std::memory_order_release);
    g_subFrameDeltaSec.store(1.0 / 120.0, std::memory_order_release);
    g_subFrameIndex.store(idx, std::memory_order_release);
    g_passDecisionLatched = false;
    g_passWillLoop = false;
    g_inSubFrameLoop = (idx + 1 < count);
    g_phase.store(int(Phase::kSubFrame1), std::memory_order_release);
    input::PollSubFrame(false);
    camera::ApplySubFrameCamera(false, alpha, 1.0f / 120.0f);
  }
}

bool ShouldLoopRenderSubFrame() {
  Phase phase = Phase(g_phase.load(std::memory_order_acquire));
  if (phase == Phase::kDisabled && ActiveFrameMode() == RateMode::kOff60) {
    return false;
  }
  if (IsActiveFrameVfr() && (phase == Phase::kSubFrame0 || phase == Phase::kSubFrame1)) {
    if (!g_passDecisionLatched) {
      DecideSubFrameContinue();
    }
    const bool quit = ng2::guest::Load32(kQuitFlag) != 0;
    if (g_passWillLoop && !quit) {
      g_inSubFrameLoop = true;
      RestoreSnapshot();
      return true;
    }
    const int64_t nowExitNs = SteadyNs();
    if (quit) {
      ResetVfrWindow();
    } else {
      g_vfrPrevFrameFinalAlpha = g_maxPassAlpha;
      if (nowExitNs > g_windowEndNs + 2 * g_windowPeriodNs) {
        g_windowStartNs = nowExitNs;
        g_windowFracNum = 0;
      } else {
        g_windowStartNs = g_windowEndNs;
        g_windowFracNum = g_windowNextFracNum;
      }
    }
    camera::RestoreLogicCamera();
    g_inSubFrameLoop = false;
    g_passDecisionLatched = false;
    g_passWillLoop = false;
    g_maxPassAlpha = 0.0f;
    g_is30FpsMode.store(false, std::memory_order_release);
    g_subFrameAlpha.store(1.0f, std::memory_order_release);
    g_subFrameIndex.store(0, std::memory_order_release);
    g_subFrameCount.store(1, std::memory_order_release);
    g_phase.store(int(Phase::kDisabled), std::memory_order_release);
    g_frameMode.store(int(RateMode::kOff60), std::memory_order_release);
    return false;
  }

  if (phase == Phase::kSubFrame0 || phase == Phase::kSubFrame1) {
    if (g_subFrameStart != std::chrono::steady_clock::time_point()) {
      const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - g_subFrameStart)
                             .count();
      NoteSubFrameDurationNs(ns);
    }
    if (!g_passDecisionLatched) {
      DecideSubFrameContinue();
    }
    const bool quit = ng2::guest::Load32(kQuitFlag) != 0;
    if (g_passWillLoop && !quit) {
      g_inSubFrameLoop = true;
      RestoreSnapshot();
      return true;
    }
  }
  camera::RestoreLogicCamera();
  g_inSubFrameLoop = false;
  g_passDecisionLatched = false;
  g_passWillLoop = false;
  g_is30FpsMode.store(false, std::memory_order_release);
  g_subFrameAlpha.store(1.0f, std::memory_order_release);
  g_subFrameIndex.store(0, std::memory_order_release);
  g_subFrameCount.store(1, std::memory_order_release);
  g_phase.store(int(Phase::kDisabled), std::memory_order_release);
  g_frameMode.store(int(RateMode::kOff60), std::memory_order_release);
  return false;
}

uint32_t TranslateLogicVblank(uint32_t devVblankCount) {
  if (!g_vblankInit) {
    g_vblankInit = true;
    g_lastDevVblank = devVblankCount;
    g_logicVblank = devVblankCount;
    g_vblankSubAccum = 0;
    return g_logicVblank;
  }
  uint32_t delta = devVblankCount - g_lastDevVblank;
  g_lastDevVblank = devVblankCount;
  if (!IsVfrActive() && Vblank120Active()) {
    g_vblankSubAccum += delta;
    g_logicVblank += g_vblankSubAccum / 2;
    g_vblankSubAccum %= 2;
  } else {
    g_logicVblank += delta;
    g_vblankSubAccum = 0;
  }
  return g_logicVblank;
}

void NoteSubFrameDurationNs(int64_t ns) {
  if (!IsActive() || IsVfrActive()) {
    return;
  }
  static uint32_t slowStreak = 0;
  static uint32_t slowWarnings = 0;
  // Normal 120 Hz VSync-locked sub-frames sit at ~8.33 ms wall time; only warn
  // when sustained sub-frame duration actually falls behind 120 Hz (> 10.0 ms).
  if (ns > 10'000'000) {
    if (++slowStreak == 32 && slowWarnings < 10) {
      slowWarnings++;
      REXLOG_WARN("high_fps: 32 consecutive sub-frames exceeded 10.0 ms (last {:.2f} ms)",
                  double(ns) / 1e6);
    }
  } else {
    slowStreak = 0;
  }
}

}  // namespace ng2::high_fps
