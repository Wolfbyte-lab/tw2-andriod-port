// tw2de (2026-12-08): proof that the ReXGlue runtime inside this build can boot the game in place of our own
// interpreter and kernel stand-ins (src/ppc_runtime.cpp, src/tw2_hle_runtime.cpp).
//
// Off by default. It turns on when any one of these exists:
//   - a file named tw2-rexruntime.flag in the game folder (next to default.xex), or in /storage/emulated/0/Download
//   - the system property debug.tw2.rexruntime set to 1
// With none of them the app boots exactly as v56 does. Delete the file to turn it off again; no rebuild.
//
// This file is compiled with the engine's SDK headers (the two-SDK separation: no translation unit sees both). The
// PPCImageInfo and PPCContext layouts the generated code uses were compared against these headers and match up to the
// extra fields at the tail of PPCContext, which only this runtime reads.
#include <rex/cvar.h>
#include <rex/kernel/init.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>  // tw2de (2026-12-19): PPCContext, for the arena probe declarations below
#include <rex/memory/utils.h>
#include <rex/runtime.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xthread.h>

#include <android/log.h>
#include <dlfcn.h>  // tw2de (2026-12-16): module+offset for the import thunk probe
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/system_properties.h>

#include <dirent.h>
#include <unistd.h>  // work965: access() for the rex-user/cache writability check

#include <cerrno>
#include <cstdlib>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <atomic>
#include <cstring>
#include <mutex>  // work819: ReadCpu prev-tick table
#include <strings.h>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>  // tw2de (2026-12-15): the gui walk's queue
#include <vector>   // tw2de (2026-12-15): the gui walk's queue

#include "renderer_select.h"
#include "tw2_log.h"

#ifndef TW2_GIT_SHA
#define TW2_GIT_SHA "unknown"
#endif

// tw2de (2026-12-10): the guest's last wait, recorded by the pass-through wrappers in
// src/tw2_import_overrides.cpp. Declared here because the boot heartbeat prints them.
// tw2de (2026-12-16): the arena this run uses, for the [sys] line in android_bridge.cpp (the loader's own static
// reports 0 when the runtime owns the arena). It is a file-static filled where the boot gets the runtime's membase:
// g_runtime itself lives inside this file's anonymous namespace, so it has no external symbol for the linker, and
// referring to it from here failed the link (ld.lld: undefined symbol: g_runtime, run 49847704039).
extern "C" void Tw2SetGameRoot(const char* root);
// work724: escape for the sparse heartbeat below (src/tw2_graphics_selftest.cpp).
extern "C" bool TW2_FlagFilePresent(const char* name) __attribute__((weak));

namespace {
// work724: latched once (restart to toggle). Escape restores head exactly:
// heartbeat stops at t=90 and the hot-list insertion keeps its head shape.
bool Heartbeat724Escape() {
  static const bool escape =
      TW2_FlagFilePresent && TW2_FlagFilePresent("tw2-no-heartbeat724.txt");
  return escape;
}
}  // namespace

namespace {
std::atomic<uint8_t*> g_tw2_guest_arena{nullptr};
std::atomic<void*> g_tw2_dispatcher{nullptr};
}
extern "C" uint8_t* TW2_GuestArenaBase() {
  return g_tw2_guest_arena.load(std::memory_order_acquire);
}
// tw2de (2026-12-16, the 23:0x abort): the function dispatcher, for the port's own diagnostics. This translation unit
// compiles against the SDK the runtime library was built with, so Runtime::function_dispatcher() here reads the member
// the library actually has; src/tw2_guest_pc.cpp, tw2_missing_funcs.cpp and tw2_indirect_guard.cpp are compiled against
// the pinned codegen SDK, whose rex::Runtime layout differs - the accessor is inline, so it read a different member and
// returned a pointer that was not a dispatcher. The dispatch-query thread then locked that object's +0xa8 and bionic's
// FORTIFY check aborted the run: the crash was in our diagnostic, not in the port's render path. The port's own boot
// line proves this translation unit is the one with the right layout: memory() through it returns the arena the guest
// runs on, while the pinned layout would have read a different member entirely.
extern "C" void* TW2_FunctionDispatcher() {
  return g_tw2_dispatcher.load(std::memory_order_acquire);
}
// tw2de (2026-12-16, the 23:3x abort): what a guest address really is, for a host thread about to call it. The vblank
// pump asked rex::runtime::ResolveIndirectFunction for the title's vertical blank callback, got a non-null answer back
// and called it: that answer was rex::runtime::InvalidFunctionTrap, whose only way out is REX_FATAL -> std::abort, and
// the run died on the vblank thread with InvalidFunctionTrap at the top of its chain. ResolveIndirectFunction answers
// the trap for every address it does not know, so "non-null" is not "callable". This asks the port's lock-free table
// (kernel import stubs and the functions the port registers) first, then the runtime's own dispatcher, and returns
// nullptr when the address is neither - a host thread then skips the call instead of aborting the process.
extern "C" ::PPCFunc* TW2_MissingFunctionFor(uint32_t address);  // src/tw2_missing_funcs.cpp
// tw2de (2026-12-19): the movie's USM header arena, counted through its two virtual doors (src/tw2_missing_funcs.cpp).
extern "C" void TW2_SetArenaProbeOriginals(void* alloc_fn, void* release_fn);
extern "C" void Tw2ArenaAllocProbe(PPCContext& ctx, uint8_t* base);
extern "C" void Tw2ArenaReleaseProbe(PPCContext& ctx, uint8_t* base);
extern "C" void* TW2_ResolveGuestFunction(uint32_t address) {
  if (void* stub = reinterpret_cast<void*>(TW2_MissingFunctionFor(address)))
    return stub;
  auto* dispatcher = static_cast<rex::runtime::FunctionDispatcher*>(TW2_FunctionDispatcher());
  if (dispatcher == nullptr)
    return nullptr;
  return reinterpret_cast<void*>(dispatcher->GetFunction(address));
}
extern "C" const char* TW2_LastWaitName();
// tw2de (2026-12-27, rev 7): names waits still in progress, which no return line can.
extern "C" void TW2_WaitStuckScan();
extern "C" unsigned long long TW2_LastWaitCount();
extern "C" const char* TW2_ProbeLastName();
extern "C" unsigned long long TW2_ProbeLastCount();
extern "C" unsigned int TW2_LastWaitHandle();
extern "C" long long TW2_LastWaitMs();
extern "C" const char* TW2_LongestWaitName();
extern "C" long long TW2_LongestWaitMs();

// tw2de (2026-12-10): which guest function the main thread is inside, sampled from its PPCContext by
// src/tw2_guest_pc.cpp. The v79 log ends with a spin that enters no probe, so the heartbeat has to name the code.
extern "C" void TW2_GuestPcStart(void* ctx, const uint8_t* membase);
extern "C" const char* TW2_GuestPcLine();
extern "C" const char* TW2_GuestStackChainLine();
extern "C" const char* TW2_GuestStackWordsLine();
extern "C" const char* Tw2UncompiledCallLine();
extern "C" const char* TW2_GuestPcDetail();
// tw2de (2026-12-10, v85): what the dispatch table answers, and where the main thread is in host code.
extern "C" const char* TW2_GuestPcDispatchReport();
extern "C" const char* TW2_GuestNativeBacktrace();
extern "C" const char* TW2_GuestNativeBacktraceForTid(int tid);
extern "C" const char* TW2_ResolverOwnerReport();
extern "C" int TW2_ResolverOwnerTid();
extern "C" int TW2_OtherGuestThreadTid(int index);
extern "C" unsigned long long TW2_GuestPcSamples();
extern "C" int TW2_GuestPcStarted();
extern "C" const char* TW2_DecodeGuestLr(uint32_t lr) __attribute__((weak));
extern "C" void TW2_DumpCodeWindow(uint32_t lr, const uint32_t* gpr) __attribute__((weak));  // 597: all-32-GPR (Instinct seq305)
extern "C" const char* TW2_EngageReport() __attribute__((weak));  // 597: [engage] counters
extern "C" const char* TW2_CbInFlightLine() __attribute__((weak));  // 597: blocking-callback watchdog
// 595 (audit C): role-based stall tracing - the ticker publishes each parked
// guest thread's actual wait handle (src/tw2_import_overrides.cpp).
extern "C" void TW2_TraceRoleHandle(uint32_t handle, uint32_t thread) __attribute__((weak));
// 595 (audit B): gated completion escape, ticked from here so it can fire
// even when no guest thread is parked in QueueFrame's Swap wait.
namespace renut::gpu::render_thread { bool CompletionEscapeTick(); }
// tw2de (2026-12-11, v99): how far the sampler's last iteration got, how many frame slots it refused to read, and the
// caller's own thread id, so every thread this port starts can be named in the log.
extern "C" const char* TW2_GuestPcStage();
extern "C" unsigned long long TW2_GuestPcSkipped();
extern "C" int TW2_SelfTid();
// tw2de (2026-12-15): how many kernel import stubs the port answers by address (src/tw2_import_stubs.cpp).
extern "C" int Tw2ImportStubCount();
// tw2de (2026-12-11, v100): the counters and the object behind the guest call the device-creation hook makes.
extern "C" const char* TW2_CriticalSectionReport();
extern "C" const char* TW2_HeapAllocReport();
extern "C" const char* TW2_EntryProbeReport();
// tw2de (2026-12-11, v101): renut's Direct3D_CreateDevice hook, wrapped at its dispatcher entry.
extern "C" const char* TW2_DeviceHookReport();
extern "C" void TW2_DeviceHookWrapper(PPCContext& ctx, uint8_t* base);
extern "C" void TW2_SetDeviceHookOriginal(void* fn);
// tw2de (2026-12-12, v102): the same wrap at 0x82D06BD8, the address the guest actually reaches. v101 wrapped
// 0x82D07C58 and the log shows it entered 0 times on all 33 heartbeats while renut's own line says the hook it runs
// is on sub_82D06BD8.
extern "C" const char* TW2_DeviceHookReport06BD8();
extern "C" void TW2_DeviceHookWrapper06BD8(PPCContext& ctx, uint8_t* base);
extern "C" void TW2_SetDeviceHookOriginal06BD8(void* fn);
// tw2de (2026-12-12, v103): the two edges of the device-creation call at the callee the image actually reaches. The
// dispatcher wraps above cannot see it: the recompiled call is a direct C++ call to the probe at 0x82D06BD8.
extern "C" const char* TW2_DeviceCallReport();
// tw2de (2026-12-12, v103): the guest's own path in the second after that call returns, and the renderer's counters.
extern "C" const char* TW2_AfterD3dLine();
extern "C" const char* TW2_RenderCountersReport();
// tw2de (2026-12-12, v104): the critical-section path, observed and not changed, and the host thread inside it.
extern "C" const char* TW2_CsHleReport();
extern "C" int TW2_CsHleInsideLeaveTid();
// tw2de (2026-12-10): every indirect call the generated code made to an address with nothing behind it.
extern "C" unsigned long long TW2_IndirectMissCount();
extern "C" uint32_t TW2_IndirectLastTarget();
extern "C" uint32_t TW2_IndirectLastSite();
// tw2de (2026-12-10, v86): whether the surface the run lives on is still there, from src/android_bridge.cpp.
extern "C" const char* TW2_SurfaceState();
// tw2de (2026-12-10): guest vtable methods the recompiler never emitted, registered natively (src/tw2_missing_funcs.cpp).
// v84 ran this on its own thread after the launch; v85 does not run it at all, because v84 showed the stall did not
// move and the extra thread is the only thing this build added that could burn a core. Kept for the next fix.
extern "C" void TW2_RegisterMissingFunctions();

