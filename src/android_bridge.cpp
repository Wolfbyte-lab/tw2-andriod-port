#define VK_USE_PLATFORM_ANDROID_KHR
#include <jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <vulkan/vulkan.h>
#include <string>
#include <filesystem>
#include <cstdio>

#define LOG_TAG "Witcher2Port"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace fs = std::filesystem;

extern "C" void TW2_Recomp_BootEntry();

static const std::string BASE_GAME_DIR = "/storage/emulated/0/Witcher2";
static std::string active_disc_path = BASE_GAME_DIR + "/Disc1";

static ANativeWindow* g_window = nullptr;
static VkInstance g_vk_instance = VK_NULL_HANDLE;
static VkSurfaceKHR g_vk_surface = VK_NULL_HANDLE;
static std::string g_gpu_name = "Initializing Vulkan...";

static uint32_t g_buttons = 0;
static float g_lx = 0.f, g_ly = 0.f, g_rx = 0.f, g_ry = 0.f, g_lt = 0.f, g_rt = 0.f;

extern "C" const char* VFS_GetActiveDiscRoot() {
    return active_disc_path.c_str();
}

extern "C" bool XamSwapDisc_Hook(uint32_t disc_number) {
    if (disc_number == 1) {
        active_disc_path = BASE_GAME_DIR + "/Disc1";
        return true;
    }
    if (disc_number == 2) {
        std::string disc2 = BASE_GAME_DIR + "/Disc2";
        if (fs::exists(disc2 + "/CookedPC")) {
            active_disc_path = disc2;
            return true;
        }
        LOGW("Disc 2 requested for Act 3, not found on storage.");
        return false;
    }
    return false;
}

static void InitVulkanBackend(ANativeWindow* window) {
    if (g_vk_instance == VK_NULL_HANDLE) {
        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "Witcher2AndroidPort";
        appInfo.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
        appInfo.pEngineName = "REDengine-Xenos-VK";
        appInfo.apiVersion = VK_API_VERSION_1_1;

        const char* extensions[] = {
            VK_KHR_SURFACE_EXTENSION_NAME,
            VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
        };

        VkInstanceCreateInfo createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        createInfo.pApplicationInfo = &appInfo;
        createInfo.enabledExtensionCount = 2;
        createInfo.ppEnabledExtensionNames = extensions;

        if (vkCreateInstance(&createInfo, nullptr, &g_vk_instance) == VK_SUCCESS) {
            uint32_t deviceCount = 0;
            vkEnumeratePhysicalDevices(g_vk_instance, &deviceCount, nullptr);
            if (deviceCount > 0) {
                VkPhysicalDevice physDevice = VK_NULL_HANDLE;
                uint32_t one = 1;
                vkEnumeratePhysicalDevices(g_vk_instance, &one, &physDevice);
                VkPhysicalDeviceProperties props{};
                vkGetPhysicalDeviceProperties(physDevice, &props);
                g_gpu_name = props.deviceName;
                LOGI("Vulkan 1.1 Active GPU: %s", g_gpu_name.c_str());
            }
        } else {
            g_gpu_name = "Vulkan Init Failed";
        }
    }

    if (g_vk_instance != VK_NULL_HANDLE && window != nullptr) {
        if (g_vk_surface != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(g_vk_instance, g_vk_surface, nullptr);
            g_vk_surface = VK_NULL_HANDLE;
        }
        VkAndroidSurfaceCreateInfoKHR surfInfo{};
        surfInfo.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        surfInfo.window = window;
        vkCreateAndroidSurfaceKHR(g_vk_instance, &surfInfo, nullptr, &g_vk_surface);
    }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_port_witcher2_MainActivity_verifyDisc1Assets(JNIEnv*, jobject) {
    std::string cooked_pc = BASE_GAME_DIR + "/Disc1/CookedPC";
    std::error_code ec;
    return (fs::exists(cooked_pc, ec) && fs::is_directory(cooked_pc, ec)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeOnSurfaceCreated(JNIEnv* env, jobject, jobject surface) {
    if (g_window) {
        ANativeWindow_release(g_window);
    }
    g_window = ANativeWindow_fromSurface(env, surface);
    InitVulkanBackend(g_window);
    TW2_Recomp_BootEntry();
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeOnSurfaceDestroyed(JNIEnv*, jobject) {
    if (g_vk_instance != VK_NULL_HANDLE && g_vk_surface != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(g_vk_instance, g_vk_surface, nullptr);
        g_vk_surface = VK_NULL_HANDLE;
    }
    if (g_window) {
        ANativeWindow_release(g_window);
        g_window = nullptr;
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
    std::string cooked_pc = BASE_GAME_DIR + "/Disc1/CookedPC";
    std::error_code ec;
    int dzipCount = 0;
    uintmax_t totalBytes = 0;

    if (fs::exists(cooked_pc, ec) && fs::is_directory(cooked_pc, ec)) {
        for (const auto& entry : fs::directory_iterator(cooked_pc, ec)) {
            if (entry.is_regular_file(ec)) {
                dzipCount++;
                totalBytes += entry.file_size(ec);
            }
        }
    }

    char buf[512];
    double gb = static_cast<double>(totalBytes) / (1024.0 * 1024.0 * 1024.0);
    std::snprintf(buf, sizeof(buf),
        "TW2 ARM64 Port | GPU: %s | Vulkan Surface: %s\n"
        "Disc1/CookedPC: %s (%d files, %.2f GB)\n"
        "XInput Mask: 0x%04X | L:(%.1f, %.1f) R:(%.1f, %.1f)",
        g_gpu_name.c_str(),
        (g_vk_surface != VK_NULL_HANDLE) ? "READY" : "WAITING",
        (dzipCount > 0) ? "MOUNTED" : "MISSING (/Witcher2/Disc1/CookedPC)",
        dzipCount, gb,
        g_buttons, g_lx, g_ly, g_rx, g_ry
    );
    return env->NewStringUTF(buf);
}
