// tw2de (2026-12-08): proof that the ReXGlue runtime inside this build can boot the game in place of our own
// interpreter and kernel stand-ins (src/ppc_runtime.cpp, src/tw2_hle_runtime.cpp).
//
// Off by default. It turns on when any one of these exists:
//   - a file named tw2-rexruntime.flag in the game folder (next to default.xex), or in /storage/emulated/0/Download
//   - the system property debug.tw2.rexruntime set to 1
// With none of them the app boots exactly as v56 does. Delete the file to turn it off again; no rebuild.
//
// This file is compiled with the engine's SDK headers (the two-SDK separation: no translation unit sees both). The
// PPCImageInfo and PPCContext layouts the generated code uses were compared against these headers and match up to the
// extra fields at the tail of PPCContext, which only this runtime reads.
#include <rex/kernel/init.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xthread.h>

#include <android/log.h>
#include <sys/stat.h>
#include <sys/system_properties.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

#include "tw2_log.h"

extern const rex::PPCImageInfo PPCImageConfig;
extern "C" const char* TW2_AppFilesDir(void);

namespace {

void Say(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  Tw2Log::Write(ANDROID_LOG_INFO, "REXPROOF", "%s", buf);
}

bool FileExists(const std::string& p) {
  struct stat st;
  return ::stat(p.c_str(), &st) == 0;
}

std::string DirOf(const std::string& path) {
  size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

rex::Runtime* g_runtime = nullptr;

void BootThread(std::string xex_path) {
  // tw2de (2026-12-08): v57 handed the runtime a relative "." root because Java passes just "default.xex", and
  // Runtime::Setup failed with 0xC0000001. Resolve to an absolute path here as well, so this path is correct even if a
  // caller forgets, and print every path it uses so a second failure names itself.
  std::error_code ec;
  std::filesystem::path abs_xex = std::filesystem::absolute(xex_path, ec);
  const std::string xex = (ec || abs_xex.empty()) ? xex_path : abs_xex.string();
  const std::string game_root = DirOf(xex);
  const char* files = TW2_AppFilesDir();
  const std::string files_dir = (files && files[0]) ? files : "/data/local/tmp";
  std::filesystem::create_directories(files_dir + "/rex-user", ec);
  std::filesystem::create_directories(files_dir + "/rex-cache", ec);

  Say("xex (absolute): %s (exists: %s)", xex.c_str(), FileExists(xex) ? "yes" : "no");
  Say("game root (absolute): %s (exists: %s)", game_root.c_str(), FileExists(game_root) ? "yes" : "no");
  Say("user dir %s/rex-user, cache dir %s/rex-cache", files_dir.c_str(), files_dir.c_str());

  // tw2de (2026-12-08): the runtime's own logger writes into this app's log file now. On v57 those lines went to
  // stdout, where nothing reads them on the phone, so a Setup failure arrived with no reason attached.
  {
    rex::LogConfig log_config;
    log_config.default_level = spdlog::level::debug;
    log_config.log_to_console = false;
    const char* log_path = Tw2Log::FilePath();
    if (log_path && log_path[0]) log_config.log_file = log_path;
    rex::InitLogging(log_config);
    Say("runtime logger: level debug, file %s", (log_path && log_path[0]) ? log_path : "(none)");
  }

  if (!FileExists(xex)) {
    Say("FAIL: the image file is not readable at %s", xex.c_str());
    return;
  }

  g_runtime = new rex::Runtime(game_root, files_dir + "/rex-user", std::filesystem::path(),
                               files_dir + "/rex-cache");

  rex::RuntimeConfig config;
  config.kernel_init = rex::kernel::InitializeKernel;
  // No graphics system, audio or input: this proves the kernel and the guest, not rendering.

  const uint32_t setup = static_cast<uint32_t>(g_runtime->Setup(PPCImageConfig, std::move(config)));
  Say("Runtime::Setup status=0x%08X", setup);
  if (setup != 0) {
    Say("FAIL: Runtime::Setup did not succeed; the runtime's own error line above says which step");
    return;
  }

  uint8_t* membase = g_runtime->memory() ? g_runtime->memory()->virtual_membase() : nullptr;
  Say("guest memory base %p", static_cast<void*>(membase));

  const uint32_t load = static_cast<uint32_t>(g_runtime->LoadXexImage("game:\\default.xex"));
  Say("LoadXexImage status=0x%08X", load);
  if (load != 0) {
    Say("FAIL: the runtime could not load default.xex");
    return;
  }

  if (membase) {
    const uint8_t* p = membase + 0x82880808u;
    const uint32_t word = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    Say("image word at entry 0x82880808 = 0x%08X", word);
  }

  auto thread = g_runtime->LaunchModule();
  if (!thread) {
    Say("FAIL: LaunchModule returned no thread");
    return;
  }
  Say("PASS-1: LaunchModule started guest thread id %u", static_cast<unsigned>(thread->thread_id()));

  for (int t = 2; t <= 90; t += 2) {
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const bool running = thread->is_running();
    if (t <= 10 || t % 10 == 0) Say("alive t=%ds guest main thread running=%d", t, running ? 1 : 0);
    if (!running) {
      Say("FAIL: guest main thread ended after about %d seconds", t);
      return;
    }
  }
  Say("PASS-2: guest main thread still running after 90 seconds");
}

}  // namespace

extern "C" bool TW2_RexBootRequested(const char* xex_path) {
  const std::string path = xex_path ? xex_path : "";
  const std::string beside = DirOf(path) + "/tw2-rexruntime.flag";
  const std::string download = "/storage/emulated/0/Download/tw2-rexruntime.flag";
  char prop[PROP_VALUE_MAX] = {0};
  __system_property_get("debug.tw2.rexruntime", prop);
  const bool on = FileExists(beside) || FileExists(download) || (prop[0] == '1');
  Say("rex runtime flag: %s (file beside default.xex: %s, file in Download: %s)", on ? "ON" : "off",
      FileExists(beside) ? "yes" : "no", FileExists(download) ? "yes" : "no");
  return on;
}

extern "C" void TW2_RexBootStart(const char* xex_path) {
  std::thread(BootThread, std::string(xex_path ? xex_path : "")).detach();
}
