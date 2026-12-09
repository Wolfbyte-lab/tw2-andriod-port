#pragma once
#include <android/native_window.h>
#include <string>

// Picks the renderer at runtime. The legacy path is src/vk_renderer.cpp, the
// one v38 shipped. The tw2de path is the ported renut_engine (plume/Vulkan)
// and only exists when the build has TW2_WITH_RENUT and the tree is vendored.
//
//   (unset)                                        -> tw2de path (default)
//   adb shell setprop debug.tw2.renderer legacy   -> legacy path
//
// tw2de (2026-12-07): the default used to be the legacy path, and it is now the
// tw2de path, because the side-by-side test build exists to exercise it. If the
// tw2de device cannot be created the app falls back to the legacy renderer and
// says so in the on-screen status report (R: legacy/renut-failed).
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
// True when the tw2de renderer is this process's live renderer and its Vulkan
// device is up (src/rex_boot.cpp asks before it hands the guest to it).
bool RenutDeviceReady();

// What the port's renderer has been handed and has presented, read straight off
// the engine's own counters. The HUD line built from this is the at-a-glance
// answer to "is the guest's Direct3D reaching the renderer", which the legacy
// loader's lines cannot answer on the rex path (they read their own state, not
// the guest's).
struct RenutStats {
  unsigned long long draws;     // draw calls that entered the engine's D3D hooks
  unsigned long long clears;    // clears and resolves that entered them
  unsigned long long presents;  // frames the host renderer presented
};
bool GetRenutStats(RenutStats& out);
}  // namespace RendererSelect
