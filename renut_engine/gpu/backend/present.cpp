/**
 * @file    gpu/backend/present.cpp
 * @brief   End of frame: swapchain acquire, guest image scan-out,
 *          submit and present.
 */
#include <algorithm>
#include <array>
#include <bit>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <plume_render_interface.h>

#include <rex/cvar.h>

#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/compile_notice.h"  // tw2de (2026-10-22)
#include "renut_engine/gpu/backend/achievement_popup.h"
#include <cmath>  // tw2de (2026-10-23)
#include "renut_engine/gpu/backend/gpu_profile.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/render/shader_library.h"  // batch 8 M2: FlushShaderCaptureSync
#include "renut_engine/gpu/render/graphics_options.h"  // tw2de (2026-11-07): Output1080p
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/log.h"

extern "C" void TW2_PortLog(const char *msg);  // src/tw2_log.h: the only logger whose lines reach the exported log
extern "C" bool TW2_FlagFilePresent(const char *name);
extern "C" void TW2_FlagFileStats(uint64_t *calls, uint64_t *probes);
// tw2de (2026-12-29, boot-path gate): one increment per frame that reaches a real present. The audio pump will not
// start until the guest presents a frame after registering its render driver client (src/renut_host_glue.cpp).
extern "C" void Tw2AudioNotePresent();
// Weak: the USM hand-off is only compiled into a build that carries FFmpeg, and a build without it links and simply
// does not offer this mode.
extern "C" __attribute__((weak)) bool TW2_UsmPictureBgra(uint8_t *dst, uint32_t pitch_texels, uint32_t w, uint32_t h,
                                                         uint64_t *seq);
// tw2de (2026-12-21): the same picture with its rows the other way up (tw2-present-movie-flip.txt).
extern "C" __attribute__((weak)) bool TW2_UsmPictureBgraFlip(uint8_t *dst, uint32_t pitch_texels, uint32_t w,
                                                             uint32_t h, uint64_t *seq);
extern "C" __attribute__((weak)) uint64_t TW2_UsmPictureSeq();
#include "renut_engine/gpu/tw2de_renut_tuning.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/video.h"
#include "renut_engine/gpu/backend/native_window.h"  // tw2de (2026-12-16): the window the swapchain presents to
#include "renut_engine/gpu/backend/video_internal.h"
#include "renut_engine/gpu/tw2de_renut_capture.h"
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>  // tw2de: tw2de_renut_capture_raw's format check
#endif

// tw2de (2026-10-17, deko3d renderer tests): the captures copy the game's frame texture as it is (4-byte formats only,
// its channels as BGRA), without the scan-out pass: which of the two a wrong capture comes from.
REXCVAR_DEFINE_BOOL(tw2de_renut_capture_raw, false, "Game/Renut",
                    "Test: frame captures copy the game's frame texture itself instead of the scanned-out picture "
                    "(deko3d builds, 4-byte formats)");

// tw2de (2026-10-18, the deko3d depth of field): one of the game's textures on screen and in the captures in place of
// the frame, to compare a pass's inputs between the back ends (the [trace] resolve lines name the headers).
REXCVAR_DEFINE_STRING(tw2de_renut_diag_show_texture, "", "Game/Renut",
                      "Diagnostic: show the host texture of this guest texture header (hex address, as the [trace] "
                      "resolve lines name them) instead of the frame, on screen and in captures");
REXCVAR_DEFINE_DOUBLE(tw2de_renut_diag_show_gamma, 1.0, "Game/Renut",
                      "Diagnostic: tw2de_renut_diag_show_texture's exponent (depth near 1 shows with 64 or so)");

// tw2de (2026-10-20): see GameGamma below.
// Batch 7 (audit I): OFF by default. Every proven picture bypassed game gamma; a nonzero
// (near-zero) ramp written during a fade could near-black the frame indistinguishably
// from the bug being hunted. The tested configuration is the code default now:
// tw2-game-gamma.txt opts in, tw2-no-game-gamma.txt still forces off, and no persisted
// cvar config loader exists in this tree to override the default (rex_boot only sets
// named cvars explicitly) - the decision line below logs the cvar value as proof.
REXCVAR_DEFINE_BOOL(tw2de_renut_game_gamma, false, "Game/Renut",
                    "Apply the gamma ramp the game loads to the output, as the Xbox 360's display does: the game's "
                    "Brightness / Gamma option. Off: the ramp ignored (the option does nothing)");

REXCVAR_DEFINE_BOOL(renut_vsync, true, "Nuts&Bolts/Graphics",
                    "Show each frame at the display's refresh: no tearing, and the game runs at "
                    "the refresh rate (frame_cap then only limits below it). Off shows frames at "
                    "once, with tearing.");

#include "renut_engine/frame_interval.h"  // tw2de (2026-10-25)
#include "renut_engine/frame_timing.h"    // tw2de (2026-11-05, tw2de_diag_vsync_timing)
REXCVAR_DECLARE(bool, log_diagnostics);  // tw2de (2026-10-25): sdk/src/system/xobject.cpp

#if defined(__SWITCH__)
extern "C" void RexSwitchPerfResolution(unsigned w, unsigned h);  // sdk/src/ui/switch_perf.cpp
extern "C" void RexStallDumpNote(const char *note);               // sdk/src/ui/switch_perf.cpp
#endif
REXCVAR_DECLARE(int32_t, tw2de_renut_upscale_filter);  // render/draw.cpp
REXCVAR_DEFINE_INT32(tw2de_diag_dump_threads_at, 0, "Game/Diagnostics",
                     "Diagnostic (2026-11-07): every thread's stack into rex_stall.log at this many seconds after the "
                     "first present, and every 10 s after it, 4 times (0 off): what a loading screen that never ends waits on")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

extern "C" void TW2_MaybeSaveShaderCache();  // tw2de_renut_deko3d.cpp, build 648

namespace renut::gpu {

// tw2de (2026-12-20): the draws the renderer's "writes nothing" heuristic dropped (render/draw.cpp). Declared at this
// scope, not inside the anonymous namespace below, or the linker looks for an internal symbol.
extern uint64_t g_tw2_inert_skipped;

extern "C" void TW2_WindowPark(int ceiling_ms);  // src/android_bridge.cpp, build 632 park

namespace {
// tw2de (2026-12-26, build 608 yflip; build 610 default ON, opt out with
// tw2-no-vulkan-yflip.txt, matching draw.cpp/pipeline.cpp): guest RTs are
// stored in guest row order (draw.cpp ComputeViewportSlow's negative-height
// viewport), so the uv-based scan-out (present_vs pairs uv v 0 with clip
// y +1) takes a negative-height viewport too and becomes a straight scan-out
// instead of flipping the stored image back. Read once, as in draw.cpp
// (restart after toggling). Off: the scan-out is exactly build 607's.
bool VulkanYFlipOn() {
  static const bool on = IsVulkan() && !TW2_FlagFilePresent("tw2-no-vulkan-yflip.txt");
  return on;
}
// tw2de (2026-12-10): colour the graphics self-test presents with; 0 is the normal black clear.
std::atomic<uint32_t> g_selftest_clear{0};
// work693-move2 audit fix: what the last successful guest scan-out put on
// screen, for the held-present skip in PresentLocked. File scope (not
// function statics) so every path that changes what is on screen can
// invalidate it: a swapchain rebuild (a recreated surface at the same size
// shows a fresh buffer, not this picture), an override/magenta/split/
// self-test present, or a refused present. Without invalidation a held
// swap after any of those matched the stale record and skipped the only
// present that would have restored the held picture. Render thread only,
// under State().mutex, like the tally.
const plume::RenderTexture *g_last_presented_texture = nullptr;
uint32_t g_last_presented_descriptor = kInvalidDescriptor;
uint32_t g_last_presented_dims[6] = {};  // image/source/swapchain w,h
float g_last_presented_gamma = 0.0f;
void InvalidateLastPresented() {
  g_last_presented_texture = nullptr;
  g_last_presented_descriptor = kInvalidDescriptor;
  for (uint32_t &d : g_last_presented_dims)
    d = 0;
  g_last_presented_gamma = 0.0f;
}
// BT2 (audit BT rank 8): present semaphores retired after a failed present.
// The submit signalled the semaphore and the failed vkQueuePresentKHR may not
// have consumed the wait, so signalling it again on the next submit is UB.
// The old semaphore is kept here (destroying it while its signal may still be
// pending is also UB) and destroyed in RebuildSwapChain after
// WaitAllSubmitted proves the signalling submit complete; a fresh semaphore
// takes its place immediately. Render thread only, under State().mutex.
std::vector<std::unique_ptr<plume::RenderCommandSemaphore>> g_retired_present_semaphores;

// renut_vsync onto the swapchain (both backends start with it on). Vulkan
// makes the change by recreating the swapchain, which needsResize asks for.
// tw2de (2026-10-25): and the frame interval (frame_interval.h: the boot menu's, 1 while a movie plays).
void ApplyVsync(VideoState &s) {
  static uint32_t applied = 1;
  const uint32_t interval = tw2de::frame_interval::SwapInterval(REXCVAR_GET(renut_vsync));
  if (interval == applied)
    return;
  s.swap_chain->setSwapInterval(interval);
  applied = interval;
  // Round690 naming: plume's Vulkan swapchain does not override
  // setSwapInterval, so the base class collapses interval 2/3/4 to
  // vsync-on FIFO - there is no display-side frame limiter on Android
  // beyond FIFO itself. Pacing is the guest's: its limiter counts
  // 60 Hz-scaled guest vblanks (device.cpp), 2 a frame = 33.3 ms at
  // any panel rate. Say so once, so a 120 Hz log is not read as a
  // 60 fps cap that never existed.
  char line[192];
  std::snprintf(line, sizeof(line),
                "[interval] swap interval %u -> FIFO vsync (plume has no "
                "interval pacing on Vulkan); guest limiter %u guest "
                "vblanks/frame (60 Hz-scaled)",
                interval, tw2de::frame_interval::GameVblanks());
  TW2_PortLog(line);
  if (REXCVAR_GET(log_diagnostics)) RGPU_INFO("Swap interval {}", interval);
}

void RebuildSwapChain(VideoState &s) {
  InvalidateLastPresented();  // work693-move2: the rebuilt swapchain's buffers are not the recorded picture
  if (detail::Contained())
    return;  // 599 containment: no swapchain rebuild on a lost device
  // Submit rather than abandon an open list: plume tracks layouts on record.
  if (s.list_open)
    detail::SubmitAndAdvance(s, nullptr, nullptr);
  detail::WaitAllSubmitted(s);
  g_retired_present_semaphores.clear();  // BT2: their signalling submits are complete now
  // tw2de (2026-12-22): a rebuild that fails must not leave the port with no framebuffers at all.
  //
  // The 57277d9 run froze on its last presented picture: "present 1s" stopped counting scan-outs at 675 while
  // "no swap framebuffers" climbed to 537 and the game kept drawing (23,675 draws, 1,210 swaps). One present the
  // swapchain refused asked for a rebuild; the rebuild emptied the list first and then failed, and nothing ever filled
  // it again, so every later frame was dropped and the screen stayed on the picture it had. The old targets are kept
  // until the new ones exist, and only when the image count still matches the swapchain they belong to.
  auto old_framebuffers = std::move(s.swap_framebuffers);
  auto old_semaphores = std::move(s.present_semaphores);
  s.swap_framebuffers.clear();
  s.present_semaphores.clear();
  const bool resized = s.swap_chain->resize() && detail::BuildSwapChainTargets(s) && !s.swap_framebuffers.empty();
  if (!resized) {
    if (s.swap_chain->getWidth() && s.swap_chain->getHeight())
      RGPU_ERROR("Swapchain resize failed");  // 0x0 while minimized is expected
    if (old_framebuffers.size() == s.swap_chain->getTextureCount() && !old_framebuffers.empty()) {
      s.swap_framebuffers = std::move(old_framebuffers);
      s.present_semaphores = std::move(old_semaphores);
      // tw2de (2026-12-22): four times, then quiet. The cfcc677 run printed this 131 times in the seven seconds after
      // its surface was destroyed, which buried everything else in the log and said nothing new after the first.
      static std::atomic<unsigned> said{0};
      if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
        char line[200];
        std::snprintf(line, sizeof(line),
                      "present: the swapchain rebuild failed; keeping the %zu framebuffers the port already had",
                      s.swap_framebuffers.size());
        TW2_PortLog(line);
      }
    }
  }
}

// The most of the game's frame trimmed off either axis to fill the output.
constexpr float kMaxTrim = 0.15f;

struct FrameFit {
  plume::RenderViewport viewport;
  float visible[2] = {1.0f, 1.0f};  // the share of the frame shown on each axis
};

// The frame fills the output (a window that is not the frame's shape, say a
// maximized one) without bars: it covers it, keeping its proportions, and the
// part that overflows is trimmed evenly from both edges. Past kMaxTrim, the
// rest is fitted with bars.
FrameFit FitFrame(uint32_t out_w, uint32_t out_h, uint32_t src_w, uint32_t src_h) {
  FrameFit fit;
  fit.viewport = plume::RenderViewport(0.0f, 0.0f, float(out_w), float(out_h));
  if (src_w == 0 || src_h == 0 || out_w == 0 || out_h == 0)
    return fit;
  // Settings panel (2026-12-30): tw2-present-stretch.txt fills the output
  // exactly, distorting the picture, instead of the trim/bars fit below.
  // Default off; the flag is read once, so toggling needs a restart.
  static const bool stretch = TW2_FlagFilePresent("tw2-present-stretch.txt");
  if (stretch) {
    static std::atomic<bool> said{false};
    if (!said.exchange(true, std::memory_order_relaxed))
      TW2_PortLog("[present] aspect stretch ON (tw2-present-stretch.txt): frame fills the output");
    return fit;
  }
  const float out_aspect = float(out_w) / float(out_h);
  float src_aspect = float(src_w) / float(src_h);
  // Round691 (present/HUD audit): on the POCO's 2.14:1 buffer the default
  // fit always trims the full kMaxTrim (15% of the 720-line picture,
  // 54 lines top and bottom) to fill, so HUD/dialogue at the frame's
  // edges is cropped before any filter runs. Opt-in
  // tw2-present-no-trim.txt keeps the whole 16:9 picture (bars inside
  // the buffer instead); default and the aspect rows are unchanged.
  // Read once, restart to change; removing the flag is the escape.
  static const bool no_trim = TW2_FlagFilePresent("tw2-present-no-trim.txt");
  const float max_trim = no_trim ? 0.0f : kMaxTrim;
  // Settings panel (2026-12-30): tw2-present-ultrawide.txt fills the output
  // by cropping the overflowing axis evenly (cover), no distortion, past
  // the kMaxTrim the default fit allows. Default off, read once.
  static const bool ultrawide = TW2_FlagFilePresent("tw2-present-ultrawide.txt");
  if (ultrawide) {
    static std::atomic<bool> said_uw{false};
    if (!said_uw.exchange(true, std::memory_order_relaxed))
      TW2_PortLog("[present] aspect ultrawide ON (tw2-present-ultrawide.txt): cover-crop fill");
    if (src_aspect > out_aspect)
      fit.visible[0] = out_aspect / src_aspect;
    else
      fit.visible[1] = src_aspect / out_aspect;
    return fit;
  }
  if (src_aspect > out_aspect) {
    fit.visible[0] = std::max(out_aspect / src_aspect, 1.0f - max_trim);
    src_aspect *= fit.visible[0];
  } else {
    fit.visible[1] = std::max(src_aspect / out_aspect, 1.0f - max_trim);
    src_aspect /= fit.visible[1];
  }
  float w = float(out_w), h = float(out_h);
  if (src_aspect > out_aspect)
    h = w / src_aspect;
  else
    w = h * src_aspect;
  fit.viewport = plume::RenderViewport((float(out_w) - w) * 0.5f, (float(out_h) - h) * 0.5f, w, h);
  return fit;
}

// tw2de (2026-10-20, tw2de_renut_game_gamma): the gamma ramp the game loads, which the 360's display applies to
// every 8-bit value it scans out (N&B's is about x^1.17: entries [64] = 192, [128] = 459, [255] = 1019 of 1023) and
// Renut's present never did. Off by default (it changes the picture); on, the present looks the ramp up by the value.
struct GameGamma {
  std::mutex mutex;
  std::array<uint16_t, 768> ramp{};  // 10-bit entries: red, green, blue
  uint32_t version = 0;
  // Render thread.
  uint32_t uploaded = 0;
  std::unique_ptr<plume::RenderTexture> texture;  // 256 x 1, RGBA32F
  std::unique_ptr<plume::RenderTextureView> view;
  uint32_t slot = kInvalidDescriptor;
  float param = 0.0f;  // UtilityPush::param1 of the scan-outs: the slot as raw bits, 0 = no ramp
};
GameGamma g_gamma;

// Batch 7 (audit I): one decision for both capture (NoteGameGamma) and apply
// (PrepareGameGammaLocked), so there is no half-state where the ramp is captured but
// never applied or the reverse. Cached: flags are read at launch.
bool GameGammaEnabled() {
  static const bool no_gamma = TW2_FlagFilePresent("tw2-no-game-gamma.txt");
  static const bool game_gamma = TW2_FlagFilePresent("tw2-game-gamma.txt");
  return !no_gamma && (game_gamma || REXCVAR_GET(tw2de_renut_game_gamma));
}

// tw2de (2026-12-26): tw2-srgb-output.txt makes the present encode linear to sRGB on the way to the front buffer,
// through the same 256-entry, 10-bit table the scan-out already looks every 8-bit value up in. It is the standard
// transfer, not a brightness multiply: a multiply would also brighten a picture that was never linear, and then we
// would have learned nothing. It replaces the game's own ramp for the run, which is the empty one here anyway
// (version 0, all zero). It applies to the whole frame, so the HUD, which is authored in sRGB and looks correct
// today, will come out too bright under it. That is the trade being tested: if the world comes up correct while the
// HUD washes out, the world is linear and the HUD is not; if both look as they do now, the output path is not where
// the darkness comes from and this is answered for good. Off by default.
bool SrgbOutputEnabled() {
  static const bool on = TW2_FlagFilePresent("tw2-srgb-output.txt");
  return on;
}
constexpr uint32_t kSrgbRampVersion = 0x80000001u;
void FillSrgbRampLocked() {
  if (g_gamma.version == kSrgbRampVersion)
    return;
  std::lock_guard lock(g_gamma.mutex);
  if (g_gamma.version == kSrgbRampVersion)
    return;
  for (uint32_t i = 0; i < 256; ++i) {
    const float linear = float(i) / 255.0f;
    const float srgb = linear <= 0.0031308f ? linear * 12.92f : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
    const float clamped = srgb < 0.0f ? 0.0f : (srgb > 1.0f ? 1.0f : srgb);
    const auto encoded = uint16_t(clamped * 1023.0f + 0.5f);
    g_gamma.ramp[i] = encoded;
    g_gamma.ramp[256 + i] = encoded;
    g_gamma.ramp[512 + i] = encoded;
  }
  g_gamma.version = kSrgbRampVersion;
}

// Before the frame's passes (a copy may not be recorded inside one). Caller holds s.mutex.
void PrepareGameGammaLocked(VideoState &s) {
  g_gamma.param = 0.0f;
  {
    static bool decision_logged = false;
    if (!decision_logged) {
      decision_logged = true;
      char line[256];
      std::snprintf(line, sizeof(line),
                    "game gamma decision: enabled %d cvar %d no_game_gamma_flag %d game_gamma_flag %d "
                    "(default off; tw2-game-gamma.txt opts in)",
                    int(GameGammaEnabled()), int(REXCVAR_GET(tw2de_renut_game_gamma)),
                    int(TW2_FlagFilePresent("tw2-no-game-gamma.txt")),
                    int(TW2_FlagFilePresent("tw2-game-gamma.txt")));
      TW2_PortLog(line);
    }
  }
  // tw2de (2026-12-30, log audit): this line used to state that the present "encodes linear to sRGB" before the
  // table was filled, and the 603/608 run logged it while the picture measured identity. It now says only what this
  // block did - the table is filled - and leaves "did the scan-out read it" to the [present] ramp slot line, which
  // prints the slot actually pushed at scan-out.
  if (SrgbOutputEnabled()) {
    FillSrgbRampLocked();
    static const bool announced = []() {
      TW2_PortLog("srgb output: ON for this run (tw2-srgb-output.txt present): the 256-entry sRGB ramp is filled "
                  "(version 0x80000001); whether the scan-out reads it is what [present] ramp slot reports");
      return true;
    }();
    (void)announced;
  }
  // tw2de (2026-12-22, black menu): tw2-no-game-gamma.txt turns the game's ramp off for one run. Every
  // picture proven on screen so far (checkerboard, poison, movie override) bypassed game gamma, so a zeroed
  // ramp mapping the whole frame to black was never excluded - and its only log line was REXLOG, which does
  // not reach the exported log. The ramp is logged through TW2_PortLog before the gate is applied.
  static const bool no_gamma = TW2_FlagFilePresent("tw2-no-game-gamma.txt");
  std::array<uint16_t, 768> ramp;
  uint32_t version;
  {
    std::lock_guard lock(g_gamma.mutex);
    ramp = g_gamma.ramp;
    version = g_gamma.version;
  }
  // tw2de (2026-12-23, batch 2a D3): an all-zero ramp maps the whole frame to black. It is never a
  // picture the game meant to show (a fade to black is done with tint, and the ramp in evidence never
  // goes all-zero across fades): it is a ramp the guest has not written yet. Never apply it, whatever
  // the flag/cvar say; param stays 0 (no ramp) until a nonzero ramp arrives.
  bool all_zero = true;
  for (uint16_t v : ramp)
    all_zero &= v == 0;
  {
    static uint32_t logged_version = UINT32_MAX;
    if (version != logged_version) {
      logged_version = version;
      char line[320];
      std::snprintf(line, sizeof(line),
                    "game gamma: version %u all_zero %d no_game_gamma_flag %d cvar %d [0]=%u/%u/%u [64]=%u/%u/%u "
                    "[128]=%u/%u/%u [255]=%u/%u/%u",
                    version, int(all_zero), int(no_gamma), int(REXCVAR_GET(tw2de_renut_game_gamma)), ramp[0],
                    ramp[256], ramp[512], ramp[64], ramp[320], ramp[576], ramp[128], ramp[384], ramp[640],
                    ramp[255], ramp[511], ramp[767]);
      TW2_PortLog(line);
    }
  }
  if (version && all_zero) {
    static uint32_t guard_logged_version = UINT32_MAX;
    if (version != guard_logged_version) {
      guard_logged_version = version;
      char line[160];
      std::snprintf(line, sizeof(line),
                    "game gamma guard: version %u all-zero ramp NOT applied (would black the frame)", version);
      TW2_PortLog(line);
    }
    return;
  }
  if (!GameGammaEnabled() && !SrgbOutputEnabled())
    return;
  if (!version || !Video::EnsureCommandListLocked())
    return;
  constexpr plume::RenderFormat kFormat = plume::RenderFormat::R32G32B32A32_FLOAT;
  if (!g_gamma.texture) {
    g_gamma.texture = s.device->createTexture(plume::RenderTextureDesc::Texture2D(256, 1, 1, kFormat));
    if (!g_gamma.texture)
      return;
    g_gamma.texture->setName("tw2de game gamma ramp");
    g_gamma.view = g_gamma.texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(kFormat));
    g_gamma.slot = g_gamma.view ? Video::AllocateTextureSlotLocked() : kInvalidDescriptor;
    if (g_gamma.slot == kInvalidDescriptor) {
      g_gamma.view.reset();
      g_gamma.texture.reset();
      return;
    }
    Video::SetTextureSlotLocked(g_gamma.slot, g_gamma.texture.get(), g_gamma.view.get());
    g_gamma.uploaded = 0;
  }
  // Every frame (4 KB): a frame's list can be dropped at start-up (run 78's first upload never arrived: black output),
  // and the copy is cheaper than tracking that.
  {
    UploadAllocation staging = s.uploads[s.frame].Allocate(256 * 16, 512);
    if (!staging)
      return;
    auto *texels = static_cast<float *>(staging.cpu);
    for (uint32_t i = 0; i < 256; ++i) {
      texels[i * 4 + 0] = float(ramp[i]) / 1023.0f;
      texels[i * 4 + 1] = float(ramp[256 + i]) / 1023.0f;
      texels[i * 4 + 2] = float(ramp[512 + i]) / 1023.0f;
      texels[i * 4 + 3] = 1.0f;
    }
    plume::RenderCommandList *cmd = s.command_list;
    cmd->barriers(plume::RenderBarrierStage::COPY,
                  plume::RenderTextureBarrier(g_gamma.texture.get(), plume::RenderTextureLayout::COPY_DEST));
    cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(g_gamma.texture.get(), 0, 0),
                           plume::RenderTextureCopyLocation::PlacedFootprint(staging.ref.ref, kFormat, 256, 1, 1, 256,
                                                                             staging.ref.offset),
                           0, 0, 0, nullptr);
    cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                  plume::RenderTextureBarrier(g_gamma.texture.get(), plume::RenderTextureLayout::SHADER_READ));
    g_gamma.uploaded = version;  // the ramp itself is logged above, through TW2_PortLog
  }
  g_gamma.param = std::bit_cast<float>(g_gamma.slot);  // the slot's bits (present_ps.hlsl); never 0, a dynamic slot
}

