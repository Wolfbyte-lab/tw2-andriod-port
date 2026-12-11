// tw2de (2026-12-10): which guest function the main thread is inside when the log goes quiet.
//
// His v79 log (12:16) ends with the guest burning 95% of a core in the main thread for ninety seconds: no waits, no
// kernel calls after the pack0.dzip read, and not one probe entered. The probes only cover the D3D functions, so a
// spin inside game code is invisible to them, and the log cannot say where the spin is.
//
// Guest registers are memory-backed, not host registers: the generated code writes ctx.r1 and ctx.lr in the context
// struct itself (a prologue does `stwu r1,-112(r1)` and `ctx.r1.u32 = ea`, and every call writes `ctx.lr`). So
// another thread can read them. This samples the main guest thread's lr, r1 and r3 every 100 ms, counts how often
// lr repeats, and walks the guest frame chain for the return addresses of the callers. Each guest address is named
// by the recompiled function that contains it, from the sorted table in tw2_guest_function_starts.cpp.
//
// His v80 log (15:12) pinned the spin to the return address 0x82F88F30, which is the call at sub_82F88EB0+0x2C: that
// function is a text-asset loader (ask the stream for its size, allocate size+1, read into it, strip a BOM, convert),
// and the call it is inside is the stream's virtual Read. lr never moves again, so the loop is inside that virtual
// method and it makes no calls of its own. A virtual method reached through a vtable has no name until we read the
// object, so when lr stops moving this also prints the object's vtable and its first eight entries: slot 1 is the
// method that is spinning, and the vtable names the class.
//
// What this cannot say: the function the thread is in when it is not making a call. lr then holds the return
// address of the last call that function made, so the line names that function and its callers; the callee is the
// bl target just before that return address, which is read out of the image afterwards.
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ucontext.h>

#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>

#include <rex/ppc/context.h>

#include "tw2_log.h"

extern "C" const uint32_t TW2_GuestFunctionStarts[];
extern "C" const uint32_t TW2_GuestFunctionStartCount;

