#pragma once
#include <android/log.h>

// tw2de (2026-12-07): logcat is not reachable from a phone with no adb, and the
// public Download folder needs an all-files grant the app may not have yet, so
// the log goes to the app's own files directory, which is always writable. Java
// copies it to /storage/emulated/0/Download/tw2-renut.log once the grant exists.
namespace Tw2Log {
// The app's files directory, handed in from Java at activity create.
void SetInternalDir(const char* dir);
// Opens <dir>/tw2-renut.log for appending. Safe to call repeatedly.
void OpenFile();
const char* FilePath();
// logcat plus the file, flushed after every line so a crash keeps the tail.
void Write(int prio, const char* tag, const char* fmt, ...);
// SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGFPE and std::terminate write a marker, the
// fault address and a backtrace before the process dies.
void InstallCrashHandlers();
}  // namespace Tw2Log

#define TW2_LOG(prio, tag, ...) Tw2Log::Write(prio, tag, __VA_ARGS__)
