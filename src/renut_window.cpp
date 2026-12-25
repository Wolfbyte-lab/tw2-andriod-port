#include "renut_window.h"

#include <cstdint>
#include <cstdio>

#include "renut_engine/gpu/backend/native_window.h"
#include "tw2_perf_round2.h"  // perf round 2: swapchain extent cap (F36)

extern "C" bool TW2_FlagFilePresent(const char* name);
extern "C" void TW2_PortLog(const char* msg);

namespace {
ANativeWindow* g_window = nullptr;
bool g_swapchain_cap_on = true;
}  // namespace

// Read by plume's Android getWindowSize (renut_plume/plume_vulkan.cpp):
// the cap decision latched when the window attached, so resize() and
// needsResize() agree with the buffer geometry set below even if
// ANativeWindow_getWidth reports the frame size instead of the buffer's.
extern "C" bool TW2_SwapchainCapOn() { return g_swapchain_cap_on; }

namespace RenutWindow {

void Set(ANativeWindow* window) {
  g_window = window;
  if (window == nullptr)
    return;
  // Perf round 2 (2026-12-25): cap the swapchain buffer extent to fit
  // 1280x720 (the guest picture's size), preserving the window aspect so
  // SurfaceFlinger's upscale to the panel frame stays uniform (a 16:9
  // buffer on the POCO's 20:9 frame would stretch; 2400x1080 caps to
  // 1280x576, -72% present-quad/clear fill). Set here, before plume
  // creates or resizes the swapchain against this window, so its
  // getWindowSize/surface extent already read the capped size; the
  // present letterbox math then runs in capped coordinates unchanged.
  // Opt out same-APK with tw2-no-swapchain-cap.txt (needs a surface
  // recreate / app restart: geometry is only set when a window attaches).
  const int32_t w = ANativeWindow_getWidth(window);
  const int32_t h = ANativeWindow_getHeight(window);
  if (w <= 0 || h <= 0)
    return;
  g_swapchain_cap_on = !TW2_FlagFilePresent("tw2-no-swapchain-cap.txt");
  if (!g_swapchain_cap_on) {
    char line[160];
    std::snprintf(line, sizeof(line),
                  "[swapchain-cap] opt-out flag present: window %dx%d uncapped", w, h);
    TW2_PortLog(line);
    return;
  }
  const tw2_perf_round2::Extent capped =
      tw2_perf_round2::CapSwapchainExtent(uint32_t(w), uint32_t(h));
  char line[200];
  if (capped.width == uint32_t(w) && capped.height == uint32_t(h)) {
    std::snprintf(line, sizeof(line),
                  "[swapchain-cap] window %dx%d already within 1280x720, unchanged", w, h);
    TW2_PortLog(line);
    return;
  }
  // Format 0 keeps the window's current pixel format.
  const int32_t rc = ANativeWindow_setBuffersGeometry(
      window, int32_t(capped.width), int32_t(capped.height), 0);
  std::snprintf(line, sizeof(line),
                "[swapchain-cap] window %dx%d -> buffer %ux%u (fit 1280x720, aspect kept), "
                "setBuffersGeometry rc %d, reads back %dx%d",
                w, h, capped.width, capped.height, rc,
                ANativeWindow_getWidth(window), ANativeWindow_getHeight(window));
  TW2_PortLog(line);
}

ANativeWindow* Get() { return g_window; }

}  // namespace RenutWindow

namespace renut::gpu {

bool GetNativeRenderWindow(plume::RenderWindow& out) {
  out = RenutWindow::Get();
  return out != nullptr;
}

bool GetRenderWindowPixelSize(uint32_t& width, uint32_t& height) {
  ANativeWindow* window = RenutWindow::Get();
  if (window == nullptr) {
    width = 0;
    height = 0;
    return false;
  }
  width = static_cast<uint32_t>(ANativeWindow_getWidth(window));
  height = static_cast<uint32_t>(ANativeWindow_getHeight(window));
  return width != 0 && height != 0;
}

}  // namespace renut::gpu