namespace {

constexpr uint32_t kCodeLow = 0x82340000u;      // the image's code range, from the boot log
constexpr uint32_t kCodeHigh = 0x833C4CECu;
constexpr uint32_t kArenaLimit = 0xF0000000u;   // the guest arena is 4 GB; keep every read well inside it
constexpr uint32_t kFrameScan = 0x40u;          // the words of a frame that can hold a saved lr
constexpr int kFrameMax = 10;
constexpr int kDistinctMax = 8;
constexpr int kChainMax = 6;
constexpr int kNameLen = 28;
constexpr int kSpinSamples = 50;                // lr unchanged this long is a spin, not a call

std::atomic<int> g_started{0};
std::atomic<unsigned long long> g_samples{0};
std::atomic<unsigned long long> g_same_lr{0};
// tw2de (v85): the last indirect target the generated code asked the dispatcher for, straight off the context.
std::atomic<uint32_t> g_last_indirect_target{0};

std::mutex g_line_lock;
char g_line[2000] = {0};
// tw2de (2026-12-11, v96): the guest return chain, kept apart from the rest so a long chain cannot push the registers
// or the cycle out of the line.
char g_chain_line[800] = {0};
// tw2de (2026-12-11, v97): the newest stack pointer and memory base, so the stack words can be read later without
// touching the context from another thread.
std::atomic<uint32_t> g_last_r1{0};
const uint8_t* g_last_membase = nullptr;

inline uint32_t ReadBe32(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
// tw2de (2026-12-10, v83): the object dump and the pointer verdict live on their own line. In the v82 log the
// frame chain had grown long enough to fill the heartbeat line, so the dump was cut off before it printed and the
// run said nothing about the object the loop runs on. A line of its own cannot be cut by anything in front of it.
char g_detail[1400] = {0};

// Names a guest address by the recompiled function that contains it: the largest start at or below it.
void FormatAddr(char* out, size_t cap, uint32_t addr) {
  uint32_t lo = 0;
  uint32_t hi = TW2_GuestFunctionStartCount;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2;
    if (TW2_GuestFunctionStarts[mid] <= addr) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo == 0) {
    std::snprintf(out, cap, "0x%08X", addr);
    return;
  }
  const uint32_t start = TW2_GuestFunctionStarts[lo - 1];
  std::snprintf(out, cap, "sub_%08X+0x%X", start, addr - start);
}

void Append(char* buf, size_t cap, const char* text) {
  std::strncat(buf, text, cap - std::strlen(buf) - 1);
}

// Guest memory holds PowerPC words in big-endian order: the generated code reads and writes it through
// REX_LOAD_U32/REX_STORE_U32, which byte-swap on every access. A plain memcpy here read them little-endian,
// so every address this sampler printed (the vtable and its slots in v81, the return addresses on the frame
// chain) came out byte-reversed and failed the range checks. Same order as Tw2GuardGuestWord in
// src/tw2_indirect_guard.cpp.
uint32_t GuestWord(const uint8_t* membase, uint32_t addr) {
  const uint8_t* p = membase + addr;
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

// Walks the frame chain the guest's own prologues build: `stwu r1,-N(r1)` stores the caller's stack pointer at the
// new frame's first word, and the prologue's register saves put the caller's lr a little above it. Only addresses
// that belong to a frame the guest itself wrote are read, so this cannot run off the stack.
void WalkFrames(const uint8_t* membase, uint32_t r1, char chain[][kNameLen], int* chain_n) {
  *chain_n = 0;
  uint32_t sp = r1;
  for (int frame = 0; frame < kFrameMax && *chain_n < kChainMax; ++frame) {
    for (uint32_t off = 0; off < kFrameScan && *chain_n < kChainMax; off += 4) {
      const uint32_t word = GuestWord(membase, sp + off);
      if (word < kCodeLow || word >= kCodeHigh) {
        continue;
      }
      char one[kNameLen];
      FormatAddr(one, sizeof(one), word);
      if (*chain_n > 0 && std::strcmp(chain[*chain_n - 1], one) == 0) {
        continue;
      }
      std::memcpy(chain[*chain_n], one, sizeof(one));
      ++*chain_n;
    }
    const uint32_t next = GuestWord(membase, sp);
    if (next <= sp || next >= kArenaLimit) {
      break;
    }
    sp = next;
  }
}

// One object: its vtable word and the first nslots entries of that table, each named.
void DescribeVtable(const uint8_t* membase, uint32_t object, int nslots, char* out, size_t cap) {
  const uint32_t vtable = GuestWord(membase, object);
  if (vtable < 0x1000u || vtable >= kArenaLimit) {
    std::snprintf(out, cap, "object 0x%08X has no vtable (0x%08X)", object, vtable);
    return;
  }
  int used = std::snprintf(out, cap, "object 0x%08X vtable 0x%08X:", object, vtable);
  for (int i = 0; i < nslots && used > 0 && static_cast<size_t>(used) < cap; ++i) {
    char one[kNameLen];
    FormatAddr(one, sizeof(one), GuestWord(membase, vtable + uint32_t(i) * 4));
    used += std::snprintf(out + used, cap - static_cast<size_t>(used), " [%d]%s", i, one);
  }
}

// The object a virtual call was made on, and the table it points at. Slot 1 of a stream is the method that reads,
// which is the one holding the thread when lr stops moving.
//
// tw2de (2026-12-10, v82): the object this names is a stream *slice*: its Read/Tell/Size/Seek are all pure
// forwarders to the stream it holds at +12 (Seek adds the base offset at +124), so slot 1 of THIS object names a
// function that only jumps. The loop is one level down, in that inner stream, so this follows +12 once and prints
// the inner object's table too, along with the base offset. The inner object's words after the vtable are printed
// as well: for a stream they hold its position and size, which is what a copy or decompress loop is driven by.
void DescribeObject(const uint8_t* membase, uint32_t object, char* out, size_t cap) {
  out[0] = 0;
  if (object < 0x1000u || object >= kArenaLimit) {
    return;
  }
  DescribeVtable(membase, object, 16, out, cap);
  const uint32_t inner = GuestWord(membase, object + 12);
  const uint32_t base = GuestWord(membase, object + 124);
  size_t used = std::strlen(out);
  if (used + 64 < cap) {
    used += static_cast<size_t>(std::snprintf(out + used, cap - used, " | base +0x%X | inner 0x%08X", base, inner));
  }
  if (inner >= 0x1000u && inner < kArenaLimit && used + 64 < cap) {
    char inner_text[400];
    DescribeVtable(membase, inner, 8, inner_text, sizeof(inner_text));
    used += static_cast<size_t>(std::snprintf(out + used, cap - used, " | %s", inner_text));
    char words[220];
    int w = std::snprintf(words, sizeof(words), "inner words:");
    for (int i = 0; i < 12 && w > 0 && static_cast<size_t>(w) < sizeof(words); ++i) {
      w += std::snprintf(words + w, sizeof(words) - static_cast<size_t>(w), " %08X",
                         GuestWord(membase, inner + uint32_t(i) * 4));
    }
    if (used + 8 < cap) {
      std::snprintf(out + used, cap - used, " | %s", words);
    }
  }
}

// tw2de (2026-12-10, v82): a loop that copies or decompresses advances its pointers; a guest spinlock on a word does
// not. Sampling the pointer registers apart tells the two apart, which is the difference between fixing the file
// layer and fixing the plumbing, so the line says which one it is instead of leaving it to the next build.
constexpr int kPointerRegs = 7;  // r4..r10
void TakePointers(const PPCContext& ctx, uint32_t out[kPointerRegs]) {
  out[0] = ctx.r4.u32;
  out[1] = ctx.r5.u32;
  out[2] = ctx.r6.u32;
  out[3] = ctx.r7.u32;
  out[4] = ctx.r8.u32;
  out[5] = ctx.r9.u32;
  out[6] = ctx.r10.u32;
}
int ComparePointers(const uint32_t a[kPointerRegs], const uint32_t b[kPointerRegs]) {
  int moved = 0;
  for (int i = 0; i < kPointerRegs; ++i) {
    if (a[i] != b[i]) {
      ++moved;
    }
  }
  return moved;
}

void SamplerLoop(void* ctx_ptr, const uint8_t* membase) {
  auto& ctx = *static_cast<PPCContext*>(ctx_ptr);
  uint32_t prev_lr = 0;
  uint32_t distinct[kDistinctMax] = {0};
  int ndistinct = 0;
  unsigned long long n = 0;
  unsigned long long same = 0;
  char chain[kChainMax][kNameLen] = {};
  int chain_n = 0;
  char object[900] = {0};
  uint32_t pointers_first[kPointerRegs] = {0};
  uint32_t pointers_now[kPointerRegs] = {0};
  int pointers_state = 0;  // 0 not taken, 1 taken, 2 compared
  char pointers_text[160] = {0};

  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const uint32_t lr = static_cast<uint32_t>(ctx.lr);
    const uint32_t r1 = ctx.r1.u32;
    g_last_r1.store(r1);
    g_last_membase = membase;
    const uint32_t r3 = ctx.r3.u32;
    g_last_indirect_target.store(ctx.last_indirect_target);
    ++n;
    if (n > 1 && lr == prev_lr) {
      ++same;
    }
    prev_lr = lr;

    bool seen = false;
    for (int i = 0; i < ndistinct; ++i) {
      if (distinct[i] == lr) {
        seen = true;
        break;
      }
    }
    if (!seen && ndistinct < kDistinctMax) {
      distinct[ndistinct++] = lr;
    }

    // The frame walk reads a handful of words per frame, so it runs every 500 ms rather than on every sample.
    if ((n % 5) == 1 && membase != nullptr && r1 >= 0x10000u && r1 < kArenaLimit) {
      WalkFrames(membase, r1, chain, &chain_n);
    }
    // Once lr has stopped moving, the object behind the last virtual call is what the loop is running on.
    if (same >= kSpinSamples && (n % 100) == 0 && membase != nullptr) {
      DescribeObject(membase, r3, object, sizeof(object));
    }
    // ...and whether the pointer registers move between two samples a second apart.
    if (same >= kSpinSamples) {
      if (pointers_state == 0) {
        TakePointers(ctx, pointers_first);
        pointers_state = 1;
      } else if (pointers_state == 1 && (n % 10) == 0) {
        TakePointers(ctx, pointers_now);
        const int moved = ComparePointers(pointers_first, pointers_now);
        std::snprintf(pointers_text, sizeof(pointers_text), "pointers %d/%d moved in 1 s (r4 %08X->%08X r5 %08X->%08X)",
                      moved, kPointerRegs, pointers_first[0], pointers_now[0], pointers_first[1], pointers_now[1]);
        pointers_state = 2;
      }
    }

    char lr_text[kNameLen];
    FormatAddr(lr_text, sizeof(lr_text), lr);
    char cycle[200] = {0};
    for (int i = 0; i < ndistinct && i < 3; ++i) {
      char one[kNameLen];
      FormatAddr(one, sizeof(one), distinct[i]);
      if (i != 0) {
        Append(cycle, sizeof(cycle), " ");
      }
      Append(cycle, sizeof(cycle), one);
    }
    // tw2de (2026-12-11, v96): this used to be 220 bytes and lived inside the same line as everything else, so the
    // return chain -- the only part that names the callers -- was the first thing cut. It gets its own line now.
    char stack[700] = {0};
    for (int i = 0; i < chain_n; ++i) {
      if (i != 0) {
        Append(stack, sizeof(stack), " <- ");
      }
      Append(stack, sizeof(stack), chain[i]);
    }

    {
      // Registers first, then the object dump and the verdict: whatever else is lost, these three survive.
      char regs[200];
      std::snprintf(regs, sizeof(regs),
                    "regs r4 %08X r5 %08X r6 %08X r7 %08X r8 %08X r9 %08X r10 %08X r11 %08X r12 %08X",
                    ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32,
                    ctx.r11.u32, ctx.r12.u32);
      std::lock_guard<std::mutex> guard(g_line_lock);
      std::snprintf(g_detail, sizeof(g_detail), "%s%s%s%s%s", regs,
                    object[0] != 0 ? " | " : "", object,
                    pointers_text[0] != 0 ? " | " : "", pointers_text);
      std::snprintf(g_line, sizeof(g_line),
                    "guest lr %s r1 0x%08X r3 0x%08X | %llu samples, lr unchanged %llu | cycle %s%s%s%s%s",
                    lr_text, r1, r3, n, same, cycle,
                    object[0] != 0 ? " | " : "", object,
                    pointers_text[0] != 0 ? " | " : "", pointers_text);
      std::snprintf(g_chain_line, sizeof(g_chain_line), "%s",
                    stack[0] != 0 ? stack : "(no return address on the frame chain)");
    }
    g_samples.store(n);
    g_same_lr.store(same);
  }
}

// ---------------------------------------------------------------------------------------------------
// tw2de (2026-12-10, v85): where the main guest thread is in HOST code.
//
// Everything this file printed before v85 is guest state: lr, r1, r3, the object. That says which guest call
// the thread is inside, and it has said the same thing for eight builds: lr on the return address of the
// stream's Size call, unchanged for the whole run. Guest state cannot say whether the thread is executing
// recompiled code, spinning inside the runtime's own dispatch, or parked in a lock it will never get, and
// those are three different bugs with three different fixes. The host program counter can say which.
//
// A thread's host registers cannot be read from outside. They can be captured from inside: send the thread a
// realtime signal and its handler is handed the interrupted register set in the ucontext. The handler copies
// four registers and nothing else, so it is safe to run wherever the thread happens to be; the frame chain is
// walked here, afterwards, under a recovery point, so one bad frame ends the walk instead of the process.

volatile sig_atomic_t g_capture_seq = 0;
uint64_t g_capture_pc = 0;
uint64_t g_capture_lr = 0;
uint64_t g_capture_sp = 0;
uint64_t g_capture_fp = 0;

// A realtime signal nothing else in the process uses. SIGURG is out (the runtime uses it for thread
// suspension) and SIGQUIT is out (an ANR dump would run this handler instead).
int HostCaptureSignal() {
  static const int sig = SIGRTMIN + 4;
  return sig;
}

void HostCaptureHandler(int, siginfo_t*, void* raw) {
  auto* uc = static_cast<ucontext_t*>(raw);
  g_capture_pc = uc->uc_mcontext.pc;
  g_capture_lr = uc->uc_mcontext.regs[30];
  g_capture_sp = uc->uc_mcontext.sp;
  g_capture_fp = uc->uc_mcontext.regs[29];
  g_capture_seq = g_capture_seq + 1;
}

bool InstallHostCapture() {
  static std::atomic<int> state{0};
  if (state.load() != 0) {
    return state.load() == 1;
  }
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = HostCaptureHandler;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&sa.sa_mask);
  const bool ok = ::sigaction(HostCaptureSignal(), &sa, nullptr) == 0;
  state.store(ok ? 1 : 2);
  return ok;
}

