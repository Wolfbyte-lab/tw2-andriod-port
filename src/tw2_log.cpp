#include "tw2_log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <unistd.h>
#include <signal.h>
#include <sys/mman.h>  // tw2de (2026-12-16): the stack-fault recovery mprotects the faulting page
#include <fcntl.h>
#include <ucontext.h>
#include <unwind.h>
#include <setjmp.h>
#include <atomic>
#include <string>  // tw2de (2026-12-16): std::to_string in the crash header
#include <thread>  // tw2de (2026-12-15): the previous-launch logcat capture runs on its own thread
#include <mutex>  // 595 (audit E): serialise Write (was unmutexed, raced g_bytes)
#include <time.h>  // 595: fflush throttle clock

namespace Tw2Log {
std::atomic<int> g_alt_stack_ok{0};  // 0 not installed yet, 1 with an alternate stack, 2 refused

namespace {
// Two files, both open at once, both written on every line. The public one is
// the one that can be sent back; the private one needs no permission and exists
// in case the public write fails. Writing both is what makes a crash two
// seconds into the run survive: there is no copy step to miss.
FILE* g_public = nullptr;
FILE* g_private = nullptr;
int g_public_fd = -1;
int g_private_fd = -1;
char g_public_path[256] = {0};
char g_private_path[256] = {0};
char g_dir[224] = {0};
int g_attempts = 0;
long g_bytes = 0;
// A runaway log would fill the phone; the boot path emits kilobytes, not more.
// tw2de (2026-12-11, v90): raised from 2 MB. The file that gets sent is now the Java-side digest, which is always
// small, so the raw log can hold a whole run; stopping at 2 MB was cutting our own heartbeat lines off early.
// tw2de (2026-12-12, v103): raised from 8 MB to 32 MB. v102's raw log is 8.9 MB of the SDK's own fault lines and not
// one line of ours, because this budget was already spent: past it every port line goes to logcat only and the file
// keeps growing with the SDK's messages, so a log from a bad run arrives with none of the instrumentation in it. 32 MB
// is still a hard bound on what a single run can leave on the phone.
constexpr long kMaxBytes = 32L * 1024L * 1024L;

const char* kPublicCandidates[] = {
    "/storage/emulated/0/Download/tw2-renut.log",
    "/sdcard/Download/tw2-renut.log",
};

void RawWrite(const char* s) {
  const size_t n = std::strlen(s);
  if (g_public_fd >= 0) {
    ssize_t ignored = ::write(g_public_fd, s, n);
    (void)ignored;
  }
  if (g_private_fd >= 0) {
    ssize_t ignored = ::write(g_private_fd, s, n);
    (void)ignored;
  }
}

// Async-signal-safe formatting: the crash path cannot use stdio.
void Append(char* buf, size_t cap, size_t& len, const char* s) {
  while (*s != '\0' && len + 1 < cap) buf[len++] = *s++;
  buf[len] = '\0';
}

void AppendHex(char* buf, size_t cap, size_t& len, unsigned long v) {
  char tmp[20];
  int n = 0;
  if (v == 0) tmp[n++] = '0';
  while (v != 0) {
    const unsigned d = static_cast<unsigned>(v & 0xFu);
    tmp[n++] = static_cast<char>(d < 10 ? ('0' + d) : ('a' + d - 10));
    v >>= 4;
  }
  while (n > 0 && len + 1 < cap) buf[len++] = tmp[--n];
  buf[len] = '\0';
}

struct UnwindState {
  char* buf;
  size_t cap;
  size_t len;
  int frames;
};

_Unwind_Reason_Code UnwindCb(_Unwind_Context* ctx, void* arg) {
  auto* st = static_cast<UnwindState*>(arg);
  if (st->frames >= 24) return _URC_END_OF_STACK;
  const uintptr_t pc = _Unwind_GetIP(ctx);
  if (pc != 0) {
    Append(st->buf, st->cap, st->len, "  #");
    AppendHex(st->buf, st->cap, st->len, static_cast<unsigned long>(st->frames));
    Append(st->buf, st->cap, st->len, " pc=0x");
    AppendHex(st->buf, st->cap, st->len, static_cast<unsigned long>(pc));
    Append(st->buf, st->cap, st->len, "\n");
    ++st->frames;
  }
  return _URC_NO_REASON;
}

// Implemented in ppc_runtime.cpp; weak so the logger still links without it.
extern "C" void TW2_AppendGuestContext(char* buf, size_t cap, size_t* len) __attribute__((weak));

// tw2de (2026-12-16): who crashed, and that thread's own stack. The 22:0x digest has the abort's fault pc and then no
// frame at all: _Unwind_Backtrace returned nothing (the handler runs on the alternate signal stack), so the log could
// not say which thread hit the FORTIFY check or what called the lock. The frame chain is walked from the ucontext's fp
// instead, bounded to the thread's own stack: [fp] is the next fp and [fp+8] the return address. Raw addresses; the
// module list printed just after gives the bases to resolve them against.
void WriteCrashingThread(const ucontext_t* uc) {
  char buf[1200];
  size_t len = 0;
  buf[0] = '\0';
  const int tid = ::gettid();
  char comm[32] = {0};
  {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    const int fd = ::open(path, O_RDONLY);
    if (fd >= 0) {
      const ssize_t n = ::read(fd, comm, sizeof(comm) - 1);
      ::close(fd);
      if (n > 0) {
        for (ssize_t i = 0; i < n; ++i)
          if (comm[i] == '\n') comm[i] = '\0';
      }
    }
  }
  Append(buf, sizeof(buf), len, "thread tid=");
  Append(buf, sizeof(buf), len, std::to_string(tid).c_str());
  Append(buf, sizeof(buf), len, " comm=");
  Append(buf, sizeof(buf), len, comm[0] != '\0' ? comm : "?");
  Append(buf, sizeof(buf), len, "\n");
  RawWrite(buf);
  if (uc == nullptr) return;
  const uintptr_t sp = static_cast<uintptr_t>(uc->uc_mcontext.sp);
  uintptr_t fp = static_cast<uintptr_t>(uc->uc_mcontext.regs[29]);
  char chain[1200];
  size_t clen = 0;
  chain[0] = '\0';
  Append(chain, sizeof(chain), clen, "  chain lr=0x");
  AppendHex(chain, sizeof(chain), clen, static_cast<unsigned long>(uc->uc_mcontext.regs[30]));
  Append(chain, sizeof(chain), clen, "\n");
  for (int i = 0; i < 24; ++i) {
    // The thread's own stack only: a frame chain that leaves it would fault the handler.
    if (fp == 0 || (fp & 7u) != 0 || fp < sp || fp > sp + (1u << 20)) break;
    const uintptr_t next = *reinterpret_cast<const volatile uintptr_t*>(fp);
    const uintptr_t ret = *reinterpret_cast<const volatile uintptr_t*>(fp + 8);
    if (ret == 0) break;
    Append(chain, sizeof(chain), clen, "  chain #");
    Append(chain, sizeof(chain), clen, std::to_string(i).c_str());
    Append(chain, sizeof(chain), clen, " pc=0x");
    AppendHex(chain, sizeof(chain), clen, static_cast<unsigned long>(ret));
    Append(chain, sizeof(chain), clen, "\n");
    if (next <= fp) break;
    fp = next;
  }
  RawWrite(chain);
}

void WriteBacktrace() {
  char buf[1400];
  size_t len = 0;
  buf[0] = '\0';
  UnwindState st{buf, sizeof(buf), 0, 0};
  _Unwind_Backtrace(UnwindCb, &st);
  if (st.len > 0) RawWrite(st.buf);
}

thread_local Recovery* t_recovery = nullptr;
char g_last_fault[640] = {0};

// Reads the WHOLE of /proc/self/maps (the v44 read stopped at 16 KB, which for a
// 220 MB library never reached libwitcher2_port.so, so every app-side pc printed
// "not inside a mapped file"), reports the module the faulting pc lands in with
// its load base, and prints the first mapping of every other module so the
// backtrace frames resolve too. open/read only: stdio is not safe here.
void ReportModules(uintptr_t fault_pc) {
  static char maps[768 * 1024];  // static: the signal stack is far too small for this
  const int fd = ::open("/proc/self/maps", O_RDONLY);
  if (fd < 0) {
    RawWrite("FAULT IN MODULE: /proc/self/maps could not be opened\n");
    return;
  }
  ssize_t total = 0;
  for (;;) {
    const ssize_t n = ::read(fd, maps + total, sizeof(maps) - 1 - size_t(total));
    if (n <= 0) break;
    total += n;
    if (size_t(total) >= sizeof(maps) - 1) break;
  }
  ::close(fd);
  if (total <= 0) {
    RawWrite("FAULT IN MODULE: /proc/self/maps was empty\n");
    return;
  }
  maps[total] = '\0';

  char out[512];
  const char* line = maps;
  const char* last_path = nullptr;
  size_t last_path_len = 0;
  // tw2de (2026-12-16): a module's load base is its FIRST mapping (file offset 0, vaddr 0), not the start of the
  // mapping the pc landed in. The old report printed the faulting mapping's own start as "base", so its "offset"
  // was a mapping-relative number that read like a file offset: the Turnip fault printed offset=0x9d2f4 while the
  // real module-relative address was 0xA732F4 (the segment is mapped 0x96000 above its file offset).
  unsigned long mod_base = 0;
  int printed = 0;
  bool resolved = false;
  while (*line != '\0' && printed < 160) {
    const char* eol = static_cast<const char*>(std::memchr(line, '\n', size_t(total - (line - maps))));
    const size_t len = (eol != nullptr) ? static_cast<size_t>(eol - line) : std::strlen(line);
    const char* slash = static_cast<const char*>(std::memchr(line, '/', len));
    if (slash != nullptr && len < 400) {
      // "start-end perms offset dev inode path"
      unsigned long lo = 0;
      unsigned long hi = 0;
      size_t i = 0;
      while (i < len && line[i] != '-') {
        const char c = line[i++];
        lo = lo * 16 + static_cast<unsigned long>(c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
      }
      if (i < len) ++i;
      while (i < len && line[i] != ' ') {
        const char c = line[i++];
        hi = hi * 16 + static_cast<unsigned long>(c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
      }
      const size_t path_len = len - static_cast<size_t>(slash - line);
      const bool same = (last_path != nullptr) && path_len == last_path_len &&
                        std::memcmp(slash, last_path, path_len) == 0;
      if (!same) mod_base = lo;  // first mapping of this module: its load base
      if (!resolved && fault_pc >= lo && fault_pc < hi) {
        resolved = true;
        size_t mlen = 0;
        out[0] = '\0';
        Append(out, sizeof(out), mlen, "FAULT IN MODULE: ");
        for (size_t k = 0; k < path_len && mlen + 1 < sizeof(out); ++k) out[mlen++] = slash[k];
        out[mlen] = '\0';
        Append(out, sizeof(out), mlen, " base=0x");
        AppendHex(out, sizeof(out), mlen, mod_base);
        Append(out, sizeof(out), mlen, " offset=0x");
        AppendHex(out, sizeof(out), mlen, fault_pc - mod_base);
        Append(out, sizeof(out), mlen, " (module-relative) mapbase=0x");
        AppendHex(out, sizeof(out), mlen, lo);
        Append(out, sizeof(out), mlen, " mapoffset=0x");
        AppendHex(out, sizeof(out), mlen, fault_pc - lo);
        Append(out, sizeof(out), mlen, "\n");
        RawWrite(out);
      }
      if (!same) {
        std::memcpy(out, line, len);
        out[len] = '\n';
        out[len + 1] = '\0';
        RawWrite(out);
        last_path = slash;
        last_path_len = path_len;
        ++printed;
      }
    }
    if (eol == nullptr) break;
    line = eol + 1;
  }
  if (!resolved) {
    char msg[160];
    size_t mlen = 0;
    msg[0] = '\0';
    Append(msg, sizeof(msg), mlen, "FAULT IN MODULE: pc 0x");
    AppendHex(msg, sizeof(msg), mlen, fault_pc);
    Append(msg, sizeof(msg), mlen, " is not inside any mapped file\n");
    RawWrite(msg);
  }
  RawWrite("--- end modules ---\n");
}

void CrashHandler(int sig, siginfo_t* info, void* ctx) {
  char buf[256];
  size_t len = 0;
  buf[0] = '\0';
  Append(buf, sizeof(buf), len, "\n*** NATIVE CRASH signal=");
  AppendHex(buf, sizeof(buf), len, static_cast<unsigned long>(sig));
  Append(buf, sizeof(buf), len, " fault=0x");
  AppendHex(buf, sizeof(buf), len,
            static_cast<unsigned long>(info != nullptr ? reinterpret_cast<uintptr_t>(info->si_addr) : 0));
  Append(buf, sizeof(buf), len, " ***\n");
  RawWrite(buf);
  // The instruction that faulted. _Unwind_Backtrace starts in this handler, so
  // without this the log has no idea where the crash actually happened.
  uintptr_t fault_pc = 0;
  if (ctx != nullptr) {
    const auto* uc = static_cast<const ucontext_t*>(ctx);
    fault_pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
    char pcbuf[128];
    size_t pclen = 0;
    pcbuf[0] = '\0';
    Append(pcbuf, sizeof(pcbuf), pclen, "fault pc=0x");
    AppendHex(pcbuf, sizeof(pcbuf), pclen, static_cast<unsigned long>(uc->uc_mcontext.pc));
    Append(pcbuf, sizeof(pcbuf), pclen, " lr=0x");
    AppendHex(pcbuf, sizeof(pcbuf), pclen, static_cast<unsigned long>(uc->uc_mcontext.regs[30]));
    Append(pcbuf, sizeof(pcbuf), pclen, " sp=0x");
    AppendHex(pcbuf, sizeof(pcbuf), pclen, static_cast<unsigned long>(uc->uc_mcontext.sp));
    Append(pcbuf, sizeof(pcbuf), pclen, "\n");
    RawWrite(pcbuf);
  }
  WriteCrashingThread(ctx != nullptr ? static_cast<const ucontext_t*>(ctx) : nullptr);
  RawWrite("--- modules ---\n");
  ReportModules(fault_pc);
  if (TW2_AppendGuestContext != nullptr) {
    char guest[512];
    size_t guest_len = 0;
    guest[0] = '\0';
    TW2_AppendGuestContext(guest, sizeof(guest), &guest_len);
    if (guest_len > 0) RawWrite(guest);
  }
  WriteBacktrace();
  RawWrite("\n");
  // If this thread is inside a recovery point, hand it the report and jump back
  // instead of taking the whole app down. The UI stays up and can show it.
  if (t_recovery != nullptr) {
    size_t rlen = 0;
    t_recovery->report[0] = '\0';
    Append(t_recovery->report, sizeof(t_recovery->report), rlen, "FAULT sig=");
    AppendHex(t_recovery->report, sizeof(t_recovery->report), rlen, static_cast<unsigned long>(sig));
    Append(t_recovery->report, sizeof(t_recovery->report), rlen, " addr=0x");
    AppendHex(t_recovery->report, sizeof(t_recovery->report), rlen,
              static_cast<unsigned long>(info != nullptr ? reinterpret_cast<uintptr_t>(info->si_addr) : 0));
    if (TW2_AppendGuestContext != nullptr) {
      size_t glen = rlen;
      TW2_AppendGuestContext(t_recovery->report, sizeof(t_recovery->report), &glen);
      rlen = glen;
    }
    std::memcpy(g_last_fault, t_recovery->report, sizeof(g_last_fault));
    g_last_fault[sizeof(g_last_fault) - 1] = '\0';
    Recovery* rec = t_recovery;
    t_recovery = nullptr;
    siglongjmp(rec->jb, 1);
  }
  ::signal(sig, SIG_DFL);
  ::raise(sig);
}

void TerminateHandler() {
  RawWrite("\n*** std::terminate ***\n");
  if (std::current_exception() != nullptr) {
    try {
      std::rethrow_exception(std::current_exception());
    } catch (const std::exception& ex) {
      RawWrite("  what(): ");
      RawWrite(ex.what());
      RawWrite("\n");
    } catch (...) {
      RawWrite("  non-std exception\n");
    }
  }
  WriteBacktrace();
  RawWrite("\n");
  std::abort();
}
}  // namespace

extern "C" void TW2_PortLog(const char* msg) {
  Tw2Log::Write(ANDROID_LOG_INFO, "TW2Port", "%s", msg != nullptr ? msg : "");
}

void Arm(Recovery* rec) { t_recovery = rec; }
void Disarm() { t_recovery = nullptr; }
const char* LastFaultReport() { return g_last_fault; }

void SetInternalDir(const char* dir) {
  if (dir == nullptr || *dir == '\0') return;
  std::snprintf(g_dir, sizeof(g_dir), "%s", dir);
}

void OpenFile() {
  // The public copy is the one he can send, so it is tried first and the private
  // one is always opened as well. Retried a few times because the all-files
  // grant may not exist yet on the very first launch.
  if (g_public == nullptr && g_attempts < 8) {
    ++g_attempts;
    for (const char* path : kPublicCandidates) {
      FILE* f = std::fopen(path, "a");
      if (f != nullptr) {
        g_public = f;
        g_public_fd = fileno(f);
        std::snprintf(g_public_path, sizeof(g_public_path), "%s", path);
        break;
      }
    }
  }
  if (g_private == nullptr && g_dir[0] != '\0') {
    std::snprintf(g_private_path, sizeof(g_private_path), "%s/tw2-renut.log", g_dir);
    FILE* f = std::fopen(g_private_path, "a");
    if (f != nullptr) {
      g_private = f;
      g_private_fd = fileno(f);
    }
  }
  if (g_public != nullptr || g_private != nullptr) {
    // tw2de (2026-12-08): the build stamp. Every log now starts with the time this translation unit was compiled, so a
    // log can be matched to the APK it came from instead of guessed at from which lines appear in it.
#ifndef TW2_GIT_SHA
#define TW2_GIT_SHA "unknown"
#endif
    const char* banner = "\n===== run start =====\nbuild " __DATE__ " " __TIME__ " commit " TW2_GIT_SHA "\n";
    RawWrite(banner);
    // tw2de (2026-12-15): whether a crash on this run can be reported at all.
    const int alt = g_alt_stack_ok.load();
    RawWrite(alt == 1   ? "crash handlers: installed, with an alternate signal stack\n"
             : alt == 2 ? "crash handlers: installed, alternate signal stack REFUSED\n"
                        : "crash handlers: not installed yet\n");
  }
  // tw2de (2026-12-07): plume and the engine print their failures to stderr, and
  // Android sends stderr to /dev/null. Point both streams at the log file so
  // their own words ("vkCreateInstance failed with error code 0x...") are in the
  // file we can actually read. Same open file description, so the order holds.
  // tw2de (2026-12-08): the redirect used to need the public file. On this phone the public file under Download no
  // longer opens (scoped storage), so the log lands in the app-private file and every stderr line from plume and the
  // engine was thrown away: the v49 log held the app's own lines and none of the renderer's. Redirect to whichever file
  // did open.
  static bool redirected = false;
  const int sink_fd = g_public_fd >= 0 ? g_public_fd : g_private_fd;
  if (!redirected && sink_fd >= 0) {
    redirected = true;
    ::dup2(sink_fd, STDOUT_FILENO);
    ::dup2(sink_fd, STDERR_FILENO);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
  }
}

const char* FilePath() { return g_public_path[0] != '\0' ? g_public_path : g_private_path; }

// tw2de (2026-12-11, v89): the v88 log arrived as a tail, and one of the reasons is that two writers share the public
// file: this side appends to it, and Java truncates it and rewrites it from the private copy every two seconds. When
// this side has it open, Java stays out of it.
bool PublicFileOpen() { return g_public_fd >= 0; }

const char* PrivateFilePath() { return g_private_path; }

extern "C" const char* TW2_AppFilesDir(void) { return g_dir; }



void InstallCrashHandlers() {
  std::set_terminate(TerminateHandler);
  // tw2de (2026-12-15): SA_ONSTACK was set below but no alternate stack was ever installed, so a fault that comes from
  // running out of stack (the engine's own parser and shader compiler recurse deeply) ran the handler on the exhausted
  // stack and died with nothing written at all - exactly the shape of the 04:20 crash, which left no marker, no
  // backtrace and no lifecycle line. A 64 KiB stack is enough for the handler's own frames and its unwind.
  static char alt_stack[64 * 1024];
  stack_t ss;
  std::memset(&ss, 0, sizeof(ss));
  ss.ss_sp = alt_stack;
  ss.ss_size = sizeof(alt_stack);
  ss.ss_flags = 0;
  const bool alt_ok = ::sigaltstack(&ss, nullptr) == 0;
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = CrashHandler;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&sa.sa_mask);
  const int signals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE};
  for (int sig : signals) {
    ::sigaction(sig, &sa, nullptr);
  }
  // Recorded, not written here: the handlers go in before the file is open, so OpenFile prints the verdict with the
  // run banner instead. Whether a crash can be reported at all now depends on this having worked.
  g_alt_stack_ok = alt_ok ? 1 : 2;
}

// tw2de (2026-12-16): the runtime refuses the pages the guest's thread stacks live on.
//
// The guest keeps its thread stacks in 0x70000000-0x7F000000. The port already commits the low two megabytes of that
// range and mprotects all of it (src/rex_boot.cpp), both report ok - and a run still spends its life on one store: the
// main thread writing guest 0x70100000 (host 0x170100000), 209,632 identical lines and no progress. 0x70100000 is the
// base word of a 64 KiB thread stack the game asked for moments earlier, and it is inside the committed window.
//
// Two bookkeepings are in play. The commit goes through rex::memory::AllocFixed on whatever TranslateVirtual resolves,
// which is the stack heap. The handler that answers the fault is the runtime's own access-violation callback, and that
// one only commits pages belonging to its physical heap (see the note at src/rex_boot.cpp:750), so a stack-heap page is
// refused and the store is retried for ever. On top of that the runtime protects a new stack's pages when it hands the
// stack out, which happens after our mprotect and covers exactly the page the next store lands on.
//
// So this installs a handler of our own after the runtime's, where it sees the fault first. Inside the stack range it
// makes the faulting page writable - mprotect on the arena mapping, which is async-signal-safe - and returns, and the
// store runs again. Anything else is handed to the handler that was installed before us, unchanged. It is a workaround
// for a page the runtime will not back, not a cure for whatever writes above a stack top; every recovery is logged so
// the pattern stays visible instead of being swallowed.
static uintptr_t g_guest_membase = 0;
static struct sigaction g_prev_segv_action;
static bool g_prev_segv_valid = false;
static std::atomic<uint64_t> g_stack_fault_recoveries{0};

static void StackFaultHandler(int sig, siginfo_t* info, void* ctx) {
  const uintptr_t addr = (info != nullptr) ? reinterpret_cast<uintptr_t>(info->si_addr) : 0;
  if (g_guest_membase != 0 && addr >= g_guest_membase) {
    const uint32_t guest = static_cast<uint32_t>(addr - g_guest_membase);
    if (guest >= 0x70000000u && guest < 0x7F000000u) {
      void* page = reinterpret_cast<void*>(addr & ~static_cast<uintptr_t>(0xFFF));
      if (::mprotect(page, 0x1000, PROT_READ | PROT_WRITE) == 0) {
        const uint64_t n = g_stack_fault_recoveries.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16 || n % 4096 == 0) {
          char line[192];
          size_t len = 0;
          line[0] = '\0';
          Append(line, sizeof(line), len, "*** STACK FAULT RECOVERED: guest 0x");
          AppendHex(line, sizeof(line), len, guest);
          Append(line, sizeof(line), len, " made writable, count ");
          AppendHex(line, sizeof(line), len, n);
          Append(line, sizeof(line), len, " ***\n");
          RawWrite(line);
        }
        return;  // the faulting store runs again
      }
    }
  }
  // Not a stack-range page: the handler that was installed before us answers, exactly as it would have.
  if (g_prev_segv_valid) {
    if ((g_prev_segv_action.sa_flags & SA_SIGINFO) != 0) {
      if (g_prev_segv_action.sa_sigaction != nullptr) {
        g_prev_segv_action.sa_sigaction(sig, info, ctx);
        return;
      }
    } else if (g_prev_segv_action.sa_handler != nullptr && g_prev_segv_action.sa_handler != SIG_DFL &&
               g_prev_segv_action.sa_handler != SIG_IGN) {
      g_prev_segv_action.sa_handler(sig);
      return;
    }
  }
  ::signal(sig, SIG_DFL);  // nothing to chain to: let it fault again as the default action
}

