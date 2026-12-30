#include "renut_window.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>

#include "renut_engine/gpu/backend/native_window.h"
#include "tw2_perf_round2.h"  // perf round 2: swapchain extent cap (F36)

extern "C" bool TW2_FlagFilePresent(const char* name);
extern "C" bool TW2_FlagFileRead(const char* name, char* buf, unsigned long cap);
extern "C" void TW2_PortLog(const char* msg);

namespace {
ANativeWindow* g_window = nullptr;
std::atomic<bool> g_swapchain_cap_on{true};
std::mutex g_cap_mutex;
// tw2de (2026-12-29, swapchain-cap size): the cap's fit size, raised from 1280x720 to 1920x898.
// Why that size: the fit is height-limited (the phone's window is 2.14:1, the picture 16:9), so the buffer's height is
// what decides whether the port's own scan-out upscales at all - at 1280x598 it downscales slightly and SurfaceFlinger
// does the whole 1.80x stretch with its own filter. 1920x898 keeps the window's aspect, makes the scan-out a 1.25x
// upscale so the Lanczos path added today actually runs, and leaves the compositor only 1.20x. It is 69% of the
// panel's pixels (1.7 Mpx against 2.5), well short of the full-panel buffer that did not open on his phone.
// tw2-swapchain-cap.txt, a file whose text is one size ("1280x720", "1728x808", "2048x958"), overrides it for a run
// without a build - including back to the old 1280x720, which is the restore path if a size does not open.
uint32_t g_cap_w = 1920, g_cap_h = 898;
bool g_cap_fit_read = false;
void ReadCapFitLocked() {
  // 689: plume getWindowSize (render thread) and RenutWindow::Set
  // (main thread) both reach here; the latch must be one answer.
  std::lock_guard<std::mutex> lock(g_cap_mutex);
  if (g_cap_fit_read)
    return;
  g_cap_fit_read = true;
  char buf[64];
  if (!TW2_FlagFileRead("tw2-swapchain-cap.txt", buf, sizeof(buf)))
    return;
  unsigned w = 0, h = 0;
  if (std::sscanf(buf, "%ux%u", &w, &h) == 2 && w >= 320 && h >= 180 && w <= 4096 && h <= 4096) {
    g_cap_w = w;
    g_cap_h = h;
    char line[200];
    std::snprintf(line, sizeof(line),
                  "[swapchain-cap] fit size %ux%u from tw2-swapchain-cap.txt (default 1920x898)", w, h);
    TW2_PortLog(line);
  } else {
    char line[220];
    std::snprintf(line, sizeof(line),
                  "[swapchain-cap] tw2-swapchain-cap.txt is not a size (read \"%s\"); keeping 1920x898", buf);
    TW2_PortLog(line);
  }
}
}  // namespace

// Read by plume's Android getWindowSize (renut_plume/plume_vulkan.cpp):
// the cap decision latched when the window attached, so resize() and
// needsResize() agree with the buffer geometry set below even if
// ANativeWindow_getWidth reports the frame size instead of the buffer's.
extern "C" bool TW2_SwapchainCapOn() { return g_swapchain_cap_on.load(std::memory_order_relaxed); }

// The extent the swapchain and the window's buffer geometry are both set to. One answer for both, or plume's
// resize()/needsResize() and the geometry disagree and the surface is rebuilt every frame.
// tw2de (2026-12-29, swapchain-cap size): the fit size comes from tw2-swapchain-cap.txt when it holds one.
extern "C" void TW2_SwapchainCapExtent(unsigned win_w, unsigned win_h, unsigned* out_w, unsigned* out_h) {
  unsigned w = win_w, h = win_h;
  if (g_swapchain_cap_on.load(std::memory_order_relaxed)) {
    ReadCapFitLocked();
    uint32_t cap_w, cap_h;
    {
      std::lock_guard<std::mutex> lock(g_cap_mutex);
      cap_w = g_cap_w;
      cap_h = g_cap_h;
    }
    const tw2_perf_round2::Extent capped =
        tw2_perf_round2::CapSwapchainExtent(win_w, win_h, cap_w, cap_h);
    w = capped.width;
    h = capped.height;
  }
  if (out_w)
    *out_w = w;
  if (out_h)
    *out_h = h;
}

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
  g_swapchain_cap_on.store(!TW2_FlagFilePresent("tw2-no-swapchain-cap.txt"),
                           std::memory_order_relaxed);
  if (!g_swapchain_cap_on.load(std::memory_order_relaxed)) {
    char line[160];
    std::snprintf(line, sizeof(line),
                  "[swapchain-cap] opt-out flag present: window %dx%d uncapped", w, h);
    TW2_PortLog(line);
    return;
  }
  unsigned capped_w = uint32_t(w), capped_h = uint32_t(h);
  TW2_SwapchainCapExtent(uint32_t(w), uint32_t(h), &capped_w, &capped_h);
  const tw2_perf_round2::Extent capped{capped_w, capped_h};
  char line[200];
  if (capped.width == uint32_t(w) && capped.height == uint32_t(h)) {
    std::snprintf(line, sizeof(line),
                  "[swapchain-cap] window %dx%d already within %ux%u, unchanged", w, h, g_cap_w, g_cap_h);
    TW2_PortLog(line);
    return;
  }
  // Format 0 keeps the window's current pixel format.
  const int32_t rc = ANativeWindow_setBuffersGeometry(
      window, int32_t(capped.width), int32_t(capped.height), 0);
  std::snprintf(line, sizeof(line),
                "[swapchain-cap] window %dx%d -> buffer %ux%u (fit %ux%u, aspect kept), "
                "setBuffersGeometry rc %d, reads back %dx%d",
                w, h, capped.width, capped.height, g_cap_w, g_cap_h, rc,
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