// The entry-point thread names itself "Main XThread (F8000018)"; the kernel keeps the first fifteen characters,
// which is why the heartbeat shows 'Main XThread (F'. No public accessor exposes the host tid, so this reads it
// from /proc the same way the CPU sampler does.
int FindGuestMainTid(char* comm_out, size_t cap) {
  DIR* d = ::opendir("/proc/self/task");
  if (d == nullptr) {
    return -1;
  }
  int found = -1;
  while (struct dirent* e = ::readdir(d)) {
    if (e->d_name[0] == '.') {
      continue;
    }
    const int tid = std::atoi(e->d_name);
    if (tid <= 0) {
      continue;
    }
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    FILE* f = std::fopen(path, "r");
    if (f == nullptr) {
      continue;
    }
    char line[64] = {0};
    const char* got = std::fgets(line, sizeof(line), f);
    std::fclose(f);
    if (got == nullptr || std::strncmp(line, "Main XThread", 12) != 0) {
      continue;
    }
    size_t n = std::strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
      line[--n] = 0;
    }
    if (comm_out != nullptr) {
      std::snprintf(comm_out, cap, "%s", line);
    }
    found = tid;
    break;
  }
  ::closedir(d);
  return found;
}

// tw2de (2026-12-11, v96): every guest thread except the main one, by index, for a bounded dump. The dispatcher lock is
// a recursive mutex, so the thread parked in GetFunction is waiting on a *different* thread: naming the main thread's
// stack every two seconds has never been able to say who that is. This walks /proc/self/task so a caller can take one
// stack per thread and find the one that is inside the dispatcher and not coming out. Returns -1 when the list is
// exhausted; the order follows /proc and is not stable between calls, which is fine for a single bounded pass.
extern "C" int TW2_OtherGuestThreadTid(int index) {
  if (index < 0) {
    return -1;
  }
  const int main_tid = FindGuestMainTid(nullptr, 0);
  DIR* d = ::opendir("/proc/self/task");
  if (d == nullptr) {
    return -1;
  }
  int seen = 0;
  int found = -1;
  while (struct dirent* e = ::readdir(d)) {
    if (e->d_name[0] == '.') {
      continue;
    }
    const int tid = std::atoi(e->d_name);
    if (tid <= 0 || tid == main_tid || tid == ::getpid()) {
      continue;
    }
    if (seen == index) {
      found = tid;
      break;
    }
    ++seen;
  }
  ::closedir(d);
  return found;
}

