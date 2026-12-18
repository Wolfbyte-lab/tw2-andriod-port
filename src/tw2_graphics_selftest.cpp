// tw2de (2026-12-10): the "Graphics (test)" switch, and nothing else.
//
// Kept out of renderer_select.cpp so it needs no engine headers: the tw2de path
// only exists in builds with TW2_WITH_RENUT, and this file has to compile in
// every build (the legacy path links it too).
//
// Default is off. Nothing on the game's own path reads this flag: only the code
// right after the plume device is created asks, and only when the flag is on.
#include "tw2_graphics_selftest.h"

#include <android/log.h>
#include <sys/stat.h>
#include <sys/system_properties.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "tw2_log.h"

#define LOG_TAG "TW2GfxTest"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

std::mutex g_mutex;
std::string g_game_dir;
bool g_checked = false;
bool g_on = false;
const char* g_source = "none";

bool FileExists(const std::string& p) {
  if (p.empty()) return false;
  struct stat st{};
  return ::stat(p.c_str(), &st) == 0;
}

}  // namespace

extern "C" void TW2_GraphicsTestSetGameDir(const char* dir) {
  if (dir == nullptr || dir[0] == '\0') return;
  std::lock_guard lock(g_mutex);
  // Before the flag has been read, remember where the game lives so the flag
  // beside default.xex is found. After it has been read, a late arrival cannot
  // change the answer: the switch is read once per process.
  if (g_checked) return;
  g_game_dir = dir;
}

// tw2de (2026-12-18): the same file-or-property switch, for the two experiments on the black frame. A named flag file
// beside default.xex or in Download turns one on for that run; nothing else changes for a normal run.
extern "C" bool TW2_FlagFilePresent(const char* name) {
  if (name == nullptr || name[0] == '\0')
    return false;
  std::lock_guard lock(g_mutex);
  const std::string beside_game = g_game_dir + "/" + name;
  const std::string in_download = std::string("/storage/emulated/0/Download/") + name;
  return FileExists(beside_game) || FileExists(in_download);
}

extern "C" bool TW2_GraphicsTestRequested() {
  std::lock_guard lock(g_mutex);
  if (g_checked) return g_on;
  g_checked = true;

  char prop[PROP_VALUE_MAX] = {0};
  const int len = __system_property_get("debug.tw2.graphicstest", prop);
  if (len > 0 && std::strcmp(prop, "1") == 0) {
    g_on = true;
    g_source = "property debug.tw2.graphicstest";
  } else if (FileExists(g_game_dir + "/tw2-graphicstest.flag")) {
    g_on = true;
    g_source = "file beside default.xex";
  } else if (FileExists("/storage/emulated/0/Download/tw2-graphicstest.flag")) {
    g_on = true;
    g_source = "file in Download";
  }

  LOGI("graphics test: %s (source: %s)", g_on ? "ON" : "off", g_source);
  return g_on;
}
