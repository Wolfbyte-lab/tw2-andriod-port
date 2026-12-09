#include <jni.h>
#include <android/native_window_jni.h>
#include <android/log.h>
#include <sys/stat.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include "xex_loader.h"
#include "renderer_select.h"
#include "tw2_vfs.h"
#include "ppc_runtime.h"
#include "xenos_gpu.h"
#include "tw2_log.h"

#define LOG_TAG "Witcher2Bridge"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

extern "C" uint32_t TW2_GetMappedFunctionCount() __attribute__((weak));extern "C" bool TW2_IsDirectCodegenActive() __attribute__((weak));
extern "C" void HLE_SetControllerState(uint16_t buttons, float lx, float ly, float rx, float ry, float lt, float rt) __attribute__((weak));
// tw2de (2026-12-08): the guest code window, set from the XEX2 image span (ppc_runtime.cpp).
extern "C" void TW2_SetGuestCodeWindow(uint32_t lo, uint32_t hi);

namespace {

ANativeWindow* g_window = nullptr;
std::string g_xex_path;
uint16_t g_ui_buttons = 0;
float g_ui_lx = 0.0f;
float g_ui_ly = 0.0f;
float g_ui_rx = 0.0f;
float g_ui_ry = 0.0f;
float g_ui_lt = 0.0f;
float g_ui_rt = 0.0f;

} // namespace

// tw2de (2026-12-07): the reNut path's guest input comes from the same touch
// overlay the legacy path drives (TouchOverlayView -> MainActivity ->
// nativeUpdateInput). renut_host_glue.cpp reads it through here, so both paths
// share one source of truth instead of growing a second input bridge.
extern "C" void TW2_GetUiControllerState(uint16_t* buttons, float* lx, float* ly, float* rx,
                                         float* ry, float* lt, float* rt) {
    if (!buttons || !lx || !ly || !rx || !ry || !lt || !rt) return;
    *buttons = g_ui_buttons;
    *lx = g_ui_lx;
    *ly = g_ui_ly;
    *rx = g_ui_rx;
    *ry = g_ui_ry;
    *lt = g_ui_lt;
    *rt = g_ui_rt;
}

extern "C" const char* VFS_GetActiveDiscRoot() {
    const auto& st = Tw2Vfs::GetStats();
    if (!st.root_path.empty()) return st.root_path.c_str();
    return "/storage/emulated/0/Download/1/Witcher2";
}

// tw2de (2026-12-08): the ReXGlue boot needs a real absolute path. Java hands in "default.xex", which only works for
// the in-tree loader because it falls back to a list of known folders. v57 handed the rex runtime a game root of "."
// and Runtime::Setup failed with 0xC0000001. Resolve the image here, the same way the loader does, and log it.
static std::string ResolveGameXexPath(const std::string& given) {
    auto usable = [](const std::string& p) {
        struct stat st;
        return !p.empty() && ::stat(p.c_str(), &st) == 0;
    };
    std::error_code ec;
    if (usable(given)) {
        auto abs = std::filesystem::absolute(given, ec);
        return ec ? given : abs.string();
    }
    const std::string candidates[] = {
        std::string(VFS_GetActiveDiscRoot()) + "/default.xex",
        "/storage/emulated/0/Download/1/Witcher2/default.xex",
        "/sdcard/Download/1/Witcher2/default.xex",
        "/storage/emulated/0/Witcher2/default.xex",
        "/storage/emulated/0/Download/Witcher2/default.xex",
    };
    for (const auto& c : candidates) {
        if (usable(c)) return c;
    }
    return given;
}

// tw2de (2026-12-07): open the log file as early as the process allows. The
// first thing that can fail on his phone is the load itself, and there is no adb
// to read logcat afterwards, so the file has to be started here.
extern "C" bool TW2_RexBootRequested(const char* xex_path) __attribute__((weak));
extern "C" void TW2_RexBootStart(const char* xex_path) __attribute__((weak));
extern "C" int TW2_RexFlagSource() __attribute__((weak));
static int g_all_files_access = -1;  // -1 unknown, 0 no, 1 yes (set from Java at surface creation)
extern "C" int TW2_RexBootStarted() __attribute__((weak));
extern "C" unsigned long long TW2_IndirectMissCount() __attribute__((weak));

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* /* vm */, void* /* reserved */) {
    // tw2de (2026-12-07): the crash handlers go in before anything else runs, so
    // a crash during the load or the first frame still leaves a record.
    Tw2Log::InstallCrashHandlers();
    Tw2Log::OpenFile();
    LOGI("JNI_OnLoad: libwitcher2_port loaded");
    return JNI_VERSION_1_6;
}