void InstallStackFaultRecovery(uint8_t* guest_membase) {
  g_guest_membase = reinterpret_cast<uintptr_t>(guest_membase);
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = StackFaultHandler;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&sa.sa_mask);
  const int rc = ::sigaction(SIGSEGV, &sa, &g_prev_segv_action);
  g_prev_segv_valid = (rc == 0);
  char line[192];
  size_t len = 0;
  line[0] = '\0';
  Append(line, sizeof(line), len, "stack fault recovery installed: membase 0x");
  AppendHex(line, sizeof(line), len, g_guest_membase);
  Append(line, sizeof(line), len, g_prev_segv_valid ? " (the runtime's handler is chained for everything else)\n"
                                                    : " (FAILED: nothing to chain to)\n");
  RawWrite(line);
}

// tw2de (2026-12-15): capture the system's own account of the last crash, on the launch after it.
//
// The 04:20 run died with no marker from our own handlers, which leaves two possibilities: a SIGKILL, which no handler
// can catch, or a fault whose handler could not run. The Android log buffer holds the line the system writes on our
// behalf in both cases ("Fatal signal 11 (SIGSEGV) ... in tid N" for a fault, and the activity manager's own lines for a
// kill), and the buffer survives the process, so reading it at the start of the NEXT launch is the only phone-only way
// to see it. An app can read the entries written under its own uid, which is exactly what this needs. Runs on its own
// thread so a slow logcat cannot delay the boot, and writes one file per launch.
void CapturePreviousLogcat() {
  if (g_dir[0] == '\0')
    return;
  char path[512];
  std::snprintf(path, sizeof(path), "%s/tw2-logcat-last.txt", g_dir);
  FILE* out = std::fopen(path, "w");
  if (out == nullptr)
    return;
  FILE* in = ::popen("logcat -d -v threadtime -t 6000", "r");
  if (in == nullptr) {
    std::fputs("logcat could not be started (popen failed)\n", out);
    std::fclose(out);
    // tw2de (2026-12-15): said in the log as well, not only in the file. Silence here was ambiguous with "the user never
    // launched the app a second time", and that ambiguity cost a round.
    Write(ANDROID_LOG_WARN, "Tw2Log", "previous logcat: logcat could not be started (popen failed), so there is no crash "
                                      "record from the last launch");
    return;
  }
  char line[1024];
  size_t kept = 0;
  int written = 0;
  while (std::fgets(line, sizeof(line), in) != nullptr) {
    const size_t n = std::strlen(line);
    if (kept + n > 512 * 1024)
      break;
    std::fputs(line, out);
    kept += n;
    ++written;
  }
  ::pclose(in);
  std::fclose(out);
  Write(ANDROID_LOG_INFO, "Tw2Log", "previous logcat: %d lines (%zu bytes) written to %s%s", written, kept, path,
        written == 0 ? " (the buffer was empty, so either this is the first launch or Android had already dropped it)" : "");
}