void RecordScanOut(VideoState &s, const PresentImage &image, uint32_t out_w, uint32_t out_h) {
  plume::RenderCommandList *cmd = s.command_list;
  if (image.layout && *image.layout != plume::RenderTextureLayout::SHADER_READ) {
    cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                  plume::RenderTextureBarrier(image.texture, plume::RenderTextureLayout::SHADER_READ));
    *image.layout = plume::RenderTextureLayout::SHADER_READ;
  }

  const uint32_t src_w = image.source_width ? image.source_width : image.width;
  const uint32_t src_h = image.source_height ? image.source_height : image.height;
  const FrameFit fit = FitFrame(out_w, out_h, src_w, src_h);
  // The fit rect stays positive (the scissor and the covers test read it);
  // only the viewport handed to the GPU flips under yflip (VulkanYFlipOn).
  plume::RenderViewport vp = fit.viewport;
  cmd->setScissors(plume::RenderRect(int32_t(vp.x), int32_t(vp.y), int32_t(vp.x + vp.width),
                                     int32_t(vp.y + vp.height)));
  if (VulkanYFlipOn()) {
    vp.y += vp.height;
    vp.height = -vp.height;
  }
  cmd->setViewports(vp);

  cmd->setGraphicsPipelineLayout(s.utility_layout.get());
  // tw2de (2026-11-07): a scan-out that upscales (a 1280x720 scene's picture to a 1920x1080 output) with the boot
  // menu's Upscaler (tw2de_renut_upscale_filter 1 Lanczos-2, 3 FSR 1's EASU); the rest bilinear.
  plume::RenderPipeline *pipeline = s.present_pipeline.get();
  // Mandate 2026-12-31 (haze/checker): the old gate (viewport wider than
  // 1.05x the source) can never fire on the POCO. The swapchain cap fits
  // 1280x720 into the 2309x1080 window as 1280x598 (1280x694 in the other
  // phase), FitFrame trims the 1280x720 guest picture to a ~1250x598
  // viewport, so the scan-out is a 0.98x/0.83x DOWNSCALE done with one
  // bilinear fetch (aliasing on checkerboard-scale detail), and Android
  // then upscales that buffer ~1.8x to the panel: two soft resamples,
  // Lanczos built ("pipeline ok", 673) but never selected in gameplay.
  // Engage the filter on any non-1:1 scan-out scale (up or down, either
  // axis, >3% off); present_lanczos_ps is written for any ratio and its
  // 5-tap cross beats a single bilinear fetch at 0.83x. A true 1:1
  // scan-out keeps the base pipeline exactly. Escape unchanged:
  // tw2-no-present-lanczos.txt.
  // Mandate 1231 checker/haze: the true resample ratio is viewport over
  // the VISIBLE part of the source, not the whole source. FitFrame trims
  // up to kMaxTrim (15%) off one axis to fill the 2.14:1 buffer, so at
  // the default 1920x898 cap the old formula logged scale 1.467x1.247
  // for what is a uniform 1.467x upscale of the visible 1280x612 --
  // misnaming the geometry the Lanczos gate and any haze verdict read.
  // Gate behaviour is unchanged in every reachable shape (both formulas
  // are >3% off 1:1 there, and 1:1 has visible 1.0); the log now names
  // the real ratio and the crop beside it.
  const float scan_scale_x =
      src_w && fit.visible[0] > 0.0f ? fit.viewport.width / (float(src_w) * fit.visible[0]) : 1.0f;
  const float scan_scale_y =
      src_h && fit.visible[1] > 0.0f ? fit.viewport.height / (float(src_h) * fit.visible[1]) : 1.0f;
  const bool scan_resamples = scan_scale_x > 1.03f || scan_scale_x < 0.97f ||
                              scan_scale_y > 1.03f || scan_scale_y < 0.97f;
  // Round691 (present/FSR audit): the filter opt-ins are read here, before
  // the gate, for two reasons. (a) Dead zone: at the Low output tier
  // (1280x720 fit box -> 1280x598 buffer on the POCO) the scan-out scale
  // is 0.979x, inside the 3% dead zone, so an explicit panel/preset
  // filter choice silently never ran and SurfaceFlinger did the whole
  // stretch. An explicit choice now engages at any scale; the no-flag
  // default keeps the old gate exactly. (b) Downscale safety: EASU/RCAS
  // are upscale-only (RCAS would sharpen checkerboard-scale detail at
  // the 854x400 tier's 0.65x); below 0.97x they fall back to Lanczos-2,
  // which is written for any ratio. Escape
  // tw2-present-fsr-downscale.txt restores the old selection exactly.
  static const bool no_lanczos = TW2_FlagFilePresent("tw2-no-present-lanczos.txt");
  static const bool fsr1 = TW2_FlagFilePresent("tw2-present-fsr1.txt") &&
                           !TW2_FlagFilePresent("tw2-no-present-fsr1.txt");
  static const bool rcas = TW2_FlagFilePresent("tw2-present-rcas.txt") &&
                           !TW2_FlagFilePresent("tw2-no-present-rcas.txt") &&
                           !TW2_FlagFilePresent("tw2-no-present-fsr1.txt");
  static const bool lanczos_explicit =
      TW2_FlagFilePresent("tw2-present-lanczos.txt") && !no_lanczos;
  static const bool fsr_downscale_ok =
      TW2_FlagFilePresent("tw2-present-fsr-downscale.txt");
  const bool fsr_scale_ok =
      fsr_downscale_ok || (scan_scale_x >= 0.97f && scan_scale_y >= 0.97f);
  const bool fsr_blocked = (fsr1 || rcas) && !fsr_scale_ok;
  if ((scan_resamples || lanczos_explicit || fsr1 || rcas) &&
      image.gamma <= 0.0f) {
    static const int32_t setting = REXCVAR_GET(tw2de_renut_upscale_filter);
    // tw2de (2026-11-08): prerendered movies always with Lanczos-2 (FSR 1 gave them random hitches).
    const int32_t filter = setting == 3 && tw2de::frame_interval::MoviePlaying() ? 1 : setting;
    // tw2de (2026-12-29, present-lanczos): an upscaling scan-out is where the phone's softness mostly lives - the
    // guest's 1280x720 picture stretched onto a 2400x1080 panel - so it takes Lanczos-2 by default instead of the one
    // bilinear fetch, on either back end that has the pipeline. Lanczos-2 rather than FSR 1's RCAS because the game
    // was not authored for the sharpening and RCAS rings on high-contrast text. Escape tw2-no-present-lanczos.txt
    // restores the bilinear scan-out exactly (it vetoes the cvar too).
    // tw2de (2026-12-30, UI mandate1231e): explicit Lanczos opt-in, written
    // by the panel's Lanczos-2 row and by every preset. Without it the
    // boot-menu Upscaler cvar = 3 silently turned a panel "Lanczos-2"
    // into EASU (the panel cannot see the cvar). The explicit flag vetoes
    // the cvar branch below; explicit FSR/RCAS opt-ins still outrank it,
    // and the Bilinear escape above wins over it. No flag at all keeps
    // the old default exactly (cvar, else Lanczos).
    // tw2de (2026-12-30, present-fsr1): FSR 1 EASU is opt-in
    // (tw2-present-fsr1.txt; tw2-no-present-fsr1.txt escape wins over it),
    // read once like the other present flags, so toggling needs a restart.
    // It outranks the Lanczos default and the cvar: before this, filter==3
    // could never be reached while a Lanczos pipeline existed. Movies keep
    // Lanczos (the 2026-11-08 hitch note above: filter is already forced
    // to 1 for them, and the flag is not honoured there either).
    // tw2de (2026-12-30, present-rcas): FSR 1's second pass, RCAS
    // sharpening, fused after EASU in one shader (present_fsr1_rcas_ps:
    // EASU at the centre and the four cross neighbours, RCAS over the
    // five; the scan-out has no intermediate target for a separate pass).
    // Opt-in tw2-present-rcas.txt (it implies the FSR 1 scan-out on its
    // own); tw2-no-present-rcas.txt escape falls back to plain EASU, and
    // tw2-no-present-fsr1.txt kills both. Strength flags, read once like
    // the rest (restart to change): tw2-rcas-soft.txt = 1 stop below
    // maximum, neither = 0.5 stops (default), tw2-rcas-sharp.txt =
    // maximum; the level rides to the shader packed in param1's bits
    // 16..17 at the push below. The pipeline is built only when opted in
    // (video.cpp), so a null pipeline here means not opted in, deko3d, or
    // a failed compile -- all fall through to plain EASU. Movies keep
    // Lanczos, as EASU does. The boot menu's Upscaler cvar = 3 stays
    // plain EASU: RCAS is flag/UI opt-in only.
    if (rcas && fsr_scale_ok && !tw2de::frame_interval::MoviePlaying() && s.present_fsr1_rcas_pipeline)
      pipeline = s.present_fsr1_rcas_pipeline.get();
    else if (fsr1 && fsr_scale_ok && !tw2de::frame_interval::MoviePlaying() && s.present_easu_pipeline)
      pipeline = s.present_easu_pipeline.get();
    // tw2de (2026-12-30, UI verify): the panel's Bilinear row writes
    // tw2-no-present-lanczos.txt; it must veto the boot-menu Upscaler cvar
    // too, or Bilinear silently stayed Lanczos/EASU for anyone who had set
    // that cvar. Explicit FSR/RCAS opt-ins above still outrank it.
    else if (lanczos_explicit && s.present_lanczos_pipeline)
      pipeline = s.present_lanczos_pipeline.get();
    else if (!no_lanczos && fsr_scale_ok && filter == 3 && s.present_easu_pipeline)
      pipeline = s.present_easu_pipeline.get();
    else if (!no_lanczos && s.present_lanczos_pipeline)
      pipeline = s.present_lanczos_pipeline.get();
  }
  {
    // Geometry naming (rides the gate fix): one line per distinct
    // src -> viewport -> swapchain shape, so a device log proves which
    // filter ran at which scale and names the swapchain extent beside
    // the cap's buffer size instead of leaving 1280x598 vs 1920x898 to
    // inference. Capped by distinct shapes, not by presents.
    static std::atomic<uint64_t> said_shapes{0};
    const uint64_t shape = (uint64_t(src_w) << 48) | (uint64_t(src_h) << 36) |
                           (uint64_t(out_w) << 24) | (uint64_t(out_h) << 12) |
                           uint64_t(pipeline == s.present_lanczos_pipeline.get()    ? 1
                                    : pipeline == s.present_fsr1_rcas_pipeline.get() ? 3
                                    : pipeline == s.present_easu_pipeline.get()      ? 2
                                                                                     : 0);
    static std::atomic<uint64_t> last_shape{0};
    if (last_shape.exchange(shape, std::memory_order_relaxed) != shape &&
        said_shapes.fetch_add(1, std::memory_order_relaxed) < 16) {
      char line[640];
      std::snprintf(line, sizeof(line),
                    "[present-filter] src %ux%u visible %.3fx%.3f viewport %.0fx%.0f "
                    "scale %.3fx%.3f target %ux%u swapchain %ux%u pipeline %s%s "
                    "rcas_req %d rcas_level %u rcas_pipe %s "
                    "(lanczos tw2-present-lanczos.txt, rcas tw2-present-rcas.txt, "
                    "escapes tw2-no-present-rcas.txt/tw2-no-present-fsr1.txt)",
                    src_w, src_h, double(fit.visible[0]), double(fit.visible[1]),
                    double(fit.viewport.width), double(fit.viewport.height),
                    double(scan_scale_x), double(scan_scale_y), out_w, out_h,
                    s.swap_chain ? s.swap_chain->getWidth() : 0u,
                    s.swap_chain ? s.swap_chain->getHeight() : 0u,
                    pipeline == s.present_lanczos_pipeline.get()    ? "lanczos"
                    : pipeline == s.present_fsr1_rcas_pipeline.get() ? "easu+rcas"
                    : pipeline == s.present_easu_pipeline.get()      ? "easu"
                                                                     : "base",
                    // work1020a: the format is "pipeline %s%s rcas_req
                    // %d rcas_level %u rcas_pipe %s" -- the second %s
                    // is the downscale suffix below, so it must come
                    // before the rcas args. Stack1019 inserted the
                    // rcas args ahead of it, shifting every type
                    // (%s read the int rcas flag as a pointer).
                    // A downscale scan-out means the cap/preset buffer is
                    // below the guest picture (598/694 shapes): Android
                    // then upscales the small buffer to the panel, the
                    // two-resample haze contributor. Name it in the log
                    // so a soft picture is priced to the preset, not
                    // chased in the renderer.
                    // tw2de (2026-12-30, log audit): the guard suffix names the pipeline that was actually
                    // selected. It used to say "->lanczos" whenever the flags asked for FSR, even when no Lanczos
                    // pipeline existed and the base bilinear scan-out ran.
                    (scan_scale_x < 0.97f || scan_scale_y < 0.97f)
                        ? (fsr_blocked
                               ? (pipeline == s.present_lanczos_pipeline.get()
                                      ? " DOWNSCALE-cap-below-guest FSR-downscale-guard->lanczos"
                                      : " DOWNSCALE-cap-below-guest FSR-downscale-guard->base (no lanczos pipeline)")
                               : " DOWNSCALE-cap-below-guest")
                        : "",
                    // work1017d: an RCAS A/B was unjudgeable from the log
                    // alone -- soft/default/sharp read identically, and
                    // rcas requested but pipeline null (not built: flag
                    // timing/compile) fell through to easu/lanczos with
                    // only the pipeline name to infer it from. Name the
                    // request, the strength level the push below packs,
                    // and whether the pipeline exists. Log-only.
                    rcas ? 1 : 0,
                    // Read once, exactly as the push below packs it, so
                    // the log can never name a level the shader did not get.
                    [] {
                      static const uint32_t level =
                          TW2_FlagFilePresent("tw2-rcas-sharp.txt")  ? 3u
                          : TW2_FlagFilePresent("tw2-rcas-soft.txt") ? 1u
                                                                     : 2u;
                      return level;
                    }(),
                    s.present_fsr1_rcas_pipeline ? "ok" : "null");
      TW2_PortLog(line);
    }
  }
  cmd->setPipeline(pipeline);
  cmd->setGraphicsDescriptorSet(UtilityTextureSetLocked(s), 0);
  cmd->setGraphicsDescriptorSet(UtilitySamplerSetLocked(s), 1);

  UtilityPush push{};
  // The frame's share of the texture, less what the fit trims from its edges.
  const float frame_u = image.width ? float(src_w) / float(image.width) : 1.0f;
  const float frame_v = image.height ? float(src_h) / float(image.height) : 1.0f;
  push.scale[0] = frame_u * fit.visible[0];
  push.scale[1] = frame_v * fit.visible[1];
  push.translate[0] = frame_u * (1.0f - fit.visible[0]) * 0.5f;
  push.translate[1] = frame_v * (1.0f - fit.visible[1]) * 0.5f;
  push.texture_index = image.descriptor;
  push.sampler_index = kLinearClampSamplerSlot;
  {
    // tw2de (2026-12-21): what the scan-out itself was handed, so a black screen cannot be a silent fallback.
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
      char line[200];
      std::snprintf(line, sizeof(line),
                    "scan-out: texture %p descriptor %u sampler %u %ux%u -> %ux%u viewport %.0fx%.0f at %.0f,%.0f "
                    "pipeline %p sets %p/%p",
                    static_cast<void *>(image.texture), push.texture_index, push.sampler_index, image.width,
                    image.height, out_w, out_h, double(fit.viewport.width), double(fit.viewport.height),
                    double(fit.viewport.x), double(fit.viewport.y), static_cast<void *>(pipeline),
                    static_cast<void *>(UtilityTextureSetLocked(s)), static_cast<void *>(UtilitySamplerSetLocked(s)));
      TW2_PortLog(line);
    }
  }
  push.param0 = image.gamma > 0.0f ? image.gamma : s.output_gamma;
  if (!(push.param0 >= 0.25f && push.param0 <= 4.0f))
    push.param0 = 1.0f;  // tw2de radical: gamma exponent clamped; pow(rgb, huge) is a black screen
  {
    static std::atomic<unsigned> said_gamma{0};
    if (said_gamma.fetch_add(1, std::memory_order_relaxed) < 4) {
      char line[160];
      std::snprintf(line, sizeof(line), "[present] gamma param0 %.4f descriptor %u %ux%u", double(push.param0),
                    push.texture_index, image.width, image.height);
      TW2_PortLog(line);
    }
  }
  push.param1 = image.gamma > 0.0f ? 0.0f : g_gamma.param;  // tw2de: not on tw2de_renut_diag_show_texture's views
  if (pipeline != nullptr && pipeline == s.present_fsr1_rcas_pipeline.get()) {
    // tw2de (2026-12-30, present-rcas): UtilityPush has no free field for
    // the RCAS strength, so the level (1 soft / 2 default / 3 sharp, from
    // tw2-rcas-soft.txt / tw2-rcas-sharp.txt, read once) is packed into
    // param1's bits 16..17. param1's low bits are the gamma-ramp slot, a
    // bindless descriptor index (< 8192), so nothing is overwritten; the
    // RCAS shader masks the slot back out. Only this pipeline ever sees
    // the packed bits -- every other scan-out shader reads param1 whole,
    // and for them the push above is unchanged. If a slot ever reached
    // 65536 the packing is skipped and the shader uses its default level
    // rather than corrupting the slot.
    static const uint32_t rcas_level = TW2_FlagFilePresent("tw2-rcas-sharp.txt")  ? 3u
                                       : TW2_FlagFilePresent("tw2-rcas-soft.txt") ? 1u
                                                                                  : 2u;
    const uint32_t slot_bits = std::bit_cast<uint32_t>(push.param1);
    if (slot_bits < 65536u)
      push.param1 = std::bit_cast<float>(slot_bits | (rcas_level << 16));
  }
  {
    // tw2de (2026-12-26): the 603/608 run logged "srgb output: ON" with the
    // sRGB ramp filled (version 0x80000001, [128]=754) yet the picture
    // measured identity. Name the ramp slot actually pushed at scan-out,
    // first presents and then every 600th, so a gameplay log proves
    // whether the table reaches the screen or param1 is 0 there.
    static std::atomic<unsigned> said_ramp{0};
    const unsigned n = said_ramp.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 4 || n % 600 == 0) {
      char line[256];
      // tw2de (build 613 ramp): name the pipeline too. On Vulkan the lanczos/easu pipelines are never built
      // (PLUME_DEKO3D only), so this must read "base" -- the pipeline whose present_ps now does the ramp
      // lookup; anything else in a phone log means the lookup is not on the path being scanned out.
      const char *pipeline_name = pipeline == s.present_pipeline.get()           ? "base"
                                  : pipeline == s.present_lanczos_pipeline.get() ? "lanczos"
                                  : pipeline == s.present_fsr1_rcas_pipeline.get() ? "easu+rcas"
                                  : pipeline == s.present_easu_pipeline.get()      ? "easu"
                                                                                   : "other";
      std::snprintf(line, sizeof(line),
                    "[present] ramp slot %u srgb %d game_gamma %d param0 %.4f present %u %ux%u pipeline %s",
                    std::bit_cast<uint32_t>(push.param1) & 0xFFFFu, int(SrgbOutputEnabled()),
                    int(GameGammaEnabled()), double(push.param0), n, image.width, image.height, pipeline_name);
      TW2_PortLog(line);
    }
  }
  cmd->setGraphicsPushConstants(0, &push, 0, sizeof(push));
  cmd->drawInstanced(3, 1, 0, 0);
}

