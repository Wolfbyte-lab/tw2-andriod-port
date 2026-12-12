// Host stand-in for <android/log.h>.
//
// The port logs through __android_log_print on every path, and tw2_log.h includes
// this header unconditionally. On the host the same call goes to stderr, which the
// harness redirects to its log file, so nothing in the port has to change.
#pragma once

#include <stdarg.h>
#include <stdio.h>

enum {
  ANDROID_LOG_UNKNOWN = 0,
  ANDROID_LOG_DEFAULT,
  ANDROID_LOG_VERBOSE,
  ANDROID_LOG_DEBUG,
  ANDROID_LOG_INFO,
  ANDROID_LOG_WARN,
  ANDROID_LOG_ERROR,
  ANDROID_LOG_FATAL,
  ANDROID_LOG_SILENT,
};

#ifdef __cplusplus
extern "C" {
#endif

static inline int __android_log_print(int prio, const char* tag, const char* fmt, ...) {
  (void)prio;
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "[%s] ", tag ? tag : "-");
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
  return 0;
}

static inline int __android_log_write(int prio, const char* tag, const char* text) {
  return __android_log_print(prio, tag, "%s", text);
}

#ifdef __cplusplus
}
#endif
