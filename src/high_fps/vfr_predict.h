// ng2 - Ninja Gaiden II static recompilation
//
// VFR presentation-slot prediction and pass-count decision, as pure functions.
// Nothing here reads game state or a wall clock: all inputs are passed in.
//
// The one rule that matters: the presentation slot is decided by CAPACITY
// (the pacing period, the display period, or measured CPU/GPU work), never by
// the measured interval between presents. Feeding a measured present gap back
// into the step self-locks Mailbox to half refresh.

#pragma once

#include <algorithm>
#include <cstdint>

namespace ng2::high_fps::vfr_predict {

enum class Mode {
  kPaced,      // PaceVfrPresent owns the beat: cap below the display refresh.
  kFifo,       // Hardware FIFO paces at the display refresh (Match Refresh, cap >= refresh).
  kUnlimited,  // Mailbox / Immediate: best effort, capacity only.
};

// Everything needed to compute one pass's presentation slot. Times are
// steady-clock nanoseconds; `capacityNs` is an estimate of how long making and
// submitting one pass takes, never a measured present-to-present interval.
struct SlotInput {
  Mode mode = Mode::kUnlimited;
  int64_t nowNs = 0;
  int64_t prevSlotNs = 0;       // slot of the previous pass (0 at startup)
  int64_t gridAnchorNs = 0;     // pace grid origin, or the display vblank anchor
  int64_t slotPeriodNs = 8'333'333;  // pace period / display period / capacity step
  int64_t expectedReadyNs = 0;  // p95 of pass record+submit (+GPU) time
  int64_t queueAhead = 0;       // presents already queued in front of this pass
  int64_t minFrontNs = 500'000; // minimum lead time when there is no grid yet
};

struct SlotResult {
  int64_t slotNs = 0;
  // True when the slot had to skip at least one grid period to get after
  // `now + expectedReadyNs` / the queue.
  bool missedSlot = false;
};

// Advance a grid of `period` from `anchor` to the first point strictly after
// `afterNs`. The anchor is kept fixed, so the result is deterministic.
inline int64_t NextGridPoint(int64_t anchorNs, int64_t periodNs, int64_t afterNs) {
  if (periodNs <= 0) {
    return afterNs;
  }
  if (anchorNs <= 0) {
    return afterNs;
  }
  int64_t n = (afterNs - anchorNs) / periodNs + 1;
  if (anchorNs + n * periodNs <= afterNs) {
    ++n;  // (guards against negative division truncating toward zero)
  }
  return anchorNs + n * periodNs;
}

// Presentation slot for one pass. Strictly monotonic across passes: even if
// the grid is behind, the slot is at least prevSlotNs + slotPeriodNs.
//
// The slot is derived from the grid point and the number of presents already
// queued in front of this one. The pass's own CPU/GPU ready time (expectedReadyNs)
// is NOT added to the grid: on a paced/FIFO display that time is consumed by
// the *preceding* grid slots, so adding it again pushes the slot past a whole
// refresh (measured: 30% of slots skipped one period, |e| 5-8 ms). It is used
// only by the capacity decision in ShouldContinuePass.
inline SlotResult PredictSlot(const SlotInput& in) {
  const int64_t period = std::max<int64_t>(1, in.slotPeriodNs);
  const int64_t minFront = std::max<int64_t>(0, in.minFrontNs);
  int64_t slot = 0;

  if (in.mode == Mode::kPaced) {
    // nextPaceNs is the next pacing grid point; presents already queued before
    // this pass occupy the following slots.
    slot = in.gridAnchorNs + in.queueAhead * period;
    if (slot < in.nowNs + minFront) {
      slot = in.nowNs + minFront;
    }
  } else if (in.mode == Mode::kFifo) {
    // Hardware FIFO: the anchor is the last shown present, and the queue
    // occupies one refresh each. Advance by whole refreshes if the anchor has
    // fallen behind the earliest ready time (never by a measured interval).
    slot = in.gridAnchorNs + (in.queueAhead + 1) * period;
    if (slot < in.nowNs + minFront && in.gridAnchorNs > 0) {
      const int64_t missed = (in.nowNs + minFront - slot + period - 1) / period;
      slot += missed * period;
    } else if (slot < in.nowNs + minFront) {
      slot = in.nowNs + minFront;
    }
  } else {
    // Unlimited: no grid, capacity only. Never use a measured present gap.
    slot = std::max(in.nowNs + minFront, in.prevSlotNs + period);
  }

  // Single clock: each pass is exactly one slot after the previous. Allowing
  // equal slots would collapse the content step to 2x.
  if (in.prevSlotNs > 0) {
    slot = std::max(slot, in.prevSlotNs + period);
  }
  const bool missed = in.prevSlotNs > 0 && slot > in.prevSlotNs + period;
  return {slot, missed};
}

// Alpha and dt for a pass, clamped to the logic window [T(n), T(n)+P].
struct AlphaInput {
  int64_t slotNs = 0;
  int64_t prevSlotNs = 0;
  int64_t windowStartNs = 0;  // T(n)
  int64_t windowPeriodNs = 16'666'667;  // P
};

struct AlphaResult {
  double alpha = 0.0;
  double dtNs = 0.0;
  int clamp = 0;  // 1: under 0, 2: over 1
};

inline AlphaResult ResolveAlpha(const AlphaInput& in) {
  const double p = double(std::max<int64_t>(1, in.windowPeriodNs));
  const double raw = double(in.slotNs - in.windowStartNs) / p;
  AlphaResult r;
  r.alpha = std::clamp(raw, 0.0, 1.0);
  r.clamp = raw < 0.0 ? 1 : (raw > 1.0 ? 2 : 0);
  r.dtNs = in.prevSlotNs > 0 ? double(in.slotNs - in.prevSlotNs) : p;
  return r;
}

// Whether to render another pass in this logic window. Based on capacity and
// the presentation horizon only - no measured present interval is involved.
struct ContinueInput {
  int64_t nowNs = 0;
  // The slot the *next* pass would get: the caller advances the last predicted
  // slot by slotStepNs once. This function therefore does not add slotStepNs
  // again - doing so demanded room for a third pass, which at 117 Hz (step
  // 8.55 ms) needs 2 * step > P and rejected every second pass.
  int64_t nextSlotNs = 0;
  int64_t slotStepNs = 0;      // pacing period / display period / capacity step
  int64_t windowEndNs = 0;     // T(n) + P
  int64_t windowPeriodNs = 16'666'667;
  int64_t queuedTotal = 0;
  int64_t maxQueued = 3;
  int64_t passRecordNs = 0;    // measured cost of recording this pass (CPU)
  int64_t frontNeedNs = 0;     // budget for the next pass's front work
  // Presentation-domain horizon check. 0 uses the default max(250 us, P/64);
  // the paced caller passes displayNs / 4 (~2.08 ms at 120 Hz). Uncapped
  // non-FIFO presents skip the horizon entirely.
  int64_t horizonEpsNs = 0;
  bool checkHorizon = true;
};

// Why a pass decision said no. Kept separate from ShouldContinuePass() so the
// caller can distinguish the doors without duplicating the conditions.
enum class ContinueReason {
  kContinue = 0,
  kQueueFull,
  kHorizon,
};

inline ContinueReason ContinuePassReason(const ContinueInput& in) {
  if (in.queuedTotal >= in.maxQueued) {
    return ContinueReason::kQueueFull;
  }
  if (in.checkHorizon) {
    const int64_t eps = in.horizonEpsNs > 0
                            ? in.horizonEpsNs
                            : std::max<int64_t>(250'000LL, in.windowPeriodNs / 64);
    if (in.nextSlotNs > in.windowEndNs + eps) {
      return ContinueReason::kHorizon;
    }
  }
  // NOTE: the CPU/front-work budget is deliberately NOT checked here. The
  // caller already gates on (now + marginNs < windowEnd) where marginNs covers
  // frontNeedNs + backend work. Duplicating it here with a different formula
  // halves the pass count, so a single pass has to cover two presents and the
  // content timeline freezes for a frame. Keep this function to the
  // presentation horizon + queue only.
  //
  // windowEndNs is T(n) + P (the presentation window's end), NOT the logic
  // window's W(n) + P: the next pass's content lands at alpha <= 1 only
  // against the presentation window. Passing W(n) + P here shortens the
  // horizon by the presentation offset D.
  (void)in.nowNs;
  (void)in.passRecordNs;
  (void)in.frontNeedNs;
  return ContinueReason::kContinue;
}

inline bool ShouldContinuePass(const ContinueInput& in) {
  return ContinuePassReason(in) == ContinueReason::kContinue;
}

// Slide the presentation offset D toward its target by at most 50 us per tick.
// A stall or a mode change resets it (handled by the caller).
inline int64_t SlideOffset(int64_t currentNs, int64_t targetNs) {
  constexpr int64_t kMaxSlideNs = 50'000;  // ~0.3% of a 16.67 ms window
  const int64_t diff = targetNs - currentNs;
  return currentNs + std::clamp(diff, -kMaxSlideNs, kMaxSlideNs);
}

}  // namespace ng2::high_fps::vfr_predict
