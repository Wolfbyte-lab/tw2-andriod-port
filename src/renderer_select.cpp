#include "renderer_select.h"

#include <android/log.h>
#include <sys/system_properties.h>

#include <chrono>
#include <cstring>

#include "renut_window.h"
#include "vk_renderer.h"

#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
#include "renut_engine/gpu/backend/video.h"
using renut::gpu::Video;
#endif

#define LOG_TAG "TW2Render"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

bool g_renut = false;
uint64_t g_last_present = 0;
std::chrono::steady_clock::time_point g_last_sample;
int g_fps = 0;

bool RenutRequested() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  char value[PROP_VALUE_MAX] = {0};
  const int len = __system_property_get("debug.tw2.renderer", value);
  return len > 0 && std::strcmp(value, "renut") == 0;
#else
  return false;
#endif
}

}  // namespace

namespace RendererSelect {

bool RenutAvailable() {
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  return true;
#else
  return false;
#endif
}

const char* BackendName() { return g_renut ? "renut" : "legacy"; }

void AttachWindow(ANativeWindow* window) {
  if (window == nullptr) return;
  g_renut = RenutRequested();
  LOGI("renderer: %s (renut compiled in: %d)", BackendName(), (int)RenutAvailable());
#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
  if (g_renut) {
    RenutWindow::Set(window);
    // The tw2de path owns the ANativeWindow from here: CreateHostDevice makes
    // the plume device and swapchain against the current window.
    if (!Video::CreateHostDevice()) {
      LOGI("renderer: renut device creation failed; staying on renut, no silent fallback");
    }
    g_last_present = Video::PresentCount();
    g_last_sample = std::chrono::steady_clock::now();
    return;
  }
#endif
  VkRenderer::AttachWindow(window);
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
