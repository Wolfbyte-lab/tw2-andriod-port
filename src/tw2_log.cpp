#include "tw2_log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <unistd.h>
#include <signal.h>
#include <unwind.h>
#include <setjmp.h>

namespace Tw2Log {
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
constexpr long kMaxBytes = 2L * 1024L * 1024L;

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

void CrashHandler(int sig, siginfo_t* info, void* /*ctx*/) {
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
    const char* banner = "\n===== run start =====\n";
    RawWrite(banner);
  }
}

const char* FilePath() { return g_public_path[0] != '\0' ? g_public_path : g_private_path; }

void InstallCrashHandlers() {
  std::set_terminate(TerminateHandler);
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = CrashHandler;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&sa.sa_mask);
  const int signals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE};
  for (int sig : signals) {
    ::sigaction(sig, &sa, nullptr);
  }
}

void Write(int prio, const char* tag, const char* fmt, ...) {
  char line[2048];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  __android_log_print(prio, tag, "%s", line);
  if (g_bytes > kMaxBytes) return;
  char out[2200];
  const int n = std::snprintf(out, sizeof(out), "%s: %s\n", tag, line);
  if (n <= 0) return;
  g_bytes += n;
  if (g_public != nullptr) {
    std::fputs(out, g_public);
    std::fflush(g_public);
  }
  if (g_private != nullptr) {
    std::fputs(out, g_private);
    std::fflush(g_private);
  }
}
}  // namespace Tw2Log