void RawNote(const char* text) {
  if (text == nullptr) return;
  const size_t n = std::strlen(text);
  if (n == 0) return;
  if (g_public_fd >= 0) {
    ssize_t ignored = ::write(g_public_fd, text, n);
    (void)ignored;
  }
  if (g_private_fd >= 0) {
    ssize_t ignored = ::write(g_private_fd, text, n);
    (void)ignored;
  }
}

void Write(int prio, const char* tag, const char* fmt, ...) {
  char line[2048];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  __android_log_print(prio, tag, "%s", line);
  // 595 (audit E, flicker): this was unmutexed and fflush'd both files on
  // every line; new hot-path callers since 583 ([stall] releases, IO trace,
  // code-window dumps) made a flush stall on a game/render thread a real
  // missed-scan-out candidate. Serialise the file write and fflush at most
  // 4/s, except warn/error and the decisive stall/fence/escape lines, which
  // still flush at once so a freeze log is never held in a buffer.
  static std::mutex write_mutex;
  std::lock_guard<std::mutex> guard(write_mutex);
  if (g_bytes > kMaxBytes) return;
  char out[2200];
  const int n = std::snprintf(out, sizeof(out), "%s: %s\n", tag, line);
  if (n <= 0) return;
  g_bytes += n;
  static long long last_flush_ms = 0;
  struct timespec ts {};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  const long long now_ms = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
  const bool urgent = prio >= ANDROID_LOG_WARN || std::strstr(line, "[stall]") != nullptr ||
                      std::strstr(line, "[fence]") != nullptr || std::strstr(line, "ESCAPE") != nullptr;
  const bool flush = urgent || now_ms - last_flush_ms >= 250;
  if (flush) last_flush_ms = now_ms;
  if (g_public != nullptr) {
    std::fputs(out, g_public);
    if (flush) std::fflush(g_public);
  }
  if (g_private != nullptr) {
    std::fputs(out, g_private);
    if (flush) std::fflush(g_private);
  }
}
}  // namespace Tw2Log

