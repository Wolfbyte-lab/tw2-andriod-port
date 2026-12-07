// tw2de (2026-12-07): the host-side symbols the prebuilt librexruntime.a
// references but was built without.
//
// Run #199 reached the linker for the first time. Of its 198 undefined symbols,
// 169 were guest functions and are now declared in tw2_manifest.toml. The rest
// are host code that the archive (renut_thirdparty/lib/librexruntime.a) calls
// into but does not contain: it is an older, partial Android build of the SDK
// runtime, so the parts below were simply left out of it.
//
// Three of the archive's missing pieces are NOT stubbed here, because the SDK's
// own sources for them compile for Android as they are and are real code:
//   src/kernel/xboxkrnl/xboxkrnl_crypt.cpp   __imp__XeCryptSha, XeKeysConsole*
//   src/kernel/xboxkrnl/xboxkrnl_ob.cpp      __imp__Nt*, __imp__Ob*
//   src/audio/audio_system.cpp               AudioSystem::{Register,Unregister}Client, SubmitFrame
// CMakeLists.txt adds those three to the port under TW2_WITH_RENUT.
//
// This file lives in src/ rather than renut_engine/cpu/ on purpose: renut_engine
// is compiled against the tw2de SDK headers first (the two-SDK split), and these
// definitions have to match the pinned SDK the archive was built from.
//
// What is stubbed here, and what it costs:
//   - Input. The guest's XamInputGetState sees no pads: every user index answers
//     X_ERROR_DEVICE_NOT_CONNECTED. TW2 wants a pad, so the game is unplayable
//     until a driver feeds these four functions; the port's own touch layer is
//     the natural source. This is the first thing to fix after the link is green.
//   - XMA audio. AllocateContext hands out an invalid context, BlockOnContext
//     reports the context ready, WriteRegister drops the write: nothing decodes,
//     so the game runs silent. The real decoder needs FFmpeg's libavutil, which
//     the Android build does not have.
//   - The six cvars are the SDK's own definitions copied from src/ui/window.cpp
//     (defaults, ranges and lifecycles included), because that file cannot be
//     compiled here: it needs imgui. Defining them keeps the guest's video mode
//     report identical to what the SDK would answer.
//   - XmaDiagCount: the archive counts decoder diagnostics through a type that
//     the vendored headers do not declare at all (its build is newer than the
//     headers we have), so the enum is declared opaque and the count is 0. It is
//     diagnostics only; nothing reads the value for behaviour.

#include <rex/audio/xma/decoder.h>
#include <rex/cvar.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>

#include <cstring>

REXCVAR_DEFINE_INT32(window_width, 0, "UI/Window",
                     "Window width in logical pixels (0 = use app default)")
    .range(0, 8192);

REXCVAR_DEFINE_INT32(window_height, 0, "UI/Window",
                     "Window height in logical pixels (0 = use app default)")
    .range(0, 8192);

REXCVAR_DEFINE_INT32(video_mode_width, 1280, "Display", "Guest video mode width in pixels")
    .range(640, 0x0FFF)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_INT32(video_mode_height, 720, "Display", "Guest video mode height in pixels")
    .range(480, 0x0FFF)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_DOUBLE(video_mode_refresh_rate, 60.0, "Display",
                      "Guest video mode refresh rate in Hz")
    .range(24.0, 240.0)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

// Empty by default, exactly as upstream: with no preset the guest video mode is
// whatever video_mode_width/height say, which is the 540p path this port wants.
REXCVAR_DEFINE_STRING(resolution, "", "Display",
                      "Common resolution preset for both guest video mode and window (for "
                      "example: 720p, 1080p, 1440p, 4k, 1280x720)");

namespace rex::input {

X_RESULT InputSystem::GetCapabilities(uint32_t user_index, uint32_t flags,
                                      X_INPUT_CAPABILITIES* out_caps) {
  (void)user_index;
  (void)flags;
  if (out_caps) {
    std::memset(out_caps, 0, sizeof(*out_caps));
  }
  return X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::GetState(uint32_t user_index, X_INPUT_STATE* out_state) {
  (void)user_index;
  if (out_state) {
    std::memset(out_state, 0, sizeof(*out_state));
  }
  return X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) {
  (void)user_index;
  (void)vibration;
  return X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::GetKeystroke(uint32_t user_index, uint32_t flags,
                                   X_INPUT_KEYSTROKE* out_keystroke) {
  (void)user_index;
  (void)flags;
  if (out_keystroke) {
    std::memset(out_keystroke, 0, sizeof(*out_keystroke));
  }
  return X_ERROR_DEVICE_NOT_CONNECTED;
}

}  // namespace rex::input

namespace rex::audio {

// The archive's XMA decoder asks for a context; with no decoder there is none.
uint32_t XmaDecoder::AllocateContext() {
  return 0xFFFFFFFFu;
}

void XmaDecoder::ReleaseContext(uint32_t guest_ptr) {
  (void)guest_ptr;
}

// true means the context is not ready yet, so the guest's blocking read has to
// come back later; with no decoder every context is immediately "done".
bool XmaDecoder::BlockOnContext(uint32_t guest_ptr, bool poll) {
  (void)guest_ptr;
  (void)poll;
  return false;
}

void XmaDecoder::WriteRegister(uint32_t addr, uint32_t value) {
  (void)addr;
  (void)value;
}

// Declared opaque: the vendored headers do not carry this enum, the archive's
// build does. Enumerators are never used here, only the count is answered.
enum XmaDiag : int;

int XmaDiagCount(XmaDiag kind) {
  (void)kind;
  return 0;
}

}  // namespace rex::audio
