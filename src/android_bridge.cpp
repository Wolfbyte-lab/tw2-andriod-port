#include <jni.h>
#include <android/native_window_jni.h>
#include <android/log.h>
#include <sys/stat.h>
#include <dirent.h>
#include <strings.h>
#include <unistd.h>  // tw2de (2026-12-16): sysconf(_SC_PAGESIZE) for the rss line
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <system_error>
#include "xex_loader.h"
#include "renderer_select.h"
#include "tw2_graphics_selftest.h"
#include "tw2_vfs.h"
#include "ppc_runtime.h"
#include "xenos_gpu.h"
#include "tw2_log.h"
#include "tw2_turnip.h"
#include "tw2_frame_capture.h"

#define LOG_TAG "Witcher2Bridge"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

// tw2de (2026-12-16): the runtime's guest arena base, for the [sys] line (rex_boot.cpp owns the runtime).
extern "C" uint8_t* TW2_GuestArenaBase() __attribute__((weak));
extern "C" uint32_t TW2_GetMappedFunctionCount() __attribute__((weak));extern "C" bool TW2_IsDirectCodegenActive() __attribute__((weak));
// tw2de (2026-12-11, v88): the guest thread's host stack, asked for at the moment the surface goes away.
extern "C" const char* TW2_GuestNativeBacktrace();
// tw2de (2026-12-11, v96): the other guest threads, so the one holding the dispatcher lock has a name in the log.
extern "C" int TW2_OtherGuestThreadTid(int index);
extern "C" const char* TW2_GuestNativeBacktraceForTid(int tid);
extern "C" void HLE_SetControllerState(uint16_t buttons, float lx, float ly, float rx, float ry, float lt, float rt) __attribute__((weak));
// tw2de (2026-12-08): the guest code window, set from the XEX2 image span (ppc_runtime.cpp).
extern "C" void TW2_SetGuestCodeWindow(uint32_t lo, uint32_t hi);
// Batch 7 (audit I): shader compile counters (renut_engine/gpu/render/shader_library.cpp).
// Weak: a build without the renut engine reports zeros instead of failing to link.
extern "C" void TW2_ShaderCompileCounts(unsigned long long* translated,
                                        unsigned long long* glsl_compiled,
                                        unsigned long long* failed) __attribute__((weak));
// Batch 8 (audit K M6): pipelines built so far (renut_engine/gpu/tw2de_renut_tuning.cpp).
extern "C" unsigned long long TW2_PipelineBuiltCount() __attribute__((weak));
// tw2de (2026-12-25, build 582 no-draw): start the audio pump from the boot ticker, not only the vblank pump.
extern "C" void Tw2AudioMaybeStartPump() __attribute__((weak));  // renut_host_glue.cpp

