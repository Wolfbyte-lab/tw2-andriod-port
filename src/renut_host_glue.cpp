// tw2de (2026-12-07): the host-side symbols the prebuilt librexruntime.a
// references but was built without.
//
// Run #199 reached the linker for the first time. Of its 198 undefined symbols,
// 169 were guest functions and are now declared in tw2_manifest.toml. The rest
// are host code that the archive (renut_thirdparty/lib/librexruntime.a) calls
// into but does not contain: it is an older, partial Android build of the SDK
// runtime, so the parts below were simply left out of it.
//
// Two of the archive's missing pieces are NOT stubbed here, because the SDK's own
// sources for them compile for Android as they are and are real code:
//   src/kernel/xboxkrnl/xboxkrnl_crypt.cpp   __imp__XeCryptSha, XeKeysConsole*
//   src/kernel/xboxkrnl/xboxkrnl_ob.cpp      __imp__Nt*, __imp__Ob*
// CMakeLists.txt adds those two, plus the vendored thirdparty/aes_128/aes.c that
// xboxkrnl_crypt.cpp's AES calls, to the port under TW2_WITH_RENUT.
//
// This file lives in src/ rather than renut_engine/cpu/ on purpose: renut_engine
// is compiled against the tw2de SDK headers first (the two-SDK split), and these
// definitions have to match the pinned SDK the archive was built from.
//
// What is here, and what it costs:
//   - Input is real for user 0: it reads the port's touch overlay, which the
//     legacy path already drives (TouchOverlayView -> MainActivity ->
//     nativeUpdateInput -> TW2_GetUiControllerState). Users 1-3 report no pad.
//     On-screen triggers now reach the legacy path too; before this they were
//     dropped in the JNI signature.
//   - XMA audio is stubbed. AllocateContext hands out an invalid context,
//     BlockOnContext reports the context ready, WriteRegister drops the write:
//     nothing decodes, so the game runs silent. The real decoder needs FFmpeg's
//     libavutil, which the Android build does not have.
//   - The six cvars are the SDK's own definitions copied from src/ui/window.cpp
//     (defaults, ranges and lifecycles included), because that file cannot be
//     compiled here: it needs imgui. Defining them keeps the guest's video mode
//     report identical to what the SDK would answer.
//   - XmaDiagCount: the archive counts decoder diagnostics through a type that
//     the vendored headers do not declare at all (its build is newer than the
//     headers we have), so the enum is declared opaque and the count is 0. It is
//     diagnostics only; nothing reads the value for behaviour.

#include <rex/audio/audio_system.h>
#include <rex/audio/xma/decoder.h>
#include <rex/cvar.h>
#include <rex/input/input_system.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xobject.h>

#include <atomic>
#include <cstring>

// The port's touch overlay publishes the on-screen pad (src/android_bridge.cpp).
// Weak, so a build without the Android bridge still links and simply has no pad.
extern "C" void TW2_GetUiControllerState(uint16_t* buttons, float* lx, float* ly, float* rx,
                                         float* ry, float* lt, float* rt) __attribute__((weak));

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

namespace {

// The touch overlay reports sticks and triggers as -1..1 / 0..1 floats; XInput
// wants signed 16-bit thumbs and unsigned 8-bit triggers.
int16_t ThumbFromFloat(float v) {
  if (v > 1.0f) v = 1.0f;
  if (v < -1.0f) v = -1.0f;
  return static_cast<int16_t>(v * 32767.0f);
}

uint8_t TriggerFromFloat(float v) {
  if (v < 0.0f) v = 0.0f;
  if (v > 1.0f) v = 1.0f;
  return static_cast<uint8_t>(v * 255.0f + 0.5f);
}

// Every button the overlay can produce: dpad, start, back, both shoulders, A/B/X/Y.
constexpr uint16_t kOverlayButtonMask = 0xF33F;

std::atomic<uint32_t> g_packet_number{0};

}  // namespace

namespace rex::system {

// The SDK's own definitions from src/system/kernel_state.cpp and
// src/system/xobject.cpp. Neither file can be compiled here: kernel_state.cpp is
// 1402 lines that pull in the whole kernel the archive already provides, and
// xobject.cpp needs that kernel's object table. Run #203's link asked for exactly
// these three once xboxkrnl_ob.cpp was compiled (it reaches the object table
// through them).
//
// shared_kernel_state_ is the archive's own global, set by KernelState's
// constructor, so this is the SDK's accessor over the live object, not a
// substitute for it.
extern KernelState* shared_kernel_state_;

KernelState* kernel_state() {
  return shared_kernel_state_;
}

void XObject::Retain() {
  ++pointer_ref_count_;
}

void XObject::Release() {
  if (--pointer_ref_count_ == 0) {
    delete this;
  }
}

}  // namespace rex::system

