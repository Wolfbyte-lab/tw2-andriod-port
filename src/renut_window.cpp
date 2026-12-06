#include "renut_window.h"

#include <cstdint>

#include "renut_engine/gpu/backend/native_window.h"

namespace {
ANativeWindow* g_window = nullptr;
}  // namespace

namespace RenutWindow {

void Set(ANativeWindow* window) { g_window = window; }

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