// A host address, named by the module it lives in and its offset from that module's base. The offset is what
// matters: with the .so from the same run, every frame can be resolved afterwards without a debugger.
void FormatHost(uint64_t addr, char* out, size_t cap) {
  Dl_info info;
  if (addr != 0 && ::dladdr(reinterpret_cast<void*>(addr), &info) != 0 && info.dli_fname != nullptr) {
    const char* name = std::strrchr(info.dli_fname, '/');
    name = name != nullptr ? name + 1 : info.dli_fname;
    std::snprintf(out, cap, "%s+0x%llx", name, static_cast<unsigned long long>(addr - reinterpret_cast<uint64_t>(info.dli_fbase)));
    return;
  }
  std::snprintf(out, cap, "0x%llx", static_cast<unsigned long long>(addr));
}

// The kernel's view of one thread: its state letter and the function it is parked in.
void ReadThreadState(int tid, char* out, size_t cap) {
  out[0] = 0;
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
  FILE* f = std::fopen(path, "r");
  if (f == nullptr) {
    std::snprintf(out, cap, "gone");
    return;
  }
  char line[512] = {0};
  const char* got = std::fgets(line, sizeof(line), f);
  std::fclose(f);
  if (got == nullptr) {
    std::snprintf(out, cap, "unreadable");
    return;
  }
  const char* paren = std::strrchr(line, ')');
  char state = paren != nullptr && paren[1] == ' ' ? paren[2] : '?';
  char wchan[64] = {0};
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/wchan", tid);
  if (FILE* w = std::fopen(path, "r")) {
    if (std::fgets(wchan, sizeof(wchan), w) == nullptr) {
      wchan[0] = 0;
    }
    std::fclose(w);
  }
  size_t n = std::strlen(wchan);
  while (n > 0 && (wchan[n - 1] == '\n' || wchan[n - 1] == '\r')) {
    wchan[--n] = 0;
  }
  std::snprintf(out, cap, "state %c, wchan %s", state, wchan[0] != 0 ? wchan : "(none)");
}

}  // namespace

