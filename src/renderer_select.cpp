#include "renderer_select.h"

#include <android/log.h>
#include <sys/system_properties.h>

#include <chrono>
#include <cstdio>
#include <cstring>

#include "renut_window.h"
#include "tw2_graphics_selftest.h"
#include "tw2_frame_capture.h"
#include "vk_renderer.h"

#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
#include "renut_engine/gpu/backend/video.h"
#include "tw2_log.h"
using renut::gpu::Video;
#endif

#define LOG_TAG "TW2Render"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

bool g_renut = false;
// Why the tw2de path did not take over, when it was asked for and failed. Shown
// in the on-screen status report so a black screen is not the only evidence.
std::string g_renut_error;
uint64_t g_last_present = 0;
std::chrono::steady_clock::time_point g_last_sample;
int g_fps = 0;

// tw2de (2026-12-07): the side-by-side test build defaults to the tw2de path,
// because that is the thing being tested. The property is still honoured, but
// now as an opt-out: "legacy" runs v38's renderer instead. Without this default
// the build would silently run the old path and prove nothing.
bool RenutRequested() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  char value[PROP_VALUE_MAX] = {0};
  const int len = __system_property_get("debug.tw2.renderer", value);
  return !(len > 0 && std::strcmp(value, "legacy") == 0);
#else
  return false;
#endif
}

}  // namespace

#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
// The engine's own counters (renut_engine/gpu/d3d/hooks/draw.cpp, device.cpp). They are plain globals at global
// scope, so these externs must sit at global scope too: inside namespace RendererSelect they name a different
// symbol (RendererSelect::g_tw2de_hook_counts) and the link fails the moment GetRenutStats is kept.
extern std::atomic<uint64_t> g_tw2de_hook_counts[6];
extern std::atomic<uint64_t> g_tw2de_draws;
#endif

namespace RendererSelect {

bool RenutAvailable() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  return true;
#else
  return false;
#endif
}

// tw2de (2026-12-09): asked by src/rex_boot.cpp, which must know whether the guest's
// Direct3D calls have a renderer to land in before it starts the guest at all.
bool RenutDeviceReady() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  return g_renut && Video::HostReady();
#else
  return false;
#endif
}

bool GetRenutStats(RenutStats& out) {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  if (!g_renut) return false;
  // [0] draws seen at the hooks, [3] clears and resolves seen at them.
  out.draws = g_tw2de_hook_counts[0].load(std::memory_order_relaxed);
  out.clears = g_tw2de_hook_counts[3].load(std::memory_order_relaxed);
  out.presents = Video::PresentCount();
  return true;
#else
  (void)out;
  return false;
#endif
}

const char* BackendName() {
  if (g_renut) return "renut";
  return g_renut_error.empty() ? "legacy" : "legacy/renut-failed";
}