namespace rex::input {

X_RESULT InputSystem::GetCapabilities(uint32_t user_index, uint32_t flags,
                                      X_INPUT_CAPABILITIES* out_caps) {
  (void)flags;
  if (!out_caps) {
    return X_ERROR_INVALID_PARAMETER;
  }
  std::memset(out_caps, 0, sizeof(*out_caps));
  if (user_index != 0 || TW2_GetUiControllerState == nullptr) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  out_caps->type = XINPUT_DEVTYPE_GAMEPAD;
  out_caps->sub_type = XINPUT_DEVTYPE_GAMEPAD;
  out_caps->flags = 0;
  out_caps->gamepad.buttons = kOverlayButtonMask;
  out_caps->gamepad.left_trigger = 255;
  out_caps->gamepad.right_trigger = 255;
  out_caps->gamepad.thumb_lx = 32767;
  out_caps->gamepad.thumb_ly = 32767;
  out_caps->gamepad.thumb_rx = 32767;
  out_caps->gamepad.thumb_ry = 32767;
  // No rumble: the overlay has no motors to drive.
  out_caps->vibration.left_motor_speed = 0;
  out_caps->vibration.right_motor_speed = 0;
  return X_ERROR_SUCCESS;
}

X_RESULT InputSystem::GetState(uint32_t user_index, X_INPUT_STATE* out_state) {
  if (!out_state) {
    return X_ERROR_INVALID_PARAMETER;
  }
  std::memset(out_state, 0, sizeof(*out_state));
  if (user_index != 0 || TW2_GetUiControllerState == nullptr) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  uint16_t buttons = 0;
  float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f, lt = 0.0f, rt = 0.0f;
  TW2_GetUiControllerState(&buttons, &lx, &ly, &rx, &ry, &lt, &rt);
  out_state->gamepad.buttons = buttons;
  out_state->gamepad.left_trigger = TriggerFromFloat(lt);
  out_state->gamepad.right_trigger = TriggerFromFloat(rt);
  out_state->gamepad.thumb_lx = ThumbFromFloat(lx);
  out_state->gamepad.thumb_ly = ThumbFromFloat(ly);
  out_state->gamepad.thumb_rx = ThumbFromFloat(rx);
  out_state->gamepad.thumb_ry = ThumbFromFloat(ry);
  // The guest uses this to tell a new poll from a repeated one.
  out_state->packet_number = g_packet_number.fetch_add(1, std::memory_order_relaxed) + 1;
  return X_ERROR_SUCCESS;
}

X_RESULT InputSystem::SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) {
  (void)user_index;
  (void)vibration;
  // Accepted and dropped: the overlay has no motors.
  return X_ERROR_SUCCESS;
}

X_RESULT InputSystem::GetKeystroke(uint32_t user_index, uint32_t flags,
                                   X_INPUT_KEYSTROKE* out_keystroke) {
  (void)flags;
  if (out_keystroke) {
    std::memset(out_keystroke, 0, sizeof(*out_keystroke));
  }
  // No keyboard on the overlay; TW2 only polls the pad.
  return X_ERROR_DEVICE_NOT_CONNECTED;
}

}  // namespace rex::input

namespace rex::audio {

// AudioSystem's client registry. src/audio/audio_system.cpp is deliberately not
// compiled: it creates the XmaDecoder, whose implementation needs FFmpeg (run
// #202's link named the decoder's ctor, dtor, Setup, Shutdown, Pause and Resume
// the moment that file was added). Registering a client therefore fails, and the
// guest runs with no audio at all.
X_STATUS AudioSystem::RegisterClient(uint32_t callback, uint32_t callback_arg,
                                     size_t* out_index) {
  (void)callback;
  (void)callback_arg;
  if (out_index) {
    *out_index = static_cast<size_t>(-1);
  }
  return X_ERROR_FUNCTION_FAILED;
}

void AudioSystem::UnregisterClient(size_t index) {
  (void)index;
}

void AudioSystem::SubmitFrame(size_t index, uint32_t samples_ptr) {
  (void)index;
  (void)samples_ptr;
}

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
