#pragma once

// tw2de (2026-12-10): the switch for the "Graphics (test)" self-test.
//
// The test itself lives in src/renderer_select.cpp, because it needs the tw2de
// engine's Vulkan device, and it runs only right after that device is created.
// This file only answers "did the user ask for it", so the game's own path can
// never reach the test: with nothing set, TW2_GraphicsTestRequested() is false
// and the code that runs it is never entered.
//
// On when any one of these exists, the same way the rex-runtime switch works:
//   - a file named tw2-graphicstest.flag next to default.xex
//   - a file named tw2-graphicstest.flag in /storage/emulated/0/Download
//   - the system property debug.tw2.graphicstest set to 1
// The answer is read once per process and cached.

extern "C" void TW2_GraphicsTestSetGameDir(const char* dir);
extern "C" bool TW2_GraphicsTestRequested();

// tw2de (2026-12-18): true when a flag file with this name is beside default.xex or in Download.
extern "C" bool TW2_FlagFilePresent(const char* name);

// Batch 7 (audit I): one capped boot block naming every recognised flag file present
// and absent, plus the driver.cfg choice (the caller's status line). Once per process;
// call after TW2_GraphicsTestSetGameDir so beside-game flags are seen.
extern "C" void TW2_LogFlagInventory(const char* driver_status);