// tw2de: the test captures (tw2de_renut_capture.h). CaptureFrame asks; the next Present, minimized or not, scans
// the guest image out once more into an offscreen target of the frame's size and reads it back.
struct FrameCapture {
  std::mutex mutex;
  std::condition_variable cv;
  std::atomic<uint64_t> requested{0};
  uint64_t served = 0;  // under mutex
  bool ok = false;
  rex::ui::RawImage image;
  // Render thread only. Kept between captures of one size (the recording takes one per frame); never in flight
  // between them, as each capture waits for the GPU.
  std::unique_ptr<plume::RenderTexture> target;
  std::unique_ptr<plume::RenderFramebuffer> framebuffer;
  std::unique_ptr<plume::RenderBuffer> readback;
  uint32_t width = 0, height = 0, row_texels = 0;
  plume::RenderFormat format = plume::RenderFormat::UNKNOWN;  // BT5a: the target's format
  uint64_t served_render = 0;
};
FrameCapture g_capture;

// BT5a (audit BT rank 8): the capture target takes the actual swapchain
// format (s.swap_chain_format, which the present pipeline is built for), not
// this constant. Hardcoding B8G8R8A8 while the POCO's swapchain is
// R8G8B8A8 made the capture draw with a pipeline whose render-target format
// mismatched the framebuffer attachment (Vulkan-invalid) and could swap R/B
// in the readback. This constant is now only the fallback for a swapchain
// format the 4-byte readback cannot interpret.
constexpr plume::RenderFormat kCaptureFormat = plume::RenderFormat::B8G8R8A8_UNORM;

bool CaptureFrameLocked(VideoState &s, const PresentImage &image, rex::ui::RawImage &out) {
  const uint32_t w = image.source_width ? image.source_width : image.width;
  const uint32_t h = image.source_height ? image.source_height : image.height;
  if (!w || !h || !Video::EnsureCommandListLocked())
    return false;
  FrameCapture &c = g_capture;
  plume::RenderFormat capture_format = s.swap_chain_format;
  if (capture_format != plume::RenderFormat::B8G8R8A8_UNORM &&
      capture_format != plume::RenderFormat::R8G8B8A8_UNORM) {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
      char line[180];
      std::snprintf(line, sizeof(line),
                    "[bt5a] swapchain format %u is not 8-bit BGRA/RGBA; capture target stays BGRA "
                    "(readback is evidence with that caveat)",
                    unsigned(capture_format));
      TW2_PortLog(line);
    }
    capture_format = kCaptureFormat;
  }
  if (!c.target || c.width != w || c.height != h || c.format != capture_format) {
    c.framebuffer.reset();
    c.target.reset();
    c.readback.reset();
    plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(w, h, 1, capture_format);
    desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
    c.target = s.device->createTexture(desc);
    if (!c.target)
      return false;
    const plume::RenderTexture *attachment = c.target.get();
    c.framebuffer = s.device->createFramebuffer(plume::RenderFramebufferDesc(&attachment, 1));
    c.row_texels = (w + 63) & ~63u;  // D3D12 copies rows of 256-byte multiples
    c.readback = s.device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(uint64_t(c.row_texels) * h * 4));
    if (!c.framebuffer || !c.readback) {
      c.framebuffer.reset();
      c.target.reset();
      c.readback.reset();
      return false;
    }
    c.width = w;
    c.height = h;
    c.format = capture_format;
  }
  plume::RenderCommandList *cmd = s.command_list;
  bool raw = false;
  bool raw_rgba = false;  // the frame texture's bytes are R G B A (else B G R A, as the scan-out's readback)
#if defined(PLUME_DEKO3D)
  if (REXCVAR_GET(tw2de_renut_capture_raw) && IsDeko3D()) {
    const auto *t = static_cast<const plume::Deko3DTexture *>(image.texture);
    if (t && t->valid) {
      switch (t->desc.format) {
      case plume::RenderFormat::R8G8B8A8_TYPELESS:
      case plume::RenderFormat::R8G8B8A8_UNORM:
        raw = raw_rgba = true;
        break;
      case plume::RenderFormat::B8G8R8A8_UNORM:
        raw = true;
        break;
      default:
        break;
      }
    }
    static int logged = 0;
    if (t && logged++ < 4)
      RGPU_INFO("tw2de_renut_capture_raw: frame texture {}x{} format {}{}", t->desc.width, t->desc.height,
                int(t->desc.format), raw ? "" : ": not 8-bit RGBA or BGRA, the scan-out is captured");
  }
#endif
  if (raw) {
    cmd->barriers(plume::RenderBarrierStage::COPY,
                  plume::RenderTextureBarrier(image.texture, plume::RenderTextureLayout::COPY_SOURCE));
    if (image.layout)
      *image.layout = plume::RenderTextureLayout::COPY_SOURCE;
    const plume::RenderBox box(0, 0, int32_t(w), int32_t(h));
    cmd->copyTextureRegion(
        plume::RenderTextureCopyLocation::PlacedFootprint(
            c.readback.get(),
            raw_rgba ? plume::RenderFormat::R8G8B8A8_UNORM : kCaptureFormat, w, h, 1,
            c.row_texels),
        plume::RenderTextureCopyLocation::Subresource(image.texture), 0, 0, 0, &box);
  } else {
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(c.target.get(), plume::RenderTextureLayout::COLOR_WRITE));
  cmd->setFramebuffer(c.framebuffer.get());
  // mandate1231e: clear first so the pass begins loadOp CLEAR instead
  // of LOADing the capture target the scan-out is about to overwrite
  // (letterbox bars become black, not stale capture content).
  // Escape tw2-no-present-clear-load.txt.
  static const bool capture_clear = !TW2_FlagFilePresent("tw2-no-present-clear-load.txt");
  if (capture_clear)
    cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
  RecordScanOut(s, image, w, h);
  cmd->setFramebuffer(nullptr);
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderTextureBarrier(c.target.get(), plume::RenderTextureLayout::COPY_SOURCE));
  cmd->copyTextureRegion(
      plume::RenderTextureCopyLocation::PlacedFootprint(c.readback.get(), c.format, w, h, 1,
                                                        c.row_texels),
      plume::RenderTextureCopyLocation::Subresource(c.target.get()));
  }
  // Submits the frame's work with the capture and waits; the next list starts with nothing bound.
  detail::SubmitAndWaitLocked(s);
  const auto *data = static_cast<const uint8_t *>(c.readback->map());
  if (!data)
    return false;
  out.width = w;
  out.height = h;
  out.stride = size_t(w) * 4;
  out.data.resize(size_t(w) * h * 4);
  for (uint32_t y = 0; y < h; ++y) {
    const uint8_t *row = data + size_t(y) * c.row_texels * 4;
    uint8_t *dest = out.data.data() + size_t(y) * w * 4;
    // B G R A -> R G B X; a raw RGBA frame texture is in order already (before 2026-10-17 it was swapped too: every
    // raw capture of the Ryujinx runs had red and blue exchanged, the screen itself did not).
    // BT5a: the scan-out capture's channel order follows the capture target's
    // format (the swapchain's), so an R8G8B8A8 swapchain is in order already.
    const bool rgba = raw ? raw_rgba : c.format == plume::RenderFormat::R8G8B8A8_UNORM;
    const uint32_t r = rgba ? 0 : 2, b = rgba ? 2 : 0;
    for (uint32_t x = 0; x < w; ++x) {
      dest[x * 4 + 0] = row[x * 4 + r];
      dest[x * 4 + 1] = row[x * 4 + 1];
      dest[x * 4 + 2] = row[x * 4 + b];
      dest[x * 4 + 3] = 0xFF;
    }
  }
  c.readback->unmap();
  return true;
}

// tw2de (2026-12-18): the port logger, whose lines are the ones that reach the exported log file.
extern "C" void TW2_PortLog(const char* msg);
extern "C" bool TW2_FlagFilePresent(const char* name);