// ctx is the main guest thread's PPCContext (XThread::thread_state()->context()); membase is the guest arena's host
// base, so guest address G reads at membase + G.
extern "C" void TW2_GuestPcStart(void* ctx, const uint8_t* membase) {
  if (ctx == nullptr) {
    return;
  }
  if (g_started.exchange(1) != 0) {
    return;
  }
  std::thread(SamplerLoop, ctx, membase).detach();
}

extern "C" int TW2_GuestPcStarted() { return g_started.load(); }

// tw2de (2026-12-11, v91): how many times the sampler loop has come round. The v90 log has no guest lr line at all for
// ninety seconds, so the sampler thread is not producing samples; this counter says whether it is dead, stuck, or just
// has nothing worth printing.
extern "C" unsigned long long TW2_GuestPcSamples() { return g_samples.load(); }

extern "C" const char* TW2_GuestPcDetail() {
  if (g_started.load() == 0) {
    return "";
  }
  std::lock_guard<std::mutex> guard(g_line_lock);
  return g_detail;
}

// tw2de (2026-12-11, v97): the words at the guest stack pointer. When the guest spins inside one function the return
// chain stops changing and the registers stop telling us anything; the frame's own locals are what is left, and they say
// whether the loop is walking a buffer, waiting on a flag, or counting something down.
extern "C" const char* TW2_GuestStackWordsLine() {
  static char out[320];
  const uint32_t r1 = g_last_r1.load();
  const uint8_t* base = g_last_membase;
  if (r1 == 0 || base == nullptr) {
    return "guest stack words: no sample yet";
  }
  char text[240] = {0};
  for (int i = 0; i < 8; ++i) {
    char one[24];
    std::snprintf(one, sizeof(one), "%s%08X", i ? " " : "", ReadBe32(base, r1 + uint32_t(i) * 4));
    Append(text, sizeof(text), one);
  }
  std::snprintf(out, sizeof(out), "guest stack words at r1 0x%08X: %s", r1, text);
  return out;
}

