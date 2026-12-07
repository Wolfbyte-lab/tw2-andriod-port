#pragma once
#include <android/log.h>

// tw2de (2026-12-07): logcat is not reachable from a phone with no adb, so every
// log line is also appended to a file in public storage. The file is what tells
// us where a launch stopped when the screen stays black.
namespace Tw2Log {
// Opens the log file (truncating any previous run) at the first candidate path
// that can be written. Safe to call more than once; only the first opens.
void OpenFile();
// Where the lines are going, or "" when no file could be opened.
const char* FilePath();
// logcat plus the file, with a flush after every line so a native crash does
// not take the tail of the log with it.
void Write(int prio, const char* tag, const char* fmt, ...);
}  // namespace Tw2Log

#define TW2_LOG(prio, tag, ...) Tw2Log::Write(prio, tag, __VA_ARGS__)
