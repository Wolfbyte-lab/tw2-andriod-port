// Standalone integration diagnostic for the real SDK ABI. No game is launched.
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>
#include <jni.h>
#include <type_traits>
#include <rex/memory/utils.h>
#include <rex/thread.h>
#include <rex/filesystem.h>
#include <exception>
#include <mutex>

namespace {
std::mutex runtime_check_mutex;
void SyntheticFunction(PPCContext& context, uint8_t*) {
    context.r3.u64 = 0x545732u;
}
static_assert(std::is_same_v<decltype(&SyntheticFunction), PPCFunc*>);
}

// Suitable for a future device harness, not called by the current Java app.
extern "C" JNIEXPORT jstring JNICALL
Java_com_port_witcher2_RuntimeDiagnostic_nativeAbiCheck(JNIEnv* env, jclass) {
    PPCContext context{};
    PPCFunc* function = SyntheticFunction;
    function(context, nullptr);
    return env->NewStringUTF(context.r3.u64 == 0x545732u
        ? "Real ReXGlue context/reference ABI check passed; no game executed"
        : "Real ReXGlue ABI check failed");
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_port_witcher2_RuntimeDiagnostic_nativeToolModeCheck(
    JNIEnv* env, jclass, jstring game_root, jstring user_root) {
    std::lock_guard<std::mutex> lock(runtime_check_mutex);
    if (!game_root || !user_root) return env->NewStringUTF("Missing paths; no setup attempted");
    if (rex::Runtime::instance()) return env->NewStringUTF("A runtime already exists; no setup attempted");
    const char* game = env->GetStringUTFChars(game_root, nullptr);
    if (!game) return nullptr;
    const char* user = env->GetStringUTFChars(user_root, nullptr);
    if (!user) {
        env->ReleaseStringUTFChars(game_root, game);
        return nullptr;
    }
    const std::string game_path(game), user_path(user);
    env->ReleaseStringUTFChars(game_root, game);
    env->ReleaseStringUTFChars(user_root, user);
    struct AndroidPlatformScope {
        AndroidPlatformScope() {
            rex::memory::AndroidInitialize();
            rex::thread::AndroidInitialize();
            rex::filesystem::AndroidInitialize();
        }
        ~AndroidPlatformScope() {
            rex::filesystem::AndroidShutdown();
            rex::thread::AndroidShutdown();
            rex::memory::AndroidShutdown();
        }
    };
    try {
    AndroidPlatformScope platform;
    rex::Runtime runtime(game_path, user_path);
    rex::RuntimeConfig config;
    config.tool_mode = true; // No GPU, audio, XEX loading, or module launch.
    const auto status = runtime.Setup(std::move(config));
    const bool ready = status == 0 && runtime.function_dispatcher() != nullptr;
    runtime.Shutdown();
    return env->NewStringUTF(ready
        ? "Real ReXGlue tool-mode setup passed; no XEX loaded or game executed"
        : "Real ReXGlue tool-mode setup failed; no game executed");
    } catch (const std::exception&) {
        return env->NewStringUTF("Real ReXGlue setup threw an exception; no game executed");
    } catch (...) {
        return env->NewStringUTF("Real ReXGlue setup failed with an unknown exception; no game executed");
    }
}