int64_t PresentTallyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// tw2de (2026-12-18): is the frame we scan out actually black? The readout proved every present lands, so the next
// question is what the frame contains. Every two seconds this reads the guest frame back through the same capture the
// test tools use and prints its mean colour and how much of it is above black, through the port logger. A mean at
// zero with presents climbing means the guest handed over an empty image; a normal mean means the frame left the port
// with a picture in it and the fault is after us. Sixty samples, then it stops.
void PeriodicFrameProbeLocked(VideoState &s, const PresentImage *image) {
  static std::atomic<int64_t> next_ms{0};
  static std::atomic<int> samples{0};
  // tw2de (2026-12-18): off unless tw2-frame-readback.flag is beside default.xex or in Download. The read-back submits
  // the frame and waits for the GPU while the render thread holds the state mutex, and on the phone that was enough to
  // ANR the app when it ran by itself every two seconds. With the flag it is a deliberate one-run measurement, and even
  // then it takes twelve samples five seconds apart rather than sixty at two.
  // tw2de (2026-12-20): the automatic single sample is gone again. The c105a90 run shows why: the read-back waits for
  // the GPU while the render thread holds the state mutex, and on this phone that wait did not return - the run went
  // from 33 fps to 20, the stall detector dumped every thread, and the line never printed. A measurement that costs
  // the frame rate and still says nothing is worse than no measurement. Back to the flag: a run that asks for it takes
  // the series, and nothing takes a read-back by itself.
  const bool readback_series = TW2_FlagFilePresent("tw2-frame-readback.flag");
  const int max_samples = readback_series ? 12 : 1;
  const int64_t first_delay_ms = readback_series ? 5000 : 15000;
  if (!readback_series)
    return;
  if (!image || !image->texture || image->descriptor == kInvalidDescriptor) {
    // tw2de (2026-12-18): the worst case is no image at all, and that was the one case the probe said nothing about.
    static std::atomic<int> said{0};
    // tw2de (2026-12-19): this said "there is no guest image at all", which is more than it knows: the graphics
    // self-test presents three frames with no image by design, and in the 02:39 run these three lines were exactly
    // those, read as the game presenting nothing. Say only what is here.
    if (said.fetch_add(1, std::memory_order_relaxed) < 8)
      TW2_PortLog("frame content: no image in this present (Present was handed nullptr)");
    return;
  }
  if (samples.load(std::memory_order_relaxed) >= max_samples)
    return;
  const int64_t now = PresentTallyMs();
  const int64_t next = next_ms.load(std::memory_order_relaxed);
  if (next == 0) {
    next_ms.store(now + first_delay_ms, std::memory_order_relaxed);
    return;
  }
  if (now < next)
    return;
  next_ms.store(now + 5000, std::memory_order_relaxed);
  rex::ui::RawImage out;
  if (!CaptureFrameLocked(s, *image, out) || out.data.empty() || out.width == 0 || out.height == 0) {
    TW2_PortLog("frame content: the read-back failed");
    samples.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  uint64_t sum_r = 0, sum_g = 0, sum_b = 0, counted = 0, lit = 0;
  for (uint32_t y = 0; y < out.height; y += 8) {
    const uint8_t *row = out.data.data() + size_t(y) * out.stride;
    for (uint32_t x = 0; x < out.width; x += 8) {
      const uint8_t *px = row + size_t(x) * 4;
      const uint32_t r = px[0], g = px[1], b = px[2];
      sum_r += r;
      sum_g += g;
      sum_b += b;
      if (r > 8 || g > 8 || b > 8)
        ++lit;
      ++counted;
    }
  }
  const unsigned long long n = counted ? counted : 1;
  char line[260];
  std::snprintf(line, sizeof(line),
                "frame content%s: %ux%u, mean R %llu G %llu B %llu, %llu of %llu sampled pixels above black (%llu%%)",
                readback_series ? "" : " (automatic single sample)", out.width, out.height,
                static_cast<unsigned long long>(sum_r / n),
                static_cast<unsigned long long>(sum_g / n), static_cast<unsigned long long>(sum_b / n),
                static_cast<unsigned long long>(lit), static_cast<unsigned long long>(counted),
                static_cast<unsigned long long>(counted ? (lit * 100 / counted) : 0));
  TW2_PortLog(line);
  samples.fetch_add(1, std::memory_order_relaxed);
}

// Frame-content measurement (safe replacement for the freezing readback
// probe): compute reduction recorded into the frame's own command list,
// harvested at the ring's existing fence wait in SubmitAndAdvance. No new
// submit, no new wait, no per-sample allocation after init except a fresh
// raw identity view/slot retired immediately. Variants: A sampled exactly
// as scan-out, B texelFetch same slot, C texelFetch raw identity slot.
// Primary + alternate target. Default OFF since the 571 picture
// (perf); tw2-frame-content.txt or TW2_FRAME_CONTENT opts in,
// tw2-no-frame-content.txt kills it.
struct FrameContentPending {
  bool recorded = false;
  uint32_t seq = 0;
  uint64_t present_index = 0;
  PresentTarget targets[frame_content::kTargets];
  bool has_primary = false;
  bool has_alt = false;
  bool has_alt2 = false;
  // Build 626: one rotating AO/exposure/shadow reduction in the buffer's
  // spare block (offset kBlocks*kBlockWords; runtime-checked against
  // kBufferBytes at record time, skipped whole if it ever stops fitting).
  bool has_extra = false;
  detail::AoContentCandidate extra;
  uint32_t extra_host_w = 0, extra_host_h = 0;
  uint64_t extra_written_frame = 0;
};
FrameContentPending g_fc_pending[kFramesInFlight];
uint64_t g_fc_present_count = 0;
uint32_t g_fc_seq = 0, g_fc_samples = 0;
int64_t g_fc_first_ms = 0, g_fc_last_ms = 0;
bool g_fc_disabled = false;
frame_content::BlockStats g_fc_last[frame_content::kTargets][frame_content::kVariants];
bool g_fc_last_valid = false, g_fc_last_has_alt = false;
uint32_t g_fc_last_seq = 0;
// Build 626 AO/exposure/shadow candidates (draw.cpp capture, this file's
// record/harvest). Render-thread only, State().mutex held at every touch.
detail::AoContentCandidate g_ao_candidates[detail::kAoContentKinds];
// Build 664: highest bind-snapshot seq per kind actually recorded for
// harvest (was a function-static inside the record block). Shared with
// NoteAoContentCandidateLocked so a present-time candidate can tell an
// unharvested snapshot from a harvested one.
uint64_t g_ao_harvested_snapshot_seq[detail::kAoContentKinds] = {};
uint32_t g_ao_next_kind = 0, g_ao_samples = 0;
int64_t g_ao_last_ms = 0;
bool g_ao_waiting_said[detail::kAoContentKinds] = {};
const char *AoContentKindName(uint32_t kind) {
  switch (kind) {
    case detail::kAoContentAo: return "ao-s7";
    case detail::kAoContentExposure: return "exposure-s1";
    case detail::kAoContentShadow: return "shadow-s4";
    case detail::kAoContentNormalInput: return "normal-s1";
    case detail::kAoContentDepthPyramid: return "depth-pyr";
    case detail::kAoContentAo320: return "ao320";
    case detail::kAoContentNormalDown: return "normal-down";
    case detail::kAoContentDepth320: return "depth320";
    case detail::kAoContentNormal320: return "normal320-bind";
    default: return "unknown";
  }
}

bool FrameContentForced() {
  static const bool forced = [] {
    const char *v = std::getenv("TW2_FRAME_CONTENT");
    return v && v[0] && v[0] != '0';
  }();
  return forced;
}

const char *PresentTargetKindName(PresentTargetKind kind) {
  switch (kind) {
    case PresentTargetKind::kDirectRt: return "direct-rt";
    case PresentTargetKind::kDirectRtMsaaStaging: return "direct-rt-msaa-staging";
    case PresentTargetKind::kDirectRtMsaa: return "direct-rt-msaa";
    case PresentTargetKind::kFront: return "front";
    case PresentTargetKind::kFrontHandover: return "front-handover";
    case PresentTargetKind::kOverride: return "override";
    case PresentTargetKind::kResolveSource: return "resolve-source";
    default: return "unknown";
  }
}

void FrameContentRecordLocked(VideoState &s, const PresentImage *image) {
  ++g_fc_present_count;
  if (g_fc_disabled || !image || !image->texture)
    return;
  static const bool kill = TW2_FlagFilePresent("tw2-no-frame-content.txt");
  // Build 624 (F9): frame-content measurement is OFF by default. It is a
  // 5 s-cadence compute dispatch + layout transitions on the present
  // targets with no place in a gameplay build (periodic hitch/noise
  // source, and its pipelines were a lazy compile on the present thread).
  // Opt in with tw2-frame-content.txt or TW2_FRAME_CONTENT;
  // tw2-no-frame-content.txt still kills it outright.
  static const bool opt_in = TW2_FlagFilePresent("tw2-frame-content.txt");
  // Build 626: the AO/exposure/shadow content sample rides this plumbing
  // default-on inside the fix build (one rotating kind every 2 s, cap 150
  // since 627 added normal-input/depth-pyramid kinds,
  // escape tw2-no-ao-content.txt; tw2-no-frame-content.txt kills both).
  // The present-target measurement above stays opt-in as 624 left it.
  static const bool ao_on = !TW2_FlagFilePresent("tw2-no-ao-content.txt");
  static const bool announced = [] {
    TW2_PortLog("[scene-lum] frame-content OFF by default (opt in: tw2-frame-content.txt); "
                "[ao-content] AO/exposure/shadow/normal/depth-pyr content ON (escape tw2-no-ao-content.txt)");
    return true;
  }();
  (void)announced;
  const bool fc_wanted = opt_in || FrameContentForced();
  if (kill || (!fc_wanted && !ao_on))
    return;
  const int64_t now = PresentTallyMs();
  if (!g_fc_first_ms)
    g_fc_first_ms = now;
  const bool fc_due = fc_wanted && g_fc_samples < 600 &&
                      (FrameContentForced() ||
                       (now - g_fc_first_ms >= 5000 &&
                        (!g_fc_last_ms || now - g_fc_last_ms >= 5000)));
  // Pick the next rotating kind with a fresh candidate (captured by this
  // frame's lighting/tonemap draw, +1 for the bookkeeping-before-present
  // mode, so its descriptor slot is this frame's bind in this frame's
  // descriptor copy, not a recycled/stale one).
  int ao_kind = -1;
  // 627: cap 150 for 5 kinds (~30 samples each)
  if (ao_on && g_ao_samples < 150 && (!g_ao_last_ms || now - g_ao_last_ms >= 2000)) {
    const uint64_t frame = TextureFrameLocked();
    for (uint32_t i = 0; i < detail::kAoContentKinds; ++i) {
      const uint32_t kind = (g_ao_next_kind + i) % detail::kAoContentKinds;
      const detail::AoContentCandidate &c = g_ao_candidates[kind];
      // Build 653: a bind-time snapshot's content is frozen at copy time,
      // so the same-frame freshness gate does not apply; snapshot_seq
      // (checked at record) keeps each snapshot harvested at most once.
      if (c.valid && (c.bind_snapshot || c.capture_frame + 1 >= frame)) {
        ao_kind = int(kind);
        break;
      }
      if (!g_ao_waiting_said[kind]) {
        g_ao_waiting_said[kind] = true;
        char line[160];
        std::snprintf(line, sizeof(line),
                      "[ao-content] armed, waiting for a fresh %s bind (gameplay lighting/tonemap)",
                      AoContentKindName(kind));
        TW2_PortLog(line);
      }
    }
  }
  if (!fc_due && ao_kind < 0)
    return;
  const uint32_t slot = s.frame;
  FrameContentPending &pending = g_fc_pending[slot];
  if (pending.recorded) {
    if (g_fc_present_count - pending.present_index > 4) {
      g_fc_disabled = true;
      TW2_PortLog("[frame-content] pending sample never harvested; measurement disabled");
    }
    return;
  }
  if (!detail::EnsureFrameContentLocked(s) || !Video::EnsureCommandListLocked())
    return;
  PresentTarget targets[frame_content::kTargets];
  targets[0] = image->primary;
  if (!targets[0].texture) {  // legacy-only image (synthetic/override)
    targets[0].texture = image->texture;
    targets[0].layout = image->layout;
    targets[0].descriptor = image->descriptor;
    targets[0].width = image->width;
    targets[0].height = image->height;
    targets[0].source_width = image->source_width;
    targets[0].source_height = image->source_height;
  }
  const bool has_alt = image->has_alt && image->alt.texture;
  if (has_alt)
    targets[1] = image->alt;
  const bool has_alt2 = image->has_alt2 && image->alt2.texture;
  if (has_alt2)
    targets[2] = image->alt2;
  const uint32_t seq = ++g_fc_seq;
  plume::RenderCommandList *cmd = s.command_list;
  bool any = false;
  // Present targets only when that measurement is due; an AO-only sample
  // records just the extra dispatch below into the same pending slot.
  for (uint32_t t = 0; fc_due && t < frame_content::kTargets; ++t) {
    if (t == 1 && !has_alt)
      continue;
    if (t == 2 && !has_alt2)
      break;
    PresentTarget &target = targets[t];
    const uint32_t src_w = target.source_width ? target.source_width : target.width;
    const uint32_t src_h = target.source_height ? target.source_height : target.height;
    if (!target.texture || !src_w || !src_h || target.descriptor == kInvalidDescriptor)
      continue;
    // Fresh raw identity view/slot (variant C), retired after recording.
    std::unique_ptr<plume::RenderTextureView> raw_view;
    uint32_t raw_slot = target.raw_descriptor;
    if (raw_slot == kInvalidDescriptor && target.format != plume::RenderFormat::UNKNOWN) {
      raw_view = target.texture->createTextureView(
          plume::RenderTextureViewDesc::Texture2D(target.format));
      if (raw_view) {
        raw_slot = Video::AllocateTextureSlotLocked();
        if (raw_slot != kInvalidDescriptor)
          Video::SetTextureSlotLocked(raw_slot, target.texture, raw_view.get());
      }
    }
    if (target.layout && *target.layout != plume::RenderTextureLayout::SHADER_READ) {
      cmd->barriers(plume::RenderBarrierStage::COMPUTE,
                    plume::RenderTextureBarrier(target.texture,
                                                plume::RenderTextureLayout::SHADER_READ));
      *target.layout = plume::RenderTextureLayout::SHADER_READ;
    }
    const FrameFit fit = FitFrame(s.headless ? s.headless_width : 1280,
                                  s.headless ? s.headless_height : 720, src_w, src_h);
    const float frame_u = target.width ? float(src_w) / float(target.width) : 1.0f;
    const float frame_v = target.height ? float(src_h) / float(target.height) : 1.0f;
    cmd->setComputePipelineLayout(s.frame_content_layout.get());
    cmd->setPipeline(target.samples > 1 ? s.frame_content_ms_pipeline.get()
                                        : s.frame_content_pipeline.get());
    cmd->setComputeDescriptorSet(UtilityTextureSetLocked(s), 0);
    cmd->setComputeDescriptorSet(UtilitySamplerSetLocked(s), 1);
    cmd->setComputeDescriptorSet(s.frame_content_set[slot].get(), 2);
    for (uint32_t variant = 0; variant < frame_content::kVariants; ++variant) {
      frame_content::Push push{};
      push.tex_index = target.descriptor;
      push.raw_index = raw_slot == kInvalidDescriptor ? target.descriptor : raw_slot;
      push.sampler_index = kLinearClampSamplerSlot;
      push.src_w = src_w;
      push.src_h = src_h;
      push.out_offset = frame_content::BlockOffsetWords(t, variant);
      push.seq = seq;
      push.variant = variant;
      push.scale_x = frame_u * fit.visible[0];
      push.scale_y = frame_v * fit.visible[1];
      push.trans_x = frame_u * (1.0f - fit.visible[0]) * 0.5f;
      push.trans_y = frame_v * (1.0f - fit.visible[1]) * 0.5f;
      cmd->setComputePushConstants(0, &push, 0, sizeof(push));
      cmd->dispatch(frame_content::kTilesX, frame_content::kTilesY, 1);
    }
    cmd->barriers(plume::RenderBarrierStage::COPY,
                  plume::RenderBufferBarrier(s.frame_content_buffer[slot].get(),
                                             plume::RenderBufferAccess::READ));
    if (raw_view) {
      if (raw_slot != kInvalidDescriptor)
        Video::FreeTextureSlotLocked(raw_slot);
      Video::RetireLocked(std::move(raw_view));
    }
    target.raw_descriptor = raw_slot;
    any = true;
  }
  // Build 626 extra: texelFetch (variant 1) through the bind's own
  // descriptor slot -- the exact view/swizzle the lighting/tonemap shader
  // sampled -- over the host texture's full size, into the spare block.
  bool extra_any = false;
  if (ao_kind >= 0) {
    const detail::AoContentCandidate &c = g_ao_candidates[ao_kind];
    constexpr uint32_t kExtraOffsetWords =
        frame_content::kTargets * frame_content::kVariants * frame_content::kBlockWords;
    static bool spare_said = false;
    HostTexture *ht = c.bind_snapshot ? nullptr : FindHostTextureLocked(c.va);
    const uint32_t host_w = ht && ht->alloc_width ? ht->alloc_width : c.width;
    const uint32_t host_h = ht && ht->alloc_height ? ht->alloc_height : c.height;
    const bool snapshot_fresh =
        !c.bind_snapshot || c.snapshot_seq > g_ao_harvested_snapshot_seq[ao_kind];
    if ((kExtraOffsetWords + frame_content::kBlockWords) * 4u > frame_content::kBufferBytes) {
      if (!spare_said) {
        spare_said = true;
        TW2_PortLog("[ao-content] no spare frame-content block; measurement skipped");
      }
    } else if (snapshot_fresh && host_w && host_h &&
               c.desc_slot < kTextureDescriptorCount &&
               (c.bind_snapshot ||
                (ht && ht->texture && ht->guest_va == c.va))) {
      if (ht && ht->layout != plume::RenderTextureLayout::SHADER_READ) {
        cmd->barriers(plume::RenderBarrierStage::COMPUTE,
                      plume::RenderTextureBarrier(ht->texture.get(),
                                                  plume::RenderTextureLayout::SHADER_READ));
        ht->layout = plume::RenderTextureLayout::SHADER_READ;
      }
      frame_content::Push push{};
      push.tex_index = c.desc_slot;
      push.raw_index = c.desc_slot;
      push.sampler_index = kLinearClampSamplerSlot;
      push.src_w = host_w;
      push.src_h = host_h;
      push.out_offset = kExtraOffsetWords;
      push.seq = seq;
      push.variant = 1;  // texelFetch, as ReduceBlock's canary expects
      push.scale_x = 1.0f;
      push.scale_y = 1.0f;
      cmd->setComputePipelineLayout(s.frame_content_layout.get());
      cmd->setPipeline(s.frame_content_pipeline.get());
      cmd->setComputeDescriptorSet(UtilityTextureSetLocked(s), 0);
      cmd->setComputeDescriptorSet(UtilitySamplerSetLocked(s), 1);
      cmd->setComputeDescriptorSet(s.frame_content_set[slot].get(), 2);
      cmd->setComputePushConstants(0, &push, 0, sizeof(push));
      cmd->dispatch(frame_content::kTilesX, frame_content::kTilesY, 1);
      cmd->barriers(plume::RenderBarrierStage::COPY,
                    plume::RenderBufferBarrier(s.frame_content_buffer[slot].get(),
                                               plume::RenderBufferAccess::READ));
      pending.extra = c;
      pending.extra_host_w = host_w;
      pending.extra_host_h = host_h;
      pending.extra_written_frame = ht ? ht->written_frame : c.capture_frame;
      if (c.bind_snapshot)
        g_ao_harvested_snapshot_seq[ao_kind] = c.snapshot_seq;
      extra_any = true;
    } else {
      char line[200];
      std::snprintf(line, sizeof(line),
                    "[ao-content] %s candidate va %08X desc %u host texture gone/mismatched; skipped",
                    AoContentKindName(uint32_t(ao_kind)), c.va, c.desc_slot);
      TW2_PortLog(line);
    }
    // Rotate either way: a broken kind must not starve the other two.
    g_ao_next_kind = (uint32_t(ao_kind) + 1) % detail::kAoContentKinds;
    g_ao_last_ms = now;
    if (extra_any)
      ++g_ao_samples;
  }
  if (!any && !extra_any)
    return;
  pending.recorded = true;
  pending.seq = seq;
  pending.present_index = g_fc_present_count;
  pending.targets[0] = targets[0];
  pending.targets[1] = targets[1];
  pending.targets[2] = targets[2];
  pending.has_primary = any;
  pending.has_alt = any && has_alt;
  pending.has_alt2 = any && has_alt2;
  pending.has_extra = extra_any;
  if (any) {
    g_fc_last_ms = now;
    ++g_fc_samples;
  }
}

// From PresentLocked: one relaxed load when nobody asked.
void ServeCaptureLocked(VideoState &s, const PresentImage *image) {
  FrameCapture &c = g_capture;
  const uint64_t requested = c.requested.load(std::memory_order_acquire);
  if (requested == c.served_render || !image || !image->texture || image->descriptor == kInvalidDescriptor)
    return;
  rex::ui::RawImage out;
  const bool ok = CaptureFrameLocked(s, *image, out);
  c.served_render = requested;
  {
    std::lock_guard lock(c.mutex);
    c.image = std::move(out);
    c.ok = ok;
    c.served = requested;
  }
  c.cv.notify_all();
}

// tw2de_renut_diag_show_texture: the texture to show instead of the frame, when it has a 2D host texture and slot.
bool DiagTextureImageLocked(PresentImage &out) {
  static const u32 va = [] {
    const std::string v = REXCVAR_GET(tw2de_renut_diag_show_texture);
    return v.empty() ? 0u : u32(std::strtoul(v.c_str(), nullptr, 16));
  }();
  if (!va)
    return false;
  HostTexture *t = FindHostTextureLocked(va);
  if (!t || !t->texture || t->slot == UINT32_MAX || t->slot == kInvalidDescriptor ||
      t->dimension != TextureDimension::Tex2D || t->stacked)
    return false;
  out.texture = t->texture.get();
  out.layout = &t->layout;
  out.descriptor = t->slot;
  out.width = t->alloc_width;
  out.height = t->alloc_height;
  out.gamma = float(REXCVAR_GET(tw2de_renut_diag_show_gamma));
  return true;
}

// tw2de (2026-12-21): a picture of our own. A file named tw2-present-checker.txt beside default.xex or in Download makes
// the present show a magenta-and-green checkerboard made and uploaded here, instead of the game's frame: if it shows,
// textures and the scan-out work and the fault is in which resource the game samples; if it does not, the present path
// is the fault and no decoder work can put a picture on this screen. Nothing else changes when the file is absent.
struct PresentChecker {
  std::unique_ptr<plume::RenderTexture> texture;
  std::unique_ptr<plume::RenderTextureView> view;
  plume::RenderTextureLayout layout = plume::RenderTextureLayout::SHADER_READ;
  uint32_t slot = kInvalidDescriptor;
  uint32_t uploads = 0;
};
PresentChecker g_checker;

bool CheckerImageLocked(VideoState &s, PresentImage &out) {
  static const bool on = TW2_FlagFilePresent("tw2-present-checker.txt");
  if (!on || !s.device)
    return false;
  constexpr plume::RenderFormat kFormat = plume::RenderFormat::B8G8R8A8_UNORM;
  constexpr uint32_t kW = 128, kH = 72;
  if (!g_checker.texture) {
    g_checker.texture = s.device->createTexture(plume::RenderTextureDesc::Texture2D(kW, kH, 1, kFormat));
    if (!g_checker.texture)
      return false;
    g_checker.texture->setName("tw2de present checker");
    g_checker.view = g_checker.texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(kFormat));
    g_checker.slot = g_checker.view ? Video::AllocateTextureSlotLocked() : kInvalidDescriptor;
    if (g_checker.slot == kInvalidDescriptor) {
      g_checker.view.reset();
      g_checker.texture.reset();
      return false;
    }
    Video::SetTextureSlotLocked(g_checker.slot, g_checker.texture.get(), g_checker.view.get());
  }
  // The first few frames: a list can be dropped at start-up, so the copy is repeated a few times and then left.
  if (g_checker.uploads < 8 && Video::EnsureCommandListLocked()) {
    UploadAllocation staging = s.uploads[s.frame].Allocate(kW * kH * 4, 256);
    if (staging) {
      // Four quadrants and a white square in the middle: orientation, red and blue order, row pitch and crop all show
      // in one picture. Red top-left, green top-right, blue bottom-left, white bottom-right.
      auto *texels = static_cast<uint8_t *>(staging.cpu);
      for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
          const bool left = x < kW / 2, top = y < kH / 2;
          uint8_t r = left ? 0xFF : 0x00, g = top ? 0xFF : 0x00, b = (!left && !top) ? 0xFF : 0x00;
          if (!left && top) { r = 0x00; g = 0xFF; b = 0x00; }
          if (!left && !top) { r = 0xFF; g = 0xFF; b = 0xFF; }
          if (x >= kW / 2 - 8 && x < kW / 2 + 8 && y >= kH / 2 - 8 && y < kH / 2 + 8) { r = g = b = 0xFF; }
          uint8_t *texel = texels + (size_t(y) * kW + x) * 4;
          texel[0] = b;
          texel[1] = g;
          texel[2] = r;
          texel[3] = 0xFF;
        }
      }
      plume::RenderCommandList *cmd = s.command_list;
      cmd->barriers(plume::RenderBarrierStage::COPY,
                    plume::RenderTextureBarrier(g_checker.texture.get(), plume::RenderTextureLayout::COPY_DEST));
      cmd->copyTextureRegion(
          plume::RenderTextureCopyLocation::Subresource(g_checker.texture.get(), 0, 0),
          plume::RenderTextureCopyLocation::PlacedFootprint(staging.ref.ref, kFormat, kW, kH, 1, kW,
                                                            staging.ref.offset),
          0, 0, 0, nullptr);
      cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                    plume::RenderTextureBarrier(g_checker.texture.get(), plume::RenderTextureLayout::SHADER_READ));
      g_checker.layout = plume::RenderTextureLayout::SHADER_READ;
      if (g_checker.uploads++ == 0)
        TW2_PortLog("present checker: the presented image is a 128x72 checkerboard of our own making");
    }
  }
  out.texture = g_checker.texture.get();
  out.layout = &g_checker.layout;
  out.descriptor = g_checker.slot;
  out.width = kW;
  out.height = kH;
  out.gamma = 1.0f;
  return true;
}

