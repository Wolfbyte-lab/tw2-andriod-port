#include "tw2_log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace Tw2Log {
namespace {
FILE* g_file = nullptr;
int g_attempts = 0;
char g_path[256] = {0};
// A runaway log fills the phone's storage; the cap is far above anything the
// boot path emits and only exists as a backstop.
constexpr long kMaxBytes = 4L * 1024L * 1024L;

const char* kCandidates[] = {
    "/storage/emulated/0/Download/tw2-renut.log",
    "/sdcard/Download/tw2-renut.log",
    "/data/local/tmp/tw2-renut.log",
};
}  // namespace

void OpenFile() {
  // Retried a few times because the first attempt usually happens before the
  // all-files grant exists; the surface is recreated after the user returns
  // from the settings screen, and that retry is what lands the file.
  if (g_file != nullptr || g_attempts >= 5) return;
  ++g_attempts;
  for (const char* path : kCandidates) {
    FILE* f = std::fopen(path, "w");
    if (f != nullptr) {
      g_file = f;
      std::snprintf(g_path, sizeof(g_path), "%s", path);
      break;
    }
  }
  Write(ANDROID_LOG_INFO, "Witcher2Log", "log file: %s",
        g_file != nullptr ? g_path : "(none writable, logcat only)");
}

const char* FilePath() { return g_path; }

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
