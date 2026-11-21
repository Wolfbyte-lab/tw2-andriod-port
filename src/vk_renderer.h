#pragma once
#include <android/native_window.h>
#include <string>

class VkRenderer {
public:
    static void AttachWindow(ANativeWindow* window);
    static void DetachWindow();
    static std::string GetGpuName();
    static bool IsSwapchainActive();
    static int GetCurrentFps();
};