// tw2de (2026-12-21): the engine's own 1x1 magenta texture, presented. It is made and uploaded the way the renderer
// uploads its own textures, so if magenta appears the present quad, its sampler and its descriptor all work and the
// fault is in the texture we build; if it does not appear, the quad itself is the fault and no texture of ours will
// ever show. One bit, no shader change.
struct PresentPoison {
  std::unique_ptr<plume::RenderTexture> texture;
  std::unique_ptr<plume::RenderTextureView> view;
  plume::RenderTextureLayout layout = plume::RenderTextureLayout::SHADER_READ;
  uint32_t slot = kInvalidDescriptor;
  uint32_t uploads = 0;
};
PresentPoison g_poison_present;

bool PoisonImageLocked(VideoState &s, PresentImage &out) {
  static const bool on = TW2_FlagFilePresent("tw2-present-poison.txt");
  if (!on || !s.device)
    return false;
  constexpr plume::RenderFormat kFormat = plume::RenderFormat::R8G8B8A8_UNORM;
  if (!g_poison_present.texture) {
    g_poison_present.texture = s.device->createTexture(plume::RenderTextureDesc::Texture2D(1, 1, 1, kFormat));
    if (!g_poison_present.texture)
      return false;
    g_poison_present.texture->setName("tw2de present poison");
    g_poison_present.view = g_poison_present.texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(kFormat));
    g_poison_present.slot = g_poison_present.view ? Video::AllocateTextureSlotLocked() : kInvalidDescriptor;
    if (g_poison_present.slot == kInvalidDescriptor) {
      g_poison_present.view.reset();
      g_poison_present.texture.reset();
      return false;
    }
    Video::SetTextureSlotLocked(g_poison_present.slot, g_poison_present.texture.get(), g_poison_present.view.get());
  }
  if (g_poison_present.uploads < 8 && Video::EnsureCommandListLocked()) {
    UploadAllocation staging = s.uploads[s.frame].Allocate(256, 512);
    if (staging) {
      std::memset(staging.cpu, 0, 256);
      const uint8_t texel[4] = {0xFF, 0x00, 0xFF, 0xFF};  // magenta, opaque
      std::memcpy(staging.cpu, texel, sizeof(texel));
      plume::RenderCommandList *cmd = s.command_list;
      cmd->barriers(plume::RenderBarrierStage::COPY,
                    plume::RenderTextureBarrier(g_poison_present.texture.get(), plume::RenderTextureLayout::COPY_DEST));
      cmd->copyTextureRegion(
          plume::RenderTextureCopyLocation::Subresource(g_poison_present.texture.get(), 0, 0),
          plume::RenderTextureCopyLocation::PlacedFootprint(staging.ref.ref, kFormat, 1, 1, 1, 64, staging.ref.offset),
          0, 0, 0, nullptr);
      cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                    plume::RenderTextureBarrier(g_poison_present.texture.get(), plume::RenderTextureLayout::SHADER_READ));
      g_poison_present.layout = plume::RenderTextureLayout::SHADER_READ;
      if (g_poison_present.uploads++ == 0)
        TW2_PortLog("present poison: presenting the engine's own 1x1 magenta texture");
    }
  }
  out.texture = g_poison_present.texture.get();
  out.layout = &g_poison_present.layout;
  out.descriptor = g_poison_present.slot;
  out.width = 1;
  out.height = 1;
  out.gamma = 1.0f;
  return true;
}

// tw2de (2026-12-21): the newest decoded movie picture as the presented image, in a texture of our own - no guest
// memory, no resolve, no resource the game owns. The picture is snapshotted under the decoder's mutex inside the
// hand-off and converted after the lock is released; the texture is small (320x180) and the scan-out stretches it, so
// this proves the present path without depending on the movie's own surface at all.
struct PresentMovie {
  std::unique_ptr<plume::RenderTexture> texture;
  std::unique_ptr<plume::RenderTextureView> view;
  plume::RenderTextureLayout layout = plume::RenderTextureLayout::SHADER_READ;
  uint32_t slot = kInvalidDescriptor;
  uint64_t uploaded_seq = 0;
  uint32_t uploads = 0;
};
PresentMovie g_movie_present;

bool MovieImageLocked(VideoState &s, PresentImage &out) {
  // tw2de (2026-12-22): off by default, on with tw2-present-movie-on.txt.
  //
  // This override covered the game's own frame. The 5ae7b4e run presented this 320x180 texture for 36 seconds of the
  // start screen and the main menu, and the UI - the logo, the buttons, the "press any button" text - is in the frame
  // it replaced. It also re-engaged whenever the game stopped drawing the movie for a moment: the 57277d9 run's
  // per-second present line names this texture on 5 of its 51 seconds, interleaved with the game's own frame, which is
  // the flicker he saw.
  //
  // Until the decoded picture reaches the game's own quad the movie is black (the hand-off writes the picture into the
  // surface the quad binds, but the quad still samples nothing - see the tw2de_usm_ffmpeg hand-off notes). Showing the
  // game's frame, and the UI with it, is the honest state of the port until that is fixed; a run that wants the
  // override back puts tw2-present-movie-on.txt in Download.
  static const bool on = TW2_FlagFilePresent("tw2-present-movie-on.txt");
  if (!on || !s.device)
    return false;
  constexpr plume::RenderFormat kFormat = plume::RenderFormat::B8G8R8A8_UNORM;
  constexpr uint32_t kW = 320, kH = 180;
  if (!g_movie_present.texture) {
    g_movie_present.texture = s.device->createTexture(plume::RenderTextureDesc::Texture2D(kW, kH, 1, kFormat));
    if (!g_movie_present.texture)
      return false;
    g_movie_present.texture->setName("tw2de movie present");
    g_movie_present.view = g_movie_present.texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(kFormat));
    g_movie_present.slot = g_movie_present.view ? Video::AllocateTextureSlotLocked() : kInvalidDescriptor;
    if (g_movie_present.slot == kInvalidDescriptor) {
      g_movie_present.view.reset();
      g_movie_present.texture.reset();
      return false;
    }
    Video::SetTextureSlotLocked(g_movie_present.slot, g_movie_present.texture.get(), g_movie_present.view.get());
  }
  if (TW2_UsmPictureSeq == nullptr || TW2_UsmPictureBgra == nullptr)
    return false;
  // tw2de (2026-12-21): the run that first presented the movie showed it upside down, so the flipped row order is now
  // the default and tw2-present-movie-no-flip.txt restores the other one.
  // Under yflip the scan-out no longer flips, so the upload must not either.
  static const bool flip = !TW2_FlagFilePresent("tw2-present-movie-no-flip.txt") && !VulkanYFlipOn();
  auto Convert = [](const UploadAllocation &staging, uint64_t *seq_out) {
    uint8_t *pixels = static_cast<uint8_t *>(staging.cpu);
    if (flip && TW2_UsmPictureBgraFlip != nullptr)
      return TW2_UsmPictureBgraFlip(pixels, kW, kW, kH, seq_out);
    return TW2_UsmPictureBgra(pixels, kW, kW, kH, seq_out);
  };
  const uint64_t newest = TW2_UsmPictureSeq();
  if (newest == 0)
    return false;  // no picture yet: leave the frame alone
  // tw2de (2026-12-21): only while the movie is playing. A new picture within the last 90 presents (about three seconds
  // at this frame rate) means the decoder is still producing; after that the guest's own frame comes back, so the game's
  // scene is not covered by the last frame of the intro.
  // tw2de (2026-12-24, 569 present-movie run): freshness is wall-clock, not presents. The device presents at ~10 fps,
  // so 90 presents covered the guest frame for ~9 s after the last picture (loop.usm's 3 pictures hid the
  // press-any-button screen for presents 590-687, prolog_loop's hid the menu/loading UI for 964-1068). Two seconds
  // of no new picture means the decoder has stopped (intro.usm produces no '@SFV' at all: pictures froze at 297 and
  // the override correctly fell back to the guest RT at present 292); transitions are logged so the next run's
  // engage/disengage points are read directly instead of inferred from the per-second scan-region line.
  static uint64_t last_newest = 0;
  static std::chrono::steady_clock::time_point last_newest_time{};
  static bool engaged = false;
  const auto now = std::chrono::steady_clock::now();
  if (newest != last_newest) {
    last_newest = newest;
    last_newest_time = now;
  }
  const int64_t picture_age_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(now - last_newest_time).count();
  if (picture_age_ms > 2000) {
    if (engaged) {
      engaged = false;
      char line[180];
      std::snprintf(line, sizeof(line),
                    "present movie: disengaged, newest picture %llu is %lld ms old, guest frame back",
                    static_cast<unsigned long long>(newest), static_cast<long long>(picture_age_ms));
      TW2_PortLog(line);
    }
    return false;
  }
  if (!engaged) {
    engaged = true;
    char line[160];
    std::snprintf(line, sizeof(line), "present movie: engaged on picture %llu (age %lld ms)",
                  static_cast<unsigned long long>(newest), static_cast<long long>(picture_age_ms));
    TW2_PortLog(line);
  }
  uint64_t seq = 0;
  if (newest != g_movie_present.uploaded_seq && Video::EnsureCommandListLocked()) {
    UploadAllocation staging = s.uploads[s.frame].Allocate(kW * kH * 4, 256);
    if (staging && Convert(staging, &seq) && seq != 0) {
      plume::RenderCommandList *cmd = s.command_list;
      cmd->barriers(plume::RenderBarrierStage::COPY,
                    plume::RenderTextureBarrier(g_movie_present.texture.get(), plume::RenderTextureLayout::COPY_DEST));
      cmd->copyTextureRegion(
          plume::RenderTextureCopyLocation::Subresource(g_movie_present.texture.get(), 0, 0),
          plume::RenderTextureCopyLocation::PlacedFootprint(staging.ref.ref, kFormat, kW, kH, 1, kW,
                                                            staging.ref.offset),
          0, 0, 0, nullptr);
      cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                    plume::RenderTextureBarrier(g_movie_present.texture.get(), plume::RenderTextureLayout::SHADER_READ));
      g_movie_present.layout = plume::RenderTextureLayout::SHADER_READ;
      g_movie_present.uploaded_seq = seq;
      if (g_movie_present.uploads++ == 0) {
        char line[200];
        std::snprintf(line, sizeof(line), "present movie: our own %ux%u texture now holds decoded picture %llu",
                      kW, kH, static_cast<unsigned long long>(seq));
        TW2_PortLog(line);
      }
    }
  }
  if (g_movie_present.uploaded_seq == 0)
    return false;
  out.texture = g_movie_present.texture.get();
  out.layout = &g_movie_present.layout;
  out.descriptor = g_movie_present.slot;
  out.width = kW;
  out.height = kH;
  out.gamma = 1.0f;
  return true;
}

// tw2de (2026-10-22): Video::LastOutputSize.
std::atomic<uint64_t> g_last_output_size{0};