extern const rex::PPCImageInfo PPCImageConfig;
extern "C" const char* TW2_AppFilesDir(void);

namespace {

void Say(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  Tw2Log::Write(ANDROID_LOG_INFO, "REXPROOF", "%s", buf);
}

// The same log, with room for a long line: the guest pc detail runs past the 512 bytes Say() keeps.
void SayLong(const char* fmt, ...) {
  char buf[1600];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  Tw2Log::Write(ANDROID_LOG_INFO, "REXPROOF", "%s", buf);
}

bool FileExists(const std::string& p) {
  struct stat st;
  return ::stat(p.c_str(), &st) == 0;
}

// work813: existence is not the right question for the xex (must be
// a regular file) or for mount/data roots (must be directories): a
// directory named default.xex passed the boot check and failed
// later inside LoadXexImage, and a regular file named globals/Data
// was mounted/listed as if it were a folder.
bool IsRegularFile(const std::string& p) {
  struct stat st;
  return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool IsDirectory(const std::string& p) {
  struct stat st;
  return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// tw2de (2026-12-09): the guest arena claims the fixed window 0x100000000..0x120000000 with MAP_FIXED, which
// replaces whatever is already there instead of failing. This prints what, if anything, already lives in that window
// and how big the process is, so a crash inside the mapping arrives with the window's contents in hand.
// tw2de (2026-12-11, v96): the guest address space, region by region. The v95 run kept faulting on guest 0x70090000
// while the guest's own stack pointer sat at 0x7008EB00, which says the region ends right there, and nothing in the log
// said what that region is or who made it. This prints every mapping inside guest space at boot and again at the
// destroy, so the next log answers that from the phone instead of from an inference.
void SayGuestMap(const char* when) {
  const unsigned long long lo = 0x100000000ull;
  const unsigned long long hi = 0x200000000ull;
  FILE* maps = ::fopen("/proc/self/maps", "r");
  if (!maps) {
    Say("%s: /proc/self/maps not readable", when);
    return;
  }
  char line[512];
  int shown = 0;
  unsigned long long covered = 0;
  while (::fgets(line, sizeof(line), maps)) {
    unsigned long long start = 0;
    unsigned long long end = 0;
    char perms[8] = {0};
    if (::sscanf(line, "%llx-%llx %7s", &start, &end, perms) != 3) continue;
    if (start >= hi || end <= lo) continue;
    covered += end - start;
    if (shown < 12) {
      line[::strcspn(line, "\n")] = 0;
      Say("%s: guest map: %s", when, line);
      shown++;
    }
  }
  ::fclose(maps);
  Say("%s: guest map: %d region(s) inside 0x100000000-0x200000000, 0x%llx bytes mapped in total", when, shown,
      covered);
}

void SayArenaWindow(const char* when) {
  const unsigned long long lo = 0x100000000ull;
  const unsigned long long hi = 0x120000000ull;
  int overlaps = 0;
  unsigned long long nearest_end = 0;
  FILE* maps = ::fopen("/proc/self/maps", "r");
  if (!maps) {
    Say("%s: /proc/self/maps not readable", when);
    return;
  }
  char line[512];
  while (::fgets(line, sizeof(line), maps)) {
    unsigned long long start = 0;
    unsigned long long end = 0;
    if (::sscanf(line, "%llx-%llx", &start, &end) != 2) continue;
    if (start < hi && end > lo) {
      if (overlaps < 3) {
        line[::strcspn(line, "\n")] = 0;
        Say("%s: window overlap: %s", when, line);
      }
      overlaps++;
    } else if (end <= lo && end > nearest_end) {
      nearest_end = end;
    }
  }
  ::fclose(maps);
  Say("%s: arena window 0x100000000-0x120000000 has %d existing mapping(s), nearest below ends at 0x%llx", when,
      overlaps, nearest_end);
  FILE* status = ::fopen("/proc/self/status", "r");
  if (!status) return;
  while (::fgets(line, sizeof(line), status)) {
    if (::strncmp(line, "VmPeak:", 7) == 0 || ::strncmp(line, "VmSize:", 7) == 0 ||
        ::strncmp(line, "VmRSS:", 6) == 0) {
      line[::strcspn(line, "\n")] = 0;
      Say("%s: %s", when, line);
    }
  }
  ::fclose(status);
}

std::string DirOf(const std::string& path) {
  size_t slash = path.find_last_of('/');
  if (slash == std::string::npos) return ".";
  // work813: "/default.xex" has its parent at the root; substr(0, 0)
  // gave an empty game root, which the runtime then mounted.
  if (slash == 0) return "/";
  return path.substr(0, slash);
}

// Implemented in src/tw2_gpu_plugin.cpp (compiled with the pinned SDK). The two SDKs declare
// rex::system::IGraphicsSystem identically, which is what makes this hand-off safe.
extern "C" void* TW2_LoadXenosGpuPlugin(const char* log_sink) __attribute__((weak));

// tw2de (2026-12-10): what the guest's threads are actually doing, as numbers.
//
// The 00:16 run on the phone printed "alive ... running=1" for ninety seconds and nothing else, and a log like that
// cannot tell a guest that is loading from a guest parked on a kernel object. A parked thread burns no CPU and a
// loading one burns a core, so the heartbeat now samples the process and every thread's CPU from /proc and prints
// the delta. kClockTicksPerSecond is USER_HZ, 100 on arm64 Android.
constexpr unsigned long long kClockTicksPerSecond = 100;

// tw2de (2026-12-10): v75's sampler reported 0% CPU for all 34 threads because sscanf never parsed anything:
// the format began with %*c on the string after ')', and %c does not skip whitespace, so it ate the space and
// the next conversion failed on the state letter. Reproduced on the host with this exact code (sscanf -> 0).
// A failed parse printed zeros, which looked exactly like an idle guest, so the parse result is now reported
// and a broken parse says so instead of looking like an answer.
struct ThreadStat {
  unsigned long long ticks = 0;
  char comm[20] = {0};
  char state = '?';
  bool ok = false;
};

// The busiest thread in the last window, with what the kernel says it is doing: state R means it is on a CPU,
// S/D means it is parked, and wchan names the kernel wait it is parked in (0 while running).
struct ThreadHot {
  int tid = 0;
  char comm[20] = {0};
  char state = '?';
  unsigned long long delta = 0;
  char wchan[40] = {0};
};

constexpr int kMaxThreads = 256;
constexpr int kHotSlots = 4;

struct CpuSample {
  unsigned long long ticks = 0;  // process utime+stime, in clock ticks
  int threads = 0;
  int running = 0;               // threads in state R right now
  int blocked = 0;               // threads in state S or D right now
  bool parsed = false;           // /proc/self/stat parsed; false means the numbers here mean nothing
  ThreadHot hot[kHotSlots];
  int hot_count = 0;
  long long window_ms = 0;  // work969: actual span the hot deltas cover
};

bool ParseThreadStat(const char* path, ThreadStat* out) {
  FILE* f = ::fopen(path, "r");
  if (!f) return false;
  char buf[1024];
  if (::fgets(buf, sizeof(buf), f)) {
    const char* lp = ::strchr(buf, '(');
    const char* rp = ::strrchr(buf, ')');
    if (lp && rp && rp > lp) {
      size_t n = static_cast<size_t>(rp - lp - 1);
      if (n >= sizeof(out->comm)) n = sizeof(out->comm) - 1;
      ::memcpy(out->comm, lp + 1, n);
      out->comm[n] = '\0';
      // The space between ')' and the state letter is what broke the v75 parse: skip it, then read state as %*c.
      const char* p = rp + 1;
      while (*p == ' ') ++p;
      if (*p != '\0') out->state = *p;
      unsigned long long utime = 0;
      unsigned long long stime = 0;
      // After the comm field: state, then ppid..cmajflt (ten fields), then utime and stime.
      if (::sscanf(p, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) == 2) {
        out->ticks = utime + stime;
        out->ok = true;
      }
    }
  }
  ::fclose(f);
  return out->ok;
}

// Ticks from the previous sample, so the report names what used CPU in this window. v75 tracked the highest
// cumulative total instead, which kept a thread that ran early and then blocked on screen as "busiest" forever.
struct PrevTick {
  int tid = 0;
  unsigned long long ticks = 0;
};
PrevTick g_prev_ticks[kMaxThreads];
int g_prev_count = 0;

unsigned long long PrevTicksFor(int tid) {
  for (int i = 0; i < g_prev_count; ++i) {
    if (g_prev_ticks[i].tid == tid) return g_prev_ticks[i].ticks;
  }
  return 0;
}

void ReadWchan(int tid, char* out, size_t cap) {
  out[0] = '\0';
  char path[96];
  ::snprintf(path, sizeof(path), "/proc/self/task/%d/wchan", tid);
  FILE* f = ::fopen(path, "r");
  if (!f) return;
  if (::fgets(out, static_cast<int>(cap), f)) {
    size_t n = ::strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
  }
  ::fclose(f);
}

// work969: track_hot=false for TW2_ProcessCpuPercent: it shared the
// prev-tick table, so a HUD poll between heartbeats reset the hot
// window and the heartbeat labelled a fraction of its window (or a
// multiple, after a long report) as the whole window.
CpuSample ReadCpu(bool track_hot = true) {
  // work819: g_prev_ticks/g_prev_count are plain globals and this is
  // called from the boot heartbeat AND TW2_ProcessCpuPercent (HUD);
  // concurrent calls raced the prev-tick table. Serialise the scan.
  static std::mutex read_cpu_lock;
  std::lock_guard<std::mutex> guard(read_cpu_lock);
  CpuSample s;
  static std::chrono::steady_clock::time_point prev_at{};
  const auto now_at = std::chrono::steady_clock::now();
  if (track_hot && prev_at.time_since_epoch().count() != 0)
    s.window_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_at - prev_at).count();
  ThreadStat self;
  s.parsed = ParseThreadStat("/proc/self/stat", &self);
  s.ticks = self.ticks;
  DIR* d = ::opendir("/proc/self/task");
  if (!d) return s;
  PrevTick next[kMaxThreads];
  int next_count = 0;
  while (struct dirent* e = ::readdir(d)) {
    if (e->d_name[0] == '.') continue;
    const int tid = ::atoi(e->d_name);
    if (tid <= 0) continue;
    char path[96];
    ::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    ThreadStat st;
    if (!ParseThreadStat(path, &st)) continue;
    s.threads++;
    if (st.state == 'R') {
      s.running++;
    } else if (st.state == 'S' || st.state == 'D') {
      s.blocked++;
    }
    if (next_count < kMaxThreads) {
      next[next_count].tid = tid;
      next[next_count].ticks = st.ticks;
      next_count++;
    }
    if (!track_hot) continue;
    const unsigned long long prev = PrevTicksFor(tid);
    const unsigned long long delta = st.ticks >= prev ? st.ticks - prev : 0;
    if (delta == 0) continue;
    int slot = -1;
    for (int i = 0; i < s.hot_count; ++i) {
      if (delta > s.hot[i].delta) {
        slot = i;
        break;
      }
    }
    if (slot < 0) {
      if (s.hot_count >= kHotSlots) continue;
      slot = s.hot_count++;
    } else if (!Heartbeat724Escape() && s.hot_count < kHotSlots) {
      // work724: head shifted within the old count, overwriting the last
      // entry and never growing the list when inserting mid-list.
      ++s.hot_count;
    }
    for (int i = s.hot_count - 1; i > slot; --i) s.hot[i] = s.hot[i - 1];
    s.hot[slot].tid = tid;
    ::snprintf(s.hot[slot].comm, sizeof(s.hot[slot].comm), "%s", st.comm);
    s.hot[slot].state = st.state;
    s.hot[slot].delta = delta;
    ReadWchan(tid, s.hot[slot].wchan, sizeof(s.hot[slot].wchan));
  }
  ::closedir(d);
  if (track_hot) {
    for (int i = 0; i < next_count; ++i) g_prev_ticks[i] = next[i];
    g_prev_count = next_count;
    prev_at = now_at;
  }
  return s;
}

rex::Runtime* g_runtime = nullptr;
static std::atomic<int> g_rex_boot_started{0};
// tw2de (2026-12-09): which renderer the runtime config got, for the HUD: 0 none (headless),
// 1 the SDK's Xenos Vulkan plugin, 2 the port's own renderer (tw2de_renderer=renut).
static std::atomic<int> g_rex_graphics_mode{0};
static std::atomic<int> g_rex_guest_running{0};
static std::atomic<int> g_runtime_setup_ok{0};

void BootThread(std::string xex_path) {
  // tw2de (2026-12-08): v57 handed the runtime a relative "." root because Java passes just "default.xex", and
  // Runtime::Setup failed with 0xC0000001. Resolve to an absolute path here as well, so this path is correct even if a
  // caller forgets, and print every path it uses so a second failure names itself.
  std::error_code ec;
  // tw2de (2026-12-09): a relative or empty path must never reach the runtime. absolute("") is the process working
  // directory ("/"), the runtime mounts DirOf(that) as \Device\Harddisk0\Partition1, and the mount then "succeeds"
  // over the wrong directory: the log said "entry not found for game:\default.xex" with a Partition1 that resolved.
  if (xex_path.empty()) {
    Say("boot: empty xex path, refusing to start the runtime");
    return;
  }
  std::filesystem::path abs_xex = std::filesystem::absolute(xex_path, ec);
  const std::string xex = (ec || abs_xex.empty()) ? xex_path : abs_xex.string();
  const std::string game_root = DirOf(xex);
  ::Tw2SetGameRoot(game_root.c_str());  // tw2de (2026-12-17): the stream probe stats guest paths against it
  const char* files = TW2_AppFilesDir();
  const std::string files_dir = (files && files[0]) ? files : "/data/local/tmp";
  // work813: rex-user is where saves/profile live; its creation
  // failing (or the /data/local/tmp fallback, unwritable by the app)
  // used to be silent, so every save failed inside the SDK with no
  // line naming the unwritable user dir. Name it; boot continues.
  {
    std::error_code user_ec, cache_ec;
    std::filesystem::create_directories(files_dir + "/rex-user", user_ec);
    std::filesystem::create_directories(files_dir + "/rex-cache", cache_ec);
    // work965: existence as a directory was the whole check, so a
    // pre-existing rex-user the app cannot write (shell-owned copy in
    // the /data/local/tmp fallback, permissions damage) passed silently
    // and every save/profile write failed inside the SDK unnamed --
    // the exact silence work813 set out to remove.
    if (!IsDirectory(files_dir + "/rex-user"))
      Say("boot: WARNING user dir %s/rex-user is not a directory (%s); saves/profile will fail",
          files_dir.c_str(), user_ec.message().c_str());
    else if (::access((files_dir + "/rex-user").c_str(), W_OK | X_OK) != 0)
      Say("boot: WARNING user dir %s/rex-user is not writable (errno %d: %s); saves/profile will fail",
          files_dir.c_str(), errno, std::strerror(errno));
    if (!IsDirectory(files_dir + "/rex-cache"))
      Say("boot: WARNING cache dir %s/rex-cache is not a directory (%s)",
          files_dir.c_str(), cache_ec.message().c_str());
    else if (::access((files_dir + "/rex-cache").c_str(), W_OK | X_OK) != 0)
      Say("boot: WARNING cache dir %s/rex-cache is not writable (errno %d: %s)",
          files_dir.c_str(), errno, std::strerror(errno));
  }

  Say("xex (absolute): %s (exists: %s)", xex.c_str(), FileExists(xex) ? "yes" : "no");
  if (!IsRegularFile(xex)) {
    Say("boot: %s is not a file, refusing to mount %s as the game root", xex.c_str(), game_root.c_str());
    return;
  }
  Say("game root (absolute): %s (exists: %s)", game_root.c_str(), FileExists(game_root) ? "yes" : "no");
  Say("user dir %s/rex-user, cache dir %s/rex-cache", files_dir.c_str(), files_dir.c_str());

  // tw2de (2026-12-09): the runtime's Android platform init was never called in this app, and that is what broke
  // Setup. rex::memory::AndroidInitialize() dlopen()s libandroid.so and resolves ASharedMemory_create; in the SDK the
  // only caller is the SDL windowed-app entry point (src/ui/windowed_app_main_sdl.cpp), which this app does not use,
  // so nothing in this repo called it. With the pointer null, CreateFileMappingHandle falls back to /dev/ashmem,
  // which Android denies to apps targeting API 29 and later, so the 4.5 GB guest mapping could not be created and
  // Memory::Initialize returned false: Runtime::Setup then failed with 0xC0000001 from the memory-init site.
  {
    Say("android init: calling memory and thread platform init");
    rex::memory::AndroidInitialize();
    Say("android init: memory init returned");
    rex::thread::AndroidInitialize();
    Say("android init: thread init returned");
    SayArenaWindow("after android init");
    SayGuestMap("after android init");
    // The same call the guest arena makes, through the runtime's own function, so this line reports whether the
    // fix took effect rather than leaving a bare status code behind.
    const size_t arena = static_cast<size_t>(0x120000000ull) + static_cast<size_t>(rex::memory::page_size());
    const std::filesystem::path probe_name("tw2_arena_probe");
    rex::memory::FileMappingHandle probe =
        rex::memory::CreateFileMappingHandle(probe_name, arena, rex::memory::PageAccess::kReadWrite, false);
    if (probe == rex::memory::kFileMappingHandleInvalid) {
      Say("android init: the 4.5 GB arena handle FAILED (errno %d: %s)", errno, std::strerror(errno));
    } else {
      Say("android init: 4.5 GB arena handle ok (fd %d), closed again", static_cast<int>(probe));
      rex::memory::CloseFileMappingHandle(probe, probe_name);
    }
  }

  // tw2de (2026-12-09): the sink has to be the app-private log, not the public one. Java copies the private log over
  // the public one and truncates it, so a line written only to the public file disappears on the next copy. v58 wrote
  // the runtime's lines to the public file and every one of them was wiped, which is why the log held our REXPROOF
  // lines and nothing from the runtime.
  {
    rex::LogConfig log_config;
    log_config.default_level = spdlog::level::debug;
    // v68: also send the runtime logger to stderr, which is already pointed at the log file. v66
    // aborted with no runtime line in the log at all, and the file sink is the one place that could
    // have said why; a second path to the same file costs nothing.
    log_config.log_to_console = true;
    const char* private_log = Tw2Log::PrivateFilePath();
    const char* public_log = Tw2Log::FilePath();
    const char* sink_path = (private_log && private_log[0]) ? private_log : public_log;
    if (sink_path && sink_path[0]) log_config.log_file = sink_path;
    rex::InitLogging(log_config);
    Say("runtime logger: level debug, sink %s", (sink_path && sink_path[0]) ? sink_path : "(none)");
  }

  if (!IsRegularFile(xex)) {
    Say("FAIL: the image file is not readable at %s", xex.c_str());
    return;
  }

  // tw2de (2026-12-09): the guest heap is 4 GB. Reserve and release that much address space before Setup, so a limit on
  // this device is visible in the log even if the runtime's own logger says nothing.
  {
    const size_t four_gb = static_cast<size_t>(4) << 30;
    void* probe = ::mmap(nullptr, four_gb, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (probe == MAP_FAILED) {
      Say("probe: a 4 GB reservation FAILED (errno %d: %s)", errno, std::strerror(errno));
    } else {
      Say("probe: a 4 GB reservation succeeded at %p, released", probe);
      ::munmap(probe, four_gb);
    }
  }

  // tw2de (2026-12-09): the runtime keeps its own on-disk index of the game folder
  // (<parent of the folder>/cache/vfs_index_<folder>.bin, and his Download/1/cache already holds one), and it mounts
  // a HostPathDevice even when listing the folder returns nothing - Initialize() only fails when the path does not
  // exist. That is a mount that succeeds with an empty tree, which is exactly how "entry not found for
  // game:\default.xex" can sit next to a file that is plainly there. Force the full rescan and the mount log line, so
  // the runtime itself prints the root it mounted and how many entries it found in it.
  rex::cvar::SetFlagByName("vfs_redo_index", "true");
  rex::cvar::SetFlagByName("log_diagnostics", "true");
  Say("vfs: forcing a full rescan of the game folder and its mount line (vfs_redo_index, log_diagnostics)");

  g_runtime = new rex::Runtime(game_root, files_dir + "/rex-user", std::filesystem::path(),
                               files_dir + "/rex-cache");

  rex::RuntimeConfig config;
  config.kernel_init = rex::kernel::InitializeKernel;
  // tw2de (2026-12-09): the port's own renderer comes first. The engine's Direct3D hooks (343 of them,
  // renut_engine/gpu/d3d/hooks/) are strong definitions of the guest's function symbols, so a guest call to
  // D3DDevice_Swap or any of the others reaches the engine instead of the generated weak body - but every hook
  // asks tw2de::renut_gpu::Active() first, which reads the SDK cvar tw2de_renderer (default "native") and falls
  // through to the game's original function when it is not "renut". Nothing in this port ever set that cvar, so
  // v71 created the plume device (status line: renut/plume, VK ACTIVE) and then fed it nothing: the guest's
  // Direct3D ran the original recompiled bodies into GPU registers with no graphics system behind them. Set it
  // here, before the guest starts, and leave the SDK's Xenos graphics system off the config: Renut draws the
  // guest's Direct3D itself through plume, so a graphics system would be a second renderer nothing calls.
  // tw2de (2026-12-09): wait for the port's renderer before deciding, because this thread starts the moment the
  // flag is found and the device is created on the surface's thread: a check that ran a few hundred ms too early
  // would take the plugin branch on a build where the port's renderer comes up a moment later. Five seconds is far
  // longer than the device takes, and the guest has not been created yet, so nothing is delayed that would run.
  bool renut_renderer = RendererSelect::RenutDeviceReady();
  for (int i = 0; !renut_renderer && i < 50; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    renut_renderer = RendererSelect::RenutDeviceReady();
  }
  if (renut_renderer) {
    const bool set = rex::cvar::SetFlagByName("tw2de_renderer", "renut");
    g_rex_graphics_mode.store(2);
    Say("gpu: renut engine is the renderer (tw2de_renderer=renut, cvar set=%d); no SDK graphics system",
        static_cast<int>(set));
  } else if (TW2_LoadXenosGpuPlugin) {
    // tw2de (2026-12-09): the fallback, the SDK's own Xenos GPU emulation (librexgpu-xenos.so, packaged in the
    // APK's lib dir); src/tw2_gpu_plugin.cpp loads it because the SDK's own loader looks next to /proc/self/exe.
    void* gpu = TW2_LoadXenosGpuPlugin(Tw2Log::PrivateFilePath());
    if (gpu) {
      config.graphics.reset(static_cast<rex::system::IGraphicsSystem*>(gpu));
      g_rex_graphics_mode.store(1);
      Say("gpu: Xenos Vulkan graphics system attached to the runtime config");
    } else {
      Say("gpu: no graphics system attached; this boot stays headless (see the gpu plugin line above)");
    }
  } else {
    Say("gpu: plugin loader not present in this build; booting headless");
  }
  // No graphics system, audio or input: this proves the kernel and the guest, not rendering.

  struct stat xst {};
  const long long xex_size = (::stat(xex.c_str(), &xst) == 0) ? static_cast<long long>(xst.st_size) : -1LL;
  SayArenaWindow("before Setup");
  SayGuestMap("before Setup");
  Say("calling Setup: root %s, xex %s, %lld bytes", game_root.c_str(), xex.c_str(), xex_size);
  const uint32_t setup = static_cast<uint32_t>(g_runtime->Setup(PPCImageConfig, std::move(config)));
  Say("Runtime::Setup status=0x%08X", setup);
  // tw2de (2026-12-14): the game opens paths with no drive on them - "globals\gui\loadingscreens\" - and the
  // runtime's VFS resolves by device prefix, so every one of those failed with "VFS: 'globals' -> [no device]"
  // and NtCreateFile returned 0xc000000f. On the console those are relative to the title's own device, so the
  // same directory the game is mounted from is registered under the name the game uses. Read-only: these are
  // the title's own data files.
  if (setup == 0 && g_runtime->file_system()) {
    // The mount root has to be the directory that actually contains "gui": the game opens globals\gui\... and the
    // first attempt mounted the game folder, which has 87 entries and none of them gui. The candidates are tried in
    // order and the first one that holds gui wins, each one logged with what it was rejected for, so one log names
    // the right root instead of one build per guess. If none has it, the old behaviour stands and nothing regresses.
    const auto has_entry = [](const std::string& dir, const char* name) -> bool {
      DIR* d = ::opendir(dir.c_str());
      if (!d)
        return false;
      bool found = false;
      const size_t len = std::strlen(name);
      while (const dirent* e = ::readdir(d)) {
        if (std::strlen(e->d_name) == len && strncasecmp(e->d_name, name, len) == 0) {
          // work928: type-blind match counted a regular file named gui
          // as the gui directory; that candidate then won the mount and
          // every globals\gui\... open failed under it, while a real
          // gui directory later in the candidate/walk order never got
          // tried. The mount root must hold a gui directory (stat
          // follows a symlink to one).
          found = IsDirectory(dir + "/" + e->d_name);
          if (found) break;  // work928: a gui file must not hide a GUI directory beside it
        }
      }
      ::closedir(d);
      return found;
    };
    std::string globals_root;
    // tw2de (2026-12-15): the fast path first, cheapest to the known layout. His rip has gui at
    // Witcher2/Data/globals/gui, so that candidate leads; the rest are the earlier guesses and cost one opendir each.
    for (const std::string& candidate :
         {game_root + "/Data/globals", game_root + "/globals", game_root + "/game/globals", game_root + "/Game/globals",
          game_root + "/game", game_root + "/Game", game_root}) {
      if (has_entry(candidate, "gui")) {
        globals_root = candidate;
        Say("vfs: globals root %s (has gui)", candidate.c_str());
        break;
      }
      Say("vfs: globals root %s rejected (no gui entry)", candidate.c_str());
    }
    // tw2de (2026-12-15): and if none of those is it, look for the folder instead of guessing another root. The game
    // opens globals\gui\loadingscreens\, so what has to be mounted is the PARENT of a directory named gui - never gui
    // itself, and never the game root's Data folder, which holds other things the game also opens. Bounded three ways
    // (depth, directories read, wall time) so a large tree cannot stall the boot; every directory it read is logged so
    // the next log shows what the walk saw.
    if (globals_root.empty()) {
      const auto started = std::chrono::steady_clock::now();
      constexpr int kMaxDepth = 5;
      constexpr size_t kMaxDirs = 4000;
      constexpr auto kMaxTime = std::chrono::milliseconds(4000);
      struct Found {
        std::string parent;
        int depth;
      };
      std::vector<Found> found;
      std::vector<std::pair<std::string, int>> queue;
      queue.emplace_back(game_root, 0);
      size_t head = 0, visited = 0, rejected = 0, logged = 0;
      bool stopped_dirs = false, stopped_time = false;
      while (head < queue.size()) {
        if (visited >= kMaxDirs) {
          stopped_dirs = true;
          break;
        }
        if (std::chrono::steady_clock::now() - started > kMaxTime) {
          stopped_time = true;
          break;
        }
        const std::string dir = queue[head].first;
        const int depth = queue[head].second;
        ++head;
        DIR* d = ::opendir(dir.c_str());
        if (!d)
          continue;
        ++visited;
        bool has_gui = false;
        std::vector<std::string> subdirs;
        size_t entries_seen = 0;
        while (const dirent* e = ::readdir(d)) {
          const char* n = e->d_name;
          if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0')))
            continue;
          // work965: the stated bounds (dirs read, wall time) did not
          // bound this loop or the queue: one huge directory was scanned
          // whole and every entry queued (DT_UNKNOWN files included), so
          // a large tree could stall boot and grow the queue without
          // limit before either bound was re-checked. Cap the pending
          // queue at the dirs bound and re-check the clock in the scan.
          if ((++entries_seen % 1024) == 0 &&
              std::chrono::steady_clock::now() - started > kMaxTime) {
            stopped_time = true;
            break;
          }
          // work928: as has_entry above, a file named gui is not the
          // gui directory the globals mount has to serve.
          if (strcasecmp(n, "gui") == 0 && IsDirectory(dir + "/" + n))
            has_gui = true;
          // work965: a symlinked directory was never traversed (DT_LNK),
          // though a gui symlink counts above and the fast candidates
          // follow symlinks via opendir; a layout reached through a
          // symlinked intermediate folder was invisible to the walk.
          // Depth + queue caps bound symlink cycles.
          if (depth + 1 <= kMaxDepth && subdirs.size() < kMaxDirs &&
              queue.size() - head + subdirs.size() < kMaxDirs &&
              (e->d_type == DT_DIR || e->d_type == DT_UNKNOWN ||
               (e->d_type == DT_LNK && IsDirectory(dir + "/" + n))))
            subdirs.emplace_back(n);
        }
        ::closedir(d);
        if (has_gui) {
          found.push_back({dir, depth});
          Say("vfs: gui walk: gui found in %s (depth %d)", dir.c_str(), depth);
        } else {
          ++rejected;
          if (logged < 60) {
            Say("vfs: gui walk: no gui in %s (depth %d)", dir.c_str(), depth);
            ++logged;
          }
        }
        for (const std::string& sub : subdirs)
          queue.emplace_back(dir + "/" + sub, depth + 1);
      }
      Say("vfs: gui walk: %zu directories read, %zu without gui, %zu with gui, %zu queued but not read%s%s", visited,
          rejected, found.size(), queue.size() - head, stopped_dirs ? " (directory bound reached)" : "",
          stopped_time ? " (time bound reached)" : "");
      int best_depth = 1 << 30;
      for (const Found& f : found) {
        const size_t slash = f.parent.find_last_of('/');
        const std::string base = slash == std::string::npos ? f.parent : f.parent.substr(slash + 1);
        if (strcasecmp(base.c_str(), "globals") == 0 && f.depth < best_depth) {
          best_depth = f.depth;
          globals_root = f.parent;
        }
      }
      if (globals_root.empty() && !found.empty()) {
        best_depth = 1 << 30;
        for (const Found& f : found) {
          if (f.depth < best_depth) {
            best_depth = f.depth;
            globals_root = f.parent;
          }
        }
        Say("vfs: gui walk: no gui folder sits in a directory named globals; using the shallowest, %s",
            globals_root.c_str());
      }
      if (!globals_root.empty())
        Say("vfs: gui walk chose %s (gui at depth %d)", globals_root.c_str(), best_depth);
    }
    if (globals_root.empty()) {
      globals_root = IsDirectory(game_root + "/globals") ? (game_root + "/globals") : game_root;
      Say("vfs: no candidate has a gui entry; mounting %s as before", globals_root.c_str());
    }
    // tw2de (2026-12-15): "globals" as a third name. The game opens both globals\gui\loadingscreens\ and
    // globals\gui\, and the 02:32 log has the second form fail at device resolution ("VFS: 'globals' -> [no device]")
    // while the first resolves on device 'globals\'. Registering the bare name answers that form too; a longer mount
    // path still wins for the paths that carry a separator.
    // tw2de (2026-12-15): the game asks for game:\data\config\... and every one of those opens fails while its siblings
    // in the same folder open, so the question is whether the folder is there at all. This says, in the log, what the
    // root holds and what Data holds, with the case as it is on disk - no guessing from a failed open.
    {
      const auto list_dir = [](const std::string& dir, char* out, size_t cap) {
        DIR* d = ::opendir(dir.c_str());
        if (d == nullptr) {
          std::snprintf(out, cap, "MISSING");
          return;
        }
        size_t used = 0;
        int shown = 0;
        while (const dirent* e = ::readdir(d)) {
          const char* n = e->d_name;
          if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0')))
            continue;
          const int wrote = std::snprintf(out + used, cap > used ? cap - used : 0, "%s%s", shown ? " " : "", n);
          if (wrote <= 0 || size_t(wrote) >= (cap > used ? cap - used : 0))
            break;
          used += size_t(wrote);
          if (++shown >= 40) {
            std::snprintf(out + used, cap > used ? cap - used : 0, " ...");
            break;
          }
        }
        ::closedir(d);
        if (shown == 0)
          std::snprintf(out, cap, "(empty)");
      };
      static char root_list[900];
      list_dir(game_root, root_list, sizeof(root_list));
      Say("vfs: game root %s holds: %s", game_root.c_str(), root_list);
      // The Data folder in whichever case it is spelled, and then its config child.
      std::string data_dir;
      for (const char* name : {"Data", "data", "DATA"}) {
        if (IsDirectory(game_root + "/" + name)) {
          data_dir = game_root + "/" + name;
          break;
        }
      }
      if (data_dir.empty()) {
        Say("vfs: no Data folder under the game root at all");
      } else {
        static char data_list[900];
        list_dir(data_dir, data_list, sizeof(data_list));
        Say("vfs: %s holds: %s", data_dir.c_str(), data_list);
        bool config_found = false;
        for (const char* name : {"config", "Config", "CONFIG"}) {
          if (IsDirectory(data_dir + "/" + name)) {
            static char config_list[900];
            list_dir(data_dir + "/" + name, config_list, sizeof(config_list));
            Say("vfs: %s/%s holds: %s", data_dir.c_str(), name, config_list);
            config_found = true;
            break;
          }
        }
        if (!config_found)
          Say("Data\\config is missing from the game folder: the game's settings cannot be loaded (every config path the "
              "engine asks for will fail, and the INIs are the game's own files - the port does not invent them)");
      }
    }
    for (const char* mount : {"globals\\", "globals:", "globals"}) {
      auto device = std::make_unique<rex::filesystem::HostPathDevice>(mount, globals_root, true);
      if (device->Initialize()) {
        Say("vfs: mounted %s -> %s", mount, globals_root.c_str());
        g_runtime->file_system()->RegisterDevice(std::move(device));
      } else {
        Say("vfs: could not mount %s -> %s", mount, globals_root.c_str());
      }
    }
  }
  // tw2de (2026-12-11, v97): the first moment the guest arena exists. v96 printed the map before Setup and got
  // "0 region(s)", which was correct and useless.
  SayGuestMap("after Setup");
  // tw2de (2026-12-11, v98): the guest keeps its thread stacks in 0x70000000-0x7F000000, and a page in that range the
  // SDK has not committed stays PROT_NONE. The runtime's access-violation callback only commits pages that belong to its
  // physical heap, so for this range it refuses and the guest re-executes the same store for as long as the app runs.
  // The v97 run is exactly that loop, on the main guest thread, writing guest 0x700D0000, 66,589 identical lines and no
  // progress. The range is made writable here, once, so a thread stack can be written whatever the bookkeeping says.
  // Nothing new is committed by doing this: the arena behind it is already an ashmem mapping, and pages are backed only
  // when they are touched.
  if (g_runtime->memory() != nullptr && g_runtime->memory()->virtual_membase() != nullptr) {
    uint8_t* vm = g_runtime->memory()->virtual_membase();
    void* lo = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(vm) + 0x70000000ull);
    const size_t len = 0x0F000000ull;
    const int rc = ::mprotect(lo, len, PROT_READ | PROT_WRITE);
    Say("guest stack heap 0x70000000-0x7F000000 made writable: mprotect %s (errno %d)",
        rc == 0 ? "ok" : "FAILED", rc == 0 ? 0 : errno);
  } else {
    Say("guest stack heap: no guest memory base yet; the stack range stays as the SDK left it");
  }
  // tw2de (2026-12-11, v101): renut's Direct3D_CreateDevice hook, wrapped at its dispatcher entry.
  // v99 and v100 put the main guest thread inside this hook with the guest lr frozen at the call that entered it, and
  // the probe line that would follow the hook never appears, so the hook has not returned. Wrapping the entry puts the
  // two edges of that call in the log: if "device hook: returned" never shows up, the hook is where the thread lives.
  //
  // tw2de (2026-12-12, v102): v101 wrapped 0x82D07C58, which is the address renut's hook carried before it was moved,
  // and the run shows that entry entered 0 times on every heartbeat. The address the guest does reach is 0x82D06BD8:
  // renut's own line in the same log says "Direct3D_CreateDevice_hook on sub_82D06BD8 entered (call 1)", and the guest
  // probe sitting on that same dispatcher entry logged its call 1 right beside it. So the wrap moves there and
  // 0x82D07C58 stays wrapped as a second counter, so the log keeps showing which of the two the guest uses.
  if (setup == 0) {
    rex::Runtime* hook_runtime = rex::Runtime::instance();
    rex::runtime::FunctionDispatcher* hook_dispatcher =
        hook_runtime != nullptr ? hook_runtime->function_dispatcher() : nullptr;
    if (hook_dispatcher == nullptr) {
      Say("device hook: no function dispatcher; neither 0x82D06BD8 nor 0x82D07C58 is wrapped");
    } else {
      ::PPCFunc* entry06bd8 = hook_dispatcher->GetFunction(0x82D06BD8u);
      Say("device hook: entry 0x82D06BD8 %s", entry06bd8 != nullptr ? "registered" : "EMPTY");
      if (entry06bd8 != nullptr) {
        TW2_SetDeviceHookOriginal06BD8(reinterpret_cast<void*>(entry06bd8));
        const bool wrapped = hook_dispatcher->SetFunction(0x82D06BD8u, &TW2_DeviceHookWrapper06BD8);
        Say("device hook: wrapper at 0x82D06BD8 installed %s", wrapped ? "ok" : "REFUSED");
      }
      ::PPCFunc* original = hook_dispatcher->GetFunction(0x82D07C58u);
      Say("device hook: entry 0x82D07C58 %s", original != nullptr ? "registered" : "EMPTY");
      if (original != nullptr) {
        TW2_SetDeviceHookOriginal(reinterpret_cast<void*>(original));
        const bool wrapped = hook_dispatcher->SetFunction(0x82D07C58u, &TW2_DeviceHookWrapper);
        Say("device hook: wrapper at 0x82D07C58 installed %s", wrapped ? "ok" : "REFUSED");
      }
    }
  }
  // tw2de (2026-12-19): the movie's USM header arena, counted through the two virtual doors the arena object carries.
  // Both are reached by an indirect call out of a vtable, so repointing the dispatcher entry catches every use that
  // matters while the real body still runs. Nothing about the answer changes; see src/tw2_missing_funcs.cpp.
  if (setup == 0) {
    rex::Runtime* arena_runtime = rex::Runtime::instance();
    rex::runtime::FunctionDispatcher* arena_dispatcher =
        arena_runtime != nullptr ? arena_runtime->function_dispatcher() : nullptr;
    if (arena_dispatcher == nullptr) {
      Say("arena probe: no function dispatcher; the USM arena is not counted");
    } else {
      ::PPCFunc* arena_alloc = arena_dispatcher->GetFunction(0x828A25F0u);
      ::PPCFunc* arena_release = arena_dispatcher->GetFunction(0x828A26E0u);
      Say("arena probe: 0x828A25F0 %s, 0x828A26E0 %s", arena_alloc != nullptr ? "registered" : "EMPTY",
          arena_release != nullptr ? "registered" : "EMPTY");
      if (arena_alloc != nullptr && arena_release != nullptr) {
        TW2_SetArenaProbeOriginals(reinterpret_cast<void*>(arena_alloc), reinterpret_cast<void*>(arena_release));
        const bool a = arena_dispatcher->SetFunction(0x828A25F0u, &Tw2ArenaAllocProbe);
        const bool r = arena_dispatcher->SetFunction(0x828A26E0u, &Tw2ArenaReleaseProbe);
        Say("arena probe: installed %s / %s", a ? "ok" : "REFUSED", r ? "ok" : "REFUSED");
      }
    }
  }

  if (setup != 0) {
    Say("FAIL: Runtime::Setup did not succeed (0x%08X)", setup);
    // tw2de (2026-12-09): this line used to run a control Setup with no game root and call a repeat failure "memory
    // init". That conclusion is only valid when no runtime is already live: a second Setup fails on the singleton
    // before it looks at memory or the VFS at all, and his 22:47 log shows exactly that - a first boot that mounted the
    // folder, loaded the image and launched the module, then a second surface reporting "global instance already
    // exists". So the control runs only when this is the first attempt in the process.
    if (g_runtime_setup_ok.load() != 0) {
      Say("BISECT: skipped, a runtime from an earlier boot in this process is already set up; 0xC0000001 here is the "
          "singleton, not memory init");
      return;
    }
    // tw2de (2026-12-09): name the failing step without depending on the runtime's logger. Setup returns
    // 0xC0000001 from three places: a second Setup on a live instance, memory init, and VFS setup. The only one that
    // depends on the game root is VFS, so a second Setup with an empty root skips it: if that one succeeds, the game
    // root was the failure; if it fails the same way, the failure is memory init (the singleton cannot be it, because
    // the failed Setup already shut itself down).
    rex::Runtime* probe_runtime =
        new rex::Runtime(std::string(), files_dir + "/rex-user", std::filesystem::path(), files_dir + "/rex-cache");
    rex::RuntimeConfig probe_config;
    probe_config.kernel_init = rex::kernel::InitializeKernel;
    const uint32_t probe_setup = static_cast<uint32_t>(probe_runtime->Setup(PPCImageConfig, std::move(probe_config)));
    Say("BISECT: Setup with no game root (VFS skipped) status=0x%08X -> %s", probe_setup,
        probe_setup == 0 ? "the game root / VFS setup was the failure"
                         : "the failure is before VFS: memory init on this device");
    delete probe_runtime;
    return;
  }

  g_runtime_setup_ok.store(1);
  uint8_t* membase = g_runtime->memory() ? g_runtime->memory()->virtual_membase() : nullptr;
  g_tw2_guest_arena.store(membase, std::memory_order_release);  // tw2de (2026-12-16): for TW2_GuestArenaBase
  Say("guest memory base %p", static_cast<void*>(membase));
  // tw2de (2026-12-16): the dispatcher's lock, so a FORTIFY "destroyed mutex (0x...)" address in the same run can be
  // matched to an object instead of guessed at. The dispatcher's recursive_mutex is at dispatcher+0xa8 (this SDK
  // build's own offsets: ResolveIndirectFunction loads the dispatcher from Runtime+0xa0 and both it and GetFunction
  // lock +0xa8).
  if (auto* dispatcher = g_runtime->function_dispatcher()) {
    g_tw2_dispatcher.store(static_cast<void*>(dispatcher), std::memory_order_release);
    Say("dispatcher %p, its dispatch mutex %p", static_cast<void*>(dispatcher),
        static_cast<void*>(reinterpret_cast<uint8_t*>(dispatcher) + 0xa8));
  } else {
    Say("dispatcher: none");
  }

  const uint32_t load = static_cast<uint32_t>(g_runtime->LoadXexImage("game:\\default.xex"));
  Say("LoadXexImage status=0x%08X", load);
  if (load != 0) {
    Say("FAIL: the runtime could not load default.xex");
    return;
  }

  if (membase) {
    const uint8_t* p = membase + 0x82880808u;
    const uint32_t word = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    Say("image word at entry 0x82880808 = 0x%08X", word);
  }

  // tw2de (2026-12-15): the death-time ticker. The heartbeat below runs every two seconds, and the 04:20 run died
  // between its t=2s beat and the t=4s one, so the moment of death was only known to within two seconds. This writes a
  // line every half second for the first ten seconds and every five after that, each stamped with CLOCK_MONOTONIC, so
  // a run that ends without a marker still says exactly when it ended. Cheap: one flushed line, twice a second at worst.
  // work933: these three diagnostic threads are not the boot. A creation
  // failure throwing out of BootThread here would stop the guest ever
  // launching (ticker, below) or kill the heartbeat after launch
  // (missing-functions / early-backtrace threads); log and carry on.
  try {
  std::thread([] {
    const auto start = std::chrono::steady_clock::now();
    for (int i = 1;; ++i) {
     try {  // work969: a diagnostic throw must not terminate the game
      const bool tight = i <= 20;
      std::this_thread::sleep_for(tight ? std::chrono::milliseconds(500) : std::chrono::seconds(5));
      const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
      Say("tick %lld ms", ms);
      renut::gpu::render_thread::CompletionEscapeTick();  // 595: gated, inert while the queue moves
      if (TW2_EngageReport != nullptr)
        Say("%s", TW2_EngageReport());  // 597: healthy-phase engagement proof, every tick
      if (TW2_CbInFlightLine != nullptr && TW2_CbInFlightLine()[0] != '\0')
        Say("%s", TW2_CbInFlightLine());
      // tw2de (2026-12-15): what the host actually has at the page the guest keeps writing to. The fault address in the
      // 17:34 log is guest 0x70094C64 (host membase+0x70094C64); this prints the /proc/self/maps line that covers that
      // page, so "mapped and writable" and "not mapped" are told apart from the log instead of argued about.
      {
        static bool said = false;
        if (!said && g_runtime->memory() != nullptr && g_runtime->memory()->virtual_membase() != nullptr) {
          said = true;
          const uintptr_t want = reinterpret_cast<uintptr_t>(g_runtime->memory()->virtual_membase()) + 0x70094000ull;
          if (FILE* maps = std::fopen("/proc/self/maps", "r")) {
            char line[256];
            while (std::fgets(line, sizeof(line), maps) != nullptr) {
              unsigned long lo = 0, hi = 0;
              char perms[8] = {0};
              if (std::sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3 && want >= lo && want < hi) {
                Say("page 0x%08lX: %s", static_cast<unsigned long>(want),
                    perms);
                break;
              }
            }
            std::fclose(maps);
          }
        }
      }
      // tw2de (2026-12-15): where every guest thread is, from the kernel's own object table, on the ticker rather than
      // on the renderer's heartbeat. The 17:34 run spent its whole life in a guest access-violation loop before device
      // creation, so the renderer's thread never existed and its heartbeat never printed: the one line that would have
      // named the faulting instruction was on the wrong thread. This one is alive from launch.
      if (auto* kernel = rex::system::kernel_state()) {
        if (auto* table = kernel->object_table()) {
          for (auto& guest_thread : table->GetObjectsByType<rex::system::XThread>()) {
            if (!guest_thread) {
              continue;
            }
            auto* ts = guest_thread->thread_state();
            if (ts == nullptr || ts->context() == nullptr) {
              continue;
            }
            const auto& c = *ts->context();
            Say("thread 0x%08X: lr 0x%08X r1 0x%08X r3 0x%08X r4 0x%08X r5 0x%08X r13 0x%08X",
                static_cast<unsigned>(guest_thread->handle()), static_cast<unsigned>(c.lr), c.r1.u32,
                static_cast<unsigned>(c.r3.u64), static_cast<unsigned>(c.r4.u64), static_cast<unsigned>(c.r5.u64),
                static_cast<unsigned>(c.r13.u64));
            // 595 (audit C): a thread parked in the wait return (lr 8288DDF8
            // in 589-594) holds its wait handle in r3; publish it by role so
            // its release is traced whatever number the handle got this run.
            if (TW2_TraceRoleHandle != nullptr && static_cast<uint32_t>(c.lr) == 0x8288DDF8u &&
                (static_cast<uint32_t>(c.r3.u64) & 0xFFFF0000u) == 0xF8000000u)
              TW2_TraceRoleHandle(static_cast<uint32_t>(c.r3.u64),
                                  static_cast<unsigned>(guest_thread->handle()));
            // tw2de (2026-12-25, 593): the lr is a return address, so the branch that got there is at lr - 4. Naming
            // its target is what turns a dump into a location. Once per distinct address; nullptr when nothing new.
            if (TW2_DecodeGuestLr != nullptr) {
              if (const char* branch = TW2_DecodeGuestLr(static_cast<uint32_t>(c.lr)))
                Say("  %s", branch);
            }
            if (TW2_DumpCodeWindow != nullptr) {
              // 597 (Instinct seq305, cdae38a): all 32 GPRs, so the code
              // window can decode each load's EA and name provenance. This
              // SDK's PPCContext has named r0..r31, hence the written-out fill.
              uint32_t gpr[32];
              gpr[0] = c.r0.u32; gpr[1] = c.r1.u32; gpr[2] = c.r2.u32; gpr[3] = c.r3.u32;
              gpr[4] = c.r4.u32; gpr[5] = c.r5.u32; gpr[6] = c.r6.u32; gpr[7] = c.r7.u32;
              gpr[8] = c.r8.u32; gpr[9] = c.r9.u32; gpr[10] = c.r10.u32; gpr[11] = c.r11.u32;
              gpr[12] = c.r12.u32; gpr[13] = c.r13.u32; gpr[14] = c.r14.u32; gpr[15] = c.r15.u32;
              gpr[16] = c.r16.u32; gpr[17] = c.r17.u32; gpr[18] = c.r18.u32; gpr[19] = c.r19.u32;
              gpr[20] = c.r20.u32; gpr[21] = c.r21.u32; gpr[22] = c.r22.u32; gpr[23] = c.r23.u32;
              gpr[24] = c.r24.u32; gpr[25] = c.r25.u32; gpr[26] = c.r26.u32; gpr[27] = c.r27.u32;
              gpr[28] = c.r28.u32; gpr[29] = c.r29.u32; gpr[30] = c.r30.u32; gpr[31] = c.r31.u32;
              TW2_DumpCodeWindow(static_cast<uint32_t>(c.lr), gpr);
            }
          }
        }
      }
     } catch (...) {
       Say("ticker: diagnostic threw; ticker stops, boot continues");
       return;
     }
    }
  }).detach();
  } catch (...) {
    Say("ticker: could not create its thread; boot continues without it");
  }

  // tw2de (2026-12-11, v99): every thread this port starts says its own kernel id, so a fault line that names a thread
  // id can be matched to one of ours instead of guessed at. This one is the thread that runs the heartbeat.
  Say("heartbeat: its own thread id %d", TW2_SelfTid());
  // tw2de (2026-12-15): the import stubs an indirect or uncompiled call can reach are answered from the port's own
  // table (src/tw2_import_stubs.cpp). Registering one with the dispatcher printed "registered" in the 20:0x run and
  // changed nothing, because an uncompiled call never asks the dispatcher: it goes to the miss resolver, which answers
  // lock-free on purpose. That resolver and the interpreter both read this table now.
  Say("kernel import stubs answered for pointer and uncompiled calls: %d", Tw2ImportStubCount());
  // tw2de (2026-12-15): the guest stack region, committed before the main thread gets its stack.
  //
  // The 17:34 run spent its whole life faulting on one store: the main guest thread writing guest 0x70094C64, which is
  // inside the thread-stack region (XThread::kStackAddressRangeBegin/End, 0x70000000-0x7F000000) and above every stack
  // that run had allocated. The runtime cannot recover that fault - its recovery is a guest physical heap lookup and the
  // stack region is a different heap - so the store is retried for ever and the game never reaches device creation.
  //
  // This commits the low two megabytes of that region read/write up front, so a write that lands there is a write and
  // not a fault: the same address in the 17:34 log (0x70094C64) and in the earlier one (0x70160000) both fall inside.
  // It is a workaround, not a cure: the pointer that produced it is still wrong, and the per-thread state on the ticker
  // is what will name it. Two megabytes of anonymous commit inside the guest arena cost nothing until touched, and the
  // heap still owns its own allocations above it. Revert by deleting this block.
  if (auto* mem = g_runtime->memory()) {
    constexpr uint32_t kStackWindowBegin = 0x70000000u;
    constexpr size_t kStackWindowSize = 0x200000u;
    if (auto* window = mem->TranslateVirtual(kStackWindowBegin)) {
      if (rex::memory::AllocFixed(window, kStackWindowSize, rex::memory::AllocationType::kCommit,
                                  rex::memory::PageAccess::kReadWrite)) {
        Say("guest stack window: 0x%08X-0x%08X committed read/write (a write above a stack top is no longer a fault)",
            kStackWindowBegin, kStackWindowBegin + uint32_t(kStackWindowSize));
      } else {
        Say("guest stack window: the commit FAILED; a write above a stack top will still fault");
      }
    } else {
      Say("guest stack window: 0x%08X does not translate; nothing committed", kStackWindowBegin);
    }
  }
  auto thread = g_runtime->LaunchModule();
  if (!thread) {
    Say("FAIL: LaunchModule returned no thread");
    return;
  }
  g_rex_guest_running.store(1);
  Say("PASS-1: LaunchModule started guest thread id %u", static_cast<unsigned>(thread->thread_id()));
  // tw2de (2026-12-15): the main thread's stack top, which is where its r1 starts. A write past the top lands in the
  // stack region's unallocated space or its guard page and cannot be recovered, so the distance from this number is
  // what says whether a fault address is above the stack or inside it.
  if (thread->thread_state() != nullptr && thread->thread_state()->context() != nullptr) {
    const auto* main_ctx = thread->thread_state()->context();
    Say("guest main thread: handle 0x%08X stack top (its r1 at launch) 0x%08X",
        static_cast<unsigned>(thread->handle()), main_ctx->r1.u32);
  }
  // tw2de (2026-12-15): the same mprotect again, now that the main thread's stack exists. The one before the launch
  // ran while the stack heap may not have been set up yet, and the heap's own setup protects its range - which is how
  // a page the port had already made writable faults again. The 17:34 run wrote to guest 0x70094C64 (host
  // 0x170094C64, inside this range) 88,526 times with the pre-launch mprotect reporting ok, so this is the cheap test
  // of that: if the fault stops, the heap setup was undoing it; if it does not, the page is not the one being written.
  if (g_runtime->memory() != nullptr && g_runtime->memory()->virtual_membase() != nullptr) {
    uint8_t* vm2 = g_runtime->memory()->virtual_membase();
    void* lo2 = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(vm2) + 0x70000000ull);
    const int rc2 = ::mprotect(lo2, 0x0F000000ull, PROT_READ | PROT_WRITE);
    Say("guest stack heap made writable again after launch: mprotect %s (errno %d)", rc2 == 0 ? "ok" : "FAILED",
        rc2 == 0 ? 0 : errno);
  }
  // tw2de (2026-12-16): the mprotect above is not enough. In the 17:30 run both mprotects reported ok and the 2 MB
  // window was committed, and the main thread still looped 209,632 times on one store, guest 0x70100000 - the base
  // word of a 64 KiB stack the game asked for a moment earlier, inside the committed window. The runtime protects a
  // new stack's pages when it hands the stack out (after this code), and its own access-violation callback only
  // commits pages out of its physical heap, so a stack-heap page is refused and the store is retried for ever.
  // This installs a handler after the runtime's that sees the fault first: inside 0x70000000-0x7F000000 it makes the
  // page writable and returns, so the store runs again, and everything else is chained to the runtime's handler.
  if (g_runtime->memory() != nullptr && g_runtime->memory()->virtual_membase() != nullptr) {
    Tw2Log::InstallStackFaultRecovery(g_runtime->memory()->virtual_membase());
  }
  // tw2de (2026-12-16): what the kernel import thunks in the reserve resolve to, one line each. The sampler names a
  // guest lr that sits just after a `bl 0x833BFxxx`, and without this the call has no name at all: the 17:31 run's
  // main thread sat inside 0x833BFA54 for the whole run and nothing in the log could say what that was. Module+offset
  // so the answer survives ASLR.
  {
    // tw2de (2026-12-16): the probe did its job in the 22:0x run - every thunk in the range resolved to the same
    // address in this library - and 129 lines of it are most of what pushed the digest past its size cap, which is
    // why that digest has no crash backtrace in it. Three lines and the count now, and the count of distinct targets,
    // which is the fact worth having.
    int printed = 0;
    int distinct = 0;
    uintptr_t last_target = 0;
    for (uint32_t thunk = 0x833BF000u; thunk < 0x833C0000u; thunk += 0x10u) {
      const PPCFunc* fn = rex::runtime::ResolveIndirectFunction(thunk);
      if (fn == nullptr) {
        continue;
      }
      Dl_info info{};
      const bool have_module =
          ::dladdr(reinterpret_cast<const void*>(fn), &info) != 0 && info.dli_fname != nullptr;
      if (reinterpret_cast<uintptr_t>(fn) != last_target) {
        last_target = reinterpret_cast<uintptr_t>(fn);
        ++distinct;
      }
      if (printed < 3) {
        Say("import thunk 0x%08X -> %s+0x%llX", thunk, have_module ? info.dli_fname : "?",
            have_module ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fn) -
                                                          reinterpret_cast<uintptr_t>(info.dli_fbase))
                        : 0ull);
      }
      ++printed;
    }
    Say("import thunks resolved: %d in 0x833BF000-0x833C0000, %d distinct target(s)", printed, distinct);
  }

  // tw2de (2026-12-10): follow the main guest thread's registers, so a spin that enters no probe still names its code.
  if (thread->thread_state() != nullptr && thread->thread_state()->context() != nullptr) {
    TW2_GuestPcStart(thread->thread_state()->context(), membase);
    Say("guest pc: sampling the main thread's context every 100 ms");
  } else {
    Say("guest pc: the main guest thread has no context; the heartbeat cannot name its code");
  }

  // tw2de (2026-12-10, v87): v84 registered the outer stream Size on its own thread here and the stall did not move,
  // but it registered only one of the two interior vtable methods this call chain runs through. Both are registered
  // now, and both are implemented from the guest instructions rather than guessed: the outer one forwards to the
  // inner stream's Size, and the inner one is two loads. Filling both slots also means the call takes the dispatch
  // table's fast path, which takes no lock, instead of the miss path, which takes two.
  try {
    std::thread([] {
      try {  // work969: detached diagnostic; a throw terminated the process
        Say("missing functions: registering on its own thread (thread id %d)", TW2_SelfTid());
        TW2_RegisterMissingFunctions();
        Say("missing functions: registration returned");
      } catch (...) {
        Say("missing functions: registration threw; continuing without it");
      }
    }).detach();
  } catch (...) {
    Say("missing functions: could not create its thread; registration skipped");
  }

  // tw2de (2026-12-11, v88): both of the last two logs end about three seconds after the launch, which is before the
  // first sample the heartbeat takes. Two samples inside that window are the only chance of catching the thread
  // while the app is still on screen, so they get their own thread and do not wait for the two-second loop below.
  try {
    std::thread([] {
      try {  // work969: detached diagnostic; a throw terminated the process
        Say("early backtraces: their own thread id %d", TW2_SelfTid());
        for (int early = 1; early <= 2; ++early) {
          std::this_thread::sleep_for(std::chrono::seconds(1));
          SayLong("native bt t=%ds (early): %s", early, TW2_GuestNativeBacktrace());
        }
      } catch (...) {
        Say("early backtraces: diagnostic threw; skipped");
      }
    }).detach();
  } catch (...) {
    Say("early backtraces: could not create their thread; skipped");
  }

  // tw2de (2026-12-11, v97): the lock-free table verifier is gone. It was v94's self-check, the resolver stopped using
  // the table in v95, and the line it printed only ever described dead code.

  CpuSample prev = ReadCpu();
  // work724: head stopped this heartbeat at t=90 (PASS-2), which also
  // stopped the only carrier of Tw2UncompiledCallLine (interp722/census723
  // summary), TW2_WaitStuckScan, the critsec/heap/entry reports and
  // rex::FlushLogging -- a freeze or kill after 90 s lost exactly the
  // lines those lanes read, and census thresholds assume a >=3 min
  // session. Keep the dense 2 s beats to t=90, then sparse 10 s beats
  // while the guest main thread runs. Escape tw2-no-heartbeat724.txt
  // restores the head stop at t=90.
  int window = 2;
  for (int t = 2;; t += window) {
    std::this_thread::sleep_for(std::chrono::seconds(window));
    // tw2de (2026-12-15): flush the runtime's and the engine's loggers every beat. The 03:22 export held the port's own
    // lines for the live launch and not one line from [sys], [fs], [krnl] or [renut_gpu], which are the lines that say
    // what the emulator itself did: they share this file but go through the SDK's own sinks, and a run that is killed
    // before it shuts down cleanly loses whatever those sinks still hold. One flush a beat costs nothing and means the
    // next log does not depend on how the app ended.
    rex::FlushLogging();
    const bool running = thread->is_running();
    const CpuSample now = ReadCpu();
    const unsigned long long delta = now.ticks >= prev.ticks ? now.ticks - prev.ticks : 0;

    // tw2de (2026-12-10, v85): the log that comes back is a tail. The head of the file is gone before it reaches us,
    // and the PASS-1 line that says the launch worked goes with it. This repeats the launch verdict inside the window
    // the tail keeps, so the file proves the boot reached the guest wherever it starts, and it repeats what the
    // dispatch table answers for the two addresses the stall sits between.
    if (t == 2 || (t % 30) == 0) {
      SayLong("recap t=%ds: launch ok, guest thread %u, sampler %s | %s | %llu indirect misses, last target 0x%08X from lr 0x%08X | %s | build %s %s commit %s",
              t, static_cast<unsigned>(thread->thread_id()), TW2_GuestPcStarted() != 0 ? "started" : "NOT started",
              TW2_GuestPcDispatchReport(), TW2_IndirectMissCount(), TW2_IndirectLastTarget(),
              TW2_IndirectLastSite(), TW2_SurfaceState(), __DATE__, __TIME__, TW2_GIT_SHA);
    }
    // tw2de (2026-12-10, v87): every 8 seconds instead of three fixed moments. The v85/v86 runs he has not
    // produced yet would have given three samples of one stall; this gives eleven, so a run that ends early still
    // carries one, and a thread that is moving between native frames shows where it moves.
    // tw2de (2026-12-11, v88): every 4 seconds. v87 asked every 8 and printed nothing, because the process ended at
    // 3 s and because the recap above had already blocked this thread at 2 s. With the query off this thread and two
    // early samples on their own thread, this is dense enough that a run which ends early still carries several.
    if (t <= 90 && t % 4 == 0) {
      SayLong("native bt t=%ds: %s", t, TW2_GuestNativeBacktrace());
    }
    // work969: delta covers sleep + the previous beat's reporting
    // (backtraces, /proc scans), not the nominal window; dividing by
    // the nominal window overstated cpu% by that reporting time.
    const long long actual_ms = now.window_ms > 0 ? now.window_ms : window * 1000LL;
    const int pct = static_cast<int>(delta * 1000ull / static_cast<unsigned long long>(actual_ms));
    // tw2de (2026-12-27, rev 7): every 2 s, whatever t is, name any wait parked past a second. This is the one line a
    // freeze cannot suppress, because it does not wait for the call to return.
    TW2_WaitStuckScan();
    // Every two seconds for the first minute, so a run that ends early still shows what the guest was doing.
    if (t <= 60 || t % 10 == 0) {
      // Name what used CPU in this window and what the kernel says each thread is doing, so a silent guest
      // arrives with either "thread 10324 was on a CPU for 1900 ms" or "every thread is parked in futex_wait"
      // attached, instead of a bare heartbeat.
      char hot[240] = {0};
      for (int i = 0; i < now.hot_count && i < 3; ++i) {
        char one[80];
        ::snprintf(one, sizeof(one), "%s%d '%s' %llums %c%s%s", i ? " | " : "", now.hot[i].tid, now.hot[i].comm,
                   now.hot[i].delta * (1000 / kClockTicksPerSecond), now.hot[i].state,
                   now.hot[i].wchan[0] && now.hot[i].wchan[0] != '0' ? " in " : "",
                   now.hot[i].wchan[0] == '0' ? "" : now.hot[i].wchan);
        ::strncat(hot, one, sizeof(hot) - ::strlen(hot) - 1);
      }
      Say("alive t=%ds guest main thread running=%d | cpu %d%% of a core (%llu ms in %lld ms) | %d threads (running %d, parked %d) | busiest %s | last wait %s x%llu (0x%08X, %lld ms) | last probe %s #%llu | longest %s %lld ms | %s",
          t, running ? 1 : 0, pct, delta * (1000 / kClockTicksPerSecond), actual_ms, now.threads, now.running, now.blocked,
          hot[0] ? hot : "none (no thread used CPU in this window)", TW2_LastWaitName(), TW2_LastWaitCount(),
          TW2_LastWaitHandle(), TW2_LastWaitMs(), TW2_ProbeLastName(), TW2_ProbeLastCount(), TW2_LongestWaitName(),
          TW2_LongestWaitMs(), TW2_GuestPcLine());
      // tw2de (2026-12-11, v96): the return chain, on its own line so the log keeps all of it.
      SayLong("guest stack chain: %s", TW2_GuestStackChainLine());
      SayLong("%s | sampler stage %s, frame slots skipped %llu", TW2_GuestStackWordsLine(), TW2_GuestPcStage(),
              TW2_GuestPcSkipped());
      {
        const char* detail = TW2_GuestPcDetail();
        if (detail != nullptr && detail[0] != 0) {
          SayLong("guest pc detail: %s", detail);
        }
      }
      // tw2de (2026-12-11, v89): the v88 log puts the main guest thread inside the miss resolver, waiting on the
      // dispatcher's recursive mutex. A recursive mutex only waits when another thread holds it, so the log now says
      // which thread is in there and has not come out.
      Say("dispatcher lock: %s | guest samples so far %llu", TW2_ResolverOwnerReport(), TW2_GuestPcSamples());
      Say("%s", Tw2UncompiledCallLine());
      SayLong("%s", TW2_CriticalSectionReport());
      SayLong("%s", TW2_HeapAllocReport());
      // tw2de (2026-12-18): the body-level probes. The dispatcher-table wrappers cannot see a direct bl, so these
      // two are inserted into the generated bodies and count every caller.
      SayLong("%s", TW2_EntryProbeReport());
      // tw2de (2026-12-12, v102): the address the guest reaches first, then the one v101 wrapped and never entered.
      Say("%s", TW2_DeviceCallReport());
      Say("%s", TW2_CsHleReport());
      {
        // tw2de (2026-12-12, v104): while the guest is inside RtlLeaveCriticalSection, the host stack of that thread
        // names where inside it the thread is, which is the lock it is waiting on. Once it has been in there for more
        // than a couple of heartbeats, the stacks of the other guest threads go in too: whoever holds the lock is one of
        // them, and its stack says what it is doing while holding it.
        const int inside = TW2_CsHleInsideLeaveTid();
        static int inside_heartbeats = 0;
        static bool others_dumped = false;
        if (inside > 0) {
          ++inside_heartbeats;
          SayLong("critsec hle: native bt of tid %d inside RtlLeaveCriticalSection (heartbeat %d): %s", inside,
                  inside_heartbeats, TW2_GuestNativeBacktraceForTid(inside));
          if (inside_heartbeats >= 2 && !others_dumped) {
            others_dumped = true;
            for (int i = 0; i < 8; ++i) {
              const int tid = TW2_OtherGuestThreadTid(i);
              if (tid <= 0 || tid == inside) continue;
              SayLong("critsec hle: while the leave is stuck, other thread %d stack: %s", tid,
                      TW2_GuestNativeBacktraceForTid(tid));
            }
          }
        } else {
          inside_heartbeats = 0;
        }
      }
      Say("%s", TW2_AfterD3dLine());
      Say("%s", TW2_RenderCountersReport());
      Say("%s", TW2_DeviceHookReport06BD8());
      Say("%s", TW2_DeviceHookReport());
      // tw2de (2026-12-11, v89): and the host stack of whoever that is, taken while they are still in there.
      {
        const int owner = TW2_ResolverOwnerTid();
        if (owner > 0) {
          SayLong("native bt t=%ds of the thread inside the miss resolver (tid %d): %s", t, owner,
                  TW2_GuestNativeBacktraceForTid(owner));
        }
      }
      // tw2de (2026-12-11, v89): and the v88 log has a thread faulting in the same place about 2000 times a second that
      // is not the main guest thread, so the main thread's stack never named it. When the busiest thread in the window
      // is some other thread, its host stack goes in too.
      // tw2de (2026-12-11, v97): one host stack per other guest thread, on a plain timer. v96 gated this on the resolver
      // owner existing, and since v95 nobody enters the resolver, so it never ran once; the other forty threads stayed
      // unnamed because of that gate and nothing else.
      if (t == 10 || t == 60) {
        for (int i = 0; i < 8; ++i) {
          const int tid = TW2_OtherGuestThreadTid(i);
          if (tid < 0) {
            break;
          }
          SayLong("native bt t=%ds of other thread %d: %s", t, tid, TW2_GuestNativeBacktraceForTid(tid));
        }
      }
      if (now.hot_count > 0 && now.hot[0].tid > 0) {
        const long long hot_ms = now.hot[0].delta * (1000 / kClockTicksPerSecond);
        // work969: actual window, as pct above
        if (hot_ms > 175LL * actual_ms / 1000 && std::strstr(now.hot[0].comm, "Main XThread") == nullptr) {
          SayLong("native bt t=%ds of the busiest thread (tid %d '%s', %lld ms of the last window): %s", t,
                  now.hot[0].tid, now.hot[0].comm, hot_ms, TW2_GuestNativeBacktraceForTid(now.hot[0].tid));
        }
      }
      if (!now.parsed) {
        Say("sampler: /proc/self/stat did not parse this window; the cpu and thread numbers above are not usable");
      }
    }
    prev = now;
    if (!running) {
      // work969: TW2_RexGuestRunning() stayed 1 forever after the
      // guest main thread ended.
      g_rex_guest_running.store(0);
      Say("FAIL: guest main thread ended after about %d seconds", t);
      return;
    }
    if (t == 90) {
      Say("PASS-2: guest main thread still running after 90 seconds");
      if (Heartbeat724Escape()) {
        Say("[heartbeat724] escape tw2-no-heartbeat724.txt: heartbeat stops at t=90 as at head");
        return;
      }
      Say("[heartbeat724] sparse 10 s heartbeat continues past t=90 (uncompiled/census line, "
          "wait-stuck scan, log flush; escape tw2-no-heartbeat724.txt)");
    }
    window = t >= 90 ? 10 : 2;
  }
}

}  // namespace