namespace {

ANativeWindow* g_window = nullptr;

// tw2de (2026-12-10, v86): the surface is what the run lives on. The guest boot starts from surfaceCreated and the
// renderer shuts itself down from surfaceDestroyed, so a surface that comes and goes is the difference between a
// run that ended and a run that is still going. His v85 log stops three seconds after the launch with the renderer's
// own "pipeline cache saved (exit)" line and nothing after it, and nothing in the file said whether the surface had
// gone away. Now the file says it, and the heartbeat repeats it, so the next log answers the question instead of
// leaving it to be inferred from a shutdown line.
std::atomic<int> g_surface_created{0};
std::atomic<int> g_surface_destroyed{0};

// tw2de (2026-12-28, build 632): the park. With the surface gone the renderer kept drawing into nothing for 41
// minutes. This blocks the present path while the window is away, and is released on surface created and changed.
// The wait is bounded by the caller's ceiling, so a signal that never comes costs one wait and no more: a frozen
// app on his phone would be worse than the battery. Escape tw2-present-no-wait.txt restores the old behaviour.
std::mutex g_window_mutex;
std::condition_variable g_window_cv;
std::atomic<bool> g_window_gone{false};

extern "C" void TW2_RequestShaderCacheSave();

extern "C" void TW2_WindowGone(bool gone) {
    {
        std::lock_guard<std::mutex> lock(g_window_mutex);
        g_window_gone.store(gone, std::memory_order_release);
    }
    g_window_cv.notify_all();
}

extern "C" void TW2_WindowPark(int ceiling_ms) {
    if (!g_window_gone.load(std::memory_order_acquire) || ceiling_ms <= 0)
        return;
    std::unique_lock<std::mutex> lock(g_window_mutex);
    g_window_cv.wait_for(lock, std::chrono::milliseconds(ceiling_ms),
                         [] { return !g_window_gone.load(std::memory_order_acquire); });
}

extern "C" const char* TW2_SurfaceState() {
    static char buf[128];
    std::snprintf(buf, sizeof(buf), "surface created %d, destroyed %d, window %s", g_surface_created.load(),
                  g_surface_destroyed.load(), g_window != nullptr ? "attached" : "detached");
    return buf;
}
std::string g_xex_path;

// tw2de (2026-12-11, v88): seconds since this process started, so the surface lines and the heartbeat sit on the same
// clock without matching timestamps by hand.
int UptimeSeconds() {
    static const auto start = std::chrono::steady_clock::now();
    return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - start).count());
}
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

