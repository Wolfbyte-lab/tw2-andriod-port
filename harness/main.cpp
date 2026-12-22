// Linux host harness for the TW2 recompiled guest.
//
// Why this exists: the device-creation wall only reproduces on the user's phone,
// and every look at it costs a build, an install and a log round. This drives the
// same recompiled guest on x86_64 through the same runtime sequence the Android
// build uses (src/rex_boot.cpp: Setup, LoadXexImage, LaunchModule), so the wall can
// be inspected with symbols and a debugger in seconds.
//
// It deliberately attaches no graphics system. The phone run reaches device
// creation with the port's own renderer; here the guest runs until it calls into
// whatever stands in for Direct3D, which is what the probes in
// src/tw2_guest_probes.cpp report on.
//
// Output goes to stderr, one line per event, prefixed HARNESS: so the log can be
// filtered on CI. The last lines are the lr histogram, which is how a spin that
// enters no probe still names its code.

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <csignal>
#include <sys/syscall.h>
#include <ucontext.h>
#include <fcntl.h>
#include <unistd.h>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <rex/cvar.h>
#include <rex/system/xthread.h>
#include <rex/image_info.h>
#include <rex/kernel/init.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/runtime.h>
#include <rex/audio/sdl/sdl_audio_system.h>
#include <rex/system/xthread.h>

extern const rex::PPCImageInfo PPCImageConfig;

// The port's own probe counters. If the guest executes any function the probes wrap,
// these move; if they stay at zero, nothing in that set has run.
// The port's registration of guest functions with no recompiled body. The Android boot
// does this on its own thread after launching the module; here it runs before the launch,
// because the first thing the guest does can be a call into one of them.
extern "C" void TW2_RegisterMissingFunctions();
extern "C" const char* TW2_ProbeLastName();
// Called by the generated stubs (see tools/gen_guest_stubs.py) when the guest calls a
// function this image has no body for. Kept to write(2) and a counter: it runs on the
// guest thread, which must not take a lock the guest itself might hold.
extern "C" void tw2_stub_hit(const char* name) {
  static std::atomic<int> hits{0};
  int n = hits.fetch_add(1);
  if (n >= 400) return;
  char buf[96];
  int len = std::snprintf(buf, sizeof(buf), "HARNESS: stub call %s\n", name ? name : "?");
  if (len > 0) {
    ssize_t ignored = write(2, buf, static_cast<size_t>(len));
    (void)ignored;
  }
}

extern "C" unsigned long long TW2_ProbeLastCount();

