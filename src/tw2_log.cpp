#include "tw2_log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <unistd.h>
#include <signal.h>
#include <unwind.h>

namespace Tw2Log {
namespace {
FILE* g_file = nullptr;
int g_fd = -1;
char g_path[256] = {0};
char g_dir[224] = {0};
int g_open_attempts = 0;
// A runaway log would fill the phone; the boot path emits kilobytes, not more.
constexpr long kMaxBytes = 2L * 1024L * 1024L;

void RawWrite(const char* s) {
  if (g_fd < 0) return;
  ssize_t ignored = ::write(g_fd, s, std::strlen(s));
  (void)ignored;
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

void SetInternalDir(const char* dir) {
  if (dir == nullptr || *dir == '\0') return;
  std::snprintf(g_dir, sizeof(g_dir), "%s", dir);
}

void OpenFile() {
  if (g_file != nullptr) return;
  if (g_dir[0] == '\0') return;
  if (g_open_attempts >= 8) return;
  ++g_open_attempts;
  std::snprintf(g_path, sizeof(g_path), "%s/tw2-renut.log", g_dir);
  FILE* f = std::fopen(g_path, "a");
  if (f == nullptr) return;
  g_file = f;
  g_fd = fileno(f);
  std::fprintf(g_file, "\n===== run start =====\n");
  std::fflush(g_file);
}

const char* FilePath() { return g_path; }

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
  if (g_file == nullptr) return;
  if (std::ftell(g_file) > kMaxBytes) return;
  std::fprintf(g_file, "%s: %s\n", tag, line);
  std::fflush(g_file);
}
}  // namespace Tw2Log