#if defined(TW2_WITH_RENUT) && TW2_WITH_RENUT
// tw2de (2026-12-07): v44 crashed with pc=0x0 right after the command queue was
// made, which is a call through a null entry point. This says which of the ones
// the next stages use are actually loaded, so the next log names the null instead
// of printing a bare 0x0. volk's globals, declared here because this file must not
// pull in the engine's headers.
#define VK_USE_PLATFORM_ANDROID_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

extern "C" {
extern PFN_vkCreateFence vkCreateFence;
extern PFN_vkCreateSemaphore vkCreateSemaphore;
extern PFN_vkCreateCommandPool vkCreateCommandPool;
extern PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers;
extern PFN_vkCreateQueryPool vkCreateQueryPool;
extern PFN_vkCreateSwapchainKHR vkCreateSwapchainKHR;
extern PFN_vkCreateAndroidSurfaceKHR vkCreateAndroidSurfaceKHR;
extern PFN_vkCreateRenderPass vkCreateRenderPass;
extern PFN_vkCreateFramebuffer vkCreateFramebuffer;
extern PFN_vkCreateImageView vkCreateImageView;
extern PFN_vkBeginCommandBuffer vkBeginCommandBuffer;
extern PFN_vkCreateGraphicsPipelines vkCreateGraphicsPipelines;
extern PFN_vkCreatePipelineCache vkCreatePipelineCache;
extern PFN_vkCreateBuffer vkCreateBuffer;
extern PFN_vkAllocateMemory vkAllocateMemory;
extern PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
extern PFN_vkGetBufferDeviceAddress vkGetBufferDeviceAddress;
extern PFN_vkGetBufferDeviceAddressKHR vkGetBufferDeviceAddressKHR;
extern PFN_vkGetBufferDeviceAddressEXT vkGetBufferDeviceAddressEXT;
extern PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr;

void TW2_AuditVulkanEntryPoints(void) {
  char buf[640];
  std::snprintf(buf, sizeof(buf),
                "device: entry points fence=%d sem=%d cmdpool=%d cmdalloc=%d querypool=%d swapchain=%d "
                "androidsurface=%d renderpass=%d framebuffer=%d imgview=%d begin=%d gfxpipeline=%d "
                "pipelinecache=%d buffer=%d mem=%d surfacecaps=%d devaddr=%d devaddrKHR=%d devaddrEXT=%d devproc=%d",
                vkCreateFence != nullptr, vkCreateSemaphore != nullptr, vkCreateCommandPool != nullptr,
                vkAllocateCommandBuffers != nullptr, vkCreateQueryPool != nullptr,
                vkCreateSwapchainKHR != nullptr, vkCreateAndroidSurfaceKHR != nullptr,
                vkCreateRenderPass != nullptr, vkCreateFramebuffer != nullptr, vkCreateImageView != nullptr,
                vkBeginCommandBuffer != nullptr, vkCreateGraphicsPipelines != nullptr,
                vkCreatePipelineCache != nullptr, vkCreateBuffer != nullptr, vkAllocateMemory != nullptr,
                vkGetPhysicalDeviceSurfaceCapabilitiesKHR != nullptr, vkGetBufferDeviceAddress != nullptr,
                vkGetBufferDeviceAddressKHR != nullptr, vkGetBufferDeviceAddressEXT != nullptr,
                vkGetDeviceProcAddr != nullptr);
  Tw2Log::Write(ANDROID_LOG_INFO, "TW2Port", "%s", buf);
}
}  // extern "C"
#endif  // TW2_WITH_RENUT