// tw2de (2026-12-09): the ReXGlue boot needs a real absolute path, and v71 handed the runtime an EMPTY one. With an
// empty path, std::filesystem::absolute("") is the process working directory ("/"), so the runtime mounted "/" as
// \Device\Harddisk0\Partition1 and then reported "entry not found for game:\default.xex" - a mount that looks
// successful and a root that is simply the wrong directory. Resolve the image here, and record what the search saw so
// the HUD can print it: a screenshot then says which of the four roots was readable and whether default.xex was in it.
namespace {

std::string g_rex_xex_report = "not searched yet";

bool PathIsDir(const std::string& p) {
    struct stat st;
    return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool PathIsFile(const std::string& p) {
    struct stat st;
    return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// Case-insensitive lookup of default.xex directly inside one directory. The file name on his phone may be
// "Default.xex", and an exact-case stat() would call that missing.
std::string FindXexInDir(const std::string& dir_path) {
    DIR* dir = ::opendir(dir_path.c_str());
    if (!dir) return std::string();
    std::string hit;
    while (struct dirent* ent = ::readdir(dir)) {
        if (::strcasecmp(ent->d_name, "default.xex") == 0) {
            hit = dir_path + "/" + ent->d_name;
            break;
        }
    }
    ::closedir(dir);
    return hit;
}

// One level below dir_path: covers "Download/1/Witcher2" when the four roots are the level above it, and covers a
// game folder nested inside the folder he picked.
std::string FindXexOneLevelDown(const std::string& dir_path) {
    DIR* dir = ::opendir(dir_path.c_str());
    if (!dir) return std::string();
    std::string hit;
    while (struct dirent* ent = ::readdir(dir)) {
        if (ent->d_name[0] == '.') continue;
        const std::string sub = dir_path + "/" + ent->d_name;
        if (!PathIsDir(sub)) continue;
        hit = FindXexInDir(sub);
        if (!hit.empty()) break;
    }
    ::closedir(dir);
    return hit;
}

std::string AbsoluteOrSelf(const std::string& p) {
    std::error_code ec;
    auto abs = std::filesystem::absolute(p, ec);
    return (ec || abs.empty()) ? p : abs.string();
}

} // namespace

// What the last search found, for the HUD.
extern "C" const char* TW2_RexXexReport() { return g_rex_xex_report.c_str(); }

static std::string ResolveGameXexPath(const std::string& given) {
    // A path Java handed in: a file, or the folder that holds the image.
    if (PathIsFile(given)) {
        const std::string abs = AbsoluteOrSelf(given);
        g_rex_xex_report = std::string("given ") + abs;
        return abs;
    }
    if (PathIsDir(given)) {
        const std::string hit = FindXexInDir(given);
        if (!hit.empty()) {
            g_rex_xex_report = std::string("in given folder ") + hit;
            return hit;
        }
    }

    const std::string candidates[] = {
        std::string(VFS_GetActiveDiscRoot()),
        "/storage/emulated/0/Download/1/Witcher2",
        "/sdcard/Download/1/Witcher2",
        "/storage/emulated/0/Witcher2",
        "/storage/emulated/0/Download/Witcher2",
    };
    size_t roots = 0;
    size_t readable = 0;
    for (const auto& root : candidates) {
        ++roots;
        if (!PathIsDir(root)) continue;
        ++readable;
        std::string hit = FindXexInDir(root);
        if (!hit.empty()) {
            g_rex_xex_report = std::string("root ") + root;
            return hit;
        }
        hit = FindXexOneLevelDown(root);
        if (!hit.empty()) {
            g_rex_xex_report = std::string("one level under ") + root;
            return hit;
        }
    }

    // Last resort: the game folder may have moved inside Download. Bounded to two levels there.
    const std::string download = "/storage/emulated/0/Download";
    if (PathIsDir(download)) {
        ++roots;
        ++readable;
        std::string hit = FindXexOneLevelDown(download);
        if (!hit.empty()) {
            g_rex_xex_report = std::string("under ") + download;
            return hit;
        }
        DIR* dir = ::opendir(download.c_str());
        if (dir) {
            while (struct dirent* ent = ::readdir(dir)) {
                if (ent->d_name[0] == '.') continue;
                const std::string sub = download + "/" + ent->d_name;
                if (!PathIsDir(sub)) continue;
                hit = FindXexOneLevelDown(sub);
                if (!hit.empty()) break;
            }
            ::closedir(dir);
            if (!hit.empty()) {
                g_rex_xex_report = std::string("two levels under ") + download;
                return hit;
            }
        }
    }

    char buf[192];
    std::snprintf(buf, sizeof(buf), "no default.xex (%zu/%zu roots readable)", readable, roots);
    g_rex_xex_report = buf;
    return std::string();
}

// tw2de (2026-12-07): open the log file as early as the process allows. The
// first thing that can fail on his phone is the load itself, and there is no adb
// to read logcat afterwards, so the file has to be started here.
extern "C" bool TW2_RexBootRequested(const char* xex_path) __attribute__((weak));
extern "C" void TW2_RexBootStart(const char* xex_path) __attribute__((weak));
extern "C" int TW2_RexFlagSource() __attribute__((weak));
static int g_all_files_access = -1;  // -1 unknown, 0 no, 1 yes (set from Java at surface creation)
extern "C" int TW2_RexBootStarted() __attribute__((weak));
extern "C" int TW2_RexGuestRunning() __attribute__((weak));
extern "C" unsigned long long TW2_IndirectMissCount() __attribute__((weak));
// 0 none (headless), 1 the SDK Xenos plugin, 2 the port's own renderer (src/rex_boot.cpp).
extern "C" int TW2_RexGraphicsMode() __attribute__((weak));
// tw2de (2026-12-10): the guest's last wait and the process's CPU, so a screenshot says where the guest stopped.
extern "C" const char* TW2_LastWaitName() __attribute__((weak));
extern "C" unsigned long long TW2_LastWaitCount() __attribute__((weak));
extern "C" unsigned int TW2_LastWaitHandle() __attribute__((weak));
extern "C" long long TW2_LastWaitMs() __attribute__((weak));
extern "C" const char* TW2_LongestWaitName() __attribute__((weak));
extern "C" long long TW2_LongestWaitMs() __attribute__((weak));
extern "C" int TW2_ProcessCpuPercent() __attribute__((weak));
// tw2de (2026-12-16): the last hooked guest function entered, for the [sys] line.
extern "C" const char* TW2_ProbeLastName() __attribute__((weak));

// tw2de (2026-12-16): what the process is holding, because every log he has sent ends with no marker at all and a
// system kill (low memory, or the activity manager's watchdog) is the one death no handler of ours can record. This is
// the RE7 port's line, and without it there is no way to tell a kill from a fault after the fact: an OOM shows here as
// rss climbing into the phone's limit, a watchdog shows as a run whose line stops moving.
namespace {

// The value of "Key:" in /proc/self/status, in kB (the kernel writes "VmPeak:   123456 kB").
long ProcStatusKb(const char* key) {
    FILE* f = std::fopen("/proc/self/status", "r");
    if (f == nullptr) {
        return -1;
    }
    char line[256];
    long value = -1;
    const size_t key_len = std::strlen(key);
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        if (std::strncmp(line, key, key_len) == 0) {
            value = std::strtol(line + key_len, nullptr, 10);
            break;
        }
    }
    std::fclose(f);
    return value;
}

int CountOpenFds() {
    DIR* d = ::opendir("/proc/self/fd");
    if (d == nullptr) {
        return -1;
    }
    int n = 0;
    while (struct dirent* e = ::readdir(d)) {
        if (e->d_name[0] != '.') {
            ++n;
        }
    }
    ::closedir(d);
    return n;
}

void LogMemoryLine() {
    // /proc/self/statm: size resident shared text lib data dt, in pages. Resident is the number the kernel's low-memory
    // killer looks at, and the one that says whether this run is close to the phone's limit.
    long rss_pages = -1;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) {
        long size_pages = 0;
        if (std::fscanf(f, "%ld %ld", &size_pages, &rss_pages) != 2) {
            rss_pages = -1;
        }
        std::fclose(f);
    }
    const long page_kb = static_cast<long>(::sysconf(_SC_PAGESIZE)) / 1024;
    const long rss_mb = rss_pages > 0 ? rss_pages * page_kb / 1024 : -1;
    const long swap_mb = ProcStatusKb("VmSwap:") / 1024;
    const long threads = ProcStatusKb("Threads:");
    const long vmpeak_mb = ProcStatusKb("VmPeak:") / 1024;
    const long vmsize_mb = ProcStatusKb("VmSize:") / 1024;
    const int fds = CountOpenFds();
    // The guest's own reservation, which the recompiled code addresses through: 4 GB of virtual space taken at boot.
    const uint8_t* guest = XexLoader::GetGuestMemoryBase();
    bool guest_mapped = XexLoader::IsGuestMemoryMapped();
    // tw2de (2026-12-16): the arena this run actually uses is the runtime's, not the loader's old static: the 17:31
    // run printed "guest arena 0 MB base 0x0 mapped=no" while the digest's own first line said the arena was mapped at
    // 0x0000000100000000. The runtime's base is reported when it has one; the loader's stays as the fallback.
    if (TW2_GuestArenaBase != nullptr) {
        if (uint8_t* arena = TW2_GuestArenaBase()) {
            guest = arena;
            guest_mapped = true;
        }
    }
    // tw2de (2026-12-16): where the guest is, so a run that dies between two lines still says what it was doing. The
    // probe table names the last hooked guest function entered.
    const char* probe = TW2_ProbeLastName ? TW2_ProbeLastName() : "none";
    // tw2de (2026-12-17): a jump between two samples, said on its own line. The 15:00 run went 487 MB -> 1645 MB ->
    // 2999 MB in four seconds and the two-second line only shows the totals, so the growth is easy to read as the
    // guest's own arena filling. This names the moment and what the guest was in when it happened.
    static std::atomic<long> last_rss{-1};
    const long previous = last_rss.exchange(rss_mb);
    if (previous >= 0 && rss_mb > 0 && rss_mb - previous >= 64) {
        LOGI("[sys] rss=%ld MB, JUMP +%ld MB since the last sample | guest arena %d MB mapped=%s | "
             "last guest function %s | threads %ld | t=%ds",
             rss_mb, rss_mb - previous, guest != nullptr ? 4096 : 0, guest_mapped ? "yes" : "no", probe, threads,
             UptimeSeconds());
    }
    LOGI("[sys] rss=%ld MB swap=%ld MB threads=%ld fds=%d | VmPeak=%ld MB VmSize=%ld MB | guest arena %d MB base %p "
         "mapped=%s | last guest function %s | t=%ds",
         rss_mb, swap_mb, threads, fds, vmpeak_mb, vmsize_mb, guest != nullptr ? 4096 : 0,
         static_cast<const void*>(guest), guest_mapped ? "yes" : "no", probe, UptimeSeconds());
}

// One line immediately, so a run that dies in its first two seconds still has it, then every ten.
void StartMemoryTicker() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) {
        return;
    }
    // tw2de (2026-12-16): every two seconds for the first minute, then every ten. The runs that die do it inside the
    // first five seconds, and a ten-second line is no line at all there.
    std::thread([] {
        for (;;) {
            LogMemoryLine();
            const int uptime = UptimeSeconds();
            // tw2de (2026-12-25, build 582 no-draw): the audio pump must also be
            // started from here. Its only starter was the vblank pump, which
            // starts at Direct3D_CreateDevice -- but with the virtual audio
            // clock (573) registration succeeds and the guest main thread
            // Sleep-polls for the first mixer callback BEFORE creating the
            // D3D device, so the vblank pump never starts and the callback
            // never comes (582 log: registration ok, zero [audio] pump lines,
            // 0 draws, KeDelay x207k). This ticker is a host thread running
            // from boot, so starting the pump here breaks the circle without
            // creating a thread inside the guest registration call (the
            // historic hang). Cheap when nothing is pending: two atomic
            // loads. Polled at 250 ms for the first minute so boot is not
            // delayed by the 2 s log cadence.
            if (uptime < 60) {
                for (int i = 0; i < 8; ++i) {
                    if (Tw2AudioMaybeStartPump) Tw2AudioMaybeStartPump();
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                }
            } else {
                if (Tw2AudioMaybeStartPump) Tw2AudioMaybeStartPump();
                std::this_thread::sleep_for(std::chrono::seconds(10));
            }
        }
    }).detach();
}

}  // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* /* vm */, void* /* reserved */) {
    // tw2de (2026-12-07): the crash handlers go in before anything else runs, so
    // a crash during the load or the first frame still leaves a record.
    Tw2Log::InstallCrashHandlers();
    Tw2Log::OpenFile();
    // tw2de (2026-12-16): the previous launch's logcat is read in nativeInit, not here. CapturePreviousLogcat needs the
    // app's files directory to write to, and at JNI_OnLoad it is still empty, so every launch so far returned from that
    // call without doing anything: the one record of a kill has never been written.
    LOGI("JNI_OnLoad: libwitcher2_port loaded");
    return JNI_VERSION_1_6;
}

