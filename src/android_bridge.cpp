#include "xex_loader.h"
#include "vk_renderer.h"
#include <jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <string>
#include <vector>
#include <filesystem>
#include <cstdio>

#define LOG_TAG "Witcher2Port"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace fs = std::filesystem;

extern "C" void TW2_Recomp_BootEntry();

static std::string active_disc_path = "/storage/emulated/0/Download/1/Witcher2";
static ANativeWindow* g_native_win = nullptr;
static XexInfo g_xex_info{};

static uint32_t g_buttons = 0;
static float g_lx = 0.f, g_ly = 0.f, g_rx = 0.f, g_ry = 0.f, g_lt = 0.f, g_rt = 0.f;

static std::string ResolveGameRoot() {
    const std::vector<std::string> candidates = {
        "/storage/emulated/0/Download/1/Witcher2",
        "/storage/emulated/0/Witcher2/Disc1",
        "/storage/emulated/0/Witcher2"
    };
    std::error_code ec;
    for (const auto& path : candidates) {
        if (fs::exists(path + "/Data", ec) || fs::exists(path + "/default.xex", ec)) {
            return path;
        }
    }
    return candidates[0];
}

extern "C" const char* VFS_GetActiveDiscRoot() {
    active_disc_path = ResolveGameRoot();
    return active_disc_path.c_str();
}

extern "C" bool XamSwapDisc_Hook(uint32_t disc_number) {
    std::error_code ec;
    if (disc_number == 1) {
        active_disc_path = ResolveGameRoot();
        return true;
    }
    if (disc_number == 2) {
        std::string disc2 = "/storage/emulated/0/Witcher2/Disc2";
        if (fs::exists(disc2 + "/Data", ec) || fs::exists(disc2 + "/default.xex", ec)) {
            active_disc_path = disc2;
            return true;
        }
        return false;
    }
    return false;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_port_witcher2_MainActivity_verifyDisc1Assets(JNIEnv*, jobject) {
    std::string root = ResolveGameRoot();
    std::error_code ec;
    return (fs::exists(root + "/Data", ec) && fs::exists(root + "/default.xex", ec)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeOnSurfaceCreated(JNIEnv* env, jobject, jobject surface) {
    if (g_native_win) {
        ANativeWindow_release(g_native_win);
    }
    g_native_win = ANativeWindow_fromSurface(env, surface);
    active_disc_path = ResolveGameRoot();
    if (!g_xex_info.loaded) {
        g_xex_info = XexLoader::ParseAndMapXex(active_disc_path + "/default.xex");
    }
    VkRenderer::AttachWindow(g_native_win);
    TW2_Recomp_BootEntry();
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeOnSurfaceDestroyed(JNIEnv*, jobject) {
    VkRenderer::DetachWindow();
    if (g_native_win) {
        ANativeWindow_release(g_native_win);
        g_native_win = nullptr;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeUpdateInput(
    JNIEnv*, jobject, jint buttons, jfloat lx, jfloat ly, jfloat rx, jfloat ry, jfloat lt, jfloat rt) {
    g_buttons = static_cast<uint32_t>(buttons);
    g_lx = lx; g_ly = ly;
    g_rx = rx; g_ry = ry;
    g_lt = lt; g_rt = rt;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_port_witcher2_MainActivity_nativeGetStatusReport(JNIEnv* env, jobject) {
    active_disc_path = ResolveGameRoot();
    if (!g_xex_info.loaded) {
        g_xex_info = XexLoader::ParseAndMapXex(active_disc_path + "/default.xex");
    }

    const char* encStr = (g_xex_info.encryption_type == 0) ? "NONE" : "RETAIL-AES";
    const char* compStr = (g_xex_info.compression_type == 0) ? "NONE" :
                          (g_xex_info.compression_type == 1) ? "BASIC" :
                          (g_xex_info.compression_type == 2) ? "LZX" : "DELTA";

    std::string libSummary;
    for (size_t i = 0; i < g_xex_info.imports.size(); ++i) {
        if (i > 0) libSummary += ", ";
        libSummary += g_xex_info.imports[i];
    }
    if (libSummary.empty()) libSummary = "None";

    char buf[768];
    std::snprintf(buf, sizeof(buf),
        "TW2 ARM64 | GPU: %s | VK Swapchain: %s (%d FPS)\n"
        "XEX2 Base: 0x%08X | Entry: 0x%08X | Enc: %s | Comp: %s\n"
        "4GB PPC VM: %s | Imports: %s\n"
        "XInput: 0x%04X | L:(%.1f, %.1f) R:(%.1f, %.1f)",
        VkRenderer::GetGpuName().c_str(),
        VkRenderer::IsSwapchainActive() ? "ACTIVE" : "INIT",
        VkRenderer::GetCurrentFps(),
        g_xex_info.image_base,
        g_xex_info.entry_point,
        encStr,
        compStr,
        XexLoader::IsGuestMemoryMapped() ? "MAPPED" : "FAIL",
        libSummary.c_str(),
        g_buttons, g_lx, g_ly, g_rx, g_ry
    );
    return env->NewStringUTF(buf);
}
