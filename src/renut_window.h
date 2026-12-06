#pragma once
#include <android/native_window.h>

// Android port (2026-12-06): the window the renut renderer draws into is the one
// the app already owns, the ANativeWindow from the Java surface. The engine's own
// native_window.cpp reaches it through SDL, which this port does not use, so the
// engine's two window entry points are implemented in renut_window.cpp against
// this pointer instead, and nothing vendored is edited.
namespace RenutWindow {
void Set(ANativeWindow* window);       // called from RendererSelect::AttachWindow
ANativeWindow* Get();
}  // namespace RenutWindow