// The app's own files directory. Java hands it in at activity create because it
// is the one place the process can always write, with no permission at all.
extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeInit(
        JNIEnv* env, jobject /* thiz */, jstring j_files_dir) {
    std::string files_dir;
    if (j_files_dir != nullptr) {
        const char* dir = env->GetStringUTFChars(j_files_dir, nullptr);
        if (dir != nullptr) {
            files_dir = dir;
            Tw2Log::SetInternalDir(dir);
            env->ReleaseStringUTFChars(j_files_dir, dir);
        }
    }
    Tw2Log::OpenFile();
    LOGI("nativeInit: log file %s", Tw2Log::FilePath());
    // tw2de (2026-12-15): the Android log buffer still holds the previous launch's crash, and it is the only place a
    // SIGKILL or a fault our own handler could not run is recorded. Read it on its own thread so a slow logcat cannot
    // delay the boot; Java copies the file to Download where he can send it.
    // tw2de (2026-12-16): moved here from JNI_OnLoad, where the files directory was not known yet and the call always
    // returned without writing anything.
    std::thread([] { Tw2Log::CapturePreviousLogcat(); }).detach();
    StartMemoryTicker();
    // tw2de (2026-12-14, Turnip import): before anything touches Vulkan, so the driver this boot uses is
    // decided once. No driver.cfg, or a driver that fails to open, leaves the system driver in place.
    if (!files_dir.empty())
        Tw2Turnip::Initialize(files_dir);
    // tw2de (2026-12-22): where the presented frame is written (src/tw2_frame_capture.cpp).
    Tw2FrameCapture::SetFilesDir(files_dir);
    Tw2Log::Write(ANDROID_LOG_INFO, "TW2Turnip", "driver for this boot: %s", Tw2Turnip::Status().c_str());
}

