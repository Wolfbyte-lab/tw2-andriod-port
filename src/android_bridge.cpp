#include <jni.h>
#include <android/log.h>
#include <string>
#include <filesystem>

#define LOG_TAG "Witcher2Port"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace fs = std::filesystem;

static const std::string BASE_GAME_DIR = "/storage/emulated/0/Witcher2";
static std::string active_disc_path = BASE_GAME_DIR + "/Disc1";

extern "C" const char* VFS_GetActiveDiscRoot() {
    return active_disc_path.c_str();
}

extern "C" bool XamSwapDisc_Hook(uint32_t disc_number) {
    if (disc_number == 1) {
        active_disc_path = BASE_GAME_DIR + "/Disc1";
        LOGI("Mounted Disc 1 from: %s", active_disc_path.c_str());
        return true;
    }

    if (disc_number == 2) {
        std::string disc2 = BASE_GAME_DIR + "/Disc2";
        if (fs::exists(disc2 + "/CookedPC")) {
            active_disc_path = disc2;
            LOGI("Swapped seamlessly to Disc 2: %s", active_disc_path.c_str());
            return true;
        } else {
            LOGW("Disc 2 requested for Act 3, but /Witcher2/Disc2 was not found!");
            return false;
        }
    }
    return false;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_port_witcher2_MainActivity_verifyDisc1Assets(JNIEnv* env, jobject /* this */) {
    std::string cooked_pc = BASE_GAME_DIR + "/Disc1/CookedPC";
    bool exists = fs::exists(cooked_pc) && fs::is_directory(cooked_pc);
    LOGI("Checking Disc 1 CookedPC (%s): %s", cooked_pc.c_str(), exists ? "FOUND" : "MISSING");
    return exists ? JNI_TRUE : JNI_FALSE;
}