namespace {

// tw2de (2026-12-18): the present path had no readout. Every early return inside PresentLocked was silent, and
// Video::Present advances PresentCount whether or not anything was presented, so from a log a black screen could not
// be told from a frame nobody presents. This tally prints once a second through TW2_PortLog, the only logger whose
// lines reach the exported log file: a 24 MB run with diagnostics on carries no [renut] or [gpu] line at all, so
// RGPU_WARN and LOGI from this engine never appear there.
struct PresentTally {
  std::atomic<uint64_t> calls{0};
  std::atomic<uint64_t> scan_out{0};
  std::atomic<uint64_t> no_framebuffers{0};
  std::atomic<uint64_t> acquire_failed{0};
  std::atomic<uint64_t> no_cmdlist{0};
  std::atomic<uint64_t> presented_true{0};
  std::atomic<uint64_t> presented_false{0};
  std::atomic<uint64_t> held_skips{0};  // work693-move2: held swaps that kept the presented buffer (calls = true + false + skips + drops)
  std::atomic<uint64_t> last_report_ms{0};
  std::atomic<uint32_t> image_w{0};
  std::atomic<uint32_t> image_h{0};
  std::atomic<uint32_t> source_w{0};
  std::atomic<uint32_t> source_h{0};
  std::atomic<uint32_t> image_index{0};
  std::atomic<uint32_t> out_w{0};
  std::atomic<uint32_t> out_h{0};
  std::atomic<uint32_t> window_current{0};
  std::atomic<uint32_t> window_swapchain{0};
  // Batch 7 (audit I): presents dropped before PresentLocked. Without these, a device
  // that never becomes ready produces no "present 1s:" line at all and reads as
  // "guest never presented" - the wrong fork.
  std::atomic<uint64_t> dropped_not_ready{0};
  std::atomic<uint64_t> dropped_shutting_down{0};
};
PresentTally g_present_tally;

// Once a second, whatever the frame did: the counters, the guest image the scan-out had, the output size, and both
// windows. A run that draws but shows nothing is then readable without a second build.
void PresentTallyLogLocked(plume::RenderSwapChain *swap_chain) {
  const int64_t now = PresentTallyMs();
  const int64_t last = int64_t(g_present_tally.last_report_ms.load(std::memory_order_relaxed));
  if (last != 0 && now - last < 1000)
    return;
  g_present_tally.last_report_ms.store(uint64_t(now), std::memory_order_relaxed);
  uint64_t flag_calls = 0, flag_probes = 0;
  TW2_FlagFileStats(&flag_calls, &flag_probes);
  char line[640];
  std::snprintf(line, sizeof(line),
                "present 1s: calls %llu, scan-out %llu (scan region %ux%u of a %ux%u texture), acquire failed %llu, no swap "
                "framebuffers %llu, no command list %llu, swapchain present true %llu false %llu | out %ux%u, last "
                "index %u | window current %p, swapchain's %p | swapchain images %u, vsync %d, format %d"
                " | dropped not-ready %llu shutting-down %llu | flag calls %llu probes %llu"
                " | held-present skips %llu",
                static_cast<unsigned long long>(g_present_tally.calls.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_present_tally.scan_out.load(std::memory_order_relaxed)),
                g_present_tally.source_w.load(std::memory_order_relaxed),
                g_present_tally.source_h.load(std::memory_order_relaxed),
                g_present_tally.image_w.load(std::memory_order_relaxed),
                g_present_tally.image_h.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(g_present_tally.acquire_failed.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_present_tally.no_framebuffers.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_present_tally.no_cmdlist.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_present_tally.presented_true.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_present_tally.presented_false.load(std::memory_order_relaxed)),
                g_present_tally.out_w.load(std::memory_order_relaxed),
                g_present_tally.out_h.load(std::memory_order_relaxed),
                g_present_tally.image_index.load(std::memory_order_relaxed),
                reinterpret_cast<void *>(uintptr_t(g_present_tally.window_current.load(std::memory_order_relaxed))),
                reinterpret_cast<void *>(uintptr_t(g_present_tally.window_swapchain.load(std::memory_order_relaxed))),
                swap_chain ? swap_chain->getTextureCount() : 0u,
                swap_chain && swap_chain->isVsyncEnabled() ? 1 : 0,
                swap_chain ? int(swap_chain->getFormat()) : -1,
                static_cast<unsigned long long>(g_present_tally.dropped_not_ready.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(
                    g_present_tally.dropped_shutting_down.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(flag_calls),
                static_cast<unsigned long long>(flag_probes),
                static_cast<unsigned long long>(g_present_tally.held_skips.load(std::memory_order_relaxed)));
  TW2_PortLog(line);
  {
    // Batch 8 (audit K M2): capture fsyncs are batched; the first tally with a scan-out
    // flushes them, so a boot that reached the picture is durable if killed right after.
    static std::atomic<bool> capture_flushed{false};
    if (g_present_tally.scan_out.load(std::memory_order_relaxed) > 0 &&
        !capture_flushed.exchange(true, std::memory_order_relaxed))
      FlushShaderCaptureSync();
  }
  // Perf (2026-12-25): the five detail lines below were byte-identical
  // most seconds in the 571 log and each is a logcat write plus two
  // fflush()ed file writes (one on FUSE) from the present path. Keep the
  // present 1s line every second (the FPS proof); details every 10th.
  static std::atomic<uint64_t> tally_count{0};
  if ((tally_count.fetch_add(1, std::memory_order_relaxed) % 10) != 0)
    return;
  {
    // tw2de (2026-12-20): what ran in the frame that just ended, oldest first. The 04:57 run clears 133,860 times over
    // 4,801 presents (28 a frame) with flags 0x0F on the whole surface, and no log line says whether a clear is the last
    // thing before a present, which would wipe the frame.
    char ops[320];
    tw2de::renut_gpu::FrameOpsText(ops, sizeof(ops));
    char ops_line[400];
    std::snprintf(ops_line, sizeof(ops_line), "frame ops (oldest first): %s", ops);
    TW2_PortLog(ops_line);
  }
  {
    // tw2de (2026-12-20): how many draws the renderer refused to draw this run, and whether the heuristic is on at all.
    char inert_line[200];
    std::snprintf(inert_line, sizeof(inert_line), "inert draws skipped: %llu (tw2de_skip_inert_draws is off in this build)",
                  static_cast<unsigned long long>(g_tw2_inert_skipped));
    TW2_PortLog(inert_line);
  }
  {
    // tw2de (2026-12-20): the viewport and scissor the last draw used.
    char vp[200], vp_line[260];
    tw2de::renut_gpu::ViewportText(vp, sizeof(vp));
    std::snprintf(vp_line, sizeof(vp_line), "draw viewport: %s", vp);
    TW2_PortLog(vp_line);
  }
  {
    // tw2de (2026-12-20): the vertex constants the last draw was given, registers 0-3.
    char vs[160], vs_line[200];
    tw2de::renut_gpu::VsConstantsText(vs, sizeof(vs));
    std::snprintf(vs_line, sizeof(vs_line), "draw vs constants: %s", vs);
    TW2_PortLog(vs_line);
  }
  {
    // tw2de (2026-12-20): the pixel shader's registers 0-3 at the same draw.
    char ps[220], ps_line[260];
    tw2de::renut_gpu::PsConstantsText(ps, sizeof(ps));
    std::snprintf(ps_line, sizeof(ps_line), "draw ps constants: %s", ps);
    TW2_PortLog(ps_line);
  }
  {
    char shaders[512], shader_line[560];
    tw2de::renut_gpu::DrawShadersText(shaders, sizeof(shaders));
    std::snprintf(shader_line, sizeof(shader_line), "draw shaders window: %s", shaders);
    TW2_PortLog(shader_line);
  }
}

}  // namespace

// Tier 2/3 headless repro: scan out into an offscreen target through the real
// RecordScanOut + descriptor journal + SubmitAndAdvance, then read it back.
// Only reachable with TW2_RENUT_HEADLESS=1 (no swapchain exists then).
std::vector<uint8_t> g_headless_frame;
uint32_t g_headless_frame_w = 0, g_headless_frame_h = 0;

void HeadlessPresentLocked(VideoState &s, const PresentImage *image) {
  g_present_tally.calls.fetch_add(1, std::memory_order_relaxed);
  PrepareGameGammaLocked(s);
  const uint32_t w = s.headless_width, h = s.headless_height;
  if (!s.headless_target) {
    plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(w, h, 1, s.swap_chain_format);
    desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
    s.headless_target = s.device->createTexture(desc);
    const plume::RenderTexture *attachment = s.headless_target ? s.headless_target.get() : nullptr;
    s.headless_framebuffer =
        attachment ? s.device->createFramebuffer(plume::RenderFramebufferDesc(&attachment, 1)) : nullptr;
    s.headless_row_texels = (w + 63) & ~63u;
    s.headless_readback = s.device->createBuffer(
        plume::RenderBufferDesc::ReadbackBuffer(uint64_t(s.headless_row_texels) * h * 4));
    if (!s.headless_target || !s.headless_framebuffer || !s.headless_readback) {
      TW2_PortLog("headless present: offscreen target creation failed");
      if (s.list_open)
        detail::SubmitAndAdvance(s, nullptr, nullptr);
      return;
    }
  }
  if (!Video::EnsureCommandListLocked()) {
    g_present_tally.no_cmdlist.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  plume::RenderCommandList *cmd = s.command_list;
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(s.headless_target.get(),
                                            plume::RenderTextureLayout::COLOR_WRITE));
  cmd->setFramebuffer(s.headless_framebuffer.get());
  cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
  const bool scan_out = image && image->texture && image->descriptor != kInvalidDescriptor;
  if (scan_out) {
    g_present_tally.scan_out.fetch_add(1, std::memory_order_relaxed);
    RecordScanOut(s, *image, w, h);
  }
  cmd->setFramebuffer(nullptr);
  FrameContentRecordLocked(s, image);  // safe measurement, rides this list
  cmd->barriers(plume::RenderBarrierStage::COPY,
                plume::RenderTextureBarrier(s.headless_target.get(),
                                            plume::RenderTextureLayout::COPY_SOURCE));
  cmd->copyTextureRegion(
      plume::RenderTextureCopyLocation::PlacedFootprint(s.headless_readback.get(), s.swap_chain_format,
                                                        w, h, 1, s.headless_row_texels),
      plume::RenderTextureCopyLocation::Subresource(s.headless_target.get()));
  const uint32_t submitted_slot = s.frame;
  detail::SubmitAndAdvance(s, nullptr, nullptr);
  detail::WaitSlotLocked(s, submitted_slot);
  const auto *data = static_cast<const uint8_t *>(s.headless_readback->map());
  if (!data)
    return;
  g_headless_frame.assign(size_t(w) * h * 4, 0);
  const bool rgba = s.swap_chain_format == plume::RenderFormat::R8G8B8A8_UNORM;
  const uint32_t r = rgba ? 0 : 2, b = rgba ? 2 : 0;
  for (uint32_t y = 0; y < h; ++y) {
    const uint8_t *row = data + size_t(y) * s.headless_row_texels * 4;
    uint8_t *dest = g_headless_frame.data() + size_t(y) * w * 4;
    for (uint32_t x = 0; x < w; ++x) {
      dest[x * 4 + 0] = row[x * 4 + r];
      dest[x * 4 + 1] = row[x * 4 + 1];
      dest[x * 4 + 2] = row[x * 4 + b];
      dest[x * 4 + 3] = 0xFF;
    }
  }
  s.headless_readback->unmap();
  g_headless_frame_w = w;
  g_headless_frame_h = h;
  g_present_tally.presented_true.fetch_add(1, std::memory_order_relaxed);
  g_last_output_size.store(uint64_t(w) << 32 | h, std::memory_order_relaxed);
}

}  // namespace

bool LastHeadlessFrame(std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height) {
  if (g_headless_frame.empty())
    return false;
  rgba = g_headless_frame;
  width = g_headless_frame_w;
  height = g_headless_frame_h;
  return true;
}

bool LastFrameContentStats(frame_content::BlockStats stats[frame_content::kTargets][frame_content::kVariants],
                           bool &has_alt, uint32_t &seq) {
  if (!g_fc_last_valid)
    return false;
  for (uint32_t t = 0; t < frame_content::kTargets; ++t)
    for (uint32_t v = 0; v < frame_content::kVariants; ++v)
      stats[t][v] = g_fc_last[t][v];
  has_alt = g_fc_last_has_alt;
  seq = g_fc_last_seq;
  return true;
}

namespace detail {
// Harvest after the slot's fence wait (SubmitAndAdvance): map the readback
// buffer, reduce, log. Canary mismatch = dispatch did not run / stale read;
// zeros are not interpreted then.
void FrameContentHarvestLocked(VideoState &s, uint32_t slot) {
  FrameContentPending &pending = g_fc_pending[slot];
  if (!pending.recorded)
    return;
  pending.recorded = false;
  if (!s.frame_content_buffer[slot])
    return;
  const auto *words = static_cast<const uint32_t *>(s.frame_content_buffer[slot]->map());
  if (!words) {
    TW2_PortLog("[frame-content] harvest map failed");
    return;
  }
  static const char *kVariantName[frame_content::kVariants] = {"A-sampled", "B-fetch", "C-raw"};
  for (uint32_t t = 0; t < frame_content::kTargets; ++t) {
    if (t == 0 && !pending.has_primary)
      continue;  // AO-only sample: no present-target blocks were recorded
    if (t == 1 && !pending.has_alt)
      continue;
    if (t == 2 && !pending.has_alt2)
      break;
    const PresentTarget &target = pending.targets[t];
    for (uint32_t v = 0; v < frame_content::kVariants; ++v) {
      frame_content::BlockStats st = frame_content::ReduceBlock(
          words + frame_content::BlockOffsetWords(t, v), pending.seq, v);
      g_fc_last[t][v] = st;
      char line[768];
      if (!st.canary_ok) {
        std::snprintf(line, sizeof(line),
                      "[frame-content] seq %u %s %s va %08X %ux%u fmt %u samples %u desc %u raw %u "
                      "gen %llu writes %llu CANARY MISMATCH (dispatch/stale, ignore zeros)",
                      pending.seq, t == 2 ? "stage2-resolve-src" : t ? "stage1-front" : "stage0-present", kVariantName[v], target.guest_va,
                      target.width, target.height, unsigned(target.format), target.samples,
                      target.descriptor, target.raw_descriptor,
                      static_cast<unsigned long long>(target.generation),
                      static_cast<unsigned long long>(target.writes));
      } else {
        char tiles[frame_content::kTiles + 1];
        for (uint32_t i = 0; i < frame_content::kTiles; ++i)
          tiles[i] = " .:-=+*#%@"[std::min(9u, st.tile_lit16[i] * 10 / 16)];
        tiles[frame_content::kTiles] = 0;
        std::snprintf(line, sizeof(line),
                      "[frame-content] seq %u %s %s kind %s va %08X %ux%u src %ux%u fmt %u samples %u "
                      "desc %u raw %u gen %llu writes %llu mean %.1f,%.1f,%.1f,%.1f max %u,%u,%u,%u "
                      "lit %llu/%llu rgb_nz %llu a_nz %llu tiles %s",
                      pending.seq, t == 2 ? "stage2-resolve-src" : t ? "stage1-front" : "stage0-present", kVariantName[v],
                      PresentTargetKindName(target.kind), target.guest_va, target.width,
                      target.height, target.source_width ? target.source_width : target.width,
                      target.source_height ? target.source_height : target.height,
                      unsigned(target.format), target.samples, target.descriptor,
                      target.raw_descriptor, static_cast<unsigned long long>(target.generation),
                      static_cast<unsigned long long>(target.writes), st.mean[0], st.mean[1],
                      st.mean[2], st.mean[3], st.maxv[0], st.maxv[1], st.maxv[2], st.maxv[3],
                      static_cast<unsigned long long>(st.lit),
                      static_cast<unsigned long long>(st.texels),
                      static_cast<unsigned long long>(st.rgb_nz),
                      static_cast<unsigned long long>(st.a_nz), tiles);
      }
      TW2_PortLog(line);
    }
  }
  // Build 626 extra harvest: same canary discipline; mean/max are the
  // shader's clamp01*255 quantisation (labelled, so a saturated exposure
  // reads 255, not its true >1 value -- 0 vs mid vs saturated is the
  // decision this sample exists to make).
  if (pending.has_extra) {
    constexpr uint32_t kExtraOffsetWords =
        frame_content::kTargets * frame_content::kVariants * frame_content::kBlockWords;
    const AoContentCandidate &c = pending.extra;
    frame_content::BlockStats st =
        frame_content::ReduceBlock(words + kExtraOffsetWords, pending.seq, 1);
    char line[900];
    if (!st.canary_ok) {
      std::snprintf(line, sizeof(line),
                    "[ao-content] seq %u %s va %08X fetch%u desc %u guest_fmt %u %ux%u host %ux%u "
                    "gpu_written %d CANARY MISMATCH (dispatch/stale, ignore zeros)",
                    pending.seq, AoContentKindName(c.kind), c.va, c.fetch_slot, c.desc_slot,
                    c.guest_fmt, c.width, c.height, pending.extra_host_w, pending.extra_host_h,
                    c.gpu_written ? 1 : 0);
    } else {
      std::snprintf(
          line, sizeof(line),
          "[ao-content] seq %u sample %u %s va %08X fetch%u desc %u guest_fmt %u %ux%u host %ux%u "
          "gpu_written %d eff_swz %03X gen %016llX capture_frame %llu written_frame %llu ps %016llX "
          "bind_snapshot %d snapshot_seq %llu mean255_clamp01 %.1f,%.1f,%.1f,%.1f max255 %u,%u,%u,%u lit %llu/%llu rgb_nz %llu "
          "a_nz %llu c53=(%.4f,%.4f,%.4f,%.4f) c54=(%.4f,%.4f,%.4f,%.4f) "
          "c71=(%.4f,%.4f,%.4f,%.4f)%s",
          pending.seq, g_ao_samples, AoContentKindName(c.kind), c.va, c.fetch_slot, c.desc_slot,
          c.guest_fmt, c.width, c.height, pending.extra_host_w, pending.extra_host_h,
          c.gpu_written ? 1 : 0, c.eff_swizzle, (unsigned long long)c.census_gen,
          (unsigned long long)c.capture_frame,
          (unsigned long long)pending.extra_written_frame, (unsigned long long)c.ps_hash,
          c.bind_snapshot ? 1 : 0, (unsigned long long)c.snapshot_seq,
          st.mean[0], st.mean[1], st.mean[2], st.mean[3], st.maxv[0], st.maxv[1], st.maxv[2],
          st.maxv[3], (unsigned long long)st.lit, (unsigned long long)st.texels,
          (unsigned long long)st.rgb_nz, (unsigned long long)st.a_nz, c.consts[0][0],
          c.consts[0][1], c.consts[0][2], c.consts[0][3], c.consts[1][0], c.consts[1][1],
          c.consts[1][2], c.consts[1][3], c.consts[2][0], c.consts[2][1], c.consts[2][2],
          c.consts[2][3], c.has_consts ? "" : " (consts n/a)");
    }
    TW2_PortLog(line);
  }
  s.frame_content_buffer[slot]->unmap();
  if (pending.has_primary) {
    g_fc_last_valid = true;
    g_fc_last_has_alt = pending.has_alt;
    g_fc_last_seq = pending.seq;
  }
}

// Build 626 capture sink (draw.cpp): latest bind per kind wins; first
// capture per kind logs once as engagement proof with its real shape.
void NoteAoContentCandidateLocked(const AoContentCandidate &candidate) {
  if (!candidate.valid || candidate.kind >= kAoContentKinds)
    return;
  AoContentCandidate &slot = g_ao_candidates[candidate.kind];
  // Build 664 snapshot candidate overwrite fix (log-only): the slot was
  // latest-wins, and every AO-final draw notes a present-time candidate
  // before the snapshot block overwrites it only on snapshot cadence
  // (first 4, then every 30th), so the next ordinary draw overwrote the
  // snapshot candidate again and the 2 s rotating harvest almost always
  // read the present-time candidate (663: ao320/normal-down harvests all
  // bind_snapshot 0, normal-down = post-final black dest, not the
  // input). A non-snapshot candidate must not overwrite an unharvested
  // snapshot candidate of the same kind; a newer snapshot still wins,
  // and once harvested (seq recorded) present-time candidates resume.
  if (!candidate.bind_snapshot && slot.valid && slot.bind_snapshot &&
      slot.snapshot_seq > g_ao_harvested_snapshot_seq[candidate.kind]) {
    static uint64_t blocked = 0;
    if (++blocked <= 4 || blocked % 600 == 0) {
      char line[200];
      std::snprintf(line, sizeof(line),
                    "[ao-content] snapshot candidate kept: %s seq %llu unharvested, "
                    "present-time candidate dropped (%llu so far)",
                    AoContentKindName(candidate.kind),
                    (unsigned long long)slot.snapshot_seq,
                    (unsigned long long)blocked);
      TW2_PortLog(line);
    }
    return;
  }
  const bool first = !slot.valid;
  slot = candidate;
  if (first) {
    char line[240];
    std::snprintf(line, sizeof(line),
                  "[ao-content] captured %s va %08X fetch%u desc %u guest_fmt %u %ux%u "
                  "gpu_written %d ps %016llX frame %llu",
                  AoContentKindName(candidate.kind), candidate.va, candidate.fetch_slot,
                  candidate.desc_slot, candidate.guest_fmt, candidate.width, candidate.height,
                  candidate.gpu_written ? 1 : 0, (unsigned long long)candidate.ps_hash,
                  (unsigned long long)candidate.capture_frame);
    TW2_PortLog(line);
  }
}
}  // namespace detail

namespace {

// Records the back-buffer pass and presents. Caller holds s.mutex.
void PresentLocked(VideoState &s, const PresentImage *image) {
  if (detail::Contained()) {
    // 599 containment: drop the frame with no acquire/rebuild/present; the
    // ring still advances (SubmitAndAdvance contained branch) and the 1 s
    // tally keeps proving the guest is alive on the frozen picture.
    g_present_tally.calls.fetch_add(1, std::memory_order_relaxed);
    PresentTallyLogLocked(s.swap_chain.get());
    if (s.list_open)
      detail::SubmitAndAdvance(s, nullptr, nullptr);
    return;
  }
  if (s.headless) {
    HeadlessPresentLocked(s, image);
    return;
  }
  Tw2AudioNotePresent();  // a frame the guest asked for and is about to get: the audio clock may start now
  // Logs, once, why the GPU stopped if an earlier submission faulted.
  ReportDeviceLost(s.device.get());
  const PresentImage *guest_image = image;  // before diag/poison/movie/checker overrides
  PresentImage diag_image;
  if (image && DiagTextureImageLocked(diag_image))
    image = &diag_image;
  ApplyVsync(s);
#if defined(PLUME_DEKO3D)
  // tw2de (2026-11-07, tw2de_test_output_1080p): the window at the output's size (1920x1080 docked).
  if (IsDeko3D()) {
    static bool applied_1080p = false;
    if (Output1080p() != applied_1080p) {
      applied_1080p = Output1080p();
      plume::Deko3DSetSwapChainSize(s.swap_chain.get(), applied_1080p ? 1920 : 1280, applied_1080p ? 1080 : 720);
      s.resize_requested.store(true, std::memory_order_release);
    }
  }
#endif
  // tw2de (2026-12-16): an Android surface that came back after the activity was recreated is a different window. The
  // swapchain has to hear about it before needsResize asks the old one for a size.
  g_present_tally.calls.fetch_add(1, std::memory_order_relaxed);
  {
    plume::RenderWindow current_window = {};
    if (renut::gpu::GetNativeRenderWindow(current_window)) {
      // RenderWindow is a pointer on Android, a {Display*, Window} struct on
      // Linux: tally its first word either way.
      uintptr_t current_bits = 0, swapchain_bits = 0;
      std::memcpy(&current_bits, &current_window, sizeof(current_bits));
      const plume::RenderWindow swapchain_window = s.swap_chain->getWindow();
      std::memcpy(&swapchain_bits, &swapchain_window, sizeof(swapchain_bits));
      g_present_tally.window_current.store(uint32_t(current_bits), std::memory_order_relaxed);
      g_present_tally.window_swapchain.store(uint32_t(swapchain_bits), std::memory_order_relaxed);
      if (current_window != s.swap_chain->getWindow()) {
        static uint32_t logged = 0;
        if (logged++ < 4)
          TW2_PortLog("present: the current window and the swapchain's differ; re-pointing the swapchain at the "
                      "current one (the swapchain rebuilds on this frame's needsResize)");
        s.swap_chain->setRenderWindow(current_window);
      }
    }
  }
  if (s.swap_chain->needsResize() || s.resize_requested.exchange(false, std::memory_order_acq_rel))
    RebuildSwapChain(s);
  PrepareGameGammaLocked(s);     // tw2de (2026-10-20, tw2de_renut_game_gamma)
  PresentImage poison_image;     // tw2de (2026-12-21): the engine's own magenta texel, to test the present quad itself
  PresentImage movie_image;      // tw2de (2026-12-21): the decoded picture in a texture of our own, when asked
  PresentImage checker_image;    // tw2de (2026-12-21): a picture of our own, when the flag file asks for one
  if (PoisonImageLocked(s, poison_image)) {
    image = &poison_image;
    static std::atomic<unsigned> said_poison{0};
    if (said_poison.fetch_add(1, std::memory_order_relaxed) < 4)
      TW2_PortLog("present poison: the presented image is the engine's own magenta texel");
  } else if (MovieImageLocked(s, movie_image)) {
    image = &movie_image;
    static std::atomic<unsigned> said_movie{0};
    if (said_movie.fetch_add(1, std::memory_order_relaxed) < 4)
      TW2_PortLog("present movie: the presented image is our own texture of the decoded picture");
  } else if (CheckerImageLocked(s, checker_image)) {
    image = &checker_image;
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
      char line[200];
      std::snprintf(line, sizeof(line), "present checker: override applied, the scan-out gets our texture %p descriptor %u",
                    static_cast<void *>(checker_image.texture), checker_image.descriptor);
      TW2_PortLog(line);
    }
  } else {
    static std::atomic<unsigned> said_no{0};
    if (said_no.fetch_add(1, std::memory_order_relaxed) < 4) {
      char line[200];
      std::snprintf(line, sizeof(line), "present checker: NOT applied (flag file tw2-present-checker.txt, game image %s)",
                    image != nullptr ? "present" : "null");
      TW2_PortLog(line);
    }
  }
  ServeCaptureLocked(s, image);  // tw2de: test captures (tw2de_renut_capture.h)
  FrameContentRecordLocked(s, guest_image);  // safe measurement of the guest image (not overrides)
  if (s.swap_framebuffers.empty()) {
    // Minimized or failed resize: keep the frame ring moving without a present.
    // tw2de (2026-12-22): and ask for a rebuild, at most twice a second. This path used to return without asking for
    // one, so a list that was emptied by a failed rebuild stayed empty for the rest of the run and the screen never
    // updated again (the 57277d9 run: scan-out frozen at 675, 537 presents dropped, the game still drawing).
    // tw2de (2026-12-22): only when the swapchain still has images. With none it has no window (the app is
    // backgrounded and the surface destroyed), a rebuild cannot succeed, and asking for one every half second just
    // spun: the cfcc677 log ends with acquire failed climbing 11, 22, 41, 62 and the scan-out stuck at 1740 while the
    // app sat in the background. A new surface re-points the swapchain and rebuilds on its own.
    static std::atomic<int64_t> asked_ms{0};
    const int64_t now_ms = PresentTallyMs();
    int64_t last_ms = asked_ms.load(std::memory_order_relaxed);
    if (!s.swap_chain->isEmpty() && now_ms - last_ms >= 500 &&
        asked_ms.compare_exchange_strong(last_ms, now_ms, std::memory_order_relaxed))
      s.resize_requested.store(true, std::memory_order_release);
    g_present_tally.no_framebuffers.fetch_add(1, std::memory_order_relaxed);
    PresentTallyLogLocked(s.swap_chain.get());
    if (s.list_open)
      detail::SubmitAndAdvance(s, nullptr, nullptr);
    return;
  }