void AttachWindow(ANativeWindow* window) {
  if (window == nullptr) return;
  g_renut = RenutRequested();
  LOGI("renderer: %s (renut compiled in: %d)", BackendName(), (int)RenutAvailable());
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  if (g_renut) {
    // tw2de (2026-12-11, v88): a surface can come back after the first one went away. If the device is already built,
    // this only points the swapchain at the new window; building a second device would throw away the queue the guest
    // is already sitting in.
    if (Video::HostReady()) {
      RenutWindow::Set(window);
      LOGI("renderer: re-attached to a new surface without recreating the device (presents=%llu)",
           static_cast<unsigned long long>(Video::PresentCount()));
      return;
    }
    RenutWindow::Set(window);
    // The tw2de path owns the ANativeWindow from here: CreateHostDevice makes
    // the plume device and swapchain against the current window.
    // tw2de (2026-12-07): a fault inside device creation must not take the app
    // down; it falls back to the legacy renderer with the fault on the status
    // line, which is both the diagnosis and a working screen.
    Tw2Log::Recovery rec;
    // volatile: written after the longjmp returns, so it must not live in a
    // register the jump restores.
    volatile bool faulted = false;
    Tw2Log::Arm(&rec);
    if (sigsetjmp(rec.jb, 1) == 0) {
      if (Video::CreateHostDevice()) {
        Tw2Log::Disarm();
        g_last_present = Video::PresentCount();
        g_last_sample = std::chrono::steady_clock::now();
        // The only line after this used to be the guest's, so a death inside
        // CreateHostDevice was indistinguishable from a death in the first guest
        // instructions. This line splits the two.
        LOGI("renderer: renut device created (presents=%llu)",
             static_cast<unsigned long long>(g_last_present));
        // tw2de (2026-12-22): one capture of the frame the renderer presents, a few seconds from now. It answers the
        // question a screenshot of the phone cannot: whether the frame that reaches the present carries the menu.
        Tw2FrameCapture::StartAfterDevice();
        // tw2de (2026-12-10): the "Graphics (test)" self-test. It presents a few empty frames on the
        // device the guest would draw into, so the answer to "does this phone's driver present at all"
        // stops being an unknown before the guest has drawn anything. Gated on a flag file or a system
        // property (src/tw2_graphics_selftest.cpp), read here and nowhere else: with the flag off, the
        // game's own path never runs this.
        if (TW2_GraphicsTestRequested()) {
          const uint64_t before = Video::PresentCount();
          // Green, not black: the point is that he SEES the frame on this phone's driver. The colour stays set
          // while the flag is on, so the test's frame is not overwritten by the engine's next black clear.
          Video::SetSelfTestClear(0x20C020FFu);
          for (int i = 0; i < 3; ++i) Video::Present(nullptr);
          const uint64_t after = Video::PresentCount();
          LOGI("graphics test: presents %llu -> %llu (%s), gpu %s, swapchain active %d",
               static_cast<unsigned long long>(before), static_cast<unsigned long long>(after),
               after > before ? "presented" : "NO PRESENT", GetGpuName().c_str(),
               static_cast<int>(IsSwapchainActive()));
        }
        return;
      }
      Tw2Log::Disarm();
      g_renut_error = "device create failed";
      Video::BeginShutdown();
    } else {
      faulted = true;
      Tw2Log::Disarm();
      g_renut_error = std::string("device fault: ") + rec.report;
      LOGI("renderer: renut device creation faulted: %s", rec.report);
    }
    // tw2de (2026-12-07): the engine deliberately has no silent fallback, and
    // that is right for a build whose whole purpose is to exercise it - but a
    // black screen tells nobody why. Shut the half-built device down, remember
    // the failure for the status report, and run v38's renderer instead.
    LOGI("renderer: renut device creation failed; falling back to legacy");
    if (faulted) {
      // BeginShutdown would block on the mutex the fault left locked.
      Video::AbandonDevice();
    } else {
      g_renut_error = "device create failed";
      Video::BeginShutdown();
    }
    g_renut = false;
  }
#endif
  LOGI("renderer: attaching the legacy renderer");
  VkRenderer::AttachWindow(window);
  LOGI("renderer: legacy attach returned");
}

void DetachWindow() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  if (g_renut) {
    Video::BeginShutdown();
    return;
  }
#endif
  VkRenderer::DetachWindow();
}

std::string GetGpuName() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  if (g_renut) return Video::HostReady() ? "renut/plume" : "renut/init";
#endif
  return VkRenderer::GetGpuName();
}

bool IsSwapchainActive() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  if (g_renut) return Video::HostReady();
#endif
  return VkRenderer::IsSwapchainActive();
}

int GetCurrentFps() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  if (g_renut) {
    const auto now = std::chrono::steady_clock::now();
    const uint64_t presents = Video::PresentCount();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_last_sample).count();
    if (elapsed >= 1000) {
      g_fps = (int)((presents - g_last_present) * 1000 / (uint64_t)elapsed);
      g_last_present = presents;
      g_last_sample = now;
    }
    return g_fps;
  }
#endif
  return VkRenderer::GetCurrentFps();
}

}  // namespace RendererSelect

// tw2de (2026-12-12, v103): the same counters the HUD shows, printed in the boot heartbeat, so a log answers "did the
// guest's Direct3D ever reach the renderer, and did a frame ever get presented" without a screenshot.
extern "C" const char* TW2_RenderCountersReport() {
  static char line[260];
  RendererSelect::RenutStats s{0, 0, 0};
  const bool have = RendererSelect::GetRenutStats(s);
  std::snprintf(line, sizeof(line),
                "render: %s (%s) | draws %llu, clears %llu, presents %llu | swapchain %s | fps %d",
                RendererSelect::BackendName(), have ? "counters live" : "no counters", s.draws, s.clears, s.presents,
                RendererSelect::IsSwapchainActive() ? "active" : "down", RendererSelect::GetCurrentFps());
  return line;
}
