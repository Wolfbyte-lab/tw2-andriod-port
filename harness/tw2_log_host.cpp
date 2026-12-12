// Host stand-in for src/tw2_log.cpp.
//
// The port's log implementation carries Android signal handling: it walks
// mcontext_t for the arm64 layout (pc, regs, sp) and writes to the app's private
// files directory. None of that exists on x86_64 Linux, and none of it is needed
// here: the harness only needs the Tw2Log API the probes and the boot path call.
//
// Everything goes to stderr, which the workflow captures.

#include "tw2_log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include <sys/syscall.h>
#include <unistd.h>

namespace {
char g_path[512] = "";
char g_report[640] = "";
}  // namespace

namespace Tw2Log {

void SetInternalDir(const char* dir) {
  std::snprintf(g_path, sizeof(g_path), "%s/tw2-harness.log", (dir && dir[0]) ? dir : "/tmp");
}

void OpenFile() {}

const char* FilePath() { return g_path; }

const char* PrivateFilePath() { return g_path; }

void Write(int prio, const char* tag, const char* fmt, ...) {
  (void)prio;
  std::fprintf(stderr, "[%s] ", (tag && tag[0]) ? tag : "-");
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(stderr, fmt, ap);
  va_end(ap);
  std::fputc('\n', stderr);
}

void InstallCrashHandlers() {}

void Arm(Recovery* rec) { (void)rec; }

void Disarm() {}

const char* LastFaultReport() { return g_report; }

}  // namespace Tw2Log

extern "C" void TW2_PortLog(const char* msg) {
  Tw2Log::Write(ANDROID_LOG_INFO, "TW2Port", "%s", msg != nullptr ? msg : "");
}

// The probes name the thread that entered them; on Android this is gettid() from
// tw2_log.cpp, and on Linux the same call returns the kernel thread id.
extern "C" int TW2_SelfTid() {
  return static_cast<int>(::syscall(SYS_gettid));
}