// The app's own files directory. Java hands it in at activity create because it
// is the one place the process can always write, with no permission at all.
extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeInit(
        JNIEnv* env, jobject /* thiz */, jstring j_files_dir) {
    if (j_files_dir != nullptr) {
        const char* dir = env->GetStringUTFChars(j_files_dir, nullptr);
        if (dir != nullptr) {
            Tw2Log::SetInternalDir(dir);
            env->ReleaseStringUTFChars(j_files_dir, dir);
        }
    }
    Tw2Log::OpenFile();
    LOGI("nativeInit: log file %s", Tw2Log::FilePath());
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeSetAllFilesAccess(
        JNIEnv* /* env */, jobject /* thiz */, jboolean granted) {
    g_all_files_access = granted ? 1 : 0;
    LOGI("all-files access reported by Java: %d", g_all_files_access);
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeOnSurfaceCreated(
        JNIEnv* env, jobject /* thiz */, jobject surface, jstring j_xex_path) {
    Tw2Log::OpenFile();
    if (g_window) {
        ANativeWindow_release(g_window);
        g_window = nullptr;
    }

    if (j_xex_path) {
        const char* raw = env->GetStringUTFChars(j_xex_path, nullptr);
        if (raw) {
            g_xex_path = raw;
            env->ReleaseStringUTFChars(j_xex_path, raw);
        }
    }

    // tw2de (2026-12-07): the renderer comes up before the guest thread does.
    // The guest reaches its first GPU call within a second or two of boot, and
    // on the tw2de path that call has no device to land on until
    // CreateHostDevice has finished, which is seconds of Vulkan work.
    g_window = ANativeWindow_fromSurface(env, surface);
    if (g_window) {
        RendererSelect::AttachWindow(g_window);
    }

    const XexInfo& existing = XexLoader::GetLastXexInfo();
    // tw2de (2026-12-08): the ReXGlue runtime proof. Only when its flag file exists; otherwise this is a no-op and the
    // boot below is unchanged.
    const std::string rex_xex = ResolveGameXexPath(g_xex_path);
    LOGI("rex boot: xex path given \"%s\", resolved \"%s\"", g_xex_path.c_str(), rex_xex.c_str());
    // tw2de (2026-12-09): a readable disc is enough to take the real runtime. The flag file lives in
    // Download, so without storage access it is invisible, and the app used to fall through to the old
    // loader and sit on a black screen that looked exactly like a permission failure.
    const bool disc_readable = Tw2Vfs::AnyCandidateRootReadable();
    const bool rex_requested = TW2_RexBootRequested && TW2_RexBootRequested(rex_xex.c_str());
    if (!existing.loaded && TW2_RexBootStart && (rex_requested || disc_readable)) {
        LOGI("rex boot: requested=%d disc_readable=%d -> starting the runtime", rex_requested ? 1 : 0,
             disc_readable ? 1 : 0);
        TW2_RexBootStart(rex_xex.c_str());
        return;
    }
    if (!existing.loaded) {
        XexInfo info = XexLoader::ParseAndMapXex(g_xex_path);
        if (info.loaded && XexLoader::IsGuestMemoryMapped()) {
            // tw2de (2026-12-08): the guest code window is the image's real span, not the loader's 32 MB default, and
            // it is logged so a later "pc outside the image" line has its bounds in the same log.
            TW2_SetGuestCodeWindow(info.image_base, info.image_base + info.image_size);
            LOGI("guest code window 0x%08X..0x%08X (image_size 0x%08X)", info.image_base,
                 info.image_base + info.image_size, info.image_size);
            PpcRuntime::Initialize(XexLoader::GetGuestMemoryBase(), info.entry_point);
            PpcRuntime::StartMainGuestThread();
        }
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeOnSurfaceChanged(
        JNIEnv* /* env */, jobject /* thiz */, jint /* width */, jint /* height */) {
    if (g_window) {
        RendererSelect::AttachWindow(g_window);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeOnSurfaceDestroyed(
        JNIEnv* /* env */, jobject /* thiz */) {
    RendererSelect::DetachWindow();
    if (g_window) {
        ANativeWindow_release(g_window);
        g_window = nullptr;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeUpdateInput(
        JNIEnv* /* env */, jobject /* thiz */,
        jint buttons, jfloat lx, jfloat ly, jfloat rx, jfloat ry, jfloat lt, jfloat rt) {
    g_ui_buttons = static_cast<uint16_t>(buttons);
    g_ui_lx = lx;
    g_ui_ly = ly;
    g_ui_rx = rx;
    g_ui_ry = ry;
    g_ui_lt = lt;
    g_ui_rt = rt;
    if (HLE_SetControllerState) {
        HLE_SetControllerState(g_ui_buttons, lx, ly, rx, ry, lt, rt);
    }
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_port_witcher2_MainActivity_nativeGetStatusReport(
        JNIEnv* env, jobject /* thiz */) {
    const XexInfo& xex = XexLoader::GetLastXexInfo();
    const VfsStats& vfs = Tw2Vfs::GetStats();
    PpcRuntimeStats ppc = PpcRuntime::GetStats();
    XenosGpuStats gpu = XenosGpu::GetStats();

    uint32_t mapped_funcs = TW2_GetMappedFunctionCount ? TW2_GetMappedFunctionCount() : 0u;
    const int flag_source = TW2_RexFlagSource ? TW2_RexFlagSource() : 0;
    const bool rex_started = TW2_RexBootStarted && TW2_RexBootStarted() != 0;
    const unsigned long long indirect_misses = TW2_IndirectMissCount ? TW2_IndirectMissCount() : 0ull;
    bool direct_cg = TW2_IsDirectCodegenActive ? TW2_IsDirectCodegenActive() : false;

    // tw2de (2026-12-09): one entry per disc root the loader tried, so a screenshot names the path that
    // failed and why instead of only "NO_PERM".
    char probe_report[512];
    {
        size_t probe_count = 0;
        const VfsProbe* probes = Tw2Vfs::GetProbes(&probe_count);
        size_t used = 0;
        probe_report[0] = '\0';
        for (size_t i = 0; i < probe_count && used + 96 < sizeof(probe_report); ++i) {
            const char* name = probes[i].path;
            if (std::strncmp(name, "/storage/emulated/0/", 20) == 0) name += 20;
            used += static_cast<size_t>(std::snprintf(
                probe_report + used, sizeof(probe_report) - used, "%s%s dir=%d files=%u", i ? " ; " : "",
                name, probes[i].is_dir ? 1 : 0, probes[i].files));
        }
        if (probe_count == 0) {
            std::snprintf(probe_report, sizeof(probe_report), "no disc root probed yet");
        }
    }

    double unpacked_mb = static_cast<double>(xex.unpacked_bytes) / (1024.0 * 1024.0);
    double disc_gb = static_cast<double>(vfs.total_bytes) / (1024.0 * 1024.0 * 1024.0);

    char report[1024];
    std::snprintf(
        report, sizeof(report),
        "TW2 ARM64 | R: %s | GPU: %s | VK: %s (%d FPS) | Xenos PM4: %u\n"
        "XEX2: 0x%08X -> 0x%08X | PE Unpacked: %s (%zu secs, %.1f MB)\n"
        "VFS: %s (%u files, %.2f GB) | pack0: %s | pl0: %s\n"
        "PPC VM: %s | Funcs: %u (CG:%d) | Stage: %s | Calls: %llu\n"
        "XInput: 0x%04X | L:(%.1f, %.1f) R:(%.1f, %.1f)\n"
        "BOOT: %s | %s | %s | indirect misses: %llu\n"
        "DISK: all-files access %s | %s",
        RendererSelect::BackendName(),
        RendererSelect::GetGpuName().c_str(),
        RendererSelect::IsSwapchainActive() ? "ACTIVE" : "INIT",
        RendererSelect::GetCurrentFps(),
        gpu.pm4_packets_processed,
        xex.image_base,
        xex.entry_point,
        xex.image_unpacked ? "OK" : "HDR",
        xex.sections.size(),
        unpacked_mb,
        vfs.mounted ? "MOUNTED" : "NO_PERM",
        vfs.indexed_files,
        disc_gb,
        vfs.pack0_valid ? "VALID" : "WAIT",
        vfs.pl0_strings_found ? "OK" : "MISS",
        XexLoader::IsGuestMemoryMapped() ? "4GB" : "ERR",
        mapped_funcs,
        direct_cg ? 1 : 0,
        ppc.stage_name,
        static_cast<unsigned long long>(ppc.dispatched_calls),
        g_ui_buttons,
        g_ui_lx, g_ui_ly, g_ui_rx, g_ui_ry,
        vfs.mounted ? "storage ok" : "STORAGE MISSING (all-files access or game folder)",
        flag_source == 1 ? "rex flag beside xex"
            : flag_source == 2 ? "rex flag in Download"
            : flag_source == 3 ? "rex flag from property"
            : "NO rex flag (old loader path)",
        rex_started ? "runtime started" : "runtime not started",
        indirect_misses,
        g_all_files_access == 1 ? "GRANTED" : g_all_files_access == 0 ? "DENIED" : "unknown",
        probe_report
    );

    const char* fault = Tw2Log::LastFaultReport();
    if (fault[0] != '\0') {
        const size_t used = std::strlen(report);
        if (used + 2 < sizeof(report)) {
            std::snprintf(report + used, sizeof(report) - used, "\n%s", fault);
        }
    }

    return env->NewStringUTF(report);
}