extern "C" const char* TW2_GuestStackChainLine() {
  std::lock_guard<std::mutex> guard(g_line_lock);
  return g_chain_line[0] != 0 ? g_chain_line : "guest stack chain: no sample yet";
}

extern "C" const char* TW2_GuestPcLine() {
  if (g_started.load() == 0) {
    return "guest lr: sampler not started (no guest thread context)";
  }
  std::lock_guard<std::mutex> guard(g_line_lock);
  return g_line[0] != 0 ? g_line : "guest lr: no sample yet";
}

// What the dispatch table answers for the two addresses the stall sits between, and the last indirect target the
// generated code asked for. An empty slot and a registered one are the difference between a call that never
// happened and a call that ran the wrong code.
// tw2de (2026-12-11, v88): this query must never run on the heartbeat thread again. GetFunction takes the
// dispatcher's lock, the stalled guest thread is holding that lock, and v85 and v87 both came back with no recap
// line and no backtrace at all because the heartbeat thread blocked in here at t=2s: it never reached the t=4s
// backtrace, and the sampler stopped sampling. The question is asked on its own one-shot thread now, and the caller
// only ever reads an answer that is already finished.
extern "C" const char* TW2_GuestPcDispatchReport() {
  static std::mutex answer_lock;
  static char buf[420] = "dispatch: no answer yet";
  static std::atomic<int> state{0};  // 0 not started, 1 in flight, 2 answered
  if (state.load() == 0) {
    int expected = 0;
    if (state.compare_exchange_strong(expected, 1)) {
      std::thread([] {
        rex::Runtime* runtime = rex::Runtime::instance();
        rex::runtime::FunctionDispatcher* dispatcher =
            runtime != nullptr ? runtime->function_dispatcher() : nullptr;
        const char* slice = "no dispatcher";
        const char* inner = "no dispatcher";
        if (dispatcher != nullptr) {
          slice = dispatcher->GetFunction(0x82F71680u) != nullptr ? "registered" : "EMPTY";
          inner = dispatcher->GetFunction(0x82472828u) != nullptr ? "registered" : "EMPTY";
        }
        {
          std::lock_guard<std::mutex> guard(answer_lock);
          std::snprintf(buf, sizeof(buf),
                        "dispatch 0x82F71680 %s, 0x82472828 %s, last indirect target 0x%08X", slice, inner,
                        g_last_indirect_target.load());
        }
        state.store(2);
      }).detach();
    }
    return "dispatch: query started, no answer yet (a blocked answer here means the guest holds the dispatcher lock)";
  }
  if (state.load() != 2) {
    return "dispatch: the dispatcher has not answered the query, so another thread holds its mutex";
  }
  std::lock_guard<std::mutex> guard(answer_lock);
  return buf;
}