// tw2de (2026-12-11, v89): tells Java whether this side is writing the public log itself, so Java stops truncating and
// rewriting it. Two writers on one file is how the v88 log lost its first five minutes.
// tw2de (2026-12-14, Turnip import): what the Driver button shows. It runs the same search the loader runs,
// so the label and the boot decision cannot disagree.
extern "C" JNIEXPORT jstring JNICALL
Java_com_port_witcher2_MainActivity_nativeDriverProbe(JNIEnv* env, jobject /* thiz */, jstring j_files_dir) {
    std::string files_dir;
    if (j_files_dir != nullptr) {
        const char* dir = env->GetStringUTFChars(j_files_dir, nullptr);
        if (dir != nullptr) {
            files_dir = dir;
            env->ReleaseStringUTFChars(j_files_dir, dir);
        }
    }
    return env->NewStringUTF(Tw2Turnip::Probe(files_dir).c_str());
}

// tw2de (2026-12-16): what the driver switch actually did on this boot, for the HUD. The button used to label itself
// from a probe that only proves the file exists, so it said "Driver: Turnip" while the loader had fallen back to the
// phone's own driver on every run.
extern "C" JNIEXPORT jstring JNICALL
Java_com_port_witcher2_MainActivity_nativeDriverStatus(JNIEnv* env, jobject /* thiz */) {
    return env->NewStringUTF(Tw2Turnip::Status().c_str());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_port_witcher2_MainActivity_nativeOwnsPublicLog(JNIEnv* /* env */, jobject /* thiz */) {
    return Tw2Log::PublicFileOpen() ? JNI_TRUE : JNI_FALSE;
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
    const int created = ++g_surface_created;
    LOGI("surface created (#%d) at t=%ds: the renderer is attached here and the guest boot starts here", created,
         UptimeSeconds());
    // tw2de (2026-12-16): the window being replaced is released one surface late, not now. The swapchain reads its size
    // (ANativeWindow_getWidth) on the frame path until it has rebuilt itself against the window below, and a window
    // released under it is a use-after-free. One reference, one generation: bounded, and never the live one.
    static ANativeWindow* previous_window = nullptr;
    if (previous_window) {
        ANativeWindow_release(previous_window);
        previous_window = nullptr;
    }
    if (g_window) {
        previous_window = g_window;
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
    // tw2de (2026-12-10): the graphics-test flag may sit next to default.xex, and the device created below is
    // what runs that test, so the game folder has to be known before the window is attached.
    {
        const std::string test_xex = ResolveGameXexPath(g_xex_path);
        if (!test_xex.empty()) {
            TW2_GraphicsTestSetGameDir(std::filesystem::path(test_xex).parent_path().c_str());
        }
        // Batch 7 (audit I): name the run's configuration once, after the game folder
        // is known and the driver choice is decided.
        TW2_LogFlagInventory(Tw2Turnip::Status().c_str());
    }
    g_window = ANativeWindow_fromSurface(env, surface);
    TW2_WindowGone(false);  // build 632: a window is back; the present path stops parking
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
    const bool want_rex = TW2_RexBootStart && (rex_requested || disc_readable);
    static bool rex_boot_fired = false;
    if (!existing.loaded && want_rex) {
        if (rex_xex.empty()) {
            // tw2de (2026-12-09): an empty path used to reach the runtime, which then mounted the process working
            // directory as Partition1 and reported "entry not found for game:\default.xex". A mount that looks fine
            // over the wrong directory is worse than no mount, so refuse and let the HUD carry the reason.
            LOGI("rex boot: no default.xex under any disc root -> runtime not started (see the REXFS HUD line)");
            return;
        }
        if (!rex_boot_fired) {
            rex_boot_fired = true;
            LOGI("rex boot: requested=%d disc_readable=%d -> starting the runtime with %s", rex_requested ? 1 : 0,
                 disc_readable ? 1 : 0, rex_xex.c_str());
            TW2_RexBootStart(rex_xex.c_str());
        }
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
        TW2_WindowGone(false);  // build 632: a changed window is a live window; stop parking
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_port_witcher2_MainActivity_nativeOnSurfaceDestroyed(
        JNIEnv* /* env */, jobject /* thiz */) {
    const int destroyed = ++g_surface_destroyed;
    LOGI("surface destroyed (#%d) at t=%ds: boot already fired=%s | %s", destroyed, UptimeSeconds(),
         (TW2_RexBootStarted && TW2_RexBootStarted() != 0) ? "yes" : "no", TW2_SurfaceState());
    // tw2de (2026-12-11, v88): the guest thread is what we are trying to see, and this is one moment we know is worth
    // looking at. The Java side logs the stack that called us; this logs where the guest thread is in host code at the
    // same instant, so the two lines answer "who dropped the window" and "was the guest still in the same stall".
    LOGI("surface destroyed (#%d): guest host stack at this instant: %s", destroyed, TW2_GuestNativeBacktrace());
    // tw2de (2026-12-11, v96): the main thread is never the owner of the lock it waits on, so its stack cannot name the
    // owner. Every other guest thread gets one stack here, at the one moment we know the run is worth reading.
    for (int i = 0; i < 8; ++i) {
        const int tid = TW2_OtherGuestThreadTid(i);
        if (tid < 0) {
            break;
        }
        LOGI("surface destroyed (#%d): other thread %d host stack: %s", destroyed, tid,
             TW2_GuestNativeBacktraceForTid(tid));
    }
    // tw2de (2026-12-11, v88): v85 and v87 both ended here. The renderer shut itself down from this callback, and the
    // sampler that was supposed to name the stall went with it, so every build since v85 has been blind. The guest and
    // the renderer now stay alive without a window: nothing is drawn while the surface is gone, the run keeps
    // sampling, and the next surface re-attaches the device it already built.
    LOGI("surface destroyed (#%d): keeping the guest and the renderer alive without a window", destroyed);
    // tw2de (2026-12-28, build 632): park the present path here rather than let it draw into a dead swapchain for
    // the rest of the run. Released by the next surface created or changed, and by the ceiling in Video::Present.
    TW2_WindowGone(true);
    // tw2de (2026-12-28, build 648): a destroyed surface is the last moment we are sure to be alive; ask the render
    // thread to write the shader store now rather than at an exit this session will never reach.
    TW2_RequestShaderCacheSave();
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

    // tw2de (2026-12-10): the lines above read the old loader's own state, so on the rex path they say ERR/INIT/0
    // while the guest is plainly alive (v73's log: guest threads, script reads, 90 s of heartbeats). These two read
    // the rex side instead: which renderer the runtime config got, and the engine's own D3D counters, which only
    // move when the guest's Direct3D calls actually reach the port's renderer.
    RendererSelect::RenutStats renut_stats{0, 0, 0};
    RendererSelect::GetRenutStats(renut_stats);
    const int gfx_mode = TW2_RexGraphicsMode ? TW2_RexGraphicsMode() : 0;
    const char* rex_graphics_mode_name =
        gfx_mode == 2 ? "renut (tw2de_renderer=renut)"
        : gfx_mode == 1 ? "xenos plugin"
        : "none (headless)";
    double unpacked_mb = static_cast<double>(xex.unpacked_bytes) / (1024.0 * 1024.0);
    double disc_gb = static_cast<double>(vfs.total_bytes) / (1024.0 * 1024.0 * 1024.0);

    // Batch 7 (audit I): first run after a translator-tag change retranslates on the
    // render thread - black screen, HUD ticking. This line is the progress proof:
    // counters moving = compiling, not hung.
    char shader_line[256];
    {
        unsigned long long translated = 0, glsl_compiled = 0, failed = 0;
        if (TW2_ShaderCompileCounts) TW2_ShaderCompileCounts(&translated, &glsl_compiled, &failed);
        const unsigned long long pipelines = TW2_PipelineBuiltCount ? TW2_PipelineBuiltCount() : 0;
        std::snprintf(shader_line, sizeof(shader_line),
                      "translated %llu, glsl-compiled %llu, failed %llu, pipelines %llu (first run compiles: "
                      "black until draws/presents move)",
                      translated, glsl_compiled, failed, pipelines);
    }
    const char* wait_name = TW2_LastWaitName ? TW2_LastWaitName() : "none";
    const unsigned long long wait_count = TW2_LastWaitCount ? TW2_LastWaitCount() : 0ull;
    const unsigned int wait_handle = TW2_LastWaitHandle ? TW2_LastWaitHandle() : 0u;
    const long long wait_ms = TW2_LastWaitMs ? TW2_LastWaitMs() : 0ll;
    const char* longest_wait = TW2_LongestWaitName ? TW2_LongestWaitName() : "none";
    const long long longest_ms = TW2_LongestWaitMs ? TW2_LongestWaitMs() : 0ll;
    const int cpu_pct = TW2_ProcessCpuPercent ? TW2_ProcessCpuPercent() : 0;
    char report[2560];
    std::snprintf(
        report, sizeof(report),
        "TW2 ARM64 | R: %s | GPU: %s | VK: %s (%d FPS) | Xenos PM4: %u\n"
        "XEX2: 0x%08X -> 0x%08X | PE Unpacked: %s (%zu secs, %.1f MB)\n"
        "VFS(legacy): %s (%u files, %.2f GB) | pack0: %s | pl0: %s\n"
        "LEGACY loader (not the rex guest): VM %s | Funcs %u (CG:%d) | Stage %s | Calls %llu\n"
        "XInput: 0x%04X | L:(%.1f, %.1f) R:(%.1f, %.1f) (stick up = +Y, D-pad/L3/R3 on overlay)\n"
        "BOOT: %s | %s | %s | indirect misses: %llu\n"
        "DISK: all-files access %s | %s\n"
        "REXFS: %s | %s\n"
        "REX GUEST: %s | renderer: %s | D3D at hooks: %llu draws, %llu clears | presents: %llu\n"
        "DRIVER: %s\n"
        "SHADERS: %s\n"
        "GUEST WAIT: %s x%llu (0x%08X, %lld ms) | longest %s %lld ms | CPU: %d%% of a core",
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
        g_all_files_access == 1 ? "storage ok"
            : g_all_files_access == 0 ? "STORAGE MISSING (all-files access denied)"
            : "storage state unknown (Java has not reported it)",
        flag_source == 1 ? "rex flag beside xex"
            : flag_source == 2 ? "rex flag in Download"
            : flag_source == 3 ? "rex flag from property"
            : "NO rex flag (old loader path)",
        rex_started ? "runtime started" : "runtime not started",
        indirect_misses,
        g_all_files_access == 1 ? "GRANTED" : g_all_files_access == 0 ? "DENIED" : "unknown",
        probe_report,
        TW2_RexXexReport(),
        rex_started ? "runtime started" : "runtime not started",
        (TW2_RexGuestRunning && TW2_RexGuestRunning()) ? "guest running" : "guest not launched",
        rex_graphics_mode_name,
        renut_stats.draws, renut_stats.clears, renut_stats.presents,
        Tw2Turnip::Status().c_str(),
        shader_line,
        wait_name, wait_count, wait_handle, wait_ms, longest_wait, longest_ms, cpu_pct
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
