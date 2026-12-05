// ng2 - Ninja Gaiden II static recompilation
//
// Native renderer: the game's D3D calls are hooked and drawn with Vulkan
// through plume, after Unleashed Recompiled's gpu/video.cpp. It draws by
// default; with NG2_RENDERER=xenos ReXGlue's xenos plugin emulates the GPU.

#pragma once

#include <string>
#include <filesystem>

#include <cstdint>
#include <vector>

namespace rex::ui {
class WindowedAppContext;
}

namespace ng2::video {

// True unless NG2_RENDERER=xenos: no GPU plugin, this renderer draws.
bool IsNativeRenderer();

// Creates the Vulkan device and swapchain on the game window (Wayland or X11).
bool CreateHostDevice();

void DestroyHostDevice();
// Where the pipelines made are listed, to make them early next time.
void SetPipelineListPath(const std::filesystem::path& path);
// The game starting a frame (for NG2_LATENCY_LOG).
void MarkFrameStart();
// Called once at Pass 0 entry of each 60 Hz logic frame to advance g_logicFrameCount
// in lockstep with draw records across 60 FPS, Fixed 120, and VFR modes.
void OnLogicFrameBegin();

// A full-screen movie's frame (Y, U, V planes, 4:2:0), shown instead of the
// game's picture while frames keep coming.
void ShowMovieFrame(const uint8_t* const planes[3], const uint32_t pitches[3], uint32_t width,
                    uint32_t height);
// The full-screen movie is still playing (no new frame this time): its last
// frame stays up.
void KeepMovieShown();

// Called from the D3D hooks on the game's D3D thread, after the original
// function ran (guest addresses; docs/d3d-map-*.md has the signatures).
// The most rects a Clear passes on (D3D's has no limit; more are dropped).
constexpr uint32_t kMaxClearRects = 64;
void OnClear(uint32_t device, uint32_t rectCount, const int32_t (*rects)[4], uint32_t flags,
             uint32_t color, float z, uint32_t stencil);
void OnResolve(uint32_t device, uint32_t flags, uint32_t sourceRect, uint32_t destTexture,
               uint32_t destPoint, uint32_t clearColor, float clearZ, uint32_t clearStencil);
void OnSwap(uint32_t device, uint32_t frontBuffer);
// Whether a frame is presented before the D3D library's Swap (Input Latency Low, Lowest) or after it.
bool PresentsBeforeSwapWait();
void OnCreateShader(uint32_t object, uint32_t container, bool pixel);
void OnDraw(uint32_t device, uint32_t primitive, uint32_t startVertex, uint32_t count,
            bool indexed, uint32_t startIndex);
// Immediate-mode draws: the game writes the data into the returned memory
// after the call; the draw is recorded at the next hooked call.
void OnBeginVertices(uint32_t device, uint32_t primitive, uint32_t vertexCount, uint32_t stride,
                     uint32_t vertexData);
void OnBeginIndexedVertices(uint32_t device, uint32_t primitive, uint32_t baseVertex,
                            uint32_t vertexCount, uint32_t indexCount, bool wideIndices,
                            uint32_t stride, uint32_t indexData, uint32_t vertexData);
// Called from sub_83767A10 hook with D3D's 64-bit MSB-first float-constant
// dirty mask (each bit = one 64B block at srcPtr) so BeginRecord skips clean
// constant blocks.
void OnDirtyFloatConstants(uint32_t device, uint64_t mask, uint32_t srcPtr);

// The draw worker (NG2_DRAW_WORKER=1, video.cpp): the calls recorded so far
// (0 when it's off), and a wait until the worker has replayed that many. The
// GPU steps (native_gpu.cpp) run after the calls before them were drawn.
uint64_t RecordedCalls();

void WaitForRecordedCalls(uint64_t records);

// Pending Swap count on DrawWorker and estimated per-pass pacing duration (ns)
// for aligning VFR interpolation timestamps with the presentation timeline.
uint32_t DrawWorkerPendingSwaps();
int64_t DrawWorkerStepNs();

// End-to-end backend presentation telemetry shared with high_fps for VFR
// continuous presentation-domain alpha/dt estimation and FIFO loop gating.
struct VfrPresentTelemetry {
  int64_t lastPresentEndNs = 0;       // SteadyNs of most recent completed present
  int64_t lastPresentAnchorNs = 0;    // PLL-smoothed present phase anchor (ns)
  int64_t lastFirstPassPresentNs = 0; // SteadyNs when Pass 0 sampled 0x84C55B50 in Present()
  int64_t nextPaceNs = 0;             // Scheduled PaceVfrPresent target (0 if uncapped/FIFO-bypassed)
  int64_t renderPresentPeriodNs = 0;  // EMA of actual end-to-end present intervals (ns)
  int64_t renderActiveWorkNs = 0;     // EMA of acquire+blit+submit+present duration (excl. pace sleep)
  int64_t drawWorkerWorkNs = 0;       // DrawWorker avgSwapWorkNs (excl. pace sleep; 0 when disabled)
  uint32_t inFlightPresents = 0;      // Presents queued to RenderCommands not yet finished
  uint32_t presentsBeforePace = 0;    // In-flight presents that have not exited PaceVfrPresent yet
  uint32_t drawWorkerPendingSwaps = 0;// Swaps queued to DrawWorker not yet entered Present()
  bool drawWorkerActive = false;      // True if DrawWorker is currently active
  bool fifoPresent = false;           // True if swapchain is currently VK_PRESENT_MODE_FIFO_KHR
  bool fifoCapBypassed = false;       // True when FIFO handles cap (cap >= displayHz - 0.5)
};
VfrPresentTelemetry GetVfrPresentTelemetry();

// Under gamescope, where frames' times on screen are reported unevenly (video.cpp).
bool UnderGamescope();
// The swapchain presents without V-Sync now (IMMEDIATE, as created: false where
// the driver hasn't it and FIFO stands in, or till a change of mode is built).
bool PresentsImmediately();
// Under gamescope without VK_EXT_present_timing (Input Latency Low can't run).
bool GamescopeUntimed();
// Input Latency Low under gamescope with present timing: vblanks locked to the display, at 50%.
bool LowLocksVblanks();
// The game a frame ahead of the display and held up by it each frame: the vblank
// timer should skip a step (video.cpp, NoteFrameWait).
bool DrainRequested();
// The display's last refresh and period (steady_clock ns), from the
// presents reaching the screen; false unless steady and recent.
bool DisplayRefresh(int64_t* lastNs, int64_t* periodNs);
// The display mode's refresh period (SDL), 0 if not known yet.
int64_t ModeRefreshNs();
// The display mode's refresh rate in Hz (SDL), 0.0 if not known yet.
double DisplayModeHz();
// With V-Sync FIFO, the display's queue has run dry: the last half second's
// swapchain acquires didn't block (native_gpu.cpp's timer refills it).
bool PresentQueueDrained();
// The app's window context, for the display queries that must run on its thread.
void SetAppContext(rex::ui::WindowedAppContext* context);
int64_t DisplayClockNow();
// NG2_LATENCY_LOG: the main thread read the pad; it started the render thread
// on a frame (the one of the update before).
void NoteInputRead();
void NoteFrameKicked();
// (a sub-frame of 120 FPS / Variable: its input poll, for the picture it draws)
void NoteSubFrameInput();

// NG2_PROFILE: time the game's threads spend waiting, by kind: the main loop
// for the render thread to take a frame, the render thread for the next frame,
// its vblank limiter, and the D3D library's GPU fence waits (src/frame_wait.cpp).
enum class WaitKind { kHandoff, kFrame, kVblank, kFence, kCount };
void NoteWait(WaitKind kind, int64_t ns);
void TakeWaitTimes(int64_t* ns);  // ns[WaitKind::kCount], since the last call

// NG2_TRACE_STACKS=1: the guest call chain of the draw about to be made, for its trace line.
void NoteDrawStack(const std::string& stack);

// The FPS counter: pictures presented so far, and whether interpolation makes
// pictures between the game's frames (then the counter shows their rate).
uint64_t PicturesPresented();
bool InterpolationOn();

// UI images: pictures of ours over the game's frame, in its 1280x720 UI
// (the achievements' icons). An image's RGBA pixels are given once, by key;
// the images to show are set each frame (dropped when not set again).
struct UiImage {
  uint32_t key = 0;
  float x = 0.0f, y = 0.0f, width = 0.0f, height = 0.0f;
  float alpha = 1.0f;
  bool grey = false;
  bool under = false;  // under the game's 2D: drawn where UiImagesUnderNow is called
};
void SetUiImagePixels(uint32_t key, uint32_t width, uint32_t height, std::vector<uint8_t> rgba);
bool HasUiImage(uint32_t key);
void SetUiImages(std::vector<UiImage> images);
// The images marked under, drawn now into the target the game draws its 2D
// in, in order with its draws (its D3D thread, e.g. as an item of the 2D
// pass is drawn).
void UiImagesUnderNow();

}  // namespace ng2::video
