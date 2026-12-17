#pragma once
#include <android/log.h>
#include <setjmp.h>

// tw2de (2026-12-17): uint8_t is used below (InstallStackFaultRecovery) and the header was relying on whoever included
// it having pulled <cstdint> first. The harness's tw2_log_host.cpp does not, so its build stopped here. Self-contained.
#include <cstdint>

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
// tw2de (2026-12-09): the app-private log, which is the file Java copies over the public one. A writer that only
// touches the public file loses its lines on the next copy, so anything logging outside Tw2Log must write here.
const char* PrivateFilePath();
// tw2de (2026-12-11, v89): true once this side has the public log open and is writing it line by line. Java then stops
// truncating and rewriting that file every two seconds: one writer per file, so a head cannot go missing again.
bool PublicFileOpen();
// logcat plus the file, flushed after every line so a crash keeps the tail.
void Write(int prio, const char* tag, const char* fmt, ...);
// tw2de (2026-12-16): write(2) straight to both files, no stdio, no formatting, no locks. For a path that is about to
// die: the 04:43 run left a trap report cut in half, and a line that goes through stdio can be lost when the process
// does not survive the call.
void RawNote(const char* text);
// SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGFPE and std::terminate write a marker, the
// fault address and a backtrace before the process dies.
void InstallCrashHandlers();
// tw2de (2026-12-16): installed after the runtime's own access-violation handler, for the guest thread-stack range
// (0x70000000-0x7F000000) only: makes the faulting page writable and lets the store run again. Everything else is
// handed to the handler that was installed before this one. guest_membase is the arena's virtual base.
void InstallStackFaultRecovery(uint8_t* guest_membase);
// tw2de (2026-12-15): the Android log buffer from the previous launch, written to <files>/tw2-logcat-last.txt.
void CapturePreviousLogcat();

// A recovery point lets a fault on one thread be logged and then jump back
// instead of killing the app, so the screen can still say what happened.
// Use it as: Recovery rec; if (sigsetjmp(rec.jb, 1) == 0) { ...work... }
// else { ...rec.report holds the fault... }
struct Recovery {
  sigjmp_buf jb;
  char report[640];
};
void Arm(Recovery* rec);
void Disarm();
// The text of the most recent recovered fault, or "" when none.
const char* LastFaultReport();
}  // namespace Tw2Log

#define TW2_LOG(prio, tag, ...) Tw2Log::Write(prio, tag, __VA_ARGS__)

// A plain C hook for code that must not include this header (the vendored engine
// sources): TW2_PortLog("step: device ok") lands in the same log file.
extern "C" void TW2_PortLog(const char* msg);