// tw2de (2026-12-09): the HUD shows why the old path was taken instead of this one, so a screenshot
// alone answers "was the flag missing or was it a permission problem". 0 none, 1 beside the xex,
// 2 in Download, 3 the system property.
static std::atomic<int> g_rex_flag_source{0};


extern "C" int TW2_RexFlagSource() { return g_rex_flag_source.load(); }
extern "C" int TW2_RexBootStarted() { return g_rex_boot_started.load(); }
extern "C" int TW2_RexGraphicsMode() { return g_rex_graphics_mode.load(); }
extern "C" int TW2_RexGuestRunning() { return g_rex_guest_running.load(); }

// tw2de (2026-12-10): the process's CPU over the last couple of seconds, for the on-screen report.

extern "C" int TW2_ProcessCpuPercent() {
  // work819: last/last_at are plain statics; two HUD callers raced them.
  // Lock order is percent -> ReadCpu's lock, never the reverse.
  static std::mutex percent_lock;
  std::lock_guard<std::mutex> guard(percent_lock);
  static CpuSample last;
  static std::chrono::steady_clock::time_point last_at;
  const CpuSample now = ReadCpu(false);  // work969: do not reset the heartbeat's hot window
  const auto at = std::chrono::steady_clock::now();
  int pct = 0;
  if (last_at.time_since_epoch().count() != 0) {
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(at - last_at).count();
    const unsigned long long delta = now.ticks >= last.ticks ? now.ticks - last.ticks : 0;
    if (ms > 0) pct = static_cast<int>(delta * 1000ull * 100ull / (kClockTicksPerSecond * static_cast<unsigned long long>(ms)));
  }
  last = now;
  last_at = at;
  return pct;
}