namespace {

void Say(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  std::fprintf(stderr, "HARNESS: ");
  std::vfprintf(stderr, fmt, ap);
  std::fputc('\n', stderr);
  va_end(ap);
  std::fflush(stderr);
}

// Process CPU time in milliseconds, from the kernel's own accounting. If this does not
// climb, nothing in the process is executing guest code, whatever the thread flags say.
double ProcessCpuMs() {
  FILE* f = std::fopen("/proc/self/stat", "r");
  if (f == nullptr) return -1.0;
  char buf[1024];
  const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  if (n == 0) return -1.0;
  buf[n] = 0;
  // Fields after the comm field, which itself may contain spaces: start from the last ')'.
  const char* p = std::strrchr(buf, ')');
  if (p == nullptr) return -1.0;
  p++;
  // utime and stime are fields 14 and 15 of the record; 11 and 12 counting from here.
  unsigned long long utime = 0, stime = 0;
  int field = 0;
  char* end = const_cast<char*>(p);
  while (field < 12 && *end) {
    while (*end == ' ') end++;
    if (field == 11) utime = std::strtoull(end, &end, 10);
    else if (field == 12) { stime = std::strtoull(end, &end, 10); break; }
    else while (*end && *end != ' ') end++;
    field++;
  }
  const double ticks = static_cast<double>(utime + stime);
  return ticks * 10.0;  // CLK_TCK is 100 on Linux
}

// The host thread's own kernel state: the letter in /proc/self/task/<tid>/stat and its
// wchan. This separates "parked in a futex before it ever ran" from "running, and inside
// the guest". A state letter of S with a wchan is a wait; R with wchan 0 is a spin.
void HostThreadState(uint32_t host_tid, char* state_out, size_t state_len, char* wchan_out, size_t wchan_len) {
  state_out[0] = '?';
  state_out[1] = 0;
  wchan_out[0] = 0;
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%u/stat", host_tid);
  if (FILE* f = std::fopen(path, "r")) {
    char buf[1024];
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    if (n > 0) {
      buf[n] = 0;
      const char* p = std::strrchr(buf, ')');
      if (p && p[1] == ' ' && p[2]) { state_out[0] = p[2]; state_out[1] = 0; }
    }
  }
  std::snprintf(path, sizeof(path), "/proc/self/task/%u/wchan", host_tid);
  if (FILE* f = std::fopen(path, "r")) {
    if (std::fgets(wchan_out, static_cast<int>(wchan_len), f) == nullptr) wchan_out[0] = 0;
    std::fclose(f);
    const size_t len = std::strlen(wchan_out);
    if (len && wchan_out[len - 1] == '\n') wchan_out[len - 1] = 0;
  }
}

std::mutex g_lr_mutex;
std::map<uint64_t, unsigned long long> g_lr_counts;
std::atomic<bool> g_sampling{true};

// The recompiled guest has no program counter: a call site is identified by the
// link register, which is exactly how the phone log names it ("guest lr
// sub_82E11438+0x140"). Sample it often enough that a spin shows up as a small
// set of addresses.
void SampleLoop(PPCContext* ctx) {
  if (ctx == nullptr) {
    Say("lr sampling: the main guest thread has no context; the histogram will be empty");
    return;
  }
  while (g_sampling.load()) {
    const uint64_t lr = ctx->lr;
    {
      std::lock_guard<std::mutex> lock(g_lr_mutex);
      ++g_lr_counts[lr];
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

// The guest's register state, published for the fault handler: when the guest faults, the
// registers say which object it was working on, and that is the difference between a crash
// report and a lead.
std::atomic<PPCContext*> g_guest_ctx{nullptr};
// The host thread that launched the guest. The register dump is that thread's context, and a
// fault on a guest thread the game started itself is a different thread, so the log has to say
// which thread the registers belong to instead of implying they are the faulting thread's.
std::atomic<long> g_guest_host_tid{0};

// tw2de (2026-12-13): the object the faulting virtual call is handed, logged at the call itself.
//
// The fault is a null list head at object+0x14 and the object arrives through a virtual call, so the
// generated code reaches it through the function table and there is no symbol to wrap. The table is one
// 8-byte pointer per 4 bytes of code at image_base+image_size (src/tw2_indirect_guard.cpp reads the same
// one), so the entry is repointed at a wrapper that logs the object's own words and then calls the real
// function. Harness only: the port and the generated code are untouched, and the entry is only written
// when it holds exactly the address this expects.
extern "C" void sub_82F776D0(PPCContext& ctx, uint8_t* base);
extern "C" void sub_82869020(PPCContext& ctx, uint8_t* base);
extern "C" void sub_82F8C6D8(PPCContext& ctx, uint8_t* base);
extern "C" void sub_8286BEF0(PPCContext& ctx, uint8_t* base);
extern "C" void sub_82499290(PPCContext& ctx, uint8_t* base);

namespace {

constexpr unsigned long long kProbeGuestMemory = 0x100000000ull;
constexpr uint32_t kProbeTableBase = 0x83950000u;
constexpr uint32_t kProbeCodeBase = 0x82340000u;

uint32_t GuestWordAt(uint8_t* base, uint32_t address) {
  if (base == nullptr || address < 0x1000u) return 0xFFFFFFFFu;
  uint32_t word = 0;
  ::memcpy(&word, base + address, sizeof(word));
  return __builtin_bswap32(word);
}

// tw2de (2026-12-13): the faulting thread's own context, not the launching thread's.
//
// The guest runs several threads and the harness published one context, so every fault on a guest-started thread
// printed another thread's registers and the dump had to be read with that caveat. Every probe already receives the
// context of the thread it runs on, so the tid is recorded here the first time a thread is seen and the fault handler
// reads the right one. No SDK call in the signal handler: this is a table lookup.
constexpr int kThreadCtxSlots = 24;
std::atomic<long> g_thread_tid[kThreadCtxSlots];
std::atomic<PPCContext*> g_thread_ctx[kThreadCtxSlots];

void RegisterThreadContext(PPCContext& ctx) {
  const long tid = static_cast<long>(::syscall(SYS_gettid));
  for (int i = 0; i < kThreadCtxSlots; ++i) {
    const long known = g_thread_tid[i].load(std::memory_order_relaxed);
    if (known == tid) {
      g_thread_ctx[i].store(&ctx, std::memory_order_relaxed);
      return;
    }
    if (known == 0) {
      g_thread_ctx[i].store(&ctx, std::memory_order_relaxed);
      g_thread_tid[i].store(tid, std::memory_order_relaxed);
      return;
    }
  }
}

PPCContext* ContextForThread(long tid) {
  for (int i = 0; i < kThreadCtxSlots; ++i) {
    if (g_thread_tid[i].load(std::memory_order_relaxed) == tid) {
      return g_thread_ctx[i].load(std::memory_order_relaxed);
    }
  }
  return nullptr;
}


// tw2de (2026-12-13): a timeline for the per-thread records.
//
// The probe shows the record half-built when the worker reads it: the queue pointer at +0x14 is null
// on all four, and the flag at +0x10 differs from the value the code reads microseconds later, which
// means another thread is writing the record while the worker reads it. A watcher thread samples the
// three fields of every record the probe has seen and logs each change, so the order of the writes is
// in the log instead of inferred from one snapshot.
constexpr int kWatchSlots = 8;
std::atomic<uint32_t> g_watch_object[kWatchSlots];
std::atomic<int> g_watch_count{0};
std::atomic<bool> g_watch_run{false};

void WatchRegister(uint32_t object) {
  if (object < 0x1000u) return;
  for (int i = 0; i < kWatchSlots; ++i) {
    const uint32_t known = g_watch_object[i].load(std::memory_order_relaxed);
    if (known == object) return;
    if (known == 0) {
      g_watch_object[i].store(object, std::memory_order_relaxed);
      if (i + 1 > g_watch_count.load()) g_watch_count.store(i + 1);
      return;
    }
  }
}

void WatchLoop() {
  uint32_t last[kWatchSlots][3] = {};
  bool seen[kWatchSlots] = {};
  while (g_watch_run.load()) {
    const int count = g_watch_count.load();
    for (int i = 0; i < count; ++i) {
      const uint32_t object = g_watch_object[i].load(std::memory_order_relaxed);
      if (object < 0x1000u) continue;
      auto* base = reinterpret_cast<uint8_t*>(kProbeGuestMemory);
      const uint32_t now[3] = {GuestWordAt(base, object + 12), GuestWordAt(base, object + 16),
                               GuestWordAt(base, object + 20)};
      if (!seen[i] || now[0] != last[i][0] || now[1] != last[i][1] || now[2] != last[i][2]) {
        char line[192];
        const int n = std::snprintf(line, sizeof(line),
                                    "HARNESS: WATCH object=0x%08X [+12]=0x%08X [+16]=0x%08X [+20]=0x%08X\n",
                                    object, now[0], now[1], now[2]);
        if (n > 0) {
          const ssize_t written = ::write(2, line, static_cast<size_t>(n));
          (void)written;
        }
        seen[i] = true;
        last[i][0] = now[0];
        last[i][1] = now[1];
        last[i][2] = now[2];
      }
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
}


void ProbeLogObject(const char* name, PPCContext& ctx, uint8_t* base) {
  RegisterThreadContext(ctx);
  static std::atomic<int> calls{0};
  const int call = ++calls;
  if (call > 8) return;
  const uint32_t object = static_cast<uint32_t>(ctx.r3.u64);
  WatchRegister(object);
  const uint32_t vtable = GuestWordAt(base, object);
  char line[512];
  const int n = std::snprintf(
      line, sizeof(line),
      "HARNESS: PROBE %s call %d tid=%ld object=0x%08X obj[+0]=0x%08X [+4]=0x%08X [+8]=0x%08X "
      "[+12]=0x%08X [+16]=0x%08X [+20]=0x%08X [+24]=0x%08X [+28]=0x%08X | vtable 0x%08X: "
      "[+0]=0x%08X [+4]=0x%08X [+8]=0x%08X [+12]=0x%08X\n",
      name, call, static_cast<long>(::syscall(SYS_gettid)), object, vtable, GuestWordAt(base, object + 4),
      GuestWordAt(base, object + 8), GuestWordAt(base, object + 12), GuestWordAt(base, object + 16),
      GuestWordAt(base, object + 20), GuestWordAt(base, object + 24), GuestWordAt(base, object + 28), vtable,
      GuestWordAt(base, vtable), GuestWordAt(base, vtable + 4), GuestWordAt(base, vtable + 8),
      GuestWordAt(base, vtable + 12));
  if (n > 0) {
    const ssize_t written = ::write(2, line, static_cast<size_t>(n));
    (void)written;
  }
}

void Probe_sub_82F776D0(PPCContext& ctx, uint8_t* base) {
  ProbeLogObject("sub_82F776D0", ctx, base);
  const uint32_t object = static_cast<uint32_t>(ctx.r3.u64);
  // tw2de (2026-12-13): carry the harness past the artifact the phone does not hit.
  //
  // The method waits on the handle at +4, reads the flag at +0x10, and only walks the queue at +0x14 when the
  // flag is non-zero. The queue is null on every record the guest builds, so the walk dereferences null and
  // the run ends before device creation. The method's own empty-queue path is loc_82F779C8, which is the
  // epilogue and nothing else: an empty queue means there is nothing to drain, and returning is what the
  // guest does when it sees the flag at zero. So an empty queue returns here instead of faulting. Harness
  // only: the port and the APK are untouched, and this is not a claim that the guest's behaviour is right.
  if (GuestWordAt(base, object + 20) == 0) {
    static std::atomic<int> skipped{0};
    const int n = ++skipped;
    if (n <= 8) {
      char line[176];
      const int k = std::snprintf(
          line, sizeof(line),
          "HARNESS: PROBE sub_82F776D0 tid=%ld queue at +20 is empty, returning the way the empty path does (%d)\n",
          static_cast<long>(::syscall(SYS_gettid)), n);
      if (k > 0) {
        const ssize_t written = ::write(2, line, static_cast<size_t>(k));
        (void)written;
      }
    }
    return;
  }
  sub_82F776D0(ctx, base);
}

void Probe_sub_82869020(PPCContext& ctx, uint8_t* base) {
  ProbeLogObject("sub_82869020", ctx, base);
  sub_82869020(ctx, base);
}

// The vtable thunk between the per-thread record and the object: its r3 is [record+88], so this is the
// same object sub_82F776D0 is handed, logged one frame earlier.
// tw2de (2026-12-13): the memory helper the run now dies in, with its three arguments.
//
// sub_8286BEF0 is a memcpy-style routine: r3 destination, r4 source, r5 length. The run faults on guest 0x0
// inside it on a guest thread, so one of those three is null. This logs them at entry and then calls the real
// function, so the fault still happens exactly as it did; what changes is that the log says which argument is
// null and which caller passed it, which is the difference between a structure another thread has not finished
// building and a value an import never supplied.
void Probe_sub_8286BEF0(PPCContext& ctx, uint8_t* base) {
  static std::atomic<int> calls{0};
  const int call = ++calls;
  if (call <= 24) {
    const uint32_t dst = static_cast<uint32_t>(ctx.r3.u64);
    const uint32_t src = static_cast<uint32_t>(ctx.r4.u64);
    const uint32_t len = static_cast<uint32_t>(ctx.r5.u64);
    char line[256];
    const int n = std::snprintf(
        line, sizeof(line),
        "HARNESS: PROBE sub_8286BEF0 call %d tid=%ld dst=0x%08X src=0x%08X len=0x%08X from lr=0x%08X%s\n", call,
        static_cast<long>(::syscall(SYS_gettid)), dst, src, len, static_cast<uint32_t>(ctx.lr),
        (dst < 0x1000u || src < 0x1000u) ? "  <-- a null argument" : "");
    if (n > 0) {
      const ssize_t written = ::write(2, line, static_cast<size_t>(n));
      (void)written;
    }
  }
  sub_8286BEF0(ctx, base);
}

// tw2de (2026-12-13): the stream read that hands memcpy a null.
//
// sub_82499290 is reached only through a function pointer, so it can be wrapped here. Its arguments are the stream
// (r3), the destination (r4) and the length (r5); it copies from [r3+12]'s first word plus [r3+16] into the
// destination. So the log says which of the three is null before the copy: the destination the caller passed, or
// the source the stream holds, which is the difference between a caller bug and a stream that was never opened.
void Probe_sub_82499290(PPCContext& ctx, uint8_t* base) {
  static std::atomic<int> calls{0};
  const int call = ++calls;
  if (call <= 24) {
    const uint32_t self = static_cast<uint32_t>(ctx.r3.u64);
    const uint32_t dst = static_cast<uint32_t>(ctx.r4.u64);
    const uint32_t len = static_cast<uint32_t>(ctx.r5.u64);
    const uint32_t source_object = GuestWordAt(base, self + 12);
    const uint32_t source_data = GuestWordAt(base, source_object);
    const uint32_t offset = GuestWordAt(base, self + 16);
    // The two vtables and the words around them name the classes and the fields that should hold the data, so a
    // single call says which object family the empty stream belongs to instead of needing a second run to ask.
    char line[560];
    const int n = std::snprintf(
        line, sizeof(line),
        "HARNESS: PROBE sub_82499290 call %d tid=%ld stream=0x%08X dst=0x%08X len=0x%08X | source object=0x%08X "
        "data=0x%08X offset=0x%08X%s | stream vtable=0x%08X [+4]=0x%08X [+8]=0x%08X [+20]=0x%08X [+24]=0x%08X "
        "[+28]=0x%08X | source vtable=0x%08X [+4]=0x%08X [+8]=0x%08X [+12]=0x%08X [+16]=0x%08X [+20]=0x%08X "
        "[+24]=0x%08X [+28]=0x%08X\n",
        call, static_cast<long>(::syscall(SYS_gettid)), self, dst, len, source_object, source_data, offset,
        (dst < 0x1000u || source_data == 0 || source_object == 0) ? "  <-- a null in the copy" : "",
        GuestWordAt(base, self), GuestWordAt(base, self + 4), GuestWordAt(base, self + 8),
        GuestWordAt(base, self + 20), GuestWordAt(base, self + 24), GuestWordAt(base, self + 28),
        GuestWordAt(base, source_object), GuestWordAt(base, source_object + 4),
        GuestWordAt(base, source_object + 8), GuestWordAt(base, source_object + 12),
        GuestWordAt(base, source_object + 16), GuestWordAt(base, source_object + 20),
        GuestWordAt(base, source_object + 24), GuestWordAt(base, source_object + 28));
    if (n > 0) {
      const ssize_t written = ::write(2, line, static_cast<size_t>(n));
      (void)written;
    }
  }
  sub_82499290(ctx, base);
}

void Probe_sub_82F8C6D8(PPCContext& ctx, uint8_t* base) {
  ProbeLogObject("sub_82F8C6D8", ctx, base);
  sub_82F8C6D8(ctx, base);
}

bool RepointTableEntry(uint32_t address, void* expected, void* replacement) {
  auto* table = reinterpret_cast<uint64_t*>(kProbeGuestMemory + kProbeTableBase);
  const uint32_t index = (address - kProbeCodeBase) >> 2;
  const uint64_t current = table[index];
  if (current != static_cast<uint64_t>(reinterpret_cast<uintptr_t>(expected))) {
    Say("PROBE: 0x%08X holds 0x%llX, expected 0x%llX; not repointed", address,
        static_cast<unsigned long long>(current),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(expected)));
    return false;
  }
  table[index] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(replacement));
  Say("PROBE: 0x%08X repointed at the harness wrapper", address);
  return true;
}

void InstallTableProbes() {
  RepointTableEntry(0x82F776D0u, reinterpret_cast<void*>(&sub_82F776D0),
                    reinterpret_cast<void*>(&Probe_sub_82F776D0));
  RepointTableEntry(0x82869020u, reinterpret_cast<void*>(&sub_82869020),
                    reinterpret_cast<void*>(&Probe_sub_82869020));
  RepointTableEntry(0x82F8C6D8u, reinterpret_cast<void*>(&sub_82F8C6D8),
                    reinterpret_cast<void*>(&Probe_sub_82F8C6D8));
  RepointTableEntry(0x8286BEF0u, reinterpret_cast<void*>(&sub_8286BEF0),
                    reinterpret_cast<void*>(&Probe_sub_8286BEF0));
  RepointTableEntry(0x82499290u, reinterpret_cast<void*>(&sub_82499290),
                    reinterpret_cast<void*>(&Probe_sub_82499290));
}

}  // namespace

// A fault handler of our own, installed over the SDK's before the guest starts.
//
// The guest host thread's interrupted PC is inside the SDK's ExceptionHandlerCallback in
// every sample, which says the thread faulted and the SDK's handler is where it stayed.
// That handler logs, and logging from a faulting thread can deadlock on the log mutex,
// which would explain the silence exactly. This one writes with write(2) and exits, so the
// fault becomes a line instead of a hang.
// Name the mapping an address belongs to by reading /proc/self/maps with read(2) only:
// the fault handler runs on the faulting thread, where anything that can take a lock may
// be the thing that already deadlocked. This is what turns a raw rip into "libfoo.so+0x1234".
void DescribeAddress(unsigned long long addr, char* out, size_t out_len) {
  out[0] = '\0';
  int fd = ::open("/proc/self/maps", O_RDONLY);
  if (fd < 0) return;
  // The whole file, in chunks: this process maps a 200 MB binary and a full SDK, so the
  // first few pages of maps do not reach the library the fault is in. Reading in chunks
  // keeps the handler to read(2) only.
  char chunk[8192];
  char partial[512];
  size_t partial_len = 0;
  ssize_t got = 0;
  while ((got = ::read(fd, chunk, sizeof(chunk))) > 0) {
    for (ssize_t i = 0; i < got; ++i) {
      if (chunk[i] == '\n') {
        partial[partial_len] = '\0';
        unsigned long long lo = 0, hi = 0;
        if (std::sscanf(partial, "%llx-%llx", &lo, &hi) == 2 && addr >= lo && addr < hi) {
          const char* path = std::strchr(partial, '/');
          std::snprintf(out, out_len, "%s+0x%llx", path != nullptr ? path : partial, addr - lo);
          ::close(fd);
          return;
        }
        partial_len = 0;
        continue;
      }
      if (partial_len + 1 < sizeof(partial)) partial[partial_len++] = chunk[i];
    }
  }
  ::close(fd);
}

// tw2de (2026-12-13): any other file in the harness that runs on a guest thread can record that thread's
// context here, so the fault handler has the right registers even for a thread that enters no probe.
extern "C" void TW2_RegisterThreadContext(PPCContext& ctx) { RegisterThreadContext(ctx); }

void HarnessFaultHandler(int sig, siginfo_t* info, void* raw) {
  char buf[320];
  const auto* uc = static_cast<const ucontext_t*>(raw);
  unsigned long long rip = 0, rsp = 0;
  if (uc != nullptr) {
    rip = static_cast<unsigned long long>(uc->uc_mcontext.gregs[REG_RIP]);
    rsp = static_cast<unsigned long long>(uc->uc_mcontext.gregs[REG_RSP]);
  }
  const long tid = static_cast<long>(::syscall(SYS_gettid));
  const long guest_tid = g_guest_host_tid.load();
  const int n = std::snprintf(buf, sizeof(buf),
                              "HARNESS: FAULT signal=%d (%s) addr=%p rip=%016llx rsp=%016llx "
                              "tid=%ld guest_tid=%ld\n", sig,
                              sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS"
                              : sig == SIGILL ? "SIGILL" : sig == SIGABRT ? "SIGABRT" : "other",
                              info ? info->si_addr : nullptr, rip, rsp, tid, guest_tid);
  if (n > 0) {
    const ssize_t written = ::write(2, buf, static_cast<size_t>(n));
    (void)written;
  }
  PPCContext* fault_ctx = ContextForThread(tid);
  if (fault_ctx == nullptr) fault_ctx = g_guest_ctx.load();
  // Say whose registers these are, so the dump is never read as the wrong thread's.
  {
    char owner[192];
    const int o = std::snprintf(
        owner, sizeof(owner),
        "HARNESS: FAULT guest registers below are tid %ld (%s)\n", guest_tid,
        fault_ctx == nullptr ? "no context recorded for any thread"
        : (fault_ctx == g_guest_ctx.load()
               ? "the launching thread's context"
               : "the faulting thread's own context"));
    if (o > 0) {
      const ssize_t written = ::write(2, owner, static_cast<size_t>(o));
      (void)written;
    }
  }
  if (PPCContext* ctx = fault_ctx) {
    // One write for the whole register set: two writes interleaved with the other guest
    // thread's log lines and the first half was lost.
    char regs[900];
    const int r = std::snprintf(
        regs, sizeof(regs),
        "HARNESS: FAULT guest r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x "
        "r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x lr=%08x\n"
        "HARNESS: FAULT guest r13=%08x r14=%08x r15=%08x r16=%08x r17=%08x r18=%08x r19=%08x "
        "r20=%08x r21=%08x r22=%08x r23=%08x r24=%08x r25=%08x r26=%08x r27=%08x r28=%08x "
        "r29=%08x r30=%08x r31=%08x\n",
        static_cast<uint32_t>(ctx->r0.u64), static_cast<uint32_t>(ctx->r1.u64),
        static_cast<uint32_t>(ctx->r2.u64), static_cast<uint32_t>(ctx->r3.u64),
        static_cast<uint32_t>(ctx->r4.u64), static_cast<uint32_t>(ctx->r5.u64),
        static_cast<uint32_t>(ctx->r6.u64), static_cast<uint32_t>(ctx->r7.u64),
        static_cast<uint32_t>(ctx->r8.u64), static_cast<uint32_t>(ctx->r9.u64),
        static_cast<uint32_t>(ctx->r10.u64), static_cast<uint32_t>(ctx->r11.u64),
        static_cast<uint32_t>(ctx->r12.u64), static_cast<uint32_t>(ctx->lr),
        static_cast<uint32_t>(ctx->r13.u64), static_cast<uint32_t>(ctx->r14.u64),
        static_cast<uint32_t>(ctx->r15.u64), static_cast<uint32_t>(ctx->r16.u64),
        static_cast<uint32_t>(ctx->r17.u64), static_cast<uint32_t>(ctx->r18.u64),
        static_cast<uint32_t>(ctx->r19.u64), static_cast<uint32_t>(ctx->r20.u64),
        static_cast<uint32_t>(ctx->r21.u64), static_cast<uint32_t>(ctx->r22.u64),
        static_cast<uint32_t>(ctx->r23.u64), static_cast<uint32_t>(ctx->r24.u64),
        static_cast<uint32_t>(ctx->r25.u64), static_cast<uint32_t>(ctx->r26.u64),
        static_cast<uint32_t>(ctx->r27.u64), static_cast<uint32_t>(ctx->r28.u64),
        static_cast<uint32_t>(ctx->r29.u64), static_cast<uint32_t>(ctx->r30.u64),
        static_cast<uint32_t>(ctx->r31.u64));
    if (r > 0) {
      const ssize_t written = ::write(2, regs, static_cast<size_t>(r));
      (void)written;
    }
  }
  // The guest's own stack: each prologue saves its caller's link register at r1-8, so the
  // saved chain sits in guest memory at r1. Printing the words that fall inside the guest
  // code range gives the call chain, where the single live lr register gives one stale frame.
  if (PPCContext* ctx = fault_ctx) {
    constexpr unsigned long long kGuestBase = 0x100000000ull;
    constexpr uint32_t kCodeLo = 0x82000000u;
    constexpr uint32_t kCodeHi = 0x84000000u;
    const uint32_t sp = static_cast<uint32_t>(ctx->r1.u64);
    char chain[768];
    int used = std::snprintf(chain, sizeof(chain), "HARNESS: FAULT guest stack code words:");
    for (int i = 0; i < 64 && used > 0 && used < static_cast<int>(sizeof(chain)) - 16; ++i) {
      const uint32_t addr = sp + static_cast<uint32_t>(i) * 4;
      if (addr < 0x70000000u) break;  // the guest stack lives here; anything else is a bad r1
      uint32_t word = 0;
      ::memcpy(&word, reinterpret_cast<const void*>(kGuestBase + addr), sizeof(word));
      word = __builtin_bswap32(word);
      if (word >= kCodeLo && word < kCodeHi) {
        used += std::snprintf(chain + used, sizeof(chain) - static_cast<size_t>(used),
                              " %08x@%08x", word, addr);
      }
    }
    used += std::snprintf(chain + used, sizeof(chain) - static_cast<size_t>(used), "\n");
    if (used > 0) {
      const ssize_t written = ::write(2, chain, static_cast<size_t>(used));
      (void)written;
    }
  }
  char where[512];
  DescribeAddress(rip, where, sizeof(where));
  char line2[640];
  const int m = std::snprintf(line2, sizeof(line2), "HARNESS: FAULT rip in %s\n", where);
  if (m > 0) {
    const ssize_t written = ::write(2, line2, static_cast<size_t>(m));
    (void)written;
  }
  // The return addresses on the faulting stack, each named the same way, so the caller is
  // in the log even when nothing symbolized the binary.
  for (int i = 0; i < 96; ++i) {
    const unsigned long long slot = rsp + static_cast<unsigned long long>(i) * 8;
    // Only read a slot the maps say is mapped: a second fault inside the handler would
    // lose the line we just wrote.
    char slot_where[512];
    DescribeAddress(slot, slot_where, sizeof(slot_where));
    if (slot_where[0] == '\0') continue;
    unsigned long long word = 0;
    ::memcpy(&word, reinterpret_cast<const void*>(slot), sizeof(word));
    if (word < 0x1000) continue;
    DescribeAddress(word, where, sizeof(where));
    if (where[0] == '\0') continue;
    const int k = std::snprintf(line2, sizeof(line2), "HARNESS: FAULT stack[%d] %016llx %s\n", i, word, where);
    if (k > 0) {
      const ssize_t written = ::write(2, line2, static_cast<size_t>(k));
      (void)written;
    }
  }
  ::_exit(90);
}

void InstallFaultHandler() {
  struct sigaction sa {};
  sa.sa_sigaction = HarnessFaultHandler;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&sa.sa_mask);
  for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGABRT}) {
    sigaction(sig, &sa, nullptr);
  }
}

// A backtrace taken on another thread, by signalling it. backtrace() in a signal handler
// is not strictly async-signal-safe, but it is what this diagnostic needs and the process
// is already stuck.
std::atomic<int> g_bt_ready{0};
void* g_bt_frames[40];
int g_bt_count = 0;

void BacktraceHandler(int) {
  g_bt_count = backtrace(g_bt_frames, 40);
  g_bt_ready.store(1, std::memory_order_release);
}

// The host thread whose comm is the guest main thread's. The SDK names it, and its comm is
// the only way to find it from /proc without a host tid.
uint32_t FindGuestHostTid() {
  DIR* dir = ::opendir("/proc/self/task");
  if (dir == nullptr) return 0;
  uint32_t found = 0;
  while (dirent* entry = ::readdir(dir)) {
    if (entry->d_name[0] == '.') continue;
    char path[128], buf[1024] = "";
    std::snprintf(path, sizeof(path), "/proc/self/task/%s/stat", entry->d_name);
    if (FILE* f = std::fopen(path, "r")) {
      const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
      std::fclose(f);
      buf[n] = 0;
    }
    if (std::strstr(buf, "Main XThread") != nullptr) {
      found = static_cast<uint32_t>(std::strtoul(entry->d_name, nullptr, 10));
      break;
    }
  }
  ::closedir(dir);
  return found;
}

void SampleOtherThreadBacktrace(uint32_t tid, const char* when) {
  if (tid == 0) {
    Say("backtrace (%s): the guest host thread was not found", when);
    return;
  }
  g_bt_ready.store(0);
  g_bt_count = 0;
  ::syscall(SYS_tgkill, ::getpid(), static_cast<int>(tid), SIGRTMIN);
  for (int i = 0; i < 40 && !g_bt_ready.load(std::memory_order_acquire); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (!g_bt_ready.load()) {
    Say("backtrace (%s): tid %u did not answer the signal", when, tid);
    return;
  }
  char** symbols = backtrace_symbols(g_bt_frames, g_bt_count);
  Say("backtrace (%s): tid %u, %d frames", when, tid, g_bt_count);
  for (int i = 0; i < g_bt_count && i < 12; ++i) {
    Say("  bt[%d] %s", i, symbols ? symbols[i] : "?");
  }
  if (symbols) std::free(symbols);
}

// Every thread in this process, from /proc: name, state letter, wchan.
void DumpHostThreads(const char* when) {
  DIR* dir = ::opendir("/proc/self/task");
  if (dir == nullptr) {
    Say("threads (%s): /proc/self/task is not readable", when);
    return;
  }
  int count = 0;
  while (dirent* entry = ::readdir(dir)) {
    if (entry->d_name[0] == '.') continue;
    const char* tid = entry->d_name;
    char path[128], comm[64] = "", state = '?', wchan[64] = "";
    std::snprintf(path, sizeof(path), "/proc/self/task/%s/stat", tid);
    if (FILE* f = std::fopen(path, "r")) {
      char buf[1024];
      const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
      std::fclose(f);
      if (n > 0) {
        buf[n] = 0;
        const char* open = std::strchr(buf, '(');
        const char* close = std::strrchr(buf, ')');
        if (open && close && close > open) {
          const size_t len = static_cast<size_t>(close - open - 1);
          std::snprintf(comm, sizeof(comm), "%.*s", static_cast<int>(len), open + 1);
        }
        if (close && close[1] == ' ' && close[2]) state = close[2];
      }
    }
    std::snprintf(path, sizeof(path), "/proc/self/task/%s/wchan", tid);
    if (FILE* f = std::fopen(path, "r")) {
      if (std::fgets(wchan, sizeof(wchan), f) == nullptr) wchan[0] = 0;
      std::fclose(f);
      const size_t len = std::strlen(wchan);
      if (len && wchan[len - 1] == '\n') wchan[len - 1] = 0;
    }
    Say("threads (%s): tid=%s comm=%s state=%c wchan=%s", when, tid, comm, state, wchan);
    ++count;
  }
  ::closedir(dir);
  Say("threads (%s): %d host threads", when, count);
}

void DumpHistogram(const char* when) {
  std::map<uint64_t, unsigned long long> copy;
  {
    std::lock_guard<std::mutex> lock(g_lr_mutex);
    copy = g_lr_counts;
  }
  unsigned long long total = 0;
  for (const auto& kv : copy) total += kv.second;
  Say("lr histogram (%s): %llu samples over %zu distinct addresses", when, total, copy.size());
  // Print the busiest addresses first: a spin is a handful of addresses with most
  // of the samples, and the top of this list is the answer.
  for (int rank = 0; rank < 12; ++rank) {
    uint64_t best = 0;
    unsigned long long best_count = 0;
    for (const auto& kv : copy) {
      if (kv.second > best_count) {
        best_count = kv.second;
        best = kv.first;
      }
    }
    if (best_count == 0) break;
    Say("lr %016llx  %llu samples (%.1f%%)", static_cast<unsigned long long>(best), best_count,
        total ? 100.0 * static_cast<double>(best_count) / static_cast<double>(total) : 0.0);
    copy.erase(best);
  }
}

}  // namespace

// tw2de (2026-12-22): harness/render_selftest.cpp - the harness can draw, or it cannot.
int Tw2HarnessRenderSelftest();

int main(int argc, char** argv) {
  const std::string xex_arg = (argc > 1) ? argv[1] : "default.xex";
  const int seconds = (argc > 2) ? std::atoi(argv[2]) : 60;
  // Before anything else, and with no game image needed: one clear into a texture, read back. The harness has never had
  // a graphics system, so this is the question under all the others.
  if (argc > 3 && std::string(argv[3]) == "selftest") {
    const int rc = Tw2HarnessRenderSelftest();
    std::printf("SELFTEST: exit %d\n", rc);
    return rc;
  }

  std::error_code ec;
  const std::filesystem::path xex = std::filesystem::absolute(xex_arg, ec);
  if (ec || xex.empty() || !std::filesystem::is_regular_file(xex)) {
    Say("FAIL: no game image at %s (%s)", xex_arg.c_str(), ec ? ec.message().c_str() : "not a file");
    return 2;
  }
  const std::string game_root = xex.parent_path().string();
  const std::filesystem::path scratch = std::filesystem::temp_directory_path();
  const std::string user_dir = (scratch / "tw2-harness-user").string();
  const std::string cache_dir = (scratch / "tw2-harness-cache").string();
  std::filesystem::create_directories(user_dir, ec);
  std::filesystem::create_directories(cache_dir, ec);

  Say("image %s (%llu bytes), game root %s", xex.string().c_str(),
      static_cast<unsigned long long>(std::filesystem::file_size(xex, ec)), game_root.c_str());

  {
    rex::LogConfig log_config;
    log_config.default_level = spdlog::level::debug;
    log_config.log_to_console = true;
    rex::InitLogging(log_config);
  }
  rex::cvar::SetFlagByName("vfs_redo_index", "true");
  rex::cvar::SetFlagByName("log_diagnostics", "true");

  auto* runtime = new rex::Runtime(game_root, user_dir, std::filesystem::path(), cache_dir);
  rex::RuntimeConfig config;
  config.kernel_init = rex::kernel::InitializeKernel;
  // No graphics system on purpose: this proves the kernel and the guest, and the
  // wall is reached before anything is drawn.
  //
  // Audio is not optional in the same way. The SDK's XAudioRegisterRenderDriverClient entry takes the runtime's
  // audio system and calls RegisterClient on it, so a runtime with no audio system hands it a null pointer: the
  // debug line prints, then the first member it touches faults at offset 0x4c. That is where every run died, right
  // after the guest registered its render client and before device creation. SDL with a dummy device accepts the
  // samples (SDL_AUDIODRIVER=dummy is set for the CI box, which has no sound card), so the registration succeeds
  // here the way it succeeds on the phone.
  config.audio_factory = REX_AUDIO_BACKEND(rex::audio::sdl::SDLAudioSystem);

  const uint32_t setup = static_cast<uint32_t>(runtime->Setup(PPCImageConfig, std::move(config)));
  Say("Runtime::Setup status=0x%08X", setup);
  if (setup != 0) {
    Say("FAIL: Setup did not succeed");
    return 3;
  }
  const uint32_t load = static_cast<uint32_t>(runtime->LoadXexImage("game:\\default.xex"));
  Say("LoadXexImage status=0x%08X", load);
  if (load != 0) {
    Say("FAIL: the runtime could not load the image");
    return 4;
  }

  {
    // The binary's load base, so a fault address can be turned into a file offset offline.
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&main), &info) != 0 && info.dli_fbase != nullptr) {
      Say("binary base %p (%s)", info.dli_fbase, info.dli_fname ? info.dli_fname : "?");
    }
  }
  InstallTableProbes();
  g_watch_run.store(true);
  std::thread(WatchLoop).detach();
  Say("watch: sampling the per-thread records every 200us");
  InstallFaultHandler();
  Say("missing functions: registering before the guest starts");
  TW2_RegisterMissingFunctions();
  Say("missing functions: registered");
  Say("fault handler installed over the SDK's");
  auto thread = runtime->LaunchModule();
  if (!thread) {
    Say("FAIL: LaunchModule returned no thread");
    return 5;
  }
  Say("PASS-1: guest launched, thread id %u", static_cast<unsigned>(thread->thread_id()));
  // What the SDK's own thread object says about the thread that is supposed to be running
  // the game. A suspend count above zero is the thread parked, waiting for a resume.
  Say("thread: guest_id=%u running=%d suspend=%u priority=%d cpu=%u last_error=0x%08X",
      static_cast<unsigned>(thread->thread_id()), thread->is_running() ? 1 : 0,
      static_cast<unsigned>(thread->suspend_count()), static_cast<int>(thread->priority()),
      static_cast<unsigned>(thread->active_cpu()), static_cast<unsigned>(thread->last_error()));

  PPCContext* ctx = nullptr;
  if (thread->thread_state() != nullptr) ctx = thread->thread_state()->context();
  g_guest_ctx.store(ctx);
  g_guest_host_tid.store(static_cast<long>(::syscall(SYS_gettid)));
  // The host thread is created suspended (params.create_suspended = true) and the SDK
  // resumes it through XThread::Resume. Two runs in a row disagreed about whether the
  // guest thread ever started, which is the shape of a lost wakeup, so give it a moment
  // and resume again if it has not started. Resuming a thread that is already running is
  // a no-op: the guest suspend count is zero, so nothing is decremented twice.
  for (int i = 0; i < 60 && !thread->is_running(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (i == 20 || i == 40) {
      const uint32_t out = 0;
      (void)out;
      thread->Resume();
      Say("thread: still not running after %d ms, resumed again (suspend=%u)", (i + 1) * 50,
          static_cast<unsigned>(thread->suspend_count()));
    }
  }
  Say("thread: running after the start wait: %d", thread->is_running() ? 1 : 0);
  // The SDK's system_id() is the guest handle, not a host tid, so the host side is read
  // from /proc: every thread in this process with its name, state letter and wchan. If the
  // guest thread is not in that list, the host thread was never created; if it is there
  // and parked, the wchan names what it is parked on.
  DumpHostThreads("after the start wait");
  // Ten backtraces of the guest host thread, one a second, so a loop is distinguishable
  // from a single slow call.
  struct sigaction sa {};
  sa.sa_handler = BacktraceHandler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;
  sigaction(SIGRTMIN, &sa, nullptr);
  const uint32_t guest_host_tid = FindGuestHostTid();
  Say("backtrace: guest host tid %u", guest_host_tid);
  for (int i = 0; i < 10; ++i) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    SampleOtherThreadBacktrace(guest_host_tid, "guest thread");
  }

  Say("watchdog starting: %d seconds", seconds);

  const auto start = std::chrono::steady_clock::now();
  for (int elapsed = 0; elapsed <= seconds; elapsed += 2) {
    if (elapsed > 0) std::this_thread::sleep_for(std::chrono::seconds(2));
    {
      const uint64_t lr_now = ctx ? ctx->lr : 0;
      std::lock_guard<std::mutex> lock(g_lr_mutex);
      ++g_lr_counts[lr_now];
    }
    const auto now = std::chrono::steady_clock::now();
    const double wall = std::chrono::duration<double>(now - start).count();
    if (elapsed % 10 == 0) {
      Say("thread t=%.0fs: running=%d suspend=%u priority=%d cpu=%u last_error=0x%08X", wall,
          thread->is_running() ? 1 : 0, static_cast<unsigned>(thread->suspend_count()),
          static_cast<int>(thread->priority()), static_cast<unsigned>(thread->active_cpu()),
          static_cast<unsigned>(thread->last_error()));
      DumpHostThreads("tick");
    }
    Say("alive t=%.0fs running=%d cpu=%.0fms lr=%08x r1=%08x r3=%08x probes=%s/%llu", wall,
        thread->is_running() ? 1 : 0, ProcessCpuMs(),
        static_cast<unsigned>(ctx ? ctx->lr : 0), static_cast<unsigned>(ctx ? ctx->r1.u32 : 0),
        static_cast<unsigned>(ctx ? ctx->r3.u32 : 0), TW2_ProbeLastName(), TW2_ProbeLastCount());
    if (!thread->is_running()) {
      Say("guest thread stopped on its own at t=%.0fs", wall);
      break;
    }
  }

  DumpHistogram("end of run");
  Say("done: the guest was still running when the watchdog stopped it");
  return 0;
}
