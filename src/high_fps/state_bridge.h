// ng2 - Ninja Gaiden II static recompilation
//
// Phase 3: Deterministic state snapshot bridge & geometry-preserving
// skeletal/pose interpolation for the high-FPS sub-frames.
//
// Captures consistent end-of-logic-frame snapshots S[n] across sub_822F0CA8
// and sub_837548F0 while retaining S[n-1], verifies entity slot / model /
// displacement continuity, and injects shortest-path quaternion SLERP +
// translation/scale LERP (with safe fallback for degenerate / collapsed
// dismemberment matrices) into:
//   - Stage & object 64B pose readers (sub_83751980, sub_83751AD0, sub_83751E00)
//   - Companion vec4 offset table 0x83AA56C8+1152 (sub_823FD810, sub_8247DAC8)
//   - Direct override part matrices in sub_8247DAC8 (when pose readers are bypassed)
//   - Anchor-local cloth bone transforms in sub_8371A9A0 (called by sub_82482F80)
//
// Because sub_8247F588 composes M_partWorld(alpha) = M_local(alpha) * M_root(alpha)
// into 0x83AA56C8+736 directly in joint/world space, both rigid attachments and
// skinned meshes (sub_82482D18 / sub_82482F80) multiply M_invBind against the
// exact same joint-space interpolated matrices with zero pivot drift or lag.

#pragma once

#include <cstddef>
#include <cstdint>

namespace ng2::high_fps::state_bridge {

// Called on the 60 Hz logic thread inside sub_822F0CA8 right before releasing
// the render thread for the current logic frame. Captures S[n] entity/slot
// metadata and wanted 64-byte stage/object poses into the pending bridge buffer.
void OnLogicHandoff();

// Called on the 60 Hz logic thread right after sub_837548F0 flips 0x84C3DA38
// and copies the new frame's AD0/E00/1152 pose buffers and render entry buffer
// indices. Refreshes all wanted poses in S[n] from the newly populated side.
void OnPostRenderCopy();

// Called on the render thread inside sub_8247EA10 on Sub-Frame 0. Advances
// S[n-1] <- S[n] and activates the pending S[n] snapshot for all sub-frames
// of the current logic frame.
void OnRenderFrameBegin();

// Resets cached per-frame render-thread state (e.g. when returning to title or
// quitting).
void Reset();

// Attempts to satisfy a 64-byte row-major pose read from S[n-1] / S[n] via
// SLERP(R) + LERP(T, S) at the current sub-frame alpha.
//   readerKind: 0 = sub_83751980, 1 = sub_83751AD0, 2 = sub_83751E00.
// Returns true if outGuest (64 bytes BE) was written cleanly.
bool TryReadInterpolatedPose64(uint8_t readerKind, uint32_t outGuest,
                               uint32_t entryPtr, uint32_t partIdx, uint32_t arg3);

// Registers a fallback pose matrix captured on Sub-Frame 0 (when a pose key
// was not yet in sub_822F0CA8's wanted list) so later sub-frames of the same
// logic frame see a frozen Curr matrix.
void RecordFallbackPose64(uint8_t readerKind, uint32_t entryPtr, uint32_t partIdx,
                          uint32_t arg3, const uint8_t* mat64BE);

// Refreshes the AD0 pose matrix in g_currFrame after sub_8371EE68 applies its
// in-place upper-body twist on Pass 0 so every sub-frame reads the twisted S[n]
// pose without re-applying the twist on Pass 1+.
void RefreshCurrAD0AfterTwist(uint32_t entryPtr);

// Interpolates a direct world-space override part matrix returned by
// sub_8247DAC8 when it bypasses sub_83751980 / sub_83751E00.
void InterpolateDirectPartMatrix(uint32_t entryPtr, uint32_t partIdx,
                                 uint32_t matGuestAddr);

// RAII scope for sub_82482F80 so sub_8371A9A0 knows the owning render entry
// for continuity/cut checks and only interpolates render-thread cloth calls.
class ClothBuildScope {
 public:
  explicit ClothBuildScope(uint32_t entryPtr);
  ~ClothBuildScope();

  ClothBuildScope(const ClothBuildScope&) = delete;
  ClothBuildScope& operator=(const ClothBuildScope&) = delete;

 private:
  uint32_t prevEntryPtr_ = 0;
  bool prevActive_ = false;
};

bool InClothBuildScope();

// Interpolates an anchor-local cloth bone matrix produced by sub_8371A9A0
// inside sub_82482F80 between S[n-1] and S[n] at SubFrameAlpha().
void InterpolateClothMatrix(uint32_t outGuest, uint32_t clothObj, uint32_t boneIdx);

// RAII guard for render readers (sub_823FD810 / sub_8247DAC8) that load
// 0x83AA56C8+1152 (vec4 companion to sub_83751E00) inline from guest memory:
// temporarily swaps the active vec3 slot to LERP(prev, curr, alpha) and
// restores the original 12 bytes on exit.
class Pose1152Scope {
 public:
  explicit Pose1152Scope(uint32_t entryPtr, bool includeParent = true,
                         bool enabled = true);
  ~Pose1152Scope();

  Pose1152Scope(const Pose1152Scope&) = delete;
  Pose1152Scope& operator=(const Pose1152Scope&) = delete;

 private:
  void PatchEntry(uint32_t entryPtr, uint32_t activeIdx, float alpha);
  struct SavedVec {
    uint32_t guestAddr = 0;
    uint8_t origData[12] = {};
  };
  static constexpr size_t kMaxSavedEntries = 2;
  SavedVec saved_[kMaxSavedEntries];
  size_t savedCount_ = 0;
};

}  // namespace ng2::high_fps::state_bridge