// The main guest thread's host registers and host frame chain, captured once. Called from the heartbeat after the
// stall has had time to settle. Returns a static line; the caller copies it into the log.
extern "C" const char* TW2_GuestNativeBacktraceForTid(int want_tid) {
  static char out[1500];
  out[0] = 0;
  // tw2de (2026-12-11, v88): the heartbeat, the early samples and the surface-destroyed path can all ask for this at
  // the same moment. One capture at a time; the loser says so instead of racing on the shared buffer.
  static std::mutex capture_lock;
  std::unique_lock<std::mutex> capture_guard(capture_lock, std::try_to_lock);
  if (!capture_guard.owns_lock()) {
    std::snprintf(out, sizeof(out), "capture: another backtrace is in progress");
    return out;
  }
  if (!InstallHostCapture()) {
    std::snprintf(out, sizeof(out), "capture: sigaction failed, no host backtrace");
    return out;
  }
  // tw2de (2026-12-11, v89): 0 means "the main guest thread", which is what every earlier build asked for. A tid names
  // any thread: the v88 log has a thread burning a core in a fault loop and it is not the main one, so the main
  // thread's stack never had a chance to name it.
  char comm[32] = {0};
  int tid = want_tid;
  if (tid <= 0) {
    tid = FindGuestMainTid(comm, sizeof(comm));
    if (tid <= 0) {
      std::snprintf(out, sizeof(out), "capture: no thread named Main XThread in /proc/self/task");
      return out;
    }
  } else {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    if (FILE* f = std::fopen(path, "r")) {
      if (std::fgets(comm, sizeof(comm), f) == nullptr) {
        comm[0] = 0;
      }
      std::fclose(f);
      for (char* c = comm; *c != 0; ++c) {
        if (*c == '\n') *c = 0;
      }
    }
  }
  char state[128];
  ReadThreadState(tid, state, sizeof(state));

  const sig_atomic_t before = g_capture_seq;
  if (::syscall(SYS_tgkill, ::getpid(), tid, HostCaptureSignal()) != 0) {
    std::snprintf(out, sizeof(out), "capture: tgkill(%d) failed, errno %d", tid, errno);
    return out;
  }
  for (int i = 0; i < 300 && g_capture_seq == before; ++i) {
    ::usleep(1000);
  }
  if (g_capture_seq == before) {
    std::snprintf(out, sizeof(out), "capture: thread %d (%s) did not take the signal (blocked or in a syscall); %s",
                  tid, comm, state);
    return out;
  }

  char pc_text[96];
  char lr_text[96];
  FormatHost(g_capture_pc, pc_text, sizeof(pc_text));
  FormatHost(g_capture_lr, lr_text, sizeof(lr_text));
  int used = std::snprintf(out, sizeof(out),
                           "host tid %d (%s, %s): pc %s lr %s sp 0x%llx fp 0x%llx | frames", tid, comm, state,
                           pc_text, lr_text, static_cast<unsigned long long>(g_capture_sp),
                           static_cast<unsigned long long>(g_capture_fp));

  // The frame chain is host memory on the guest thread's own stack, so a bad link would fault here rather than
  // there. The recovery point turns that into a line in this string instead of a dead app.
  Tw2Log::Recovery rec;
  if (sigsetjmp(rec.jb, 1) == 0) {
    Tw2Log::Arm(&rec);
    uint64_t fp = g_capture_fp;
    for (int frame = 0; frame < 12; ++frame) {
      if (fp < 0x1000u || (fp & 7u) != 0 || fp < g_capture_sp || fp > g_capture_sp + (16u << 20)) {
        break;
      }
      const auto* words = reinterpret_cast<const uint64_t*>(fp);
      const uint64_t next = words[0];
      const uint64_t ret = words[1];
      if (ret != 0) {
        char text[96];
        FormatHost(ret, text, sizeof(text));
        if (used > 0 && static_cast<size_t>(used) < sizeof(out)) {
          used += std::snprintf(out + used, sizeof(out) - static_cast<size_t>(used), " #%d %s", frame, text);
        }
      }
      if (next <= fp) {
        break;
      }
      fp = next;
    }
    Tw2Log::Disarm();
  } else {
    if (used > 0 && static_cast<size_t>(used) < sizeof(out)) {
      std::snprintf(out + used, sizeof(out) - static_cast<size_t>(used), " (frame walk faulted: %s)",
                    Tw2Log::LastFaultReport());
    }
  }
  return out;
}

// The main guest thread, which is what the heartbeat and the surface path have always asked for.
extern "C" const char* TW2_GuestNativeBacktrace() { return TW2_GuestNativeBacktraceForTid(0); }
