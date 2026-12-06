#pragma once
#include <android/native_window.h>
#include <string>

// Picks the renderer at runtime. The legacy path is src/vk_renderer.cpp, the
// one v38 shipped. The tw2de path is the ported renut_engine (plume/Vulkan)
// and only exists when the build has TW2_WITH_RENUT and the tree is vendored.
//
//   adb shell setprop debug.tw2.renderer renut    -> tw2de path
//   adb shell setprop debug.tw2.renderer legacy   -> legacy path (default)
//
// The property is read on every AttachWindow, so a restart is enough to
// switch; nothing else in the app has to know which one is live.
namespace RendererSelect {
void AttachWindow(ANativeWindow* window);
void DetachWindow();
std::string GetGpuName();
bool IsSwapchainActive();
int GetCurrentFps();
// "legacy" or "renut", the path actually serving this process.
const char* BackendName();
// True when the tw2de renderer is compiled in at all.
bool RenutAvailable();
}  // namespace RendererSelect