extern "C" bool TW2_RexBootRequested(const char* xex_path) {
  const std::string path = xex_path ? xex_path : "";
  const std::string beside = DirOf(path) + "/tw2-rexruntime.flag";
  const std::string download = "/storage/emulated/0/Download/tw2-rexruntime.flag";
  char prop[PROP_VALUE_MAX] = {0};
  __system_property_get("debug.tw2.rexruntime", prop);
  // work928: the gate is a file named tw2-rexruntime.flag (header);
  // FileExists also counted a directory of that name, enabling the
  // rex runtime on a malformed flag entry. IsRegularFile follows a
  // symlink to a real flag file.
  const bool has_beside = IsRegularFile(beside);
  const bool has_download = IsRegularFile(download);
  int source = 0;
  if (has_beside) {
    source = 1;
  } else if (has_download) {
    source = 2;
  } else if (prop[0] == '1') {
    source = 3;
  }
  g_rex_flag_source.store(source);
  const bool on = source != 0;
  Say("rex runtime flag: %s (file beside default.xex: %s, file in Download: %s)", on ? "ON" : "off",
      has_beside ? "yes" : "no", has_download ? "yes" : "no");
  return on;
}

extern "C" void TW2_RexBootStart(const char* xex_path) {
  // work898: once only, atomically. TW2_RexBootStarted() is a check the
  // caller can race (two surface threads both read 0), and a second
  // BootThread overwrites g_runtime, duplicates the ticker/heartbeat and
  // re-runs Setup against the live singleton. The started flag already
  // latches for the process, so refusing a second start preserves the
  // intended semantics; it only closes the check-then-start window.
  if (g_rex_boot_started.exchange(1) != 0) {
    Say("boot: TW2_RexBootStart called again; the first boot owns the runtime, ignoring");
    return;
  }
  // work933: a thread-creation failure must not latch started with no
  // boot running (and throw into the surface thread): un-latch so a
  // later surface can retry, the guest_pc sampler shape (work898).
  try {
    // work969: BootThread is detached; any throw inside it (allocations,
    // filesystem, SDK setup, heartbeat reporting) escaped the thread
    // and terminated the process instead of failing the boot. Contain
    // it here: the guest, if already launched, keeps running without
    // the heartbeat rather than dying with it.
    std::thread([path = std::string(xex_path ? xex_path : "")] {
      try {
        BootThread(path);
      } catch (...) {
        Say("boot: BootThread threw; boot/heartbeat stops, process continues");
      }
    }).detach();
  } catch (...) {
    g_rex_boot_started.store(0);
    Say("boot: could not create the boot thread; a later start may retry");
  }
}
