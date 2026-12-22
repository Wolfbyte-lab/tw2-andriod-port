// tw2de (2026-12-22): the frame the renderer presents, written to a file the player can send back.
//
// The port's black screen has been argued about for weeks without one decisive measurement: whether the frame that
// reaches the present carries the menu or nothing. A screenshot of the phone cannot tell those apart - a black screen
// is a black screen - but the renderer's own scan-out readback can, and it is the same measurement Zandatsu's port
// used to find its own black screen (a BGRA swapchain its driver refused, with the title drawing perfectly behind it).
//
// Nothing here runs unless the renderer came up: the capture asks the next Present for the guest image once, a few
// seconds after the device is created, and writes it as a BMP next to the log.
#pragma once

#include <string>

namespace Tw2FrameCapture {

// The app's files directory, where the picture is written (under logs/). Set once, from the JNI bridge.
void SetFilesDir(const std::string& files_dir);

// Starts the one capture this run takes. Safe to call more than once: only the first call starts anything.
void StartAfterDevice();

}  // namespace Tw2FrameCapture