  // work693-move2 (held-present skip, default ON, escape
  // tw2-no-held-present-skip.txt, read once at launch like the other
  // present escapes): a held swap (draw.cpp held_last_good: light
  // class-hold streak capped at 4, incomplete-hold capped at 15/3)
  // re-presents the image already on screen, yet PresentLocked still
  // paid acquire + a full Lanczos scan-out (1920x898) + present for it
  // -- ~31% of gameplay swaps in the 687 cadence. The compositor keeps
  // showing the last presented buffer, so when the held image is the
  // one last really presented (same texture/descriptor/gamma/size, no
  // diag/poison/movie/checker/magenta/split override, no self-test
  // clear, and the record not invalidated by a rebuild/override/refusal
  // since), submit the light frame's own list and advance the ring
  // exactly as the contained/no-framebuffer paths do, and skip only
  // acquire/scan-out/present: no surface image is acquired, so none is
  // owed back, and no present semaphore is signalled or retired. Guest
  // callbacks, fences and the vblank pump (Choreographer, not
  // present-driven) are untouched; capture/frame-content already ran
  // above. Compile-notice/achievement overlays wait for the next real
  // present (<=4 light holds, <=15 incomplete holds). The held texture
  // is not re-read after the light draws recorded ahead of the
  // scan-out, so the screen keeps the clean heavy buffer. Any mismatch
  // falls through to the full path.
  static const bool no_held_skip = TW2_FlagFilePresent("tw2-no-held-present-skip.txt");
  const uint32_t held_dims[6] = {image ? image->width : 0, image ? image->height : 0,
                                 image ? image->source_width : 0, image ? image->source_height : 0,
                                 s.swap_chain->getWidth(), s.swap_chain->getHeight()};
  if (!no_held_skip && image && image->held_last_good && image->texture &&
      image == guest_image && !s.swap_framebuffers.empty() &&
      image->texture == g_last_presented_texture &&
      image->descriptor == g_last_presented_descriptor &&
      image->gamma == g_last_presented_gamma &&
      std::memcmp(held_dims, g_last_presented_dims, sizeof(held_dims)) == 0 &&
      !TW2_FlagFilePresent("tw2-magenta.flag") &&
      !TW2_FlagFilePresent("tw2-present-split.txt") &&
      g_selftest_clear.load(std::memory_order_relaxed) == 0) {
    const uint64_t held_skips =
        g_present_tally.held_skips.fetch_add(1, std::memory_order_relaxed) + 1;
    if (held_skips == 1 || held_skips % 300 == 0) {
      char line[192];
      std::snprintf(line, sizeof(line),
                    "[held-present-skip] %llu held light swaps kept the presented buffer "
                    "(no acquire/scan-out/present; escape tw2-no-held-present-skip.txt)",
                    (unsigned long long)held_skips);
      TW2_PortLog(line);
    }
    PresentTallyLogLocked(s.swap_chain.get());
    if (s.list_open)
      detail::SubmitAndAdvance(s, nullptr, nullptr);
    return;
  }

  // work697-move (audit warning #2; corrects the work695 acquire-slot
  // shape): open the command list BEFORE selecting/acquiring the
  // swapchain image. The 695 slice picked the next slot's semaphore on
  // a no-draw swap (deferred advance pending, no list open) but still
  // acquired before EnsureCommandListLocked, so if Ensure then failed
  // (not host-ready / shutting down) PresentLocked returned holding an
  // acquired image it never presents and a signalled semaphore nobody
  // waits on -- repeats drain the image pool into bounded-acquire
  // timeouts -- and the next slot's semaphore was re-signalled before
  // that slot's fence wait, moving the pending-wait binary-semaphore
  // hazard instead of closing it. Ensuring first completes the advance
  // (fence wait included, now before any image is held), so s.frame
  // names the slot the scan-out records into and its semaphore is the
  // right one by construction; the no-cmdlist return below then
  // happens before any acquire, so nothing leaks. When draws already
  // opened the list (the gameplay path) Ensure is a no-op and this
  // changes nothing. Escape tw2-no-ensure-before-acquire.txt restores
  // the exact 97cde99 order (695 slot pick, acquire, Ensure after).
  static const bool no_ensure_before_acquire =
      TW2_FlagFilePresent("tw2-no-ensure-before-acquire.txt");
  if (!no_ensure_before_acquire) {
    const bool list_was_open = s.list_open;
    if (!Video::EnsureCommandListLocked()) {
      g_present_tally.no_cmdlist.fetch_add(1, std::memory_order_relaxed);
      static std::atomic<unsigned> said_no_cmdlist{0};
      if (said_no_cmdlist.fetch_add(1, std::memory_order_relaxed) < 4)
        TW2_PortLog("[ensure-before-acquire] no command list before acquire; "
                    "frame dropped without acquiring (no image/semaphore leak; "
                    "escape tw2-no-ensure-before-acquire.txt)");
      PresentTallyLogLocked(s.swap_chain.get());
      return;
    }
    if (!list_was_open) {
      static std::atomic<uint64_t> ensured_before_acquire{0};
      const uint64_t ensured =
          ensured_before_acquire.fetch_add(1, std::memory_order_relaxed) + 1;
      if (ensured == 1 || ensured % 300 == 0) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "[ensure-before-acquire] %llu no-draw swaps completed the slot "
                      "advance before acquire (escape tw2-no-ensure-before-acquire.txt)",
                      (unsigned long long)ensured);
        TW2_PortLog(line);
      }
    }
  }

  namespace ft = tw2de::frame_timing;  // tw2de (2026-11-05): the stages against the refresh (frame_timing.h)
  const uint64_t timed_swap = ft::Presenting();
  ft::Mark(timed_swap, ft::kAcquireBegin);
  if (ft::On())
    ft::NoteWaitedBeforeAcquire(timed_swap, render_thread::WaitedMsThisFrame());
  // work695-move: with a deferred advance still pending and no list open
  // (a no-draw swap), s.frame still names the slot just submitted, whose
  // acquire semaphore that submit is waiting on; EnsureCommandListLocked
  // below completes the advance and the scan-out records into the NEXT
  // slot. Acquiring on the old slot's semaphore re-signals a binary
  // semaphore whose wait may not have executed yet (Vulkan forbids a
  // pending semaphore here), and the submit then waits it from the other
  // slot. Take the semaphore of the slot the scan-out will record into.
  // After a rebuild below, WaitAllSubmitted has completed the advance, so
  // s.frame is that slot and the re-read there is already right. Escape
  // tw2-no-acquire-slot-fix.txt restores s.frame exactly.
  // work697-move: with Ensure-before-acquire above (the default) the list
  // is already open here, so this pick always lands on s.frame -- the
  // correct slot by construction -- and the next-slot arm only runs
  // under tw2-no-ensure-before-acquire.txt, reproducing 97cde99 exactly.
  // tw2-no-acquire-slot-fix.txt alone no longer reintroduces the wrong
  // slot; it only matters combined with that escape.
  static const bool no_acquire_slot_fix = TW2_FlagFilePresent("tw2-no-acquire-slot-fix.txt");
  const uint32_t acquire_slot =
      !no_acquire_slot_fix && s.advance_pending && !s.list_open
          ? (s.frame + 1) % kFramesInFlight
          : s.frame;
  plume::RenderCommandSemaphore *acquire = s.acquire_semaphores[acquire_slot].get();
#if defined(PLUME_DEKO3D)
  // tw2de (2026-11-05, sixth round): a fence before the acquire and one after it, the display's real changes
  // (frame_timing::NoteAcquire). Only with tw2de_diag_vsync_timing.
  const bool seen_probe = ft::On() && IsDeko3D();
  plume::Deko3DFenceCopy seen_before;
  if (seen_probe)
    seen_before = plume::Deko3DSignalNow(s.device.get());
#endif
  uint32_t image_index = 0;
  auto acquire_image = [&] {
    render_thread::WaitScope wait;
    return s.swap_chain->acquireTexture(acquire, &image_index);
  };
  if (!acquire_image()) {
    if (detail::Contained()) {  // 599: the acquire itself saw the loss; no rebuild/retry
      g_present_tally.acquire_failed.fetch_add(1, std::memory_order_relaxed);
      PresentTallyLogLocked(s.swap_chain.get());
      if (s.list_open)
        detail::SubmitAndAdvance(s, nullptr, nullptr);
      return;
    }
    RebuildSwapChain(s);
    acquire = s.acquire_semaphores[s.frame].get();
    // work697-move: the rebuild submitted the open list and completed the
    // advance, so no list is open for the scan-out now. Ensure again
    // BEFORE the retry acquire (default path), so a no-cmdlist failure
    // here also returns holding no acquired image; s.frame does not move
    // (the advance already completed), so the semaphore re-read above
    // stays the recording slot's. Under the escape the old order stands:
    // retry acquire first, Ensure after it below.
    if (!no_ensure_before_acquire && !s.swap_framebuffers.empty() &&
        !Video::EnsureCommandListLocked()) {
      g_present_tally.no_cmdlist.fetch_add(1, std::memory_order_relaxed);
      PresentTallyLogLocked(s.swap_chain.get());
      return;
    }
    if (s.swap_framebuffers.empty() || !acquire_image()) {
      g_present_tally.acquire_failed.fetch_add(1, std::memory_order_relaxed);
      // 592: the acquire is bounded now (renut_plume/plume_vulkan.cpp:2997, 500 ms), so reaching this line twice in a
      // row means the swapchain had no image for half a second - not that the call refused at once. The frame is
      // dropped rather than waited for, and the render thread goes on to the items behind it, which is what lets the
      // guest's callbacks and their fences move again. Capped: the first four, then every three hundredth.
      {
        const uint64_t dropped = g_present_tally.acquire_failed.load(std::memory_order_relaxed);
        if (dropped <= 4 || (dropped % 300) == 0) {
          char line[220];
          std::snprintf(line, sizeof(line),
                        "present: no image from the swapchain within 500 ms (bounded acquire), twice running; the "
                        "frame is dropped, not waited for (%llu dropped this way)",
                        static_cast<unsigned long long>(dropped));
          TW2_PortLog(line);
        }
      }
      PresentTallyLogLocked(s.swap_chain.get());
      if (s.list_open)
        detail::SubmitAndAdvance(s, nullptr, nullptr);
      return;
    }
  }

  ft::Mark(timed_swap, ft::kAcquired);
#if defined(PLUME_DEKO3D)
  if (seen_probe)
    ft::NoteAcquire(timed_swap, image_index, seen_before, plume::Deko3DSignalNow(s.device.get()));
#endif
  // work697-move: default path already ensured before acquiring (and
  // again before the rebuild retry), so the list is open here; only the
  // escape path still ensures after the acquire, exactly as 97cde99 did
  // (including its leak on failure -- that is what the escape isolates).
  if (no_ensure_before_acquire && !Video::EnsureCommandListLocked()) {
    g_present_tally.no_cmdlist.fetch_add(1, std::memory_order_relaxed);
    PresentTallyLogLocked(s.swap_chain.get());
    return;
  }
  static const uint32_t kProfileLabel = gpu_profile::Label("present");
  gpu_profile::Mark(s, kProfileLabel);
  if (image_index >= s.swap_framebuffers.size()) {
    // tw2de (2026-12-22): the swapchain handed back an image the port has no framebuffer for (a rebuild kept the old
    // ones, or the image count changed under it). Rebuild for the next frame rather than index past the end.
    static std::atomic<unsigned> said_index{0};
    if (said_index.fetch_add(1, std::memory_order_relaxed) < 4) {
      char line[200];
      std::snprintf(line, sizeof(line), "present: image %u of %zu framebuffers; rebuilding the swapchain",
                    image_index, s.swap_framebuffers.size());
      TW2_PortLog(line);
    }
    s.resize_requested.store(true, std::memory_order_release);
    if (s.list_open)
      detail::SubmitAndAdvance(s, nullptr, nullptr);
    return;
  }
  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderTexture *back = s.swap_chain->getTexture(image_index);
  plume::RenderFramebuffer *back_fb = s.swap_framebuffers[image_index].get();
  const uint32_t out_w = s.swap_chain->getWidth();
  const uint32_t out_h = s.swap_chain->getHeight();
  g_last_output_size.store(uint64_t(out_w) << 32 | out_h, std::memory_order_relaxed);  // tw2de (2026-10-22)
#if defined(__SWITCH__)
  {
    static const int32_t dump_at = REXCVAR_GET(tw2de_diag_dump_threads_at);
    static auto first = std::chrono::steady_clock::now();
    static int dumps = 0;
    if (dump_at > 0 && dumps < 4 &&
        std::chrono::steady_clock::now() - first >= std::chrono::seconds(dump_at + 10 * dumps)) {
      ++dumps;
      RexStallDumpNote("tw2de_diag_dump_threads_at");
    }
  }
  {
    // tw2de (2026-11-07): the Status Monitor overlay's "Viewport": the presented size (was 1280x720 always).
    static uint64_t reported = 0;
    const uint64_t size = uint64_t(out_w) << 32 | out_h;
    if (size != reported) {
      reported = size;
      RexSwitchPerfResolution(out_w, out_h);
    }
  }
#endif

  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(back, plume::RenderTextureLayout::COLOR_WRITE));
  cmd->setFramebuffer(back_fb);
  const bool scan_out = image && image->texture && image->descriptor != kInvalidDescriptor;
  g_present_tally.out_w.store(out_w, std::memory_order_relaxed);
  g_present_tally.out_h.store(out_h, std::memory_order_relaxed);
  if (scan_out) {
    g_present_tally.scan_out.fetch_add(1, std::memory_order_relaxed);
    g_present_tally.image_w.store(image->width, std::memory_order_relaxed);
    g_present_tally.image_h.store(image->height, std::memory_order_relaxed);
    g_present_tally.source_w.store(image->source_width, std::memory_order_relaxed);
    g_present_tally.source_h.store(image->source_height, std::memory_order_relaxed);
  }
  // Letterbox bars (and the whole output when there is no guest image). tw2de (2026-10-19, GPU): not when the
  // frame covers the whole output, where the scan-out writes every pixel the clear would.
  // mandate1231e: that saving was backwards on a tile GPU. Skipping
  // the clear made the pass begin loadOp LOAD, pulling the whole
  // swapchain (1920x898, ~6.9 MB pre-UBWC) into GMEM for the scan-out
  // to overwrite; the deferred clear rides the begin as loadOp
  // CLEAR, which costs no load. So clear always (escape
  // tw2-no-present-clear-load.txt restores the old gate). Where the
  // scan-out blends or discards, black replaces the acquired image's
  // undefined/stale content -- deterministic, and what the letterbox
  // path already showed.
  bool covers = false;
  if (scan_out) {
    const FrameFit fit = FitFrame(out_w, out_h, image->source_width ? image->source_width : image->width,
                                  image->source_height ? image->source_height : image->height);
    covers = fit.viewport.x <= 0.0f && fit.viewport.y <= 0.0f && fit.viewport.x + fit.viewport.width >= float(out_w) &&
             fit.viewport.y + fit.viewport.height >= float(out_h);
  }
  static const bool present_clear = !TW2_FlagFilePresent("tw2-no-present-clear-load.txt");
  if (!covers || present_clear) {
    // tw2de (2026-12-10): the graphics self-test paints its frames instead of clearing them black, so the test is
    // something he can see on screen and not only a line in the log. 0 is the normal path and stays black.
    const uint32_t selftest = g_selftest_clear.load(std::memory_order_relaxed);
    if (selftest != 0) {
      cmd->clearColor(0, plume::RenderColor(float((selftest >> 24) & 0xFFu) / 255.0f,
                                            float((selftest >> 16) & 0xFFu) / 255.0f,
                                            float((selftest >> 8) & 0xFFu) / 255.0f,
                                            float(selftest & 0xFFu) / 255.0f));
    } else {
      cmd->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
    }
    // tw2de (2026-12-30, log audit): printed after the clear is recorded, and as the request it is - the pass
    // begin (and whether it becomes loadOp CLEAR) is plume's decision, and the merge/deferred-clear path can change
    // it, so the old wording stated an outcome nobody had checked.
    if (covers) {
      static std::atomic<uint64_t> clear_loads{0};
      const uint64_t n = clear_loads.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n == 1 || (n % 10000) == 0)
        TW2_PortLog(("[present-clear] " + std::to_string(n) +
                     " full-cover presents asked the pass begin for loadOp CLEAR instead of LOAD swapchain")
                        .c_str());
    }
  }

  // tw2de (2026-12-20): the one test that splits the black screen in two.
  //
  // Magenta here, and not the guest's frame, so a single run answers a question no log can: does anything this port
  // draws reach the display? If he sees magenta, the swapchain, the surface, the alpha and the display chain are all
  // fine and the fault is in what the game draws. If he still sees black, the fault is the display chain itself and
  // nothing about the game's draws matters yet. It runs only when a file named tw2-magenta.flag is beside default.xex
  // or in Download, the same way tw2-frame-readback.flag works, so the build is not a one-shot.
  const bool magenta_scan_out = TW2_FlagFilePresent("tw2-magenta.flag");
  // tw2de (2026-12-21): both answers in one picture, because a black screen from inside the log cannot say which half
  // of the present path failed. The back buffer is cleared magenta (no pipeline, no descriptor, no shader) and the
  // scan-out is then drawn into its top-left quarter. Magenta around a black quarter: the clear and the display chain
  // work and the scan-out's draw writes nothing. The picture in the quarter: all of it works, and the black is
  // somewhere else. Black everywhere: the display chain itself, and no draw of ours matters yet.
  const bool split_scan_out = TW2_FlagFilePresent("tw2-present-split.txt");
  if (split_scan_out) {
    static bool told = false;
    if (!told) {
      told = true;
      TW2_PortLog("present split: the back buffer is cleared magenta and the scan-out drawn into its top-left quarter. "
                  "Magenta around a black quarter = the draw writes nothing; the picture in the quarter = all of it "
                  "works; black everywhere = the display chain itself.");
    }
    cmd->clearColor(0, plume::RenderColor(1.0f, 0.0f, 1.0f, 1.0f));
  } else if (magenta_scan_out) {
    static bool told = false;
    if (!told) {
      told = true;
      TW2_PortLog("[magenta] tw2-magenta.flag found: the swapchain is cleared magenta and the guest frame is not "
                  "scanned out. Magenta on screen = the display chain works; black = it does not.");
    }
    cmd->clearColor(0, plume::RenderColor(1.0f, 0.0f, 1.0f, 1.0f));
  } else if (scan_out) {
    RecordScanOut(s, *image, out_w, out_h);
  }
  if (split_scan_out && scan_out)
    RecordScanOut(s, *image, out_w > 1 ? out_w / 2 : 1, out_h > 1 ? out_h / 2 : 1);
  // tw2de (2026-10-23): the picture's top left on the output, for the achievement popup.
  int32_t picture_x = 0, picture_y = 0;
  if (scan_out) {
    const FrameFit fit = FitFrame(out_w, out_h, image->source_width ? image->source_width : image->width,
                                  image->source_height ? image->source_height : image->height);
    picture_x = int32_t(std::lround(fit.viewport.x));
    picture_y = int32_t(std::lround(fit.viewport.y));
  }

  cmd->setViewports(plume::RenderViewport(0.0f, 0.0f, float(out_w), float(out_h)));
  cmd->setScissors(plume::RenderRect(0, 0, int32_t(out_w), int32_t(out_h)));
  // tw2de (2026-10-22): "Compiling shaders...", over everything (the GPU's own draw: compile_notice.h).
  const bool notice = compile_notice::DrawLocked(s, cmd, out_w, out_h);
  // tw2de (2026-10-23): "Achievement unlocked", at the picture's top left (below the notice when it is up).
  achievement_popup::DrawLocked(s, cmd, out_w, out_h, picture_x, picture_y, compile_notice::BottomLocked());

  cmd->setFramebuffer(nullptr);
  cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                plume::RenderTextureBarrier(back, plume::RenderTextureLayout::PRESENT));

  // BT2: never index or deref a missing/null present semaphore (a kept-old
  // rebuild can leave the vectors different lengths; a retired semaphore's
  // replacement can fail to be created). Recreate on the spot; if even that
  // fails, submit and present without the semaphore rather than crash in
  // plume -- allocation failure at this point means a dying process anyway.
  plume::RenderCommandSemaphore *present_semaphore = nullptr;
  if (image_index < s.present_semaphores.size()) {
    if (!s.present_semaphores[image_index])
      s.present_semaphores[image_index] = s.device->createCommandSemaphore();
    present_semaphore = s.present_semaphores[image_index].get();
  }
  // Build 639 (movement pacing): enqueue the present as soon as the scan-out
  // list is submitted, BEFORE AdvanceSlotLocked waits the previous frame's
  // fence. That wait used to sit between submit and vkQueuePresentKHR, so a
  // GPU-bound frame's present reached the display queue up to a whole GPU
  // frame late and could miss the refresh its buffer was ready for
  // (repeat-then-step). The wait itself is unchanged and still runs in this
  // item, before any next-frame recording; only the enqueue moves earlier.
  // Escape tw2-no-present-early.txt restores the old order exactly.
  static const bool present_early = !TW2_FlagFilePresent("tw2-no-present-early.txt");
  static std::atomic<unsigned> said_early{0};
  if (present_early)
    detail::SubmitCurrentLocked(s, acquire, present_semaphore);
  else
    detail::SubmitAndAdvance(s, acquire, present_semaphore);
  // tw2de (2026-12-30, log audit): this line moved after the submit it describes. It used to print before
  // SubmitCurrentLocked/SubmitAndAdvance ran, so a submit that then failed still left "enqueued" in the log.
  if (present_early && said_early.fetch_add(1, std::memory_order_relaxed) == 0)
    TW2_PortLog("[present-early] present submitted before the previous frame's fence wait "
                "(escape tw2-no-present-early.txt)");
  ft::Mark(timed_swap, ft::kSubmitted);
  plume::RenderCommandSemaphore *waits[] = {present_semaphore};
  bool presented;
  {
    // With vsync the present can hold until the display takes a frame.
    render_thread::WaitScope wait;
    presented = s.swap_chain->present(image_index, present_semaphore ? waits : nullptr,
                                      present_semaphore ? 1 : 0);
  }
  // tw2de (2026-12-30, log audit): the bt2 line now prints after the present, and says what the present returned
  // rather than assuming it succeeded.
  if (!present_semaphore) {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
      char line[192];
      std::snprintf(line, sizeof(line),
                    "[bt2] no present semaphore for this image; submitted and presented without one "
                    "(present returned %s)",
                    presented ? "true" : "false");
      TW2_PortLog(line);
    }
  }
  if (present_early)
    detail::AdvanceSlotLocked(s);
  ft::Mark(timed_swap, ft::kPresented);
  g_present_tally.image_index.store(image_index, std::memory_order_relaxed);
  if (presented) {
    // work693-move2: remember what is actually on screen for the
    // held-present skip above -- only a real, successful guest scan-out
    // with no magenta/split/self-test paint over it. Any other presented
    // picture (diag/poison/movie/checker override, magenta, split)
    // invalidates the record instead of leaving it stale.
    if (image && image == guest_image && scan_out && !magenta_scan_out && !split_scan_out &&
        g_selftest_clear.load(std::memory_order_relaxed) == 0) {
      g_last_presented_texture = image->texture;
      g_last_presented_descriptor = image->descriptor;
      g_last_presented_gamma = image->gamma;
      std::memcpy(g_last_presented_dims, held_dims, sizeof(held_dims));
    } else {
      InvalidateLastPresented();
    }
    g_present_tally.presented_true.fetch_add(1, std::memory_order_relaxed);
  } else {
    InvalidateLastPresented();  // work693-move2: refused present + rebuild requested; screen state unknown
    const uint64_t refusals = g_present_tally.presented_false.fetch_add(1, std::memory_order_relaxed) + 1;
    if (refusals == 1 || refusals % 300 == 0)
      TW2_PortLog("present: the swapchain refused the frame (present returned false); a swapchain rebuild is requested "
                  "for the next frame");
  }
  PresentTallyLogLocked(s.swap_chain.get());
  compile_notice::NotePresentedLocked(s, presented ? image_index : UINT32_MAX, notice);
  if (!presented && !detail::Contained()) {  // 599: a loss seen by present retires nothing
    // BT2: retire this image's present semaphore before it can be signalled
    // again (see g_retired_present_semaphores); the rebuild requested below
    // destroys the retired one after WaitAllSubmitted, and a kept-old
    // rebuild restores the fresh replacement, never the possibly-signalled
    // original.
    if (image_index < s.present_semaphores.size() && s.present_semaphores[image_index]) {
      g_retired_present_semaphores.push_back(std::move(s.present_semaphores[image_index]));
      s.present_semaphores[image_index] = s.device->createCommandSemaphore();
    }
    s.resize_requested.store(true, std::memory_order_release);
  }
}

} // namespace

namespace {


int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

} // namespace

// tw2de (2026-10-19, latency batch 3): the fences of the last guest presents' frames, as copies (the slot's fence is
// re-armed two frames later), for the display thread (renut_engine/display_sync.cpp) to test without waiting. Its own
// mutex: the render thread holds State().mutex for whole frames.
namespace {
constexpr uint32_t kPresentFences = 8;
struct PresentFence {
  uint64_t index = 0;
#if defined(PLUME_DEKO3D)
  plume::Deko3DFenceCopy fence;
#endif
};
std::mutex g_present_fence_mutex;
PresentFence g_present_fences[kPresentFences];
std::atomic<uint64_t> g_present_count{0};
} // namespace

void Video::SetSelfTestClear(uint32_t rgba) {
  g_selftest_clear.store(rgba, std::memory_order_relaxed);
}

uint64_t Video::PresentCount() {
  return g_present_count.load(std::memory_order_acquire);
}

int Video::PresentDone(uint64_t index) {
#if defined(PLUME_DEKO3D)
  if (!index || index > g_present_count.load(std::memory_order_acquire))
    return -1;
  plume::Deko3DFenceCopy fence;
  {
    // Copied out: the test (an ioctl) runs without the mutex the render thread takes at every present.
    std::lock_guard lock(g_present_fence_mutex);
    const PresentFence &p = g_present_fences[index % kPresentFences];
    if (p.index != index)
      return 1;  // older than the ring: long finished (two frames in flight)
    fence = p.fence;
  }
  return plume::Deko3DFenceCopyDone(fence) ? 1 : 0;
#else
  (void)index;
  return -1;
#endif
}

void Video::NoteGameGamma(const uint8_t *ramp) {
  if (!ramp || !GameGammaEnabled())
    return;
  std::array<uint16_t, 768> r;
  for (uint32_t i = 0; i < 768; ++i)
    r[i] = uint16_t(((uint32_t(ramp[i * 2]) << 8 | ramp[i * 2 + 1]) >> 6) & 0x3FF);
  std::lock_guard lock(g_gamma.mutex);
  if (r != g_gamma.ramp || !g_gamma.version) {
    g_gamma.ramp = r;
    ++g_gamma.version;
  }
}

void Video::Present(const PresentImage *image) {
  // tw2de (2026-12-28, build 632): with no window the renderer drew into a destroyed surface for 41 minutes. Park
  // here, before the state lock, while the surface is gone: the guest's own threads keep running, so nothing the
  // game does depends on this thread, and the wait is released on surface created/changed and by a ceiling of two
  // seconds, so a missed signal costs one wait and never a frozen app. Escape tw2-present-no-wait.txt restores the
  // old behaviour exactly.
  {
    static const bool no_wait = TW2_FlagFilePresent("tw2-present-no-wait.txt");
    if (!no_wait)
      TW2_WindowPark(2000);
  }
  // tw2de (2026-12-28, build 648): write the shader store while the game is running, not only at a clean exit that a
  // phone session never reaches. Render thread, once a present, a no-op unless requested or two minutes have passed.
  TW2_MaybeSaveShaderCache();
  auto &s = State();
  // Batch 7 (audit I): the silent returns are capped-logged with a tally (first, then
  // every 600th), so host-not-ready is separable from guest-silent in the digest.
  if (s.shutting_down.load(std::memory_order_acquire)) {
    const uint64_t n = g_present_tally.dropped_shutting_down.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || n % 600 == 0) {
      char line[160];
      std::snprintf(line, sizeof(line), "present dropped: shutting down (dropped %llu so far)",
                    static_cast<unsigned long long>(n));
      TW2_PortLog(line);
    }
    return;
  }
  std::lock_guard lock(s.mutex);
  tw2de::frame_timing::Mark(tw2de::frame_timing::Presenting(), tw2de::frame_timing::kPresentLocked);
  if (!s.host_ready || s.shutting_down.load(std::memory_order_acquire)) {
    if (s.shutting_down.load(std::memory_order_acquire)) {
      g_present_tally.dropped_shutting_down.fetch_add(1, std::memory_order_relaxed);
    } else {
      const uint64_t n = g_present_tally.dropped_not_ready.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n == 1 || n % 600 == 0) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "present dropped: host not ready (dropped %llu so far; guest is presenting, "
                      "the device/swapchain is not up yet)",
                      static_cast<unsigned long long>(n));
        TW2_PortLog(line);
      }
    }
    return;
  }
  PresentLocked(s, image);
  s.last_guest_present_ms.store(NowMs(), std::memory_order_release);
  detail::LatencyTrimLocked(s);  // tw2de (2026-10-20, input latency, tw2de_deko3d_latency_trim)
  {
    // The frame just submitted: the slot before the one SubmitAndAdvance moved to.
    std::lock_guard fence_lock(g_present_fence_mutex);
    const uint64_t index = g_present_count.load(std::memory_order_relaxed) + 1;
    PresentFence &p = g_present_fences[index % kPresentFences];
    p.index = index;
#if defined(PLUME_DEKO3D)
    p.fence = plume::Deko3DCopyFence(s.fences[(s.frame + kFramesInFlight - 1) % kFramesInFlight].get());
#endif
    g_present_count.store(index, std::memory_order_release);
  }
}

// tw2de (2026-11-05, tw2de_diag_vsync_timing): waits until the GPU has finished the frame of the 'index'-th
// present; false when that is not known (too old for the ring, no fence copies, the queue failed).
bool Video::WaitPresentDone(uint64_t index) {
#if defined(PLUME_DEKO3D)
  if (!index || index > g_present_count.load(std::memory_order_acquire))
    return false;
  plume::Deko3DFenceCopy fence;
  {
    std::lock_guard lock(g_present_fence_mutex);
    const PresentFence &p = g_present_fences[index % kPresentFences];
    if (p.index != index)
      return false;
    fence = p.fence;
  }
  return plume::Deko3DFenceCopyWait(fence, State().device.get());
#else
  (void)index;
  return false;
#endif
}

bool Video::LastOutputSize(uint32_t &width, uint32_t &height) {
  const uint64_t v = g_last_output_size.load(std::memory_order_relaxed);
  width = uint32_t(v >> 32);
  height = uint32_t(v);
  return width && height;
}

bool CaptureFrame(rex::ui::RawImage &out, int timeout_ms) {
  FrameCapture &c = g_capture;
  std::unique_lock lock(c.mutex);
  const uint64_t ticket = c.requested.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (!c.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return c.served >= ticket; }) || !c.ok)
    return false;
  out = c.image;
  return true;
}

} // namespace renut::gpu
