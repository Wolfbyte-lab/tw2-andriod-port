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
//     BlockOnContext reports not-blocked, WriteRegister drops the write:
//     nothing decodes, so the game runs silent. Calls are counted and
//     the first ones logged ([xma] lines, F44). The real decoder needs FFmpeg's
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
#include <rex/ppc.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xobject.h>
#include <rex/system/xthread.h>

#include <android/log.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>  // batch 3: the keystroke queue
#include <cstdlib>
#include <cstring>
#include <thread>

#include "tw2_audio_clock.h"
#include "tw2_audio_output.h"
#include "tw2_log.h"

// tw2de (2026-12-16): the render driver client pump logs through the port's own log, so its lines land in the file the
// digest reads, next to the kernel's.
#define LOG_TAG "Witcher2Audio"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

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
  // work813: NaN fails both clamps and float->int16 of NaN is UB
  // (UBSan float-cast-overflow); a centred stick is the safe answer.
  if (v != v) return 0;
  if (v > 1.0f) v = 1.0f;
  if (v < -1.0f) v = -1.0f;
  return static_cast<int16_t>(v * 32767.0f);
}

uint8_t TriggerFromFloat(float v) {
  if (v != v) return 0;  // work813: NaN, as ThumbFromFloat
  if (v < 0.0f) v = 0.0f;
  if (v > 1.0f) v = 1.0f;
  return static_cast<uint8_t>(v * 255.0f + 0.5f);
}

// Every button the overlay can produce: dpad, start, back, both stick clicks
// (batch 9: the overlay draws/hit-tests D-pad and L3/R3 now, audit N), both
// shoulders, A/B/X/Y.
constexpr uint16_t kOverlayButtonMask = 0xF3FF;

std::atomic<uint32_t> g_packet_number{0};

// work893: serialize sample+note (and packet assignment) across
// GetState/GetKeystroke callers. The keystroke queue's own mutex only
// protects the queue: two concurrent pollers could sample in one order
// and note in the reverse (T1 samples A-down, T2 samples A-up after the
// real release, T2 notes first = no change, T1 notes A-down), queueing
// a KEYDOWN timestamped after the release -- fresh, so the 750 ms
// expiry cannot drop it and a keystroke prompt auto-answers -- and
// stamping the older state with the newer packet_number. Lock order is
// sample -> queue only (the drain takes the queue mutex alone), and
// TW2_GetUiControllerState only reads the published overlay state, so
// it cannot call back into here. Uncontended in the normal one-poller
// case; the movie-wait pad poll is ~1/ms.
std::mutex g_sample_mutex;

// Batch 3 (beyond-menu input): GetKeystroke used to always return NOT_CONNECTED, so any
// prompt that polls keystrokes instead of pad state (press-start, profile/save pickers)
// could never be answered. Mirror overlay transitions into a small queue GetKeystroke
// drains. GetState is unchanged apart from noting transitions; GetKeystroke also
// samples the overlay itself, in case the guest never calls GetState.
// Batch 9 (audit N): the mirror covers every button the overlay can produce (D-pad,
// L3/R3, LB/RB, X/Y included; batch 3 mirrored only Start/A/Back/B) plus LT/RT
// threshold edges, so a keystroke-polled prompt can be answered with any control.
// VK_PAD_* values are the XInput keystroke codes (xinput.h).
// Batch 10 (audit O must-fix): events are stamped and expire. Transitions are
// queued whenever the guest polls GetState, whether or not it ever polls
// GetKeystroke; with 14 buttons + 2 trigger edges mirrored (batch 9) ordinary
// menu/gameplay tapping keeps the queue saturated with history, and a later
// keystroke-polled prompt (profile/save picker, difficulty confirm) would
// replay up to 16 stale transitions -- auto-confirming on a stale A KEYDOWN
// or stepping on stale D-pad KEYDOWNs before anything is touched. A guest
// actively polling keystrokes drains within a frame or two, so expiring
// events older than ~750 ms on drain only drops history queued while nobody
// was listening; a button pressed just before the first poll is fresh and
// survives (GetKeystroke samples the overlay before draining).
constexpr int64_t kKeystrokeStaleMs = 750;
int64_t KeystrokeNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
struct KeystrokeQueue {
  std::mutex mutex;
  uint16_t prev_buttons = 0;
  bool prev_lt_on = false;
  bool prev_rt_on = false;
  struct Event {
    uint16_t vk = 0;
    uint16_t flags = 0;
    int64_t queued_ms = 0;
  };
  Event events[16] = {};
  unsigned head = 0;
  unsigned count = 0;
  uint64_t stale_discarded = 0;  // batch 10: total expired on drain (log proof)

  // Caller holds mutex. Full: drop the oldest, keep the newest transition
  // (bounded, never blocks input).
  void Push(uint16_t vk, bool down) {
    const Event event{vk, uint16_t(down ? 0x0001 : 0x0002),  // KEYDOWN / KEYUP
                      KeystrokeNowMs()};
    if (count < 16) {
      events[(head + count) % 16] = event;
      ++count;
    } else {
      events[head] = event;
      head = (head + 1) % 16;
    }
  }
};
KeystrokeQueue g_keystrokes;

void NoteOverlayButtons(uint16_t buttons, float lt, float rt) {
  struct Map { uint16_t button; uint16_t vk; };
  static constexpr Map kMap[] = {
      {0x0001, 0x5810},  // X_INPUT_GAMEPAD_DPAD_UP -> VK_PAD_DPAD_UP
      {0x0002, 0x5811},  // X_INPUT_GAMEPAD_DPAD_DOWN -> VK_PAD_DPAD_DOWN
      {0x0004, 0x5812},  // X_INPUT_GAMEPAD_DPAD_LEFT -> VK_PAD_DPAD_LEFT
      {0x0008, 0x5813},  // X_INPUT_GAMEPAD_DPAD_RIGHT -> VK_PAD_DPAD_RIGHT
      {0x0010, 0x5814},  // X_INPUT_GAMEPAD_START -> VK_PAD_START
      {0x0020, 0x5815},  // X_INPUT_GAMEPAD_BACK -> VK_PAD_BACK
      {0x0040, 0x5816},  // X_INPUT_GAMEPAD_LEFT_THUMB -> VK_PAD_LTHUMB_PRESS
      {0x0080, 0x5817},  // X_INPUT_GAMEPAD_RIGHT_THUMB -> VK_PAD_RTHUMB_PRESS
      {0x0100, 0x5805},  // X_INPUT_GAMEPAD_LEFT_SHOULDER -> VK_PAD_LSHOULDER
      {0x0200, 0x5804},  // X_INPUT_GAMEPAD_RIGHT_SHOULDER -> VK_PAD_RSHOULDER
      {0x1000, 0x5800},  // X_INPUT_GAMEPAD_A -> VK_PAD_A
      {0x2000, 0x5801},  // X_INPUT_GAMEPAD_B -> VK_PAD_B
      {0x4000, 0x5802},  // X_INPUT_GAMEPAD_X -> VK_PAD_X
      {0x8000, 0x5803},  // X_INPUT_GAMEPAD_Y -> VK_PAD_Y
  };
  uint16_t changed = 0;
  bool trigger_edge = false;
  {
    std::lock_guard lock(g_keystrokes.mutex);
    changed = uint16_t(buttons ^ g_keystrokes.prev_buttons);
    // Analogue triggers (batch 9: pressure-based) keystroke on a threshold
    // edge with hysteresis, so pressure jitter around one level cannot spam
    // the queue: on past 0.20, off below 0.10 (guest threshold is 30/255).
    const bool lt_on = g_keystrokes.prev_lt_on ? lt >= 0.10f : lt > 0.20f;
    const bool rt_on = g_keystrokes.prev_rt_on ? rt >= 0.10f : rt > 0.20f;
    trigger_edge = lt_on != g_keystrokes.prev_lt_on || rt_on != g_keystrokes.prev_rt_on;
    if (!changed && !trigger_edge) return;
    g_keystrokes.prev_buttons = buttons;
    for (const Map& m : kMap) {
      if (changed & m.button) g_keystrokes.Push(m.vk, (buttons & m.button) != 0);
    }
    if (lt_on != g_keystrokes.prev_lt_on) g_keystrokes.Push(0x5806, lt_on);  // VK_PAD_LTRIGGER
    if (rt_on != g_keystrokes.prev_rt_on) g_keystrokes.Push(0x5807, rt_on);  // VK_PAD_RTRIGGER
    g_keystrokes.prev_lt_on = lt_on;
    g_keystrokes.prev_rt_on = rt_on;
  }
  static std::atomic<unsigned> said{0};
  if (said.fetch_add(1, std::memory_order_relaxed) < 64) {
    LOGI("[input] overlay buttons now %04X (changed %04X) lt %.2f rt %.2f; "
         "all buttons + trigger edges mirrored to keystroke queue",
         buttons, changed, double(lt), double(rt));
  }
}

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
  {
    // work893: sample, note and packet stamp are one atomic step
    // against other pollers (see g_sample_mutex).
    std::lock_guard sample_lock(g_sample_mutex);
    TW2_GetUiControllerState(&buttons, &lx, &ly, &rx, &ry, &lt, &rt);
    // work813: never report bits GetCapabilities does not advertise
    // (kOverlayButtonMask); reserved 0x0400/0x0800 must not reach the guest
    // or the keystroke mirror's prev_buttons.
    buttons &= kOverlayButtonMask;
    NoteOverlayButtons(buttons, lt, rt);  // batch 3/9: queue keystrokes (state itself unchanged)
    out_state->gamepad.buttons = buttons;
    out_state->gamepad.left_trigger = TriggerFromFloat(lt);
    out_state->gamepad.right_trigger = TriggerFromFloat(rt);
    out_state->gamepad.thumb_lx = ThumbFromFloat(lx);
    // Batch 9 (audit N): ly/ry arrive XInput convention (stick up = +Y). The
    // overlay negates its screen-space touch offset when reporting; before
    // that both sticks reached the guest inverted.
    out_state->gamepad.thumb_ly = ThumbFromFloat(ly);
    out_state->gamepad.thumb_rx = ThumbFromFloat(rx);
    out_state->gamepad.thumb_ry = ThumbFromFloat(ry);
    // The guest uses this to tell a new poll from a repeated one.
    out_state->packet_number = g_packet_number.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT InputSystem::SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) {
  if (!vibration) {
    return X_ERROR_INVALID_PARAMETER;
  }
  // work813: was SUCCESS for every user, including the disconnected
  // 1-3 GetState/GetCapabilities report NOT_CONNECTED for.
  if (user_index != 0 || TW2_GetUiControllerState == nullptr) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  // Accepted and dropped: the overlay has no motors.
  return X_ERROR_SUCCESS;
}

X_RESULT InputSystem::GetKeystroke(uint32_t user_index, uint32_t flags,
                                   X_INPUT_KEYSTROKE* out_keystroke) {
  if (!out_keystroke) {
    return X_ERROR_INVALID_PARAMETER;
  }
  std::memset(out_keystroke, 0, sizeof(*out_keystroke));
  static std::atomic<unsigned long long> calls{0};
  const unsigned long long n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
  // Batch 10 (audit O section 8): XUSER_INDEX_ANY (0xFF) is answered from the
  // same (only) pad's queue instead of NOT_CONNECTED -- a prompt polling
  // ANY-user could not be answered at all before. Other indices still have
  // no pad. GetState/GetCapabilities are unchanged (not asked for, and a
  // state poll for ANY has no single answer to fake).
  const bool any_user = user_index == 0xFF;
  if ((user_index != 0 && !any_user) || TW2_GetUiControllerState == nullptr) {
    if (n <= 16 || n % 600 == 0)
      LOGI("[input] GetKeystroke call %llu user %u flags %08X -> NOT_CONNECTED", n, user_index, flags);
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (any_user) {
    static std::atomic<unsigned> any_said{0};
    if (any_said.fetch_add(1, std::memory_order_relaxed) < 16)
      LOGI("[input] GetKeystroke ANY-user (255) served from user 0 queue (call %llu)", n);
  }
  // Sample the overlay here too: a guest that only polls keystrokes never calls GetState,
  // so transitions would otherwise never be queued.
  {
    // work893: same sample+note serialization as GetState.
    std::lock_guard sample_lock(g_sample_mutex);
    uint16_t buttons = 0;
    float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f, lt = 0.0f, rt = 0.0f;
    TW2_GetUiControllerState(&buttons, &lx, &ly, &rx, &ry, &lt, &rt);
    buttons &= kOverlayButtonMask;  // work813: as GetState
    NoteOverlayButtons(buttons, lt, rt);
  }
  KeystrokeQueue::Event event{};
  unsigned depth = 0;
  unsigned discarded = 0;
  uint64_t stale_total = 0;
  int64_t oldest_age_ms = 0;
  {
    std::lock_guard lock(g_keystrokes.mutex);
    // Batch 10 expiry: drop stale head events before returning one (see
    // kKeystrokeStaleMs). Fresh events queued behind them -- including one
    // sampled just above -- are kept in order.
    const int64_t now_ms = KeystrokeNowMs();
    while (g_keystrokes.count != 0) {
      const int64_t age_ms = now_ms - g_keystrokes.events[g_keystrokes.head].queued_ms;
      if (age_ms <= kKeystrokeStaleMs) break;
      if (discarded == 0) oldest_age_ms = age_ms;
      g_keystrokes.head = (g_keystrokes.head + 1) % 16;
      --g_keystrokes.count;
      ++discarded;
    }
    if (discarded != 0) {
      g_keystrokes.stale_discarded += discarded;
      stale_total = g_keystrokes.stale_discarded;
    }
    depth = g_keystrokes.count;
    if (depth != 0) {
      event = g_keystrokes.events[g_keystrokes.head];
      g_keystrokes.head = (g_keystrokes.head + 1) % 16;
      --g_keystrokes.count;
    }
  }
  if (discarded != 0) {
    static std::atomic<unsigned> stale_said{0};
    const unsigned said = stale_said.fetch_add(1, std::memory_order_relaxed) + 1;
    if (said <= 32 || said % 256 == 0)
      LOGI("[input] keystroke queue: discarded %u stale event(s) older than 750 ms "
           "(oldest %lld ms, %llu discarded in total); stale keystrokes expire, "
           "only fresh input reaches the prompt",
           discarded, static_cast<long long>(oldest_age_ms),
           static_cast<unsigned long long>(stale_total));
  }
  if (depth == 0) {
    if (n <= 16 || n % 600 == 0)
      LOGI("[input] GetKeystroke call %llu user %u flags %08X -> EMPTY (queue empty)", n, user_index, flags);
    return X_ERROR_EMPTY;
  }
  out_keystroke->virtual_key = event.vk;
  out_keystroke->unicode = 0;
  out_keystroke->flags = event.flags;
  out_keystroke->user_index = 0;
  out_keystroke->hid_code = 0;
  if (n <= 64 || n % 600 == 0)
    LOGI("[input] GetKeystroke call %llu -> vk %04X flags %04X (queue depth was %u)", n, event.vk,
         event.flags, depth);
  return X_ERROR_SUCCESS;
}

}  // namespace rex::input

namespace rex::audio {

// tw2de (2026-12-16): the render driver clients, for real.
//
// AudioSystem's client registry used to be a stub that failed every registration, so the guest's
// XAudioRegisterRenderDriverClient got an error and its audio callback was never called (the port ran with no audio at
// all). src/audio/audio_system.cpp still cannot be compiled - it pulls in the XmaDecoder, which needs FFmpeg - so the
// registry and the pump live here instead.
//
// What the SDK would have done, and what this does: keep a table of clients, hand each one an index, and call its
// guest callback periodically from a host thread so the guest's audio mixer has frames to fill. The SDK calls the
// guest with a pointer to a heap cell that holds the callback argument (its `wrapped_callback_arg`); that is what the
// pump passes, and the first registration logs the callback, the argument and the cell so a log says which pointer
// the guest was handed before anything can go wrong with it.
//
// Batch 7 (audit I) made registration OFF by default: audio-on hung inside
// XAudioRegisterRenderDriverClient and never produced a frame.
//
// 2026-12-25 (572 loading stall): that refusal is now convicted as the
// movie/loading stall. With tw2-audio-off.txt present the mixer callback
// was never pumped, intro.usm demuxed '@SFA' at ~3,300/s for 63 s with
// '@SFV' frozen (CRI paces against the audio clock), and prolog_loop /
// New Game loading never progressed. This port has no output device in
// any mode (SubmitFrame drops samples), so "off" never needed to remove
// the clock. Registration now succeeds and the pump runs as a virtual
// (silent) audio clock in every mode; tw2-audio-off.txt / TW2_AUDIO_OFF
// still mean silent, tw2-audio-on.txt is accepted and also silent. The
// historic hang was pump-thread creation inside the registration call;
// that creation is deferred to the vblank host thread
// (Tw2AudioMaybeStartPump) and RegisterClient only stores the callback.
// Escape hatch restoring the old refusal if the callback itself hangs:
// tw2-audio-no-virtual.txt or TW2_AUDIO_NO_VIRTUAL=1. Decision logic:
// src/tw2_audio_clock.h (harness F34).
namespace {

extern "C" void* TW2_ResolveGuestFunction(uint32_t address);  // src/rex_boot.cpp
extern "C" bool TW2_FlagFilePresent(const char* name);  // src/tw2_graphics_selftest.cpp
extern "C" bool TW2_FlagFileRead(const char* name, char* buf, unsigned long cap);

constexpr size_t kMaxClients = 8;
// The caller frame a host thread leaves for the guest code it calls (see the vblank pump in
// renut_engine/gpu/d3d/hooks/device.cpp): GuestToHostFunction sets the callee's r1 to this thread's r1 minus 0x70,
// which is not enough for a real guest function, so the frame is reserved once when the thread starts.
constexpr uint32_t kPumpCallerFrame = 0x2000;
// F44: one render-driver quantum is 256 samples at 48 kHz (187.5/s),
// not a 60 Hz video frame; see tw2_audio_clock::DecideQuantumNs. The
// period is decided with the mode (legacy 60 Hz escape) and cached.
std::atomic<int64_t> g_quantum_ns{tw2_audio_clock::kQuantumNs};

struct ClientSlot {
  std::atomic<uint32_t> callback{0};
  std::atomic<uint32_t> arg{0};
  std::atomic<uint32_t> wrapped{0};
  std::atomic<bool> active{false};
  // 679 audit: claimed under g_client_claim_mutex from slot search until
  // UnregisterClient. active alone could not mark a slot whose wrapped
  // cell is still being allocated, so two registering threads could pick
  // the same index and one client silently overwrote the other.
  std::atomic<bool> claimed{false};
  // 680 audit: dedupe returns this index for an exact re-registration, so
  // the slot is refcounted - one unregister of a twice-registered client
  // must not kill the mixer clock the guest still believes it owns.
  std::atomic<int> refs{0};
  // Resolved callback cache, keyed by callback address (pump thread
  // stores, claim/unregister clear): resolving through the guest-function
  // map every quantum is wasted pump CPU, and a stale pair can never be
  // used for a different callback because the key must match.
  std::atomic<uint32_t> resolved_for{0};
  std::atomic<void*> resolved{nullptr};
  // tw2de (2026-12-16): said once, not per frame, if the callback the guest registered is not guest code.
  std::atomic<bool> resolve_failed{false};
  // 584: said once if an active client is skipped for callback/wrapped==0
  // (was a silent 187.5 Hz continue forever).
  std::atomic<bool> skip_said{false};
  // 682 audit: our guest heap cell for the wrapped argument, kept across
  // unregister so the next client in this slot reuses it instead of
  // leaking a cell per register cycle (see DecideReuseWrappedCell).
  std::atomic<uint32_t> wrapped_cell{0};
  // work693 audit: pump reads active/callback/wrapped lock-free, so an
  // unregister+reclaim racing a pump round could pair the old callback
  // with the new wrapped cell (contents already rewritten for the new
  // client) or vice versa (audit684 named it, no fix shipped). Bumped
  // on claim and on unregister-clear under the claim mutex; the pump
  // snapshots it around callback/wrapped and rechecks before calling.
  std::atomic<uint64_t> generation{0};
  // work869: pump sets before final generation recheck, clears after
  // guest call; RegisterClient must not rewrite wrapped cell while set.
  std::atomic<bool> callback_in_flight{false};
};

ClientSlot g_clients[kMaxClients];
// Serialises slot claim/dedupe/unregister only. Held for atomic stores,
// never across a guest call, heap alloc or Setup, so the publish-before-
// alloc boot shape is unchanged.
std::mutex g_client_claim_mutex;
std::atomic<uint64_t> g_duplicate_registrations{0};
// 681 audit lifecycle counters (ride pump stats): register entries
// (entry-log cadence total), invalid unregisters, would-be-invalid
// submits, and last-submit time so a stats line separates silent
// mixer / frozen clock / stale-voice shapes in one read.
std::atomic<uint64_t> g_register_entries{0};
std::atomic<uint64_t> g_invalid_unregisters{0};
std::atomic<uint64_t> g_invalid_submits{0};
std::atomic<int64_t> g_last_submit_ms{0};
std::atomic<uint64_t> g_zero_callback_refusals{0};
std::atomic<uint64_t> g_full_refusals{0};
std::atomic<uint64_t> g_wrapped_cell_reuses{0};
std::atomic<uint64_t> g_generation_skips{0};  // work693, rides pump stats
std::atomic<bool> g_pump_started{false};
// 584: last failed Create() time; ticker retries are throttled to 2 s so a
// permanently failing Create cannot spam thread objects at 250 ms cadence.
std::atomic<int64_t> g_pump_last_fail_ms{0};
// tw2de (2026-12-16): the pump thread is created from a host thread, never from the guest's registration call. The
// registration runs on a guest thread inside a kernel import; XHostThread::Create goes back into the kernel, and
// doing that from there is exactly the shape of a call that never returns - which is what the 17:31 run shows: with
// audio on, the main thread sits inside XAudioRegisterRenderDriverClient for the whole run, and with the switch on
// (registration refused) the game goes straight on to draw.
std::atomic<bool> g_pump_requested{false};
// work933: serialises the first-accepted gate-clock claim in
// RegisterClient (see there). Held for atomic stores only.
std::mutex g_gate_mutex;
// tw2de (2026-12-29, boot-path gate): with the virtual clock on, his phone never finished starting the guest (the
// 664 run had to be force stopped), while the same build with the clock refused boots and draws. The mixer callback
// runs as a synchronous guest call on the pump thread, so a callback that blocks while the guest is still booting is
// a start that never happens, and a parked guest call cannot be reclaimed (killing a guest thread corrupts state).
// So the clock stays out of the boot path. 674 (673 run 2, device-proven): accepting the boot client and merely
// holding the pump deadlocked - the guest registers BEFORE Direct3D_CreateDevice and spins waiting for the
// callback, so no frame can ever arrive to open the gate, and the old 15 s permanent give-up ("the guest is
// never called") made that unrecoverable. Now a registration arriving before the guest has presented anything
// is REFUSED, exactly as in the proven no-flag boot (673 run 1), and a later registration - run 1 shows the
// guest registering again ~11 s in, after presents - is accepted and starts pump/AAudio. Escape
// tw2-audio-no-boot-gate.txt / TW2_AUDIO_NO_BOOT_GATE accepts the boot client again for A/B. Bounded endings,
// both logged:
//   - accepted and no frame since registration for 2 s: timeout-start the pump anyway, never a permanent
//     give-up (a guest waiting on the callback can only be unblocked by calling it);
//   - pump running, presents have flowed, then frames stop advancing for 10 s: no further callbacks are
//     issued (the parked one cannot be reclaimed, so the line says the clock stopped, never that it
//     recovered). A pump timeout-started before any present is exempt until presents flow.
std::atomic<uint64_t> g_frames_presented{0};
std::atomic<uint64_t> g_frames_at_register{0};
std::atomic<int64_t> g_pump_requested_ms{0};
std::atomic<int64_t> g_last_frame_ms{0};
std::atomic<uint64_t> g_frames_last_seen{0};
std::atomic<bool> g_pump_give_up{false};
std::atomic<bool> g_gate_said{false};
std::atomic<int64_t> g_gate_open_ms{0};
std::atomic<bool> g_dwell_said{false};
constexpr int64_t kStallGiveUpMs = 10000;
// 674: boot-client refusals / accepted clients, named in every
// registration and pump-start line so one device log says which branch ran.
std::atomic<uint64_t> g_boot_refusals{0};
std::atomic<uint64_t> g_accepted_clients{0};
std::atomic<bool> g_timeout_start_said{false};
// Presents have flowed at some point (pump started with frames > 0, or
// frames advanced while it ran): only then may the 10 s stall stop apply.
std::atomic<bool> g_presents_flowed{false};
// Stall-episode logging (post-674): said once when presents stop for
// >10 s while the pump keeps calling, once when they resume.
std::atomic<bool> g_stall_said{false};
std::atomic<int64_t> g_stall_start_ms{0};
// The guest must be presenting for this long before the clock starts, so a boot splash or a single loading frame
// cannot open the boot path to the mixer callback.
constexpr int64_t kPresentDwellMs = 3000;
std::atomic<uint64_t> g_pumped{0};
std::atomic<uint64_t> g_submitted{0};
std::atomic<uint64_t> g_dropped_quanta{0};
// In-flight callback tracking for the vblank stuck check: a mixer
// callback that spins (XMA stub shape) never returns to log itself.
std::atomic<bool> g_callback_in_flight{false};
std::atomic<int64_t> g_callback_start_ms{0};
std::atomic<uint64_t> g_callback_seq{0};
std::atomic<uint32_t> g_callback_addr{0};
std::atomic<bool> g_stuck_said{false};
// XMA stub call counters (cumulative totals ride the pump stats line).
std::atomic<uint64_t> g_xma_allocate{0};
std::atomic<uint64_t> g_xma_release{0};
std::atomic<uint64_t> g_xma_block{0};
std::atomic<uint64_t> g_xma_write_register{0};

// XMA decode slice (2026-12-29): when TW2_XMA_ON (CI FFmpeg xenia fork
// with xmaframes), the pinned SDK XMA TUs are compiled with the four
// archive-called entry points renamed to *Real (CMake compile
// definitions), so the wrappers at the bottom of this file stay the
// symbols librexruntime.a binds to. They forward to a real decoder
// once Setup ran on the host/vblank thread; before that, or with
// tw2-xma-off.txt, they keep the old stub behaviour exactly. Opt-in:
// tw2-xma-on.txt (escape tw2-xma-off.txt wins). The decoder object is
// also installed into AudioSystem::xma_decoder_ (offset +0x18, the
// slot the archive's XMAEnable/Disable/Initialize dereference for
// register_file ContextArrayAddress at decoder+0x18f0) so those
// entries stop dereferencing a null decoder once XMA is on.
#ifdef TW2_XMA_ON
extern "C" uint32_t Tw2XmaAllocateReal(void* self)
    asm("_ZN3rex5audio10XmaDecoder19AllocateContextRealEv");
extern "C" void Tw2XmaReleaseReal(void* self, uint32_t guest_ptr)
    asm("_ZN3rex5audio10XmaDecoder18ReleaseContextRealEj");
extern "C" bool Tw2XmaBlockReal(void* self, uint32_t guest_ptr, bool poll)
    asm("_ZN3rex5audio10XmaDecoder18BlockOnContextRealEjb");
extern "C" void Tw2XmaWriteRegisterReal(void* self, uint32_t addr, uint32_t value)
    asm("_ZN3rex5audio10XmaDecoder17WriteRegisterRealEjj");
#endif
std::atomic<void*> g_xma_decoder{nullptr};       // rex::audio::XmaDecoder*
std::atomic<bool> g_xma_setup_done{false};
std::atomic<bool> g_xma_setup_requested{false};
std::atomic<void*> g_audio_system_for_xma{nullptr};
// 689 audit: construction (alloc + slot install) still ran synchronously
// on the guest registration thread - the same thread class whose hang
// in 685 (decoder construction on the boot path) froze startup, moved
// post-presents by 686 but not removed. Registration now only stores
// the system pointer + a request flag (atomics, publish-before-alloc
// unchanged); the host/vblank thread constructs before Setup, with the
// pump stats round as backstop. The null xma_decoder_ slot window this
// opens (accepted registration -> next vblank tick) is strictly smaller
// than the already device-proven boot -> accepted-registration window
// (~300 presents, 687) and every refusal-mode run. Escape
// tw2-xma-construct-on-register.txt restores synchronous construction.
std::atomic<void*> g_xma_construct_system{nullptr};  // AudioSystem*
std::atomic<bool> g_xma_construct_requested{false};
// work898: request sequence + consumer-handled sequence. The bool +
// system-pointer compare in MaybeConstructXmaDeferred could not tell
// a re-request for a recreated AudioSystem at the SAME address from
// the request it had just handled: consumer loads system S, a new
// system allocated at S requests construction, consumer compares
// pointers (equal) and clears requested - the new system's slot
// install is lost until its next registration. The sequence makes
// every request distinct; the consumer only clears requested when
// no newer request arrived while it constructed.
std::atomic<uint64_t> g_xma_construct_seq{0};
std::atomic<uint64_t> g_xma_construct_handled{0};
// work933: readers (Setup-imminent, early-construct gate, pump
// backstop, stats) still read the bool, which can stick true: a
// requester increments seq, the consumer snapshots that seq,
// constructs, stores handled and clears the bool, and only then does
// the requester's requested=true store land. seq==handled forever
// after, so the consumer early-returns and never clears it -
// imminent stayed true past a permanently failing Setup (alloc
// waits until the lifetime budget burned), the early-construct gate
// stayed shut, and stats lied. The sequence is authoritative (see
// above); read it. Handled loads first so a request landing
// mid-read reads pending (a bounded wait) rather than not-pending
// (a voice allocated 0). The bool stores stay as a hint only.
bool XmaConstructPending() {
  const uint64_t handled =
      g_xma_construct_handled.load(std::memory_order_acquire);
  return g_xma_construct_seq.load(std::memory_order_acquire) != handled;
}
// 677 audit: Setup failure was permanent (requested exchanged false and
// never re-armed), so one transient failure stubbed XMA - and every
// dialogue voice - for the run. Bounded retry on the vblank thread
// (DecideRecoveryRetry); escape tw2-xma-no-setup-retry.txt.
std::atomic<int> g_xma_setup_attempts{0};
std::atomic<int64_t> g_xma_setup_last_fail_ms{0};
// work697 (work696 audit warning #1): true only while a Setup attempt
// is actually executing on the host thread (set before Setup, cleared
// after setup_done is published or the failure re-arms the retry).
// AllocateContext's imminent test reads this instead of "decoder
// constructed", which stayed true forever after construction and made
// a permanently failing Setup stall guest threads 2 s per 10 s for
// the whole run. See tw2_audio_clock::DecideSetupImminent.
std::atomic<bool> g_xma_setup_in_progress{false};
// Register writes issued before Setup ran (boot window: decoder
// constructed at boot refusal, Setup on the next vblank tick after the
// device exists) were dropped, losing kick/clear/lock for any context
// the guest enabled in between - that voice then never decodes.
// Capture bounded, in order, and replay after Setup succeeds; escape
// tw2-xma-no-write-replay.txt. Mutex only on the pre-Setup branch.
struct XmaPendingWrite { uint32_t addr; uint32_t value; };
// 679 audit: 128 was small against a boot window that can kick/clear many
// of the 320 contexts before the vblank thread runs Setup; writes past
// the cap were dropped silently, losing exactly the kicks replay exists
// to save. Static storage, snapshot in 128-write chunks below.
constexpr size_t kMaxPendingXmaWrites = 2048;
constexpr size_t kXmaReplayChunk = 128;
std::mutex g_xma_pending_mutex;
XmaPendingWrite g_xma_pending[kMaxPendingXmaWrites];
size_t g_xma_pending_count = 0;  // under g_xma_pending_mutex
std::atomic<uint64_t> g_xma_alloc_before_setup{0};
std::atomic<uint64_t> g_xma_write_before_setup{0};
std::atomic<uint64_t> g_xma_write_replayed{0};
std::atomic<uint64_t> g_xma_write_dropped{0};  // capture overflow, named
// 678 audit deciders: a real AllocateContext returning 0 (context pool
// exhausted) vs succeeding, and BlockOnContext actually blocking, are
// what separate "XMA context starved" from "script/subtitle stuck" in
// one log; totals alone could not.
std::atomic<uint64_t> g_xma_alloc_ok{0};
std::atomic<uint64_t> g_xma_alloc_zero{0};
std::atomic<uint64_t> g_xma_block_true{0};
std::atomic<uint64_t> g_xma_invalid_context{0};  // guarded 0/0xFFFFFFFF
// work694 audit: AllocateContext bounded wait for deferred Setup (see
// tw2_audio_clock::DecideAllocWait). Waits/timeouts ride pump stats;
// thread hashes name the two threads that must never wait (the vblank
// thread drives Setup, the pump thread is the mixer clock).
std::atomic<uint64_t> g_xma_alloc_waits{0};
std::atomic<uint64_t> g_xma_alloc_wait_timeouts{0};
std::atomic<int64_t> g_xma_alloc_wait_last_timeout_ms{0};
std::atomic<size_t> g_setup_driver_thread_hash{0};
std::atomic<size_t> g_pump_thread_hash{0};
// work695 audit: AudioSystem stored at the boot refusal (atomics only) so
// the vblank host thread can construct+Setup XMA after the first present,
// before the guest re-registers (see DecideEarlyXmaConstruct). Cleared when
// claimed for early construction or once a decoder exists by any path.
std::atomic<void*> g_xma_early_system{nullptr};  // AudioSystem*
std::atomic<uint64_t> g_xma_early_constructs{0};
// work746: boot-born voice-pool resurrection (see DecideBootXmaConstruct).
// Spawned once at the boot refusal; AllocateContext reads it as
// Setup-imminent so a pool created before the first present waits for
// the host thread's construct+Setup instead of dying on 0.
std::atomic<bool> g_xma_boot_construct_spawned{false};
std::atomic<uint64_t> g_xma_boot_constructs{0};
// work790: boot_imminent must expire with the boot thread. Before,
// spawned stayed true forever, so AllocateContext treated Setup as
// imminent for the whole run after the 30 s thread had exited (the
// alloc-wait lifetime budget was the only bound). The deadline is
// stamped at spawn; after it only DecideSetupImminent applies.
std::atomic<int64_t> g_xma_boot_construct_deadline_ms{0};
// work790: the boot thread drives Setup like the vblank thread, so
// AllocateContext on it must never wait for Setup it itself must
// produce. It was missing from the on-driver-thread test (only the
// vblank/pump hashes were checked): a Setup/ctor-internal
// AllocateContext would self-wait the full cap and burn a timeout.
std::atomic<size_t> g_boot_thread_hash{0};
// Replay ordering (678 audit): setup_done used to publish before the
// pending-write snapshot, so a write in that window could forward to
// the real decoder and then be overtaken by replayed older writes, and
// a write that checked setup_done=false then locked after the snapshot
// was captured into a queue nobody drained again (lost kick). Writers
// now capture while replaying and recheck under the mutex; MaybeSetupXma
// drains until empty before clearing replaying under the same mutex.
std::atomic<bool> g_xma_replaying{false};
std::mutex g_xma_construct_mutex;

int64_t SteadyNowMs() {
  return int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now().time_since_epoch())
                     .count());
}
std::atomic<int> g_audio_mode{-1};  // -1 not looked yet, else tw2_audio_clock::Mode

bool EnvFlagOn(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr &&
         (value[0] == '1' || value[0] == 'y' || value[0] == 'Y' || value[0] == 't' || value[0] == 'T');
}

bool SwitchFilePresent(const char* name) {
  // Beside default.xex or in Download (TW2_FlagFilePresent), plus the legacy paths the
  // old off switch searched, so no placement that used to work stops working.
  if (TW2_FlagFilePresent(name)) {
    return true;
  }
  char path[128];
  std::snprintf(path, sizeof(path), "/sdcard/Download/%s", name);
  if (::access(path, F_OK) == 0) {
    return true;
  }
  std::snprintf(path, sizeof(path), "/data/local/tmp/%s", name);
  return ::access(path, F_OK) == 0;
}


// Cached launch-flag read for registration-path escapes: these used to
// hit the filesystem on EVERY RegisterClient, so a guest retrying a
// refused/duplicate registration in a loop hammered storage. Flags are
// read at launch (flag inventory says restart after changing them).
bool CachedSwitchFlag(const char* env_name, const char* file_name,
                      std::atomic<int>& cached) {
  int v = cached.load(std::memory_order_relaxed);
  if (v < 0) {
    v = (EnvFlagOn(env_name) || SwitchFilePresent(file_name)) ? 1 : 0;
    cached.store(v, std::memory_order_relaxed);
  }
  return v == 1;
}

bool XmaEnabledByFlag() {
#ifdef TW2_XMA_ON
  // Cached: this was filesystem access on every RegisterClient and
  // every pre-Setup AllocateContext (a guest poll loop could hammer
  // storage). Flags are read at launch, like AudioMode's cache.
  static std::atomic<int> cached{-1};
  int v = cached.load(std::memory_order_relaxed);
  if (v < 0) {
    v = (!EnvFlagOn("TW2_XMA_OFF") && !SwitchFilePresent("tw2-xma-off.txt") &&
         (EnvFlagOn("TW2_XMA_ON") || SwitchFilePresent("tw2-xma-on.txt")))
            ? 1
            : 0;
    cached.store(v, std::memory_order_relaxed);
  }
  return v == 1;
#else
  return false;
#endif
}

// Construct (alloc only, no thread/MMIO) + install into the archive's
// xma_decoder_ slot. 689: called from the host/vblank thread (or the
// pump backstop), never from RegisterClient's guest thread; Setup
// follows on the same host caller.
// work969: returns false only for a retryable failure (ctor threw).
// Null system / XMA off are consumed requests, not failures.
bool MaybeConstructXma(AudioSystem* system) {
#ifdef TW2_XMA_ON
  if (system == nullptr || !XmaEnabledByFlag()) {
    return true;
  }
  // Serialised: two registering guest threads could both see no decoder
  // and construct two, one leaked and possibly installed in the slot
  // while wrappers forward to the other. The lock covers alloc+install
  // only (already on this path); no guest call, no thread creation, so
  // the boot gate's deadlock shape is unchanged.
  std::lock_guard<std::mutex> construct_lock(g_xma_construct_mutex);
  void** slot = reinterpret_cast<void**>(
      reinterpret_cast<char*>(system) + 0x18);
  if (auto* existing = static_cast<XmaDecoder*>(
          g_xma_decoder.load(std::memory_order_acquire))) {
    // A recreated AudioSystem used to keep a null xma_decoder_ slot
    // (early return above) for the archive's XMAEnable to dereference.
    if (*slot == nullptr) {
      *slot = existing;
      LOGI("[xma] existing decoder installed into new AudioSystem slot");
    } else if (*slot != existing) {
      // work869: cadenced - this branch is now also reached from the
      // boot-refusal path, which a guest can retry in a loop.
      static std::atomic<uint64_t> divergence_logs{0};
      const uint64_t n =
          divergence_logs.fetch_add(1, std::memory_order_relaxed) + 1;
      if (tw2_audio_clock::ShouldLogRegistrationEvent(n)) {
        LOGI("[xma] AudioSystem slot holds a different decoder %p than the "
             "wrapper decoder %p; archive entries and wrappers diverge",
             *slot, (void*)existing);
      }
    }
    return true;
  }
  XmaDecoder* decoder = nullptr;
  try {
    decoder = new XmaDecoder(system->function_dispatcher());
  } catch (...) {
    // work869: an uncaught throw here terminated the process on
    // whichever host thread constructed (boot/vblank/pump). Name it,
    // leave decoder null; the boot loop / next registration retries.
    static std::atomic<uint64_t> construct_failures{0};
    const uint64_t n =
        construct_failures.fetch_add(1, std::memory_order_relaxed) + 1;
    if (tw2_audio_clock::ShouldLogRegistrationEvent(n)) {
      LOGI("[xma] decoder construction threw (failure %llu); XMA stays "
           "stubbed until a retry constructs",
           static_cast<unsigned long long>(n));
    }
    return false;
  }
  if (*slot == nullptr) {
    *slot = decoder;
  } else {
    LOGI("[xma] AudioSystem slot already holds decoder %p; wrappers use "
         "constructed %p, archive entries use the slot - divergence named",
         *slot, (void*)decoder);
  }
  g_audio_system_for_xma.store(system, std::memory_order_release);
  g_xma_decoder.store(decoder, std::memory_order_release);
  g_xma_setup_requested.store(true, std::memory_order_release);
  LOGI("[xma] decoder constructed, Setup deferred to host thread");
  return true;
#else
  (void)system;
  return true;
#endif
}

// Guest-thread entry: atomics only, never alloc/install/log-flood.
// Store pointer before flag (both release) so the host consumer that
// exchanges the flag and then loads the pointer can never lose a
// request: a registration racing the consumer re-arms the flag and the
// next tick re-runs the idempotent install check for the newest system.
void RequestXmaConstruct(AudioSystem* system) {
#ifdef TW2_XMA_ON
  if (system == nullptr || !XmaEnabledByFlag()) {
    return;
  }
  static std::atomic<int> on_register_cached{-1};
  if (CachedSwitchFlag("TW2_XMA_CONSTRUCT_ON_REGISTER",
                       "tw2-xma-construct-on-register.txt",
                       on_register_cached)) {
    MaybeConstructXma(system);  // escape: pre-689 synchronous shape
    return;
  }
  g_xma_construct_system.store(system, std::memory_order_release);
  // work898: sequence before the flag, so a consumer that sees the
  // flag also sees this request's sequence (see g_xma_construct_seq).
  g_xma_construct_seq.fetch_add(1, std::memory_order_release);
  g_xma_construct_requested.store(true, std::memory_order_release);
  // work690 audit: cadence like the other registration logs; a guest
  // re-registering in a loop must not pay log IO per request.
  static std::atomic<uint64_t> construct_requests{0};
  const uint64_t requests =
      construct_requests.fetch_add(1, std::memory_order_relaxed) + 1;
  if (tw2_audio_clock::ShouldLogRegistrationEvent(requests)) {
    LOGI("[xma] decoder construction requested; host thread constructs "
         "before Setup (escape tw2-xma-construct-on-register.txt)");
  }
#else
  (void)system;
#endif
}

// Host-thread consumer (vblank via Tw2AudioMaybeStartPump, pump stats
// backstop). work869: construct_requested stays true DURING
// construction, cleared after only if no newer system stored meanwhile;
// exchange-clear-first opened an imminent=false window in which a
// racing AllocateContext returned 0 instead of waiting.
void MaybeConstructXmaDeferred() {
#ifdef TW2_XMA_ON
  // work898: the sequence, not the bool, is authoritative for "a
  // request is unhandled" (a racing clear of the bool cannot lose a
  // request whose sequence is still unhandled; the next tick here
  // re-arms the bool for the imminent/stats readers).
  if (g_xma_construct_seq.load(std::memory_order_acquire) ==
      g_xma_construct_handled.load(std::memory_order_acquire)) {
    return;
  }
  // work969: a ctor throw used to be consumed exactly like success
  // (handled = seq below), so one transient construction failure
  // stubbed XMA for the session unless the guest happened to
  // re-register - the one-way door Setup failure got bounded retry
  // for at 677. Keep the request pending on failure and retry on
  // the same bounded backoff; pending stays truthful for the
  // imminent/early-gate readers meanwhile.
  static std::atomic<int> construct_attempts{0};
  static std::atomic<int64_t> construct_last_fail_ms{0};
  const int attempts = construct_attempts.load(std::memory_order_relaxed);
  if (attempts > 0 &&
      !tw2_audio_clock::DecideRecoveryRetry(
          attempts,
          SteadyNowMs() -
              construct_last_fail_ms.load(std::memory_order_relaxed),
          false)) {
    return;
  }
  g_xma_construct_requested.store(true, std::memory_order_release);
  const uint64_t seq =
      g_xma_construct_seq.load(std::memory_order_acquire);
  auto* system = static_cast<AudioSystem*>(
      g_xma_construct_system.load(std::memory_order_acquire));
  if (system != nullptr && !MaybeConstructXma(system)) {
    construct_attempts.store(attempts + 1, std::memory_order_relaxed);
    construct_last_fail_ms.store(SteadyNowMs(),
                                 std::memory_order_relaxed);
    return;  // handled not stored: the request stays pending
  }
  construct_attempts.store(0, std::memory_order_relaxed);
  g_xma_construct_handled.store(seq, std::memory_order_release);
  if (g_xma_construct_seq.load(std::memory_order_acquire) == seq &&
      g_xma_construct_system.load(std::memory_order_acquire) == system) {
    g_xma_construct_requested.store(false, std::memory_order_release);
  }
#endif
}

// work869: bounded guest-thread wait for construction + slot install
// (see DecideConstructWait). Construction stays on the host thread
// (boot thread at the refusal, vblank/pump after accepted
// registration); this only stops the guest racing ahead into a voice
// pool that dies on the archive's null-slot check before
// AllocateContext's own wait can engage. Slot install precedes the
// g_xma_decoder release-store in MaybeConstructXma, so observing a
// decoder implies the slot is installed for the captured system.
// Escape tw2-xma-no-alloc-wait.txt disables every guest-thread XMA
// wait. No-op once a decoder exists, so only the first
// refusal/registration of the run can pay the cap.
void WaitForXmaConstruct(const char* why) {
#ifdef TW2_XMA_ON
  if (g_xma_decoder.load(std::memory_order_acquire) != nullptr ||
      !XmaEnabledByFlag()) {
    return;
  }
  static std::atomic<int> no_alloc_wait_cached{-1};
  const bool no_wait = CachedSwitchFlag(
      "TW2_XMA_NO_ALLOC_WAIT", "tw2-xma-no-alloc-wait.txt",
      no_alloc_wait_cached);
  const int64_t start_ms = SteadyNowMs();
  while (tw2_audio_clock::DecideConstructWait(
      true,
      g_xma_decoder.load(std::memory_order_acquire) != nullptr,
      no_wait, SteadyNowMs() - start_ms)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  static std::atomic<uint64_t> construct_waits{0};
  const uint64_t waits =
      construct_waits.fetch_add(1, std::memory_order_relaxed) + 1;
  if (!no_wait && tw2_audio_clock::ShouldLogRegistrationEvent(waits)) {
    LOGI("[xma] %s waited %lld ms for decoder construction: %s "
         "(cap %lld ms; escape tw2-xma-no-alloc-wait.txt)",
         why, static_cast<long long>(SteadyNowMs() - start_ms),
         g_xma_decoder.load(std::memory_order_acquire) != nullptr
             ? "constructed, slot installed before guest voices"
             : "not constructed inside the cap, guest proceeds as at 694",
         static_cast<long long>(tw2_audio_clock::kConstructWaitCapMs));
  }
#else
  (void)why;
#endif
}

// Returns true only when Setup was actually called (not requested /
// retry backoff / deferred decoder-or-kernel-null / lost exchange race
// all return false) so the pump backstop log cannot name an attempt
// that did not happen (work693 audit fix).
bool MaybeSetupXma() {
#ifdef TW2_XMA_ON
  if (!g_xma_setup_requested.load(std::memory_order_acquire)) {
    return false;
  }
  // work869: single-entry via setup_in_progress; setup_requested stays
  // true for the whole attempt (exchange-clear opened imminent=false
  // window). Failure/deferral keep request armed; success clears it.
  if (g_xma_setup_in_progress.exchange(true, std::memory_order_acq_rel)) {
    return false;
  }
  // Retry gate: first attempt runs at once; a failure re-arms only
  // after the backoff and only a bounded number of times, so a
  // permanently failing Setup cannot spin on the vblank thread.
  static std::atomic<int> no_retry_cached{-1};
  int no_retry = no_retry_cached.load(std::memory_order_relaxed);
  if (no_retry < 0) {
    no_retry = (EnvFlagOn("TW2_XMA_NO_SETUP_RETRY") ||
                SwitchFilePresent("tw2-xma-no-setup-retry.txt"))
                   ? 1
                   : 0;
    no_retry_cached.store(no_retry, std::memory_order_relaxed);
  }
  int attempts = g_xma_setup_attempts.load(std::memory_order_relaxed);
  if (attempts > 0 &&
      !tw2_audio_clock::DecideRecoveryRetry(
          attempts,
          SteadyNowMs() -
              g_xma_setup_last_fail_ms.load(std::memory_order_relaxed),
          no_retry == 1)) {
    g_xma_setup_in_progress.store(false, std::memory_order_release);
    return false;
  }
  // work819 stale-attempts race closed by in_progress guard: attempts
  // only written here, by the guard holder.
  g_xma_setup_attempts.store(attempts + 1, std::memory_order_relaxed);
  auto* decoder = static_cast<XmaDecoder*>(
      g_xma_decoder.load(std::memory_order_acquire));
  auto* kernel = rex::system::kernel_state();
  if (decoder == nullptr || kernel == nullptr) {
    // work693: this runs on every vblank tick while the state
    // persists; cadence it like the other registration logs.
    static std::atomic<uint64_t> setup_deferred{0};
    const uint64_t deferred =
        setup_deferred.fetch_add(1, std::memory_order_relaxed) + 1;
    if (tw2_audio_clock::ShouldLogRegistrationEvent(deferred)) {
      LOGI("[xma] Setup deferred: decoder %p kernel %p (deferral %llu)",
           (void*)decoder, (void*)kernel,
           static_cast<unsigned long long>(deferred));
    }
    g_xma_setup_attempts.store(attempts, std::memory_order_relaxed);
    g_xma_setup_in_progress.store(false, std::memory_order_release);
    return false;
  }
  X_STATUS status = X_ERROR_FUNCTION_FAILED;
  try {
    status = decoder->Setup(kernel);
  } catch (...) {
    // work869: a throwing Setup terminated the process on the
    // boot/vblank/pump thread and left setup_in_progress latched.
    // Treat as a failed attempt; the bounded retry below owns it.
    LOGI("[xma] Setup threw; treating as a failed attempt");
  }
  if (status == X_ERROR_SUCCESS) {
    const bool replay = !EnvFlagOn("TW2_XMA_NO_WRITE_REPLAY") &&
                        !SwitchFilePresent("tw2-xma-no-write-replay.txt");
    // Publish done + replaying under the capture mutex, then drain
    // until empty: writes arriving during replay keep capturing (in
    // order) instead of forwarding past older replayed writes, and a
    // write that raced the publish is either in a snapshot or sees
    // replaying=false under the mutex and forwards after. Bounded
    // drains; a pathological continuous writer still ends with one
    // final snapshot replayed after publishing (named in the log).
    uint64_t replayed_total = 0;
    uint64_t dropped_total = 0;
    for (int drain = 0;; ++drain) {
      XmaPendingWrite pending[kXmaReplayChunk];
      size_t pending_count = 0;
      // work918 slice C: the drain bound used to clear replaying (and
      // drop the remainder) BEFORE replaying the final chunk, so a
      // concurrent WriteRegister forwarded at once and overtook up to
      // 128 older captured writes - the exact kick/clear reordering
      // replay exists to prevent. Keep replaying set across the final
      // chunk; writes arriving during it capture, then are dropped
      // (named) atomically with clearing replaying below.
      const bool final_chunk = drain >= 32;
      {
        std::lock_guard<std::mutex> lock(g_xma_pending_mutex);
        if (drain == 0) {
          g_xma_replaying.store(true, std::memory_order_release);
          g_xma_setup_done.store(true, std::memory_order_release);
        }
        pending_count = g_xma_pending_count < kXmaReplayChunk
                            ? g_xma_pending_count
                            : kXmaReplayChunk;
        for (size_t i = 0; i < pending_count; ++i) pending[i] = g_xma_pending[i];
        // Shift the remainder down; bounded by the 2048 cap, under the
        // capture mutex only, never across WriteRegisterReal.
        for (size_t i = pending_count; i < g_xma_pending_count; ++i)
          g_xma_pending[i - pending_count] = g_xma_pending[i];
        g_xma_pending_count -= pending_count;
        if (pending_count == 0) {
          // Empty snapshot: every captured write has been replayed in
          // order, new writes may forward.
          g_xma_replaying.store(false, std::memory_order_release);
        }
      }
      if (pending_count == 0) {
        break;
      }
      if (replay) {
        for (size_t i = 0; i < pending_count; ++i) {
          Tw2XmaWriteRegisterReal(decoder, pending[i].addr, pending[i].value);
        }
        replayed_total += pending_count;
      } else {
        dropped_total += pending_count;
      }
      if (final_chunk) {
        // Bound hit: drop whatever captured during the final chunk
        // (and any remainder) instead of leaving it queued forever,
        // clearing replaying only once no older write is in flight.
        std::lock_guard<std::mutex> lock(g_xma_pending_mutex);
        dropped_total += g_xma_pending_count;
        g_xma_pending_count = 0;
        g_xma_replaying.store(false, std::memory_order_release);
        break;
      }
    }
    g_xma_write_replayed.fetch_add(replayed_total, std::memory_order_relaxed);
    // 681 audit: replay-off / drain-bound drops were named in this line
    // but never added to write-dropped, so pump stats undercounted the
    // exact lost-kick shape they exist to name.
    if (dropped_total != 0) {
      g_xma_write_dropped.fetch_add(dropped_total, std::memory_order_relaxed);
    }
    g_xma_setup_requested.store(false, std::memory_order_release);
    g_xma_setup_in_progress.store(false, std::memory_order_release);
    LOGI("[xma] Setup ok, context array phys 0x%08X (attempt %d); "
         "replayed %llu pre-Setup register writes in order, dropped %llu "
         "(escape tw2-xma-no-write-replay.txt)",
         decoder->context_array_ptr(), attempts + 1,
         static_cast<unsigned long long>(replayed_total),
         static_cast<unsigned long long>(dropped_total));
  } else {
    g_xma_setup_last_fail_ms.store(SteadyNowMs(),
                                   std::memory_order_relaxed);
    // Request stays armed (work869); retry gate bounds the next try.
    g_xma_setup_in_progress.store(false, std::memory_order_release);
    LOGI("[xma] Setup failed status 0x%08X (attempt %d/%d); XMA stubbed "
         "until a bounded retry succeeds (escape "
         "tw2-xma-no-setup-retry.txt)",
         static_cast<uint32_t>(status), attempts + 1,
         tw2_audio_clock::kMaxRecoveryAttempts);
  }
  return true;
#endif
  return false;
}

// work746: one-shot host thread spawned at the boot refusal (guest
// thread only spawns and returns - the 685 construction-on-guest-thread
// shape is not recreated). Drives the existing construct/Setup
// consumers until Setup lands or the bound expires; a hang here hangs
// only this detached thread, and guest AllocateContext waits stay
// bounded by the alloc-wait cap/cooldown/lifetime budget, after which
// the answer is exactly the 694 one. Escape
// tw2-xma-no-boot-construct.txt restores the presents>0 early gate.
void MaybeBootConstructXma(AudioSystem* system) {
#ifdef TW2_XMA_ON
  static std::atomic<int> no_boot_construct_cached{-1};
  const bool no_boot_construct = CachedSwitchFlag(
      "TW2_XMA_NO_BOOT_CONSTRUCT", "tw2-xma-no-boot-construct.txt",
      no_boot_construct_cached);
  if (system == nullptr || !XmaEnabledByFlag() || no_boot_construct) {
    return;
  }
  if (g_xma_decoder.load(std::memory_order_acquire) != nullptr) {
    // work869: a decoder already exists (recreated AudioSystem, or
    // construction landed via another path) but THIS system's slot
    // may still be null, and DecideBootXmaConstruct's decoder_exists
    // term returned without installing it - guest XMA calls on this
    // system then died on the archive's null-slot check until its
    // accepted registration. Install synchronously: the existing-
    // decoder branch is a mutex + pointer store, no construction on
    // the guest thread (685 shape not recreated).
    MaybeConstructXma(system);
    return;
  }
  if (!tw2_audio_clock::DecideBootXmaConstruct(
          true,
          g_xma_boot_construct_spawned.load(std::memory_order_acquire),
          false,
          g_xma_setup_done.load(std::memory_order_acquire),
          false)) {
    // Boot thread already spawned and still constructing: the guest
    // pool race is the same as at first spawn, so wait bounded for
    // the slot install here too.
    WaitForXmaConstruct("boot refusal (boot thread already spawned)");
    return;
  }
  // work869: stamp the deadline BEFORE publishing spawned. Before,
  // a concurrent AllocateContext between the exchange and the store
  // read spawned=true with deadline 0, boot_imminent false, and
  // returned 0 in the exact window the spawn exists to cover. A
  // race loser's stamp differs by microseconds and is harmless.
  g_xma_boot_construct_deadline_ms.store(
      SteadyNowMs() + tw2_audio_clock::kBootXmaConstructBoundMs,
      std::memory_order_release);
  if (g_xma_boot_construct_spawned.exchange(true,
                                            std::memory_order_acq_rel)) {
    WaitForXmaConstruct("boot refusal (lost spawn race)");
    return;  // lost the spawn race; the winner owns it
  }
  g_xma_boot_constructs.fetch_add(1, std::memory_order_relaxed);
  LOGI("[xma] boot construction thread spawning at boot refusal "
       "(host thread constructs+Setups while the guest boots; voices "
       "created before the first present wait for Setup instead of "
       "dying on AllocateContext 0; escape "
       "tw2-xma-no-boot-construct.txt)");
  // work790: std::thread creation can throw (resource exhaustion);
  // uncaught on the guest registration thread that terminates the
  // process, and the spawned latch stayed set so no retry and
  // boot_imminent never cleared. Catch, unlatch, and fall back to
  // the presents>0 early-construct path exactly.
  try {
  std::thread([system]() {
    g_boot_thread_hash.store(
        std::hash<std::thread::id>{}(std::this_thread::get_id()),
        std::memory_order_relaxed);
    const int64_t start_ms = SteadyNowMs();
    try {
    while (!g_xma_setup_done.load(std::memory_order_acquire) &&
           SteadyNowMs() - start_ms <
               tw2_audio_clock::kBootXmaConstructBoundMs) {
      // work790: construct only until a decoder exists. Before, every
      // 50 ms iteration re-entered MaybeConstructXma, dereferencing
      // the captured AudioSystem slot for the full 30 s (stale-pointer
      // window if the system is recreated; the divergence branch
      // also logged uncadenced, up to ~600 lines). Setup retries do
      // not need the system pointer.
      if (g_xma_decoder.load(std::memory_order_acquire) == nullptr) {
        MaybeConstructXma(system);
      }
      MaybeSetupXma();
      if (!g_xma_setup_done.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    }
    LOGI("[xma] boot construction thread done after %lld ms: Setup %s "
         "(boot-constructs %llu, alloc-before-setup %llu, alloc-ok %llu)",
         static_cast<long long>(SteadyNowMs() - start_ms),
         g_xma_setup_done.load(std::memory_order_acquire)
             ? "done, boot-born voices can allocate for real"
             : "not done inside the bound, vblank/accepted paths own "
               "recovery as at 694",
         static_cast<unsigned long long>(
             g_xma_boot_constructs.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(
             g_xma_alloc_before_setup.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(
             g_xma_alloc_ok.load(std::memory_order_relaxed)));
    } catch (...) {
      // work869: an exception escaping a detached thread terminates
      // the process. Unlatch so a later boot refusal can respawn and
      // boot_imminent stops claiming a dead thread is imminent.
      g_xma_boot_construct_spawned.store(false,
                                         std::memory_order_release);
      g_xma_boot_construct_deadline_ms.store(0,
                                            std::memory_order_release);
      LOGI("[xma] boot construction thread threw; unlatched, early/"
           "accepted paths own recovery as at 694");
    }
  }).detach();
  } catch (...) {
    g_xma_boot_construct_spawned.store(false, std::memory_order_release);
    g_xma_boot_construct_deadline_ms.store(0, std::memory_order_release);
    LOGI("[xma] boot construction thread spawn failed; falling back to "
         "early construction after the first present (escape "
         "tw2-xma-no-boot-construct.txt shape)");
    return;
  }
  // work869: do not return the refusal until construction + slot
  // install land (bounded). Returning at once let the guest create
  // its voice pool against a null slot - NO_MEMORY inside the
  // archive, wrapper never reached, alloc wait never engaged - if
  // it won the race against this thread's spawn+ctor, which is the
  // exact boot-born ordering resurrection exists for.
  WaitForXmaConstruct("boot refusal");
#else
  (void)system;
#endif
}

tw2_audio_clock::Mode AudioMode() {
  // work933: acquire, pairing the release store below - the quantum
  // store precedes the mode store, and PumpThreadMain loads the
  // period once for the session, so a relaxed pair could publish
  // the mode with the default quantum still visible and defeat the
  // legacy-60 Hz escape for the whole run on ARM64.
  const int cached = g_audio_mode.load(std::memory_order_acquire);
  if (cached >= 0) {
    return static_cast<tw2_audio_clock::Mode>(cached);
  }
  const bool off_requested = EnvFlagOn("TW2_AUDIO_OFF") || SwitchFilePresent("tw2-audio-off.txt");
  const bool on_requested = EnvFlagOn("TW2_AUDIO_ON") || SwitchFilePresent("tw2-audio-on.txt");
  const bool no_virtual =
      EnvFlagOn("TW2_AUDIO_NO_VIRTUAL") || SwitchFilePresent("tw2-audio-no-virtual.txt");
  // 585: virtual clock is opt-in only; refusal is the proven default.
  const bool virtual_opt_in =
      EnvFlagOn("TW2_AUDIO_VIRTUAL") || SwitchFilePresent("tw2-audio-virtual.txt");
  const bool legacy_60hz =
      EnvFlagOn("TW2_AUDIO_60HZ") || SwitchFilePresent("tw2-audio-60hz.txt");
  // Output slice: one flag opts into sound and implies the clock.
  // tw2-audio-off.txt vetoes sound (silent virtual A/B, same clock);
  // tw2-audio-no-virtual.txt still refuses everything (escape).
  const bool output_opt_in =
      EnvFlagOn("TW2_AUDIO_OUTPUT") || SwitchFilePresent("tw2-audio-output.txt");
  const tw2_audio_clock::Mode mode = tw2_audio_clock::DecideMode(off_requested, on_requested, no_virtual, virtual_opt_in, output_opt_in);
  g_quantum_ns.store(tw2_audio_clock::DecideQuantumNs(legacy_60hz),
                     std::memory_order_relaxed);
  g_audio_mode.store(static_cast<int>(mode), std::memory_order_release);
  LOGI("[audio] render driver clients: %s, quantum %lld ns%s",
       mode == tw2_audio_clock::Mode::kRefuse
           ? (no_virtual && (output_opt_in || virtual_opt_in)
                  ? "refused: tw2-audio-no-virtual.txt VETOES the audio opt-in "
                    "also present - remove it for the sound test (687 trap)"
                  : "refused (default since 585; proven drawing path, no audio clock; opt in with tw2-audio-output.txt + tw2-xma-on.txt)")
           : mode == tw2_audio_clock::Mode::kOutputClock
                 ? "output clock (opted in: tw2-audio-output.txt or TW2_AUDIO_OUTPUT; AAudio device, samples played; escape tw2-audio-no-virtual.txt, silent A/B tw2-audio-off.txt)"
                 : "virtual clock, silent (opted in: tw2-audio-virtual.txt or TW2_AUDIO_VIRTUAL; pump runs, samples dropped)",
       static_cast<long long>(g_quantum_ns.load(std::memory_order_relaxed)),
       legacy_60hz ? " (legacy 60 Hz escape tw2-audio-60hz.txt/TW2_AUDIO_60HZ)"
                   : " (256 samples at 48 kHz, 187.5/s)");
  return mode;
}

void PumpThreadMain() {
  g_pump_thread_hash.store(
      std::hash<std::thread::id>{}(std::this_thread::get_id()),
      std::memory_order_relaxed);
  auto* ts = rex::runtime::ThreadState::Get();
  // 584: unconditional entry line. Before this, a pump thread that never
  // entered, or entered without ThreadState, was indistinguishable from
  // one that entered fine (all silent) - exactly the 582/583 ambiguity.
  LOGI("[audio] pump thread entered: thread-state %p context %p r1 0x%08X",
       static_cast<void*>(ts),
       ts != nullptr ? static_cast<void*>(ts->context()) : nullptr,
       (ts != nullptr && ts->context() != nullptr) ? ts->context()->r1.u32 : 0u);
  if (ts != nullptr && ts->context() != nullptr) {
    auto* ctx = ts->context();
    const uint32_t before = ctx->r1.u32;
    if (before >= 0x70000000u && before < 0x7F000000u) {
      ctx->r1.u32 = before - kPumpCallerFrame;
      LOGI("[audio] pump caller frame: r1 0x%08X -> 0x%08X (%u bytes)", before, ctx->r1.u32, kPumpCallerFrame);
    } else {
      LOGI("[audio] pump thread has no guest stack (r1 0x%08X); guest calls keep the 0x70 frame", before);
    }
  }
  // Pump priority (679 audit): the mixer callback is the dialogue/movie
  // clock at 187.5/s but ran at default nice against render/record; a
  // starved pump drops whole quanta (dropped-quanta in stats). Ask for
  // audio-thread nice on this thread only and log the result - Android
  // may refuse, which is named, never fatal. Escape
  // tw2-audio-no-pump-priority.txt.
  if (!EnvFlagOn("TW2_AUDIO_NO_PUMP_PRIORITY") &&
      !SwitchFilePresent("tw2-audio-no-pump-priority.txt")) {
    const long tid = ::syscall(SYS_gettid);
    errno = 0;
    const int rc = ::setpriority(PRIO_PROCESS, static_cast<id_t>(tid), -8);
    const int err = errno;
    errno = 0;
    const int nice_now = ::getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
    LOGI("[audio] pump priority: setpriority(-8) rc %d errno %d, nice now %d "
         "(escape tw2-audio-no-pump-priority.txt)",
         rc, err, nice_now);
  }
  using clock = std::chrono::steady_clock;
  const tw2_audio_clock::Mode mode = AudioMode();  // decide + cache the quantum
  // Live volume state (679 audit): panel volume used to be read once at
  // pump start, so a settings change needed a restart and a missing/
  // invalid file silently meant default gain. Panel mode re-reads on the
  // ~10 s stats round below; quiet/loud flags still win for the session.
  bool volume_from_panel = false;
  int last_volume_percent = -1;
  const bool no_live_volume =
      EnvFlagOn("TW2_AUDIO_NO_LIVE_VOLUME") ||
      SwitchFilePresent("tw2-audio-no-live-volume.txt");
  // Output slice: the AAudio stream opens HERE, on the pump thread -
  // never in RegisterClient (582/583 publish-before-alloc stays intact)
  // and never on a guest/render thread. Failure = silent virtual clock.
  if (mode == tw2_audio_clock::Mode::kOutputClock) {
    // Master gain flags (default 0.6 unchanged): quiet halves it, loud
    // removes the headroom scaling; guest per-voice volume stays in the
    // mixer, this is only the downmix master. Read once, pump thread.
    tw2_audio_output::SetHardClamp(EnvFlagOn("TW2_AUDIO_HARD_CLAMP") ||
                                   SwitchFilePresent("tw2-audio-hard-clamp.txt"));
    if (EnvFlagOn("TW2_AUDIO_QUIET") || SwitchFilePresent("tw2-audio-quiet.txt")) {
      tw2_audio_output::SetMasterGain(0.3f);
      LOGI("[audio-out] quiet flag wins over tw2-volume.txt settings volume");
    } else if (EnvFlagOn("TW2_AUDIO_LOUD") ||
               SwitchFilePresent("tw2-audio-loud.txt")) {
      tw2_audio_output::SetMasterGain(1.0f);
      LOGI("[audio-out] loud flag wins over tw2-volume.txt settings volume");
    } else {
      // Settings panel volume: tw2-volume.txt holds 0-100, 90 = master
      // 0.6, 100 = master 1.0 (DecideVolumeGain). Missing/invalid is
      // named with the default it leaves in place.
      volume_from_panel = true;
      char buf[32];
      int volume = -1;
      if (TW2_FlagFileRead("tw2-volume.txt", buf, sizeof(buf)) &&
          std::sscanf(buf, "%d", &volume) == 1) {
        last_volume_percent = volume < 0 ? 0 : (volume > 100 ? 100 : volume);
        LOGI("[audio-out] volume %d%% (tw2-volume.txt; 90 = master 0.6, "
             "100 = master 1.0%s)",
             last_volume_percent,
             no_live_volume ? "" : "; live re-read on, escape "
                                   "tw2-audio-no-live-volume.txt");
        tw2_audio_output::SetMasterGain(
            tw2_audio_clock::DecideVolumeGain(last_volume_percent));
      } else {
        LOGI("[audio-out] no readable tw2-volume.txt; default master 0.6 "
             "(panel volume applies live once the file appears%s)",
             no_live_volume ? ", live re-read escaped off" : "");
      }
    }
  }
  if (mode == tw2_audio_clock::Mode::kOutputClock &&
      !tw2_audio_output::Start()) {
    LOGI("[audio] output device unavailable; silent virtual clock");
  }
  const int64_t period_ns = g_quantum_ns.load(std::memory_order_relaxed);
  const auto period = std::chrono::nanoseconds(period_ns);
  auto next = clock::now() + period;
  long long window_max_call_us = 0;
  uint64_t pump_rounds = 0;
  // Dialogue naming (682 audit): rounds where an active client submitted
  // nothing (mixer alive, no frame - script/voice starvation shape) vs
  // rounds submitting >1 frame (two distinct clients both submitting:
  // device pacing then halves the guest clock, the duplicate-client
  // shape dedupe cannot see). Totals ride pump stats.
  uint64_t zero_submit_rounds = 0;
  uint64_t multi_submit_rounds = 0;
  // work696 audit: the stats line carried no elapsed time, so the
  // achieved clock rate (rounds per real second vs 187.5) could not
  // be read from the log at all, and dropped-quanta is only counted
  // on the wall-clock path - in device-paced output mode a stalled
  // pump resynced silently. stats-age/clock-permille name the rate;
  // floor-late-rounds counts device-paced rounds whose floor deadline
  // was already >1 period past (cadence lost, cushion present).
  int64_t last_stats_ms = SteadyNowMs();
  uint64_t floor_late_rounds = 0;
  for (;;) {
    ++pump_rounds;
    if (g_pump_give_up.load(std::memory_order_acquire)) {
      LOGI("[audio] pump thread exiting: the clock was given up (see the [audio] line that said why)");
      // The AAudio stream was opened on this thread; close it here rather than leave a device open behind a
      // pump that has stopped.
      tw2_audio_output::StopAndDisable("virtual clock given up: the guest stopped presenting");
      return;
    }
    // AAudio error / no-consumption: close on this (pump) thread, never
    // in the AAudio callback, then pace on the virtual clock all session.
    if (tw2_audio_output::ErrorPending()) {
      tw2_audio_output::StopAndDisable("aaudio error or no consumption");
    }
    // Bounded AAudio reopen after an error/route change/backgrounding
    // (677 audit): output used to stay dead for the session while the
    // clock ran on. Pump thread only, backoff inside MaybeRestart.
    if (mode == tw2_audio_clock::Mode::kOutputClock &&
        !tw2_audio_output::Active()) {
      static std::atomic<int> no_restart_cached{-1};
      int cached = no_restart_cached.load(std::memory_order_relaxed);
      if (cached < 0) {
        cached = (EnvFlagOn("TW2_AUDIO_NO_RESTART") ||
                  SwitchFilePresent("tw2-audio-no-restart.txt"))
                     ? 1
                     : 0;
        no_restart_cached.store(cached, std::memory_order_relaxed);
      }
      tw2_audio_output::MaybeRestart(cached == 1);
    }
    const uint64_t submitted_before = g_submitted.load(std::memory_order_relaxed);
    size_t active_this_round = 0;
    for (size_t i = 0; i < kMaxClients; ++i) {
      // work819: acquire, pairing RegisterClient's release store of
      // active; the relaxed load did not order callback/wrapped reads
      // after the stores that published them.
      if (!g_clients[i].active.load(std::memory_order_acquire)) {
        continue;
      }
      ++active_this_round;
      // work693 generation snapshot (escape
      // tw2-audio-no-generation-guard.txt = pre-693 lock-free pairing).
      static std::atomic<int> no_gen_guard_cached{-1};
      const bool gen_guard = !CachedSwitchFlag(
          "TW2_AUDIO_NO_GENERATION_GUARD",
          "tw2-audio-no-generation-guard.txt", no_gen_guard_cached);
      const uint64_t generation =
          g_clients[i].generation.load(std::memory_order_acquire);
      const uint32_t callback = g_clients[i].callback.load(std::memory_order_relaxed);
      const uint32_t argument = g_clients[i].wrapped.load(std::memory_order_relaxed);
      if (gen_guard &&
          (g_clients[i].generation.load(std::memory_order_acquire) !=
               generation ||
           !g_clients[i].active.load(std::memory_order_relaxed))) {
        // Slot changed hands mid-snapshot: callback/wrapped may belong
        // to different clients. Skip this quantum; next round calls
        // the (single) current client with its own cell.
        g_generation_skips.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      if (callback == 0 || argument == 0) {
        // 584: name the silent skip once per client instead of spinning
        // at 187.5 Hz with no log (wrapped==0 = heap cell alloc failed
        // and callback_arg was 0, so there is nothing to call with).
        if (!g_clients[i].skip_said.exchange(true, std::memory_order_relaxed)) {
          LOGI("[audio] pump: client %zu active but callback 0x%08X wrapped 0x%08X; skipped, never called",
               i, callback, argument);
        }
        continue;
      }
      // tw2de (2026-12-16): the port's resolver, not ResolveIndirectFunction, which answers InvalidFunctionTrap - a
      // non-null pointer whose call is REX_FATAL -> std::abort - for an address it does not know.
      // Callback cache (680 audit): resolve once per callback address,
      // not 187.5x/s. Key must match, so slot reuse for a different
      // callback re-resolves; a failed resolve is never cached (the code
      // may load later). Escape tw2-audio-no-callback-cache.txt.
      static std::atomic<int> no_callback_cache_cached{-1};
      const bool no_callback_cache = CachedSwitchFlag(
          "TW2_AUDIO_NO_CALLBACK_CACHE", "tw2-audio-no-callback-cache.txt",
          no_callback_cache_cached);
      PPCFunc* function = nullptr;
      if (!no_callback_cache &&
          g_clients[i].resolved_for.load(std::memory_order_acquire) ==
              callback) {
        function = reinterpret_cast<PPCFunc*>(
            g_clients[i].resolved.load(std::memory_order_relaxed));
      }
      if (function == nullptr) {
        function =
            reinterpret_cast<PPCFunc*>(TW2_ResolveGuestFunction(callback));
        if (function != nullptr && !no_callback_cache &&
            (!gen_guard ||
             g_clients[i].generation.load(std::memory_order_acquire) ==
                 generation)) {
          // work693: never cache a resolve into a slot that changed
          // hands during the resolve (key check alone would still
          // protect a different callback, this keeps the cache honest
          // for a same-callback re-registration).
          g_clients[i].resolved.store(
              reinterpret_cast<void*>(function), std::memory_order_relaxed);
          g_clients[i].resolved_for.store(callback,
                                          std::memory_order_release);
        }
      }
      if (function == nullptr) {
        // tw2de (2026-12-16): a callback that is not guest code would have been skipped every frame in silence, which
        // is exactly the shape of a game that registers its render driver client and then waits for a frame that never
        // comes. One line per client, then the pump keeps going.
        if (!g_clients[i].resolve_failed.exchange(true, std::memory_order_relaxed)) {
          LOGI("[audio] pump: callback 0x%08X (client %zu) does not resolve to guest code; that client is never called",
               callback, i);
        }
        continue;
      }
      const uint64_t n = g_pumped.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n <= 8) {
        LOGI("[audio] pump: callback 0x%08X with 0x%08X (client %zu, call %llu)", callback, argument, i,
             static_cast<unsigned long long>(n));
      }
      // work869: mark in-flight BEFORE final recheck (see field note).
      g_clients[i].callback_in_flight.store(true,
                                            std::memory_order_seq_cst);
      if (gen_guard &&
          (g_clients[i].generation.load(std::memory_order_acquire) !=
               generation ||
           !g_clients[i].active.load(std::memory_order_relaxed) ||
           g_clients[i].callback.load(std::memory_order_relaxed) !=
               callback ||
           g_clients[i].wrapped.load(std::memory_order_relaxed) !=
               argument)) {
        // Changed hands during resolve: do not call either client
        // with the other's cell.
        g_clients[i].callback_in_flight.store(false,
                                              std::memory_order_release);
        g_generation_skips.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      const auto call_start = clock::now();
      g_callback_addr.store(callback, std::memory_order_relaxed);
      g_callback_seq.store(n, std::memory_order_relaxed);
      g_callback_start_ms.store(SteadyNowMs(), std::memory_order_relaxed);
      g_stuck_said.store(false, std::memory_order_relaxed);
      g_callback_in_flight.store(true, std::memory_order_release);
      rex::ppc::GuestToHostFunction<void>(function, argument);
      g_clients[i].callback_in_flight.store(false,
                                            std::memory_order_release);
      g_callback_in_flight.store(false, std::memory_order_release);
      // A mixer callback that blocks stalls the virtual clock itself;
      // name it (capped) instead of letting the movie stall unexplained.
      // The window max rides the stats line below for smaller stalls.
      const long long call_us =
          std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - call_start).count();
      if (call_us > window_max_call_us) {
        window_max_call_us = call_us;
      }
      if (call_us >= 50000) {
        static std::atomic<unsigned> slow_said{0};
        if (slow_said.fetch_add(1, std::memory_order_relaxed) < 16) {
          LOGI("[audio] pump: callback 0x%08X took %lld ms (call %llu); virtual clock delayed by that much",
               callback, call_us / 1000, static_cast<unsigned long long>(n));
        }
      }
      (void)n;
    }
    {
      const uint64_t submitted_delta =
          g_submitted.load(std::memory_order_relaxed) - submitted_before;
      if (active_this_round > 0 && submitted_delta == 0) {
        ++zero_submit_rounds;
      } else if (submitted_delta > 1) {
        ++multi_submit_rounds;
      }
    }
    // ~10 s stats by ROUND, not by callback count: the old in-client
    // stats went silent exactly when no client was active/resolving,
    // which is a dialogue-decider case. calls vs submitted vs clients
    // vs output/xma state separates dead clock, dead XMA, context
    // starvation (alloc-zero), and script-stuck in one line.
    if (pump_rounds % 1875 == 0) {
      // Live panel volume: one small file read per ~10 s on the pump
      // thread, applied only on change. Quiet/loud sessions never enter
      // panel mode, so the flags keep winning.
      if (volume_from_panel && !no_live_volume) {
        char buf[32];
        int volume = -1;
        if (TW2_FlagFileRead("tw2-volume.txt", buf, sizeof(buf)) &&
            std::sscanf(buf, "%d", &volume) == 1) {
          const int clamped = volume < 0 ? 0 : (volume > 100 ? 100 : volume);
          if (clamped != last_volume_percent) {
            last_volume_percent = clamped;
            LOGI("[audio-out] volume changed live to %d%% (tw2-volume.txt)",
                 clamped);
            tw2_audio_output::SetMasterGain(
                tw2_audio_clock::DecideVolumeGain(clamped));
          }
        }
      }
      // XMA Setup backstop (679 audit): Setup/retry are driven by
      // Tw2AudioMaybeStartPump on the vblank thread; if that caller
      // stalls (device/loading stretch) while the pump keeps the clock,
      // XMA stayed stubbed and dialogue voices never decoded. The pump
      // drives the same bounded MaybeSetupXma once per stats round -
      // the requested-flag exchange makes vblank/pump single-entry, and
      // this runs between mixer rounds, never inside a guest callback.
      // Escape tw2-xma-no-pump-setup.txt.
      if (XmaConstructPending() ||
          (!g_xma_setup_done.load(std::memory_order_acquire) &&
           g_xma_setup_requested.load(std::memory_order_acquire))) {
        static std::atomic<int> no_pump_setup_cached{-1};
        int cached = no_pump_setup_cached.load(std::memory_order_relaxed);
        if (cached < 0) {
          cached = (EnvFlagOn("TW2_XMA_NO_PUMP_SETUP") ||
                    SwitchFilePresent("tw2-xma-no-pump-setup.txt"))
                       ? 1
                       : 0;
          no_pump_setup_cached.store(cached, std::memory_order_relaxed);
        }
        // work690 audit: construction is not Setup; the no-pump-setup
        // escape must not also block the construct backstop, or with
        // the vblank caller stalled XMA never constructs at all.
        MaybeConstructXmaDeferred();
        if (cached == 0 &&
            !g_xma_setup_done.load(std::memory_order_acquire) &&
            g_xma_setup_requested.load(std::memory_order_acquire)) {
          // work693: previously logged "Setup backstop" every stats
          // round whenever only construction was pending, and during
          // retry backoff when MaybeSetupXma would no-op - naming a
          // Setup attempt that did not happen. Audit fix: log only
          // when MaybeSetupXma reports Setup was actually called
          // (so this line follows the Setup ok/failed line).
          if (MaybeSetupXma()) {
            LOGI("[xma] Setup backstop from pump thread (vblank caller "
                 "not driving; escape tw2-xma-no-pump-setup.txt)");
          }
        }
      }
      size_t active_clients = 0;
      size_t claimed_not_active = 0;
      int client_refs = 0;
      for (size_t i = 0; i < kMaxClients; ++i) {
        if (g_clients[i].active.load(std::memory_order_relaxed)) {
          ++active_clients;
          client_refs += g_clients[i].refs.load(std::memory_order_relaxed);
        } else if (g_clients[i].claimed.load(std::memory_order_relaxed)) {
          // Claimed but never activated = registration thread parked in
          // the wrapped-cell alloc (or died mid-registration): pump runs,
          // mixer never called, dialogue clock dead with clients 0.
          ++claimed_not_active;
        }
      }
      const tw2_audio_output::Counters out_counters =
          tw2_audio_output::GetCounters();
      LOGI("[audio] pump stats: rounds %llu calls %llu submitted %llu "
           "dropped-quanta %llu presents %llu clients %zu client-refs %d dup-reg %llu "
           "window-max-call %lld us "
           "output %s occupancy %llu out-submitted %llu out-dropped %llu "
           "underrun %llu clipped %llu | xma setup %s attempts %d allocate %llu "
           "alloc-ok %llu alloc-zero %llu release %llu block %llu block-true %llu "
           "write-register %llu alloc-before-setup %llu write-before-setup %llu "
           "write-replayed %llu write-dropped %llu invalid-context %llu "
           "alloc-waits %llu alloc-wait-timeouts %llu "
           "xma-early-constructs %llu "
           "register-entries %llu boot-refusals %llu invalid-unregister %llu "
           "invalid-submit %llu last-submit-age-ms %lld peak-peek %.3f "
           "zero-submit-rounds %llu multi-submit-rounds %llu "
           "xma-requested %d xma-decoder %d last-present-age-ms %lld "
           "wrapped-cell-reuses %llu bad-callbacks %llu "
           "zero-callback-refusals %llu full-refusals %llu "
           "claimed-not-active %zu xma-construct-requested %d "
           "generation-skips %llu stats-age-ms %lld clock-permille %lld "
           "floor-late-rounds %llu out-consumed %llu credit-timeouts %llu",
           static_cast<unsigned long long>(pump_rounds),
           static_cast<unsigned long long>(g_pumped.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_submitted.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_dropped_quanta.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_frames_presented.load(std::memory_order_relaxed)),
           active_clients, client_refs,
           static_cast<unsigned long long>(
               g_duplicate_registrations.load(std::memory_order_relaxed)),
           window_max_call_us,
           tw2_audio_output::Active() ? "active" : "inactive",
           static_cast<unsigned long long>(tw2_audio_output::Occupancy()),
           static_cast<unsigned long long>(out_counters.submitted_frames),
           static_cast<unsigned long long>(out_counters.dropped_frames),
           static_cast<unsigned long long>(out_counters.underrun_frames),
           static_cast<unsigned long long>(out_counters.clipped_samples),
           g_xma_setup_done.load(std::memory_order_relaxed) ? "done" : "not-done",
           g_xma_setup_attempts.load(std::memory_order_relaxed),
           static_cast<unsigned long long>(g_xma_allocate.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_alloc_ok.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_alloc_zero.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_release.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_block.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_block_true.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_write_register.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_alloc_before_setup.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_write_before_setup.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_write_replayed.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_write_dropped.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_invalid_context.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_alloc_waits.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_alloc_wait_timeouts.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_early_constructs.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_register_entries.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_boot_refusals.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_invalid_unregisters.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_invalid_submits.load(std::memory_order_relaxed)),
           static_cast<long long>(
               g_last_submit_ms.load(std::memory_order_relaxed) != 0
                   ? SteadyNowMs() -
                         g_last_submit_ms.load(std::memory_order_relaxed)
                   : -1),
           static_cast<double>(out_counters.peak),
           static_cast<unsigned long long>(zero_submit_rounds),
           static_cast<unsigned long long>(multi_submit_rounds),
           g_xma_setup_requested.load(std::memory_order_relaxed) ? 1 : 0,
           g_xma_decoder.load(std::memory_order_relaxed) != nullptr ? 1 : 0,
           static_cast<long long>(
               g_last_frame_ms.load(std::memory_order_relaxed) != 0
                   ? SteadyNowMs() -
                         g_last_frame_ms.load(std::memory_order_relaxed)
                   : -1),
           static_cast<unsigned long long>(
               g_wrapped_cell_reuses.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(out_counters.bad_callbacks),
           static_cast<unsigned long long>(
               g_zero_callback_refusals.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(
               g_full_refusals.load(std::memory_order_relaxed)),
           claimed_not_active,
           XmaConstructPending() ? 1 : 0,
           static_cast<unsigned long long>(
               g_generation_skips.load(std::memory_order_relaxed)),
           static_cast<long long>(SteadyNowMs() - last_stats_ms),
           static_cast<long long>(
               period_ns > 0 && SteadyNowMs() > last_stats_ms
                   ? 1875LL * period_ns /
                         ((SteadyNowMs() - last_stats_ms) * 1000LL)
                   : -1),
           static_cast<unsigned long long>(floor_late_rounds),
           static_cast<unsigned long long>(out_counters.consumed_frames),
           static_cast<unsigned long long>(out_counters.credit_timeouts));
      last_stats_ms = SteadyNowMs();
      window_max_call_us = 0;
    }
    // No-burst schedule (F44, tw2_audio_clock::DecideNextStart): a
    // round that finished a whole quantum late resyncs a full period
    // out and counts the skipped quanta instead of bursting immediate
    // callbacks until 4 periods behind, as the old loop did.
    // Device-paced round: wait for AAudio consumption (ring space)
    // instead of the wall clock. WaitForCredit returns false when the
    // virtual schedule should run (no device, nothing submitted last
    // round, or device stopped), so fallback is the proven path below.
    if (tw2_audio_output::WaitForCredit(
            period_ns,
            g_submitted.load(std::memory_order_relaxed) != submitted_before)) {
      // Quantum floor (678 audit): device pacing alone bursts ~4
      // callbacks then pauses (occupancy target = 4 quanta). Once a
      // 2-quanta cushion exists, space rounds to the console's 5.33 ms
      // quantum; below the cushion, bursting rebuilds it. Pump thread
      // only, bounded by one period, escape restores pure pacing.
      static std::atomic<int> no_floor_cached{-1};
      int cached = no_floor_cached.load(std::memory_order_relaxed);
      if (cached < 0) {
        cached = (EnvFlagOn("TW2_AUDIO_NO_QUANTUM_FLOOR") ||
                  SwitchFilePresent("tw2-audio-no-quantum-floor.txt"))
                     ? 1
                     : 0;
        no_floor_cached.store(cached, std::memory_order_relaxed);
      }
      static int64_t floor_deadline_ns = 0;  // pump thread only
      const int64_t now_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              clock::now().time_since_epoch())
              .count();
      const uint64_t floor_occupancy = tw2_audio_output::Occupancy();
      if (cached == 0 && floor_deadline_ns > 0 &&
          floor_deadline_ns < now_ns - period_ns &&
          floor_occupancy >=
              tw2_audio_clock::kQuantumFloorMinOccupancy) {
        // work696: cadence lost in device-paced mode (see
        // floor-late-rounds above); cushion existed, so this is a
        // late pump round, not cushion rebuilding.
        ++floor_late_rounds;
      }
      const int64_t sleep_until_ns =
          tw2_audio_clock::DecideQuantumFloorSleepUntilNs(
              floor_deadline_ns, now_ns, period_ns, floor_occupancy,
              cached == 1);
      if (sleep_until_ns > 0) {
        std::this_thread::sleep_until(
            clock::time_point(std::chrono::nanoseconds(sleep_until_ns)));
        floor_deadline_ns = sleep_until_ns + period_ns;
      } else {
        floor_deadline_ns = now_ns + period_ns;
      }
      next = clock::now() + period;  // resync so fallback cannot burst
      continue;
    }
    const auto now = clock::now();
    const int64_t scheduled_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(next.time_since_epoch()).count();
    const int64_t now_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    static std::atomic<int> legacy_resync_cached{-1};
    const bool legacy_resync = CachedSwitchFlag(
        "TW2_AUDIO_LEGACY_RESYNC", "tw2-audio-legacy-resync.txt",
        legacy_resync_cached);
    const tw2_audio_clock::NextStart decision =
        tw2_audio_clock::DecideNextStart(scheduled_ns, now_ns, period_ns,
                                         legacy_resync);
    if (decision.dropped != 0) {
      g_dropped_quanta.fetch_add(decision.dropped, std::memory_order_relaxed);
      next = clock::time_point(std::chrono::nanoseconds(decision.start_ns));
    }
    std::this_thread::sleep_until(next);
    next += period;
  }
}

void StartPump() {
  // 584: throttle retries after a failed Create() (see g_pump_last_fail_ms).
  const int64_t last_fail = g_pump_last_fail_ms.load(std::memory_order_relaxed);
  if (last_fail != 0 && SteadyNowMs() - last_fail < 2000) {
    return;
  }
  if (g_pump_started.exchange(true)) {
    return;
  }
  auto* kernel = rex::system::kernel_state();
  if (kernel == nullptr) {
    // work969: stamp the fail throttle like Create() failure below;
    // without it this unlatch + log ran on every vblank tick for as
    // long as kernel state stayed null.
    LOGI("[audio] no kernel state; the render driver clients are registered but never pumped");
    g_pump_last_fail_ms.store(SteadyNowMs(), std::memory_order_relaxed);
    g_pump_started.store(false, std::memory_order_release);
    return;
  }
  auto* thread = new rex::system::XHostThread(kernel, 1024 * 1024, 0, []() {
    PumpThreadMain();
    return 0;
  });
  thread->set_name("tw2de audio");
  // 584: check Create()'s result. Before this the latch was set before
  // creation, the result ignored and success logged unconditionally, so
  // one failed Create() (e.g. from the plain ticker thread, which has no
  // guest ThreadState) permanently disabled the pump while the log lied.
  const X_STATUS create_status = thread->Create();
  if (!tw2_audio_clock::PumpCreateSucceeded(
          create_status == X_ERROR_SUCCESS)) {
    LOGI("[audio] pump thread Create() failed: status 0x%08X; will retry from the ticker/vblank",
         static_cast<uint32_t>(create_status));
    g_pump_last_fail_ms.store(SteadyNowMs(), std::memory_order_relaxed);
    g_pump_started.store(false, std::memory_order_release);
    return;
  }
  LOGI("[audio] pump started: presents %llu boot-refusals %llu accepted-clients %llu "
       "calls %llu submitted %llu (AAudio start result on the [audio-out] line, output mode only)",
       static_cast<unsigned long long>(g_frames_presented.load(std::memory_order_relaxed)),
       static_cast<unsigned long long>(g_boot_refusals.load(std::memory_order_relaxed)),
       static_cast<unsigned long long>(g_accepted_clients.load(std::memory_order_relaxed)),
       static_cast<unsigned long long>(g_pumped.load(std::memory_order_relaxed)),
       static_cast<unsigned long long>(g_submitted.load(std::memory_order_relaxed)));
}

}  // namespace

// Called from the present path (renut_engine/gpu/backend/present.cpp), once per frame that reaches a real present.
// One relaxed increment; it is the only evidence the port has that the guest is running rather than waiting on us.
extern "C" void Tw2AudioNotePresent() {
  g_frames_presented.fetch_add(1, std::memory_order_relaxed);
}

// tw2de (2026-12-16): called from a host thread (the vblank pump) so the pump thread is never created inside the
// guest's registration call. Cheap: one atomic load when nothing is pending.
extern "C" void Tw2AudioMaybeStartPump() {
  g_setup_driver_thread_hash.store(
      std::hash<std::thread::id>{}(std::this_thread::get_id()),
      std::memory_order_relaxed);
#ifdef TW2_XMA_ON
  // work695: early construction after the first present (see
  // DecideEarlyXmaConstruct). Cheap when inert: one atomic load unless a
  // boot refusal stored a system, and the escape read is cached. Host
  // thread only; construction/Setup run in the consumers just below.
  if (auto* early_system = static_cast<AudioSystem*>(
          g_xma_early_system.load(std::memory_order_acquire))) {
    if (g_xma_decoder.load(std::memory_order_acquire) != nullptr) {
      // work869: clearing without installing left a recreated
      // system's slot null until its accepted registration. The
      // existing-decoder branch installs it (host thread here).
      void* claimed = g_xma_early_system.exchange(
          nullptr, std::memory_order_acq_rel);
      if (claimed == static_cast<void*>(early_system)) {
        MaybeConstructXma(early_system);
      } else if (claimed != nullptr) {
        // A newer boot refusal overwrote the store between load and
        // exchange; restore it for the next tick instead of
        // discarding the newest system (work869). If an even newer
        // store landed meanwhile, that one wins and claimed is
        // superseded.
        void* expected = nullptr;
        g_xma_early_system.compare_exchange_strong(
            expected, claimed, std::memory_order_acq_rel);
      }
    } else {
      static std::atomic<int> no_early_cached{-1};
      const bool no_early = CachedSwitchFlag(
          "TW2_XMA_NO_EARLY_CONSTRUCT", "tw2-xma-no-early-construct.txt",
          no_early_cached);
      if (tw2_audio_clock::DecideEarlyXmaConstruct(
              XmaEnabledByFlag(),
              g_frames_presented.load(std::memory_order_relaxed),
              /*have_system=*/true, /*decoder_exists=*/false,
              XmaConstructPending(),
              g_xma_setup_done.load(std::memory_order_acquire), no_early)) {
        void* claimed = g_xma_early_system.exchange(
            nullptr, std::memory_order_acq_rel);
        if (claimed == static_cast<void*>(early_system)) {
          g_xma_early_constructs.fetch_add(1, std::memory_order_relaxed);
          LOGI("[xma] early construction after first present (presents %llu, "
               "before accepted registration; voices created from here wait "
               "for Setup instead of dying on AllocateContext 0; escape "
               "tw2-xma-no-early-construct.txt)",
               static_cast<unsigned long long>(
                   g_frames_presented.load(std::memory_order_relaxed)));
          RequestXmaConstruct(early_system);
        } else if (claimed != nullptr) {
          // work869: newer system overwrote the store between load
          // and exchange; restore it for the next tick (the old
          // exchange-and-compare discarded it, and with the boot
          // thread already spawned nothing constructed for it).
          void* expected = nullptr;
          g_xma_early_system.compare_exchange_strong(
              expected, claimed, std::memory_order_acq_rel);
        }
      }
    }
  }
#endif
  MaybeConstructXmaDeferred();
  MaybeSetupXma();
  if (!g_pump_requested.load(std::memory_order_acquire)) {
    return;
  }
  if (g_pump_give_up.load(std::memory_order_acquire)) {
    return;
  }
  const int64_t now_ms = SteadyNowMs();
  if (!g_pump_started.load(std::memory_order_acquire)) {
    const uint64_t frames = g_frames_presented.load(std::memory_order_relaxed);
    if (frames <= g_frames_at_register.load(std::memory_order_relaxed)) {
      const int64_t requested_ms = g_pump_requested_ms.load(std::memory_order_relaxed);
      const int64_t age_ms = requested_ms != 0 ? now_ms - requested_ms : 0;
      // 674: no permanent give-up. An accepted client with no frame since
      // registration timeout-starts the pump after 2 s instead of the old
      // 15 s "never called" state that deadlocked 673 run 2.
      if (tw2_audio_clock::DecideTimeoutStartPump(age_ms, false)) {
        if (!g_timeout_start_said.exchange(true, std::memory_order_relaxed)) {
          LOGI("[audio] pump timeout-start: accepted client, no frame in %lld ms since registration "
               "(presents %llu, boot-refusals %llu, accepted-clients %llu); starting the pump anyway - "
               "a guest waiting on the callback can only be unblocked by calling it",
               static_cast<long long>(age_ms),
               static_cast<unsigned long long>(frames),
               static_cast<unsigned long long>(g_boot_refusals.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(g_accepted_clients.load(std::memory_order_relaxed)));
        }
        if (frames > 0) {
          g_presents_flowed.store(true, std::memory_order_release);
        }
        g_last_frame_ms.store(now_ms, std::memory_order_relaxed);
        g_frames_last_seen.store(frames, std::memory_order_relaxed);
        StartPump();
      } else if (!g_gate_said.exchange(true, std::memory_order_relaxed)) {
        LOGI("[audio] virtual clock held back until the guest presents a frame of its own (presents %llu); "
             "if none arrives within %lld ms of registration the pump timeout-starts instead of giving up",
             static_cast<unsigned long long>(frames),
             static_cast<long long>(tw2_audio_clock::kAcceptedNoFrameTimeoutMs));
      }
      return;
    }
    const int64_t open_ms = g_gate_open_ms.load(std::memory_order_relaxed);
    if (open_ms == 0) {
      g_gate_open_ms.store(now_ms, std::memory_order_relaxed);
      return;
    }
    if (now_ms - open_ms < kPresentDwellMs) {
      if (!g_dwell_said.exchange(true, std::memory_order_relaxed)) {
        LOGI("[audio] the guest is presenting; the virtual clock starts once it has kept presenting for %lld ms",
             static_cast<long long>(kPresentDwellMs));
      }
      return;
    }
    g_presents_flowed.store(true, std::memory_order_release);
    g_last_frame_ms.store(now_ms, std::memory_order_relaxed);
    g_frames_last_seen.store(frames, std::memory_order_relaxed);
    StartPump();
    return;
  }
  // Pump running: a clock whose guest stopped presenting is a clock to stop, not to keep calling into.
  const uint64_t frames_now = g_frames_presented.load(std::memory_order_relaxed);
  if (frames_now != g_frames_last_seen.load(std::memory_order_relaxed)) {
    g_frames_last_seen.store(frames_now, std::memory_order_relaxed);
    g_last_frame_ms.store(now_ms, std::memory_order_relaxed);
    if (frames_now > 0) {
      g_presents_flowed.store(true, std::memory_order_release);
    }
    if (g_stall_said.exchange(false, std::memory_order_relaxed)) {
      LOGI("[audio] presents resumed after %lld ms stall (presents %llu, calls %llu submitted %llu); "
           "the pump kept calling through it, audio clock never stopped",
           static_cast<long long>(now_ms - g_stall_start_ms.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(frames_now),
           static_cast<unsigned long long>(g_pumped.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_submitted.load(std::memory_order_relaxed)));
    }
    return;
  }
  const int64_t last_frame_ms = g_last_frame_ms.load(std::memory_order_relaxed);
  // 674: the 10 s stall stop only applies once presents have flowed. A
  // pump timeout-started before the first present keeps calling - the
  // callback may be what the guest needs to reach its first frame.
  // Post-674 audit: even after presents flowed, the old stop was
  // PERMANENT (pump exits, AAudio closed, later clients never pumped),
  // so one >10 s loading/skull/background stretch killed the clock for
  // the run. Default now keeps pumping through the stall (console audio
  // clock does not stop when video stalls; dialogue/CRI pacing needs
  // it); escape tw2-audio-stall-give-up.txt restores the permanent stop.
  if (!g_presents_flowed.load(std::memory_order_acquire)) {
    g_last_frame_ms.store(now_ms, std::memory_order_relaxed);
  } else if (last_frame_ms != 0 && now_ms - last_frame_ms > kStallGiveUpMs) {
    // Cached: this branch runs every vblank tick during a stall, and
    // SwitchFilePresent is filesystem access.
    static std::atomic<int> stall_give_up_cached{-1};
    int cached = stall_give_up_cached.load(std::memory_order_relaxed);
    if (cached < 0) {
      cached = (EnvFlagOn("TW2_AUDIO_STALL_GIVE_UP") ||
                SwitchFilePresent("tw2-audio-stall-give-up.txt"))
                   ? 1
                   : 0;
      stall_give_up_cached.store(cached, std::memory_order_relaxed);
    }
    const bool stall_give_up = cached == 1;
    if (tw2_audio_clock::DecideStallAction(now_ms - last_frame_ms, true,
                                           stall_give_up) ==
        tw2_audio_clock::PumpStallAction::kGiveUpPermanently) {
      g_pump_give_up.store(true, std::memory_order_release);
      LOGI("[audio] pump gave up: no frame presented in %lld ms (callback 0x%08X in flight %d, call %llu); no "
           "further callbacks are made - tw2-audio-stall-give-up.txt escape, this run continues with no "
           "audio clock",
           static_cast<long long>(now_ms - last_frame_ms),
           g_callback_addr.load(std::memory_order_relaxed),
           g_callback_in_flight.load(std::memory_order_acquire) ? 1 : 0,
           static_cast<unsigned long long>(g_callback_seq.load(std::memory_order_relaxed)));
    } else if (!g_stall_said.exchange(true, std::memory_order_relaxed)) {
      g_stall_start_ms.store(last_frame_ms, std::memory_order_relaxed);
      LOGI("[audio] present stall %lld ms (presents %llu, callback 0x%08X in flight %d, call %llu "
           "submitted %llu); pump KEEPS calling - loading/dialogue pacing keeps its clock "
           "(escape tw2-audio-stall-give-up.txt restores the old permanent stop)",
           static_cast<long long>(now_ms - last_frame_ms),
           static_cast<unsigned long long>(frames_now),
           g_callback_addr.load(std::memory_order_relaxed),
           g_callback_in_flight.load(std::memory_order_acquire) ? 1 : 0,
           static_cast<unsigned long long>(g_callback_seq.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_submitted.load(std::memory_order_relaxed)));
      // work736 census (log-only, escape tw2-audio-no-black-census.txt):
      // one line at the stall naming every audio lane at once, so a
      // post-intro black screen splits in one read: calls/submitted
      // frozen = pump callback blocked; submitted advancing + output
      // consumed advancing + peak 0 = silent mixer (dead voices);
      // peak >0 + consumed advancing = AAudio route/volume; alloc-ok 0
      // + alloc-before-setup >0 = boot-born voice pool. Cached flag:
      // this branch is once per stall episode, never per tick.
      static std::atomic<int> no_census_cached{-1};
      if (!CachedSwitchFlag("TW2_AUDIO_NO_BLACK_CENSUS",
                            "tw2-audio-no-black-census.txt",
                            no_census_cached)) {
        const tw2_audio_output::Counters census_out =
            tw2_audio_output::GetCounters();
        size_t census_clients = 0;
        for (size_t i = 0; i < kMaxClients; ++i) {
          if (g_clients[i].active.load(std::memory_order_relaxed))
            ++census_clients;
        }
        LOGI("[audio] black-census at present stall: presents %llu calls "
             "%llu submitted %llu clients %zu callback-in-flight %d "
             "callback-age-ms %lld output %s out-submitted %llu "
             "out-consumed %llu peak %.3f xma-setup %s alloc-ok %llu "
             "alloc-zero %llu alloc-before-setup %llu write-register %llu "
             "block-true %llu register-entries %llu boot-refusals %llu "
             "accepted %llu (escape tw2-audio-no-black-census.txt)",
             static_cast<unsigned long long>(frames_now),
             static_cast<unsigned long long>(
                 g_pumped.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(
                 g_submitted.load(std::memory_order_relaxed)),
             census_clients,
             g_callback_in_flight.load(std::memory_order_acquire) ? 1 : 0,
             static_cast<long long>(
                 g_callback_in_flight.load(std::memory_order_acquire)
                     ? now_ms -
                           g_callback_start_ms.load(
                               std::memory_order_relaxed)
                     : -1),
             tw2_audio_output::Active() ? "active" : "inactive",
             static_cast<unsigned long long>(census_out.submitted_frames),
             static_cast<unsigned long long>(census_out.consumed_frames),
             static_cast<double>(census_out.peak),
             g_xma_setup_done.load(std::memory_order_relaxed) ? "done"
                                                              : "not-done",
             static_cast<unsigned long long>(
                 g_xma_alloc_ok.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(
                 g_xma_alloc_zero.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(
                 g_xma_alloc_before_setup.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(
                 g_xma_write_register.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(
                 g_xma_block_true.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(
                 g_register_entries.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(
                 g_boot_refusals.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(
                 g_accepted_clients.load(std::memory_order_relaxed)));
      }
    }
  }
  // F44 stuck check (vblank thread, ~60 Hz, atomic loads only): a
  // mixer callback spinning against the XMA stub never returns, so
  // its own slow line never prints and the virtual clock silently
  // stops. Name it once per callback; killing a guest thread from
  // here would corrupt guest state, so the escape stays
  // tw2-audio-no-virtual.txt on the next launch.
  if (g_callback_in_flight.load(std::memory_order_acquire)) {
    const int64_t age_ms =
        SteadyNowMs() - g_callback_start_ms.load(std::memory_order_relaxed);
    if (tw2_audio_clock::PumpStuck(
            age_ms, g_stuck_said.load(std::memory_order_relaxed)) &&
        !g_stuck_said.exchange(true, std::memory_order_relaxed)) {
      LOGI("[audio] pump stuck: callback 0x%08X in flight %lld ms (call %llu, "
           "submitted %llu, dropped-quanta %llu, xma allocate %llu block %llu "
           "write-register %llu); virtual clock stopped, escape "
           "tw2-audio-no-virtual.txt",
           g_callback_addr.load(std::memory_order_relaxed),
           static_cast<long long>(age_ms),
           static_cast<unsigned long long>(g_callback_seq.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_submitted.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_dropped_quanta.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_allocate.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_block.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_xma_write_register.load(std::memory_order_relaxed)));
    }
  }
}

X_STATUS AudioSystem::RegisterClient(uint32_t callback, uint32_t callback_arg, size_t* out_index) {
  // 587: entry breadcrumb BEFORE AudioMode() - in 582/583 the mode line
  // printed and nothing after it did; this separates "never entered"
  // from "hung in AudioMode flag access" from "hung after mode".
  // 681 audit: this breadcrumb logged EVERY call, defeating the 680
  // refusal cadence - a guest retrying the refused boot registration
  // in a loop paid log IO per retry on the boot path. First-8-then-
  // sparse now (totals: register-entries/boot-refusals in pump
  // stats); escape tw2-audio-no-register-log-cadence.txt restores
  // every-call logging for a hang hunt.
  const uint64_t entry_number =
      g_register_entries.fetch_add(1, std::memory_order_relaxed) + 1;
  {
    static std::atomic<int> no_cadence_cached{-1};
    const bool no_cadence = CachedSwitchFlag(
        "TW2_AUDIO_NO_REGISTER_LOG_CADENCE",
        "tw2-audio-no-register-log-cadence.txt", no_cadence_cached);
    if (tw2_audio_clock::ShouldLogRegisterEntry(entry_number, no_cadence)) {
      LOGI("[audio] RegisterClient entered: callback 0x%08X argument 0x%08X host tid %zu entry %llu",
           callback, callback_arg,
           std::hash<std::thread::id>{}(std::this_thread::get_id()) % 100000,
           static_cast<unsigned long long>(entry_number));
    }
  }
  if (out_index) {
    *out_index = static_cast<size_t>(-1);
  }
  if (AudioMode() == tw2_audio_clock::Mode::kRefuse) {
    return X_ERROR_FUNCTION_FAILED;
  }
  if (callback == 0) {
    // Cadence (682 audit): a guest retrying this in a loop flooded the
    // log per retry, same shape the register-entry cadence fixed.
    const uint64_t refusals =
        g_zero_callback_refusals.fetch_add(1, std::memory_order_relaxed) + 1;
    if (tw2_audio_clock::ShouldLogRegistrationEvent(refusals)) {
      LOGI("[audio] registration with no callback refused (presents %llu, "
           "refusal %llu)",
           static_cast<unsigned long long>(g_frames_presented.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(refusals));
    }
    return X_ERROR_FUNCTION_FAILED;
  }
  // 674 boot gate (673 run 2 circular wait, see gate comment above): a
  // client registering before the guest has presented anything is the
  // boot client; accepting it deadlocks boot, refusing it is the proven
  // no-flag path and the guest registers again after presents. Same
  // failure code as kRefuse mode, nothing stored, no pump requested.
  // Opt-in modes only reach here; default refusal above is untouched.
  {
    const uint64_t frames = g_frames_presented.load(std::memory_order_relaxed);
    static std::atomic<int> no_boot_gate_cached{-1};
    const bool no_boot_gate = CachedSwitchFlag(
        "TW2_AUDIO_NO_BOOT_GATE", "tw2-audio-no-boot-gate.txt",
        no_boot_gate_cached);
    if (tw2_audio_clock::DecideBootRegistration(frames, no_boot_gate) ==
        tw2_audio_clock::BootRegistration::kRefuseBootClient) {
      const uint64_t refusals =
          g_boot_refusals.fetch_add(1, std::memory_order_relaxed) + 1;
      // Rate-limited: a guest retrying this refusal in a loop must not
      // flood the log (totals ride pump stats as boot-refusals).
      if (tw2_audio_clock::ShouldLogRegistrationEvent(refusals)) {
        LOGI("[audio] boot client refused: callback 0x%08X presents %llu refusal %llu - "
             "registration before the first present deadlocked 673 (guest waits for the "
             "callback before creating the device that presents); boot continues exactly "
             "as with the clock refused, a later registration after presents is accepted "
             "and starts pump/AAudio (xma-on flag %s)",
             callback, static_cast<unsigned long long>(frames),
             static_cast<unsigned long long>(refusals),
             XmaEnabledByFlag() ? "present" : "absent");
      }
      // 686 (685 device log): do NOT construct the XMA decoder here.
      // The boot refusal must be exactly the proven refusal-mode boot
      // (673 run 1: refusal, then Direct3D_CreateDevice ~immediately).
      // In 685 the guest never reached CreateDevice (entered 0,
      // presents 0) and its main thread sat in a 1 ms delay loop after
      // this refusal, with no "[xma] decoder constructed" line; the
      // only difference from refusal mode on this path was the decoder
      // construction/install. Construction is deferred to the accepted
      // registration after presents (MaybeConstructXma below), which is
      // also where Setup was already deferred to. AllocateContext
      // before construction keeps the stub answer.
      // work695: store the system pointer only (atomics, no construction,
      // no guest-visible change) so the vblank host thread can construct
      // after the first present instead of waiting for re-registration.
      // The refusal above is byte-for-byte the proven shape.
#ifdef TW2_XMA_ON
      if (XmaEnabledByFlag()) {
        g_xma_early_system.store(this, std::memory_order_release);
        // work746: also spawn the one-shot host construction thread
        // now, so Setup can land before/at voice-pool creation instead
        // of after the first present. Guest thread spawns + returns;
        // construction/Setup never run on it (685 lesson). Escape
        // tw2-xma-no-boot-construct.txt keeps the 694/695 shape.
        MaybeBootConstructXma(this);
      }
#endif
      return X_ERROR_FUNCTION_FAILED;
    }
    if (frames == 0 && no_boot_gate) {
      LOGI("[audio] boot client accepted at presents 0: tw2-audio-no-boot-gate.txt escape; "
           "pump timeout-starts after %lld ms if no frame arrives",
           static_cast<long long>(tw2_audio_clock::kAcceptedNoFrameTimeoutMs));
    }
  }
  // Slot claim + duplicate dedupe under one brief mutex (679 audit).
  // Before: the free-slot scan was unserialised (two guest threads could
  // claim the same index; active is only set after the wrapped-cell
  // alloc) and an exact callback+argument re-registration occupied a
  // second slot, so the pump called the mixer twice per quantum and
  // device pacing halved the guest dialogue clock. The lock covers
  // atomic stores only - publish-before-alloc below is unchanged, no
  // guest call/alloc/Setup happens inside it. Escape
  // tw2-audio-allow-duplicate-client.txt restores duplicate slots.
  size_t index = kMaxClients;
  size_t duplicate_of = kMaxClients;
  uint64_t claim_generation = 0;  // work898: publish guard, see below
  {
    static std::atomic<int> allow_duplicate_cached{-1};
    const bool allow_duplicate = CachedSwitchFlag(
        "TW2_AUDIO_ALLOW_DUPLICATE_CLIENT",
        "tw2-audio-allow-duplicate-client.txt", allow_duplicate_cached);
    std::lock_guard<std::mutex> claim_lock(g_client_claim_mutex);
    for (size_t i = 0; i < kMaxClients; ++i) {
      if (g_clients[i].claimed.load(std::memory_order_relaxed) &&
          tw2_audio_clock::DecideDuplicateClient(
              g_clients[i].callback.load(std::memory_order_relaxed),
              g_clients[i].arg.load(std::memory_order_relaxed), callback,
              callback_arg, allow_duplicate)) {
        duplicate_of = i;
        break;
      }
    }
    if (duplicate_of != kMaxClients) {
      // Shared index: count this registration so one unregister cannot
      // clear a client the guest registered twice (680 audit).
      g_clients[duplicate_of].refs.fetch_add(1, std::memory_order_relaxed);
    }
    if (duplicate_of == kMaxClients) {
      for (size_t i = 0; i < kMaxClients; ++i) {
        if (!g_clients[i].claimed.load(std::memory_order_relaxed)) {
          index = i;
          claim_generation =
              g_clients[i].generation.fetch_add(1,
                                                std::memory_order_acq_rel) +
              1;
          g_clients[i].claimed.store(true, std::memory_order_relaxed);
          // Publish identity inside the claim so a concurrent duplicate
          // scan sees this client even before active is set below.
          // work898: every per-client reset also happens here, under
          // the mutex - the copies after the claim block could land
          // after a stale unregister + re-claim and overwrite the new
          // client's identity with this registration's.
          g_clients[i].callback.store(callback, std::memory_order_relaxed);
          g_clients[i].arg.store(callback_arg, std::memory_order_relaxed);
          g_clients[i].wrapped.store(0, std::memory_order_relaxed);
          g_clients[i].resolve_failed.store(false,
                                            std::memory_order_relaxed);
          g_clients[i].skip_said.store(false, std::memory_order_relaxed);
          g_clients[i].refs.store(1, std::memory_order_relaxed);
          g_clients[i].resolved_for.store(0, std::memory_order_relaxed);
          g_clients[i].resolved.store(nullptr, std::memory_order_relaxed);
          break;
        }
      }
    }
  }
  if (duplicate_of != kMaxClients) {
    const uint64_t dups =
        g_duplicate_registrations.fetch_add(1, std::memory_order_relaxed) + 1;
    if (tw2_audio_clock::ShouldLogRegistrationEvent(dups)) {
      LOGI("[audio] duplicate registration deduped: callback 0x%08X "
           "argument 0x%08X already client %zu refs %d (dup %llu); returning "
           "the existing index so the mixer is called once per quantum and "
           "one unregister keeps it (escapes "
           "tw2-audio-allow-duplicate-client.txt / "
           "tw2-audio-no-client-refcount.txt)",
           callback, callback_arg, duplicate_of,
           g_clients[duplicate_of].refs.load(std::memory_order_relaxed),
           static_cast<unsigned long long>(dups));
    }
    if (out_index) {
      *out_index = duplicate_of;
    }
    // Still request XMA construction exactly as the normal path does,
    // outside the claim lock (689: host thread constructs).
    RequestXmaConstruct(this);
    // work869: same null-slot race as the accepted path below.
    WaitForXmaConstruct("duplicate registration");
    return X_ERROR_SUCCESS;
  }
  if (index == kMaxClients) {
    const uint64_t refusals =
        g_full_refusals.fetch_add(1, std::memory_order_relaxed) + 1;
    if (tw2_audio_clock::ShouldLogRegistrationEvent(refusals)) {
      LOGI("[audio] registration refused: all %zu clients are in use "
           "(refusal %llu)",
           kMaxClients, static_cast<unsigned long long>(refusals));
    }
    return X_ERROR_FUNCTION_FAILED;
  }
  // 584 (582/583 no-draw root): publish BEFORE anything that can block.
  // In 582/583 the AudioMode line printed but "client registered" never
  // did: execution hung between them, in SystemHeapAlloc or in the
  // ResolveIndirectFunction+dladdr diagnostic that used to sit here, and
  // g_pump_requested was only stored after that log - so the 583 ticker
  // polled a flag that was never set and the pump never started. Now the
  // slot is stored, the pump is requested and a plain registering line is
  // logged first; the heap-cell alloc is the only remaining hangable call
  // and registering-without-registered convicts it in one run. The
  // resolve/dladdr diagnostic is deleted from this path entirely:
  // PumpThreadMain resolves the callback itself and logs if it cannot.
  // (Identity/wrapped/resolve resets were published inside the claim
  // above; work898 removed the unlocked re-stores here.)
  // The gate's clock starts here: frames from before this point do not count, so a boot splash cannot open the
  // boot path to the mixer callback.
  // Post-674 audit: only the FIRST accepted registration sets the gate
  // clocks. A second accepted client used to reset frames-at-register /
  // requested-ms, delaying the 2 s timeout-start, while gate-open/dwell
  // state stayed stale from any earlier episode. Once the pump runs
  // these clocks are inert, so later registrations leave them alone.
  {
    // work933: the check-then-store was unserialised, so two
    // concurrent accepted registrations could both pass it; the
    // loser, resumed after the vblank thread had opened the dwell
    // gate or armed the timeout, reset frames-at-register /
    // requested-ms / gate-open-ms and restarted the dwell and the
    // 2 s timeout-start from its own resume point. Claim + clocks +
    // requested publish are one brief critical section (atomic
    // stores only, no log/alloc/guest call), so the vblank thread
    // seeing requested (acquire) also sees the first client's
    // clocks, exactly as the single-registration shape intended.
    std::lock_guard<std::mutex> gate_lock(g_gate_mutex);
    if (!g_pump_started.load(std::memory_order_acquire) &&
        !g_pump_requested.load(std::memory_order_acquire)) {
      g_frames_at_register.store(g_frames_presented.load(std::memory_order_relaxed), std::memory_order_relaxed);
      g_pump_requested_ms.store(SteadyNowMs(), std::memory_order_relaxed);
      g_timeout_start_said.store(false, std::memory_order_relaxed);
      g_gate_said.store(false, std::memory_order_relaxed);
      g_gate_open_ms.store(0, std::memory_order_relaxed);
      g_dwell_said.store(false, std::memory_order_relaxed);
    }
    g_pump_requested.store(true, std::memory_order_release);
  }
  const uint64_t accepted =
      g_accepted_clients.fetch_add(1, std::memory_order_relaxed) + 1;
  LOGI("[audio] client %zu registering: callback 0x%08X argument 0x%08X presents %llu "
       "accepted %llu boot-refusals %llu",
       index, callback, callback_arg,
       static_cast<unsigned long long>(g_frames_at_register.load(std::memory_order_relaxed)),
       static_cast<unsigned long long>(accepted),
       static_cast<unsigned long long>(g_boot_refusals.load(std::memory_order_relaxed)));
  RequestXmaConstruct(this);
  // work869: construction is deferred to the vblank thread, but the
  // guest races ahead on return; a voice pool created before that
  // tick dies on the archive's null-slot check and AllocateContext's
  // wait never engages. Wait bounded for slot install (no-op once a
  // decoder exists; pump already requested above, publish-before-
  // alloc unchanged).
  WaitForXmaConstruct("accepted registration");
  // The SDK's convention: the guest is called with a pointer to a guest cell that holds its own argument.
  // 682 audit: reuse this slot's cell from a previous client when there
  // is one (rewrite contents, no alloc, no leak); escape
  // tw2-audio-no-wrapped-cell-reuse.txt restores alloc-per-registration.
  // work898 publish guard (DecidePublishClient): the construct wait
  // above widened the claim->publish window to 500 ms. A stale
  // unregister for this slot's previous occupant landing in it (or
  // that plus a re-claim by a newer registration) must not be
  // published over. The cell rewrite and the final wrapped/active
  // publish run under the claim mutex with the generation rechecked,
  // so they are atomic against UnregisterClient; the hangable heap
  // alloc stays outside it. Aborting returns the refusal code: the
  // guest's registration did not take, exactly as if the slot had
  // been full, instead of success for a client the pump would call
  // with another client's cell (or never call, active-but-unclaimed).
  auto still_owner = [&]() {
    return tw2_audio_clock::DecidePublishClient(
        g_clients[index].claimed.load(std::memory_order_relaxed),
        claim_generation,
        g_clients[index].generation.load(std::memory_order_relaxed),
        g_clients[index].callback.load(std::memory_order_relaxed) ==
                callback &&
            g_clients[index].arg.load(std::memory_order_relaxed) ==
                callback_arg);
  };
  uint32_t wrapped = 0;
  bool cell_reused = false;
  bool claim_lost = false;
  {
    static std::atomic<int> no_reuse_cached{-1};
    const bool no_reuse = CachedSwitchFlag(
        "TW2_AUDIO_NO_WRAPPED_CELL_REUSE",
        "tw2-audio-no-wrapped-cell-reuse.txt", no_reuse_cached);
    std::lock_guard<std::mutex> claim_lock(g_client_claim_mutex);
    if (!still_owner()) {
      // Logged by the caller-visible line below via the abort flag:
      // no log IO under the claim mutex on this new path.
      claim_lost = true;
    } else {
    const uint32_t cell =
        g_clients[index].wrapped_cell.load(std::memory_order_relaxed);
    if (tw2_audio_clock::DecideReuseWrappedCell(cell, no_reuse) &&
        !g_clients[index].callback_in_flight.load(
            std::memory_order_seq_cst) &&
        memory() != nullptr) {
      rex::memory::store_and_swap<uint32_t>(
          memory()->TranslateVirtual(cell), callback_arg);
      wrapped = cell;
      cell_reused = true;
      g_wrapped_cell_reuses.fetch_add(1, std::memory_order_relaxed);
    }
    }
  }
  if (claim_lost) {
    LOGI("[audio] client %zu registration aborted: slot changed hands "
         "during the construct wait (stale unregister/re-claim); "
         "refusing instead of publishing over the new owner",
         index);
    return X_ERROR_FUNCTION_FAILED;
  }
  uint32_t allocated_cell = 0;
  if (wrapped == 0) {
    if (rex::memory::Memory* mem = memory()) {
      const uint32_t cell = mem->SystemHeapAlloc(0x4);
      if (cell != 0) {
        rex::memory::store_and_swap<uint32_t>(mem->TranslateVirtual(cell), callback_arg);
        wrapped = cell;
        allocated_cell = cell;
      }
    }
  }
  if (wrapped == 0) {
    // No guest heap to wrap it in: hand the guest its own argument rather than nothing, and say so.
    wrapped = callback_arg;
    LOGI("[audio] no guest cell for the callback argument; the guest is called with the argument itself (0x%08X)",
         callback_arg);
  }
  bool publish_aborted = false;
  {
    std::lock_guard<std::mutex> claim_lock(g_client_claim_mutex);
    if (!still_owner()) {
      // allocated_cell (if any) is leaked, never stored into a slot
      // that now belongs to another client; 4 bytes on a path that
      // needs a stale unregister inside one registration window.
      publish_aborted = true;
    } else {
      if (allocated_cell != 0) {
        g_clients[index].wrapped_cell.store(allocated_cell,
                                            std::memory_order_relaxed);
      }
      g_clients[index].wrapped.store(wrapped, std::memory_order_relaxed);
      g_clients[index].active.store(true, std::memory_order_release);
    }
  }
  if (publish_aborted) {
    LOGI("[audio] client %zu registration aborted at publish: slot "
         "changed hands during the wrapped-cell alloc; refusing "
         "instead of publishing over the new owner",
         index);
    return X_ERROR_FUNCTION_FAILED;
  }
  if (out_index) {
    *out_index = index;
  }
  LOGI("[audio] client %zu registered: callback 0x%08X argument 0x%08X guest is called with 0x%08X%s",
       index, callback, callback_arg, wrapped,
       cell_reused ? " (wrapped cell reused)" : "");
  return X_ERROR_SUCCESS;
}

void AudioSystem::UnregisterClient(size_t index) {
  if (index >= kMaxClients) {
    // 682 audit: out-of-range unregister returned silently and was not
    // even in invalid-unregister, so that lifecycle shape was invisible.
    const uint64_t bad =
        g_invalid_unregisters.fetch_add(1, std::memory_order_relaxed) + 1;
    if (tw2_audio_clock::ShouldLogRegistrationEvent(bad)) {
      LOGI("[audio] client %zu invalid unregister: index out of range "
           "(count %llu); ignored",
           index, static_cast<unsigned long long>(bad));
    }
    return;
  }
  // Same claim mutex as registration: clearing identity/claimed must not
  // interleave with a duplicate scan or a fresh claim of this slot.
  static std::atomic<int> no_refcount_cached{-1};
  const bool no_refcount = CachedSwitchFlag(
      "TW2_AUDIO_NO_CLIENT_REFCOUNT", "tw2-audio-no-client-refcount.txt",
      no_refcount_cached);
  std::lock_guard<std::mutex> claim_lock(g_client_claim_mutex);
  const int refs = g_clients[index].refs.load(std::memory_order_relaxed);
  const bool claimed =
      g_clients[index].claimed.load(std::memory_order_relaxed);
  if (tw2_audio_clock::IsInvalidUnregister(claimed, refs)) {
    // 681 audit: double/stale unregister said nothing. Count + name it
    // (rate-limited). Unclaimed slot: return without clearing zeros.
    // Claimed with refs<=0: fall through to the old clear, which
    // recovers the slot. A double unregister after re-claim by a new
    // client is indistinguishable by index and is not claimed fixed.
    const uint64_t bad =
        g_invalid_unregisters.fetch_add(1, std::memory_order_relaxed) + 1;
    if (tw2_audio_clock::ShouldLogRegistrationEvent(bad)) {
      LOGI("[audio] client %zu invalid unregister: claimed %d refs %d "
           "(count %llu)%s",
           index, claimed ? 1 : 0, refs,
           static_cast<unsigned long long>(bad),
           claimed ? "; clearing to recover the slot"
                   : "; slot already free, ignored");
    }
    if (tw2_audio_clock::ShouldGuardUnregister(claimed, refs)) {
      return;
    }
  }
  if (tw2_audio_clock::DecideUnregister(refs, no_refcount) ==
      tw2_audio_clock::UnregisterAction::kKeepClient) {
    g_clients[index].refs.store(refs - 1, std::memory_order_relaxed);
    LOGI("[audio] client %zu unregister: refs %d -> %d, client kept "
         "(registered more than once; escape "
         "tw2-audio-no-client-refcount.txt)",
         index, refs, refs - 1);
    return;
  }
  g_clients[index].generation.fetch_add(1, std::memory_order_acq_rel);
  if (g_clients[index].active.exchange(false)) {
    LOGI("[audio] client %zu unregistered", index);
  }
  g_clients[index].callback.store(0, std::memory_order_relaxed);
  g_clients[index].arg.store(0, std::memory_order_relaxed);
  g_clients[index].wrapped.store(0, std::memory_order_relaxed);
  g_clients[index].refs.store(0, std::memory_order_relaxed);
  g_clients[index].resolved_for.store(0, std::memory_order_relaxed);
  g_clients[index].resolved.store(nullptr, std::memory_order_relaxed);
  // wrapped_cell deliberately kept for reuse by the next client in this
  // slot (682 audit); the pump only calls active slots, so a stale cell
  // pointer here is never handed to guest code.
  g_clients[index].claimed.store(false, std::memory_order_release);
}

void AudioSystem::SubmitFrame(size_t index, uint32_t samples_ptr) {
  const uint64_t n = g_submitted.fetch_add(1, std::memory_order_relaxed) + 1;
  g_last_submit_ms.store(SteadyNowMs(), std::memory_order_relaxed);
  // 681 audit: index was ignored - a stale submit after unregister
  // played like a live voice, null samples counted as submitted.
  // Archive index semantics are unproven on device, so default only
  // counts/names would-be-invalid submits (invalid-submit in pump
  // stats); opt-in tw2-audio-submit-index-guard.txt drops them as
  // the zero-download A/B if a log shows stale submits.
  {
    const bool valid_index = tw2_audio_clock::IsValidSubmitIndex(
        index, kMaxClients,
        index < kMaxClients &&
            g_clients[index].claimed.load(std::memory_order_relaxed));
    if (!valid_index || samples_ptr == 0) {
      const uint64_t bad =
          g_invalid_submits.fetch_add(1, std::memory_order_relaxed) + 1;
      static std::atomic<int> guard_cached{-1};
      const bool guard = CachedSwitchFlag(
          "TW2_AUDIO_SUBMIT_INDEX_GUARD",
          "tw2-audio-submit-index-guard.txt", guard_cached);
      const bool drop = tw2_audio_clock::DecideDropInvalidSubmit(
          valid_index, samples_ptr == 0, guard);
      if (tw2_audio_clock::ShouldLogRegistrationEvent(bad)) {
        LOGI("[audio] invalid submit: index %zu claimed %d samples 0x%08X "
             "(count %llu); %s (opt-in tw2-audio-submit-index-guard.txt "
             "drops these)",
             index,
             (index < kMaxClients &&
              g_clients[index].claimed.load(std::memory_order_relaxed))
                 ? 1
                 : 0,
             samples_ptr, static_cast<unsigned long long>(bad),
             drop ? "dropped by guard"
                  : "played/dropped exactly as before (guard off)");
      }
      if (drop) {
        return;
      }
    }
  }
  // Output slice: hand the guest frame to the AAudio ring when the
  // device is up. SubmitGuestFrame never blocks/allocates (downmix +
  // try-lock + ring copy or counted drop), so the mixer callback cannot
  // stall on audio. Inactive output = the old count-and-drop exactly.
  const bool played = tw2_audio_output::Active() && samples_ptr != 0 &&
                      memory() != nullptr;
  if (played) {
    tw2_audio_output::SubmitGuestFrame(
        static_cast<const uint8_t*>(memory()->TranslateVirtual(samples_ptr)));
  }
  if (n <= 8 || n % 1875 == 0) {
    LOGI("[audio] the guest submitted frame %llu (index %zu, samples 0x%08X); %s",
         static_cast<unsigned long long>(n), index, samples_ptr,
         played ? "queued to AAudio output"
                : "no output device active, samples dropped");
  }
}

// work969: setup_done publishes at the first replay drain, while
// captured register writes are still replaying and new writes keep
// capturing. Allocate/Release/Block forwarded at once in that
// window, overtaking the captured writes: a release + realloc could
// hand a context to a new voice and the old voice's captured
// kick/clear then replayed onto it, and Block answered from
// pre-replay register state. Alloc waiters woke on setup_done into
// the same window. Wait bounded for replay to finish before
// forwarding any of the three; the driver threads that run Setup
// never wait (reentry through WriteRegisterReal would stall the
// replay itself), and the cap forwards anyway rather than wedge a
// guest thread if replay somehow never clears.
static void WaitForXmaReplay() {
#ifdef TW2_XMA_ON
  if (!g_xma_replaying.load(std::memory_order_acquire)) {
    return;
  }
  const size_t self_hash =
      std::hash<std::thread::id>{}(std::this_thread::get_id());
  if (self_hash ==
          g_setup_driver_thread_hash.load(std::memory_order_relaxed) ||
      self_hash == g_pump_thread_hash.load(std::memory_order_relaxed) ||
      self_hash == g_boot_thread_hash.load(std::memory_order_relaxed)) {
    return;
  }
  // 50 ms: replay is at most 33 chunks of register writes; a
  // longer cap would stall every BlockOnContext poll if replay
  // ever wedged with the flag set.
  const int64_t start_ms = SteadyNowMs();
  while (g_xma_replaying.load(std::memory_order_acquire) &&
         SteadyNowMs() - start_ms < 50) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
#endif
}

// The archive's XMA decoder asks for a context; with no decoder there is none.
// F44: return values are unchanged (the archive caller's failure check
// is not in this tree, so changing 0xFFFFFFFF to the upstream 0 blind
// could trade one invalid pointer for another), but every entry point
// is now counted and the first calls logged. Until now the stub was
// silent, so a device log could not even say whether the virtual
// clock's mixer callback ever reached XMA, let alone spun on it.
// Cumulative totals ride the pump stats / stuck lines.
uint32_t XmaDecoder::AllocateContext() {
  const uint64_t n = g_xma_allocate.fetch_add(1, std::memory_order_relaxed) + 1;
#ifdef TW2_XMA_ON
  // work694 audit: construction+Setup are deferred to the vblank host
  // thread at accepted registration (689), but this guest thread races
  // ahead into voice creation and every allocation in that window
  // returned 0 - a voice created on NO_MEMORY is never resurrected
  // when Setup lands, so dialogue/music voices born in the window stay
  // dead for the run. Wait bounded for Setup when it is imminent
  // (DecideAllocWait: never before accepted registration, never on the
  // vblank/pump threads, one timeout then a 10 s cooldown so a voice
  // pool cannot pay the cap per voice; escape
  // tw2-xma-no-alloc-wait.txt restores return-0 at once).
  if (!g_xma_setup_done.load(std::memory_order_acquire) &&
      XmaEnabledByFlag()) {
    static std::atomic<int> no_alloc_wait_cached{-1};
    const bool no_wait = CachedSwitchFlag(
        "TW2_XMA_NO_ALLOC_WAIT", "tw2-xma-no-alloc-wait.txt",
        no_alloc_wait_cached);
    const size_t self_hash =
        std::hash<std::thread::id>{}(std::this_thread::get_id());
    const bool on_driver_thread =
        self_hash ==
            g_setup_driver_thread_hash.load(std::memory_order_relaxed) ||
        self_hash == g_pump_thread_hash.load(std::memory_order_relaxed) ||
        self_hash == g_boot_thread_hash.load(std::memory_order_relaxed);
    // work697 (work696 audit warning #1): imminent is an attempt
    // pending/running/due inside the wait window, never "decoder
    // constructed" (true forever) and never a retry armed a minute
    // out. DecideAllocWait's lifetime timeout budget is the hard
    // bound behind this decider. Boot window: nothing requested, no
    // attempt running, so imminent stays false and this returns 0 at
    // once exactly as the proven refusal shape requires.
    static std::atomic<int> no_setup_retry_cached{-1};
    const bool no_retry = CachedSwitchFlag(
        "TW2_XMA_NO_SETUP_RETRY", "tw2-xma-no-setup-retry.txt",
        no_setup_retry_cached);
    const int64_t last_fail =
        g_xma_setup_last_fail_ms.load(std::memory_order_relaxed);
    // work746: a spawned boot-construction thread is Setup-imminent
    // even before it requests construction, so the boot-born pool
    // waits instead of dying; the wait stays bounded by
    // DecideAllocWait's cap/cooldown/lifetime budget below.
    const bool boot_imminent =
        g_xma_boot_construct_spawned.load(std::memory_order_acquire) &&
        !g_xma_setup_done.load(std::memory_order_acquire) &&
        SteadyNowMs() <
            g_xma_boot_construct_deadline_ms.load(
                std::memory_order_acquire);
    const bool imminent = boot_imminent ||
        tw2_audio_clock::DecideSetupImminent(
        XmaConstructPending(),
        g_xma_setup_requested.load(std::memory_order_acquire),
        g_xma_setup_in_progress.load(std::memory_order_acquire),
        g_xma_setup_attempts.load(std::memory_order_relaxed),
        last_fail == 0 ? -1 : SteadyNowMs() - last_fail, no_retry);
    const int64_t last_timeout =
        g_xma_alloc_wait_last_timeout_ms.load(std::memory_order_relaxed);
    const int64_t since_timeout =
        last_timeout == 0 ? -1 : SteadyNowMs() - last_timeout;
    if (tw2_audio_clock::DecideAllocWait(
            true, false, imminent, no_wait, on_driver_thread,
            since_timeout,
            g_xma_alloc_wait_timeouts.load(std::memory_order_relaxed),
            boot_imminent)) {
      const uint64_t waits =
          g_xma_alloc_waits.fetch_add(1, std::memory_order_relaxed) + 1;
      if (tw2_audio_clock::ShouldLogXmaCall(waits)) {
        LOGI("[xma] AllocateContext call %llu waiting up to %lld ms for "
             "deferred Setup (wait %llu; escape "
             "tw2-xma-no-alloc-wait.txt)",
             static_cast<unsigned long long>(n),
             static_cast<long long>(tw2_audio_clock::kAllocWaitCapMs),
             static_cast<unsigned long long>(waits));
      }
      const int64_t wait_start = SteadyNowMs();
      // work969: done means Setup AND replay finished (see
      // WaitForXmaReplay); waking on setup_done alone allocated
      // ahead of the captured writes.
      while (!(g_xma_setup_done.load(std::memory_order_acquire) &&
               !g_xma_replaying.load(std::memory_order_acquire)) &&
             SteadyNowMs() - wait_start <
                 tw2_audio_clock::kAllocWaitCapMs) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      const bool done =
          g_xma_setup_done.load(std::memory_order_acquire) &&
          !g_xma_replaying.load(std::memory_order_acquire);
      if (!done) {
        g_xma_alloc_wait_timeouts.fetch_add(1,
                                            std::memory_order_relaxed);
        g_xma_alloc_wait_last_timeout_ms.store(SteadyNowMs(),
                                               std::memory_order_relaxed);
      }
      if (tw2_audio_clock::ShouldLogXmaCall(waits)) {
        LOGI("[xma] AllocateContext wait ended after %lld ms: Setup %s "
             "(alloc-wait-timeouts %llu/%llu; at the cap no guest "
             "thread waits again this run)",
             static_cast<long long>(SteadyNowMs() - wait_start),
             done ? "done, allocating for real"
                  : "not done, returning 0 (10 s wait cooldown)",
             static_cast<unsigned long long>(
                 g_xma_alloc_wait_timeouts.load(
                     std::memory_order_relaxed)),
             static_cast<unsigned long long>(
                 tw2_audio_clock::kAllocWaitMaxTimeouts));
      }
    }
  }
  if (g_xma_setup_done.load(std::memory_order_acquire)) {
    WaitForXmaReplay();  // work969: never overtake captured writes
    // 681 audit: setup_done with a null decoder forwarded nullptr into
    // the real decoder. No decoder = no context (0), counted/named.
    if (g_xma_decoder.load(std::memory_order_acquire) == nullptr) {
      const uint64_t bad =
          g_xma_invalid_context.fetch_add(1, std::memory_order_relaxed) + 1;
      g_xma_alloc_zero.fetch_add(1, std::memory_order_relaxed);
      if (tw2_audio_clock::ShouldLogXmaCall(bad)) {
        LOGI("[xma] AllocateContext after Setup but decoder null; "
             "returning 0 (invalid-context %llu)",
             static_cast<unsigned long long>(bad));
      }
      return 0;
    }
    const uint32_t guest_ptr = Tw2XmaAllocateReal(
        g_xma_decoder.load(std::memory_order_acquire));
    if (guest_ptr != 0) {
      g_xma_alloc_ok.fetch_add(1, std::memory_order_relaxed);
    } else {
      g_xma_alloc_zero.fetch_add(1, std::memory_order_relaxed);
    }
    if (tw2_audio_clock::ShouldLogXmaCall(n)) {
      LOGI("[xma] AllocateContext call %llu -> 0x%08X",
           static_cast<unsigned long long>(n), guest_ptr);
    }
    return guest_ptr;
  }
  if (XmaEnabledByFlag()) {
    g_xma_alloc_before_setup.fetch_add(1, std::memory_order_relaxed);
    // XMA on but Setup has not run yet: 0 = NO_MEMORY to the guest,
    // never a bogus pointer its Initialize would dereference.
    if (tw2_audio_clock::ShouldLogXmaCall(n)) {
      LOGI("[xma] AllocateContext call %llu before Setup, returning 0",
           static_cast<unsigned long long>(n));
    }
    return 0;
  }
#endif
  if (tw2_audio_clock::ShouldLogXmaCall(n)) {
    LOGI("[xma] AllocateContext call %llu: no decoder, returning invalid context 0xFFFFFFFF",
         static_cast<unsigned long long>(n));
  }
  return 0xFFFFFFFFu;
}

void XmaDecoder::ReleaseContext(uint32_t guest_ptr) {
  const uint64_t n = g_xma_release.fetch_add(1, std::memory_order_relaxed) + 1;
#ifdef TW2_XMA_ON
  if (g_xma_setup_done.load(std::memory_order_acquire) &&
      tw2_audio_clock::IsInvalidXmaContext(guest_ptr)) {
    // Cached pre-Setup 0 / stub 0xFFFFFFFF must not reach the real
    // decoder (680 audit); nothing was allocated, nothing to release.
    static std::atomic<int> no_guard_cached{-1};
    if (!CachedSwitchFlag("TW2_XMA_NO_INVALID_CONTEXT_GUARD",
                          "tw2-xma-no-invalid-context-guard.txt",
                          no_guard_cached)) {
      const uint64_t bad =
          g_xma_invalid_context.fetch_add(1, std::memory_order_relaxed) + 1;
      if (tw2_audio_clock::ShouldLogXmaCall(bad)) {
        LOGI("[xma] ReleaseContext invalid context 0x%08X guarded (count %llu; "
             "escape tw2-xma-no-invalid-context-guard.txt)",
             guest_ptr, static_cast<unsigned long long>(bad));
      }
      return;
    }
  }
  if (g_xma_setup_done.load(std::memory_order_acquire)) {
    WaitForXmaReplay();  // work969: never overtake captured writes
    if (g_xma_decoder.load(std::memory_order_acquire) == nullptr) {
      g_xma_invalid_context.fetch_add(1, std::memory_order_relaxed);
      return;  // nothing allocated by a null decoder, nothing to free
    }
    Tw2XmaReleaseReal(g_xma_decoder.load(std::memory_order_acquire),
                      guest_ptr);
    return;
  }
#endif
  if (tw2_audio_clock::ShouldLogXmaCall(n)) {
    LOGI("[xma] ReleaseContext call %llu guest_ptr 0x%08X (no-op)",
         static_cast<unsigned long long>(n), guest_ptr);
  }
}

// False = not blocked (the fake/base context behaviour upstream), so a
// caller polling for the context lock proceeds at once. It does not
// mean any samples were decoded: with no decoder, none ever are, and a
// guest waiting on output-ring progress in its own context memory
// would spin there, which the pump stuck line is there to name.
bool XmaDecoder::BlockOnContext(uint32_t guest_ptr, bool poll) {
  const uint64_t n = g_xma_block.fetch_add(1, std::memory_order_relaxed) + 1;
#ifdef TW2_XMA_ON
  if (g_xma_setup_done.load(std::memory_order_acquire) &&
      tw2_audio_clock::IsInvalidXmaContext(guest_ptr)) {
    // Same cached-bogus-pointer shape as ReleaseContext: no context =
    // not blocked (pre-Setup stub semantics), never forward 0/0xFFFFFFFF.
    static std::atomic<int> no_guard_cached{-1};
    if (!CachedSwitchFlag("TW2_XMA_NO_INVALID_CONTEXT_GUARD",
                          "tw2-xma-no-invalid-context-guard.txt",
                          no_guard_cached)) {
      const uint64_t bad =
          g_xma_invalid_context.fetch_add(1, std::memory_order_relaxed) + 1;
      if (tw2_audio_clock::ShouldLogXmaCall(bad)) {
        LOGI("[xma] BlockOnContext invalid context 0x%08X guarded, not "
             "blocked (count %llu; escape "
             "tw2-xma-no-invalid-context-guard.txt)",
             guest_ptr, static_cast<unsigned long long>(bad));
      }
      return false;
    }
  }
  if (g_xma_setup_done.load(std::memory_order_acquire)) {
    WaitForXmaReplay();  // work969: never overtake captured writes
    if (g_xma_decoder.load(std::memory_order_acquire) == nullptr) {
      g_xma_invalid_context.fetch_add(1, std::memory_order_relaxed);
      return false;  // no decoder = not blocked, stub semantics
    }
    const bool blocked = Tw2XmaBlockReal(
        g_xma_decoder.load(std::memory_order_acquire), guest_ptr, poll);
    if (blocked) {
      g_xma_block_true.fetch_add(1, std::memory_order_relaxed);
    }
    return blocked;
  }
#endif
  if (tw2_audio_clock::ShouldLogXmaCall(n)) {
    LOGI("[xma] BlockOnContext call %llu guest_ptr 0x%08X poll %d: not blocked",
         static_cast<unsigned long long>(n), guest_ptr, poll ? 1 : 0);
  }
  return false;
}

void XmaDecoder::WriteRegister(uint32_t addr, uint32_t value) {
  const uint64_t n =
      g_xma_write_register.fetch_add(1, std::memory_order_relaxed) + 1;
#ifdef TW2_XMA_ON
  if (g_xma_setup_done.load(std::memory_order_acquire) &&
      !g_xma_replaying.load(std::memory_order_acquire)) {
    if (g_xma_decoder.load(std::memory_order_acquire) == nullptr) {
      // Capturing would queue for a replay that already finished;
      // drop + count instead of forwarding nullptr or losing it silently.
      g_xma_invalid_context.fetch_add(1, std::memory_order_relaxed);
      g_xma_write_dropped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    Tw2XmaWriteRegisterReal(g_xma_decoder.load(std::memory_order_acquire),
                            addr, value);
    return;
  }
  if (XmaEnabledByFlag()) {
    // Before Setup (or during replay): capture for ordered replay
    // instead of dropping/overtaking the kick/clear/lock. Recheck
    // under the mutex: replay may have finished between the fast-path
    // check and the lock, in which case forward in order now.
    {
      std::lock_guard<std::mutex> lock(g_xma_pending_mutex);
      if (!(g_xma_setup_done.load(std::memory_order_relaxed) &&
            !g_xma_replaying.load(std::memory_order_relaxed))) {
        g_xma_write_before_setup.fetch_add(1, std::memory_order_relaxed);
        if (g_xma_pending_count < kMaxPendingXmaWrites) {
          g_xma_pending[g_xma_pending_count++] = {addr, value};
        } else {
          g_xma_write_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        if (tw2_audio_clock::ShouldLogXmaCall(n)) {
          LOGI("[xma] WriteRegister call %llu addr 0x%08X value 0x%08X "
               "(before Setup/replay, captured for ordered replay)",
               static_cast<unsigned long long>(n), addr, value);
        }
        return;
      }
    }
    if (g_xma_decoder.load(std::memory_order_acquire) == nullptr) {
      g_xma_invalid_context.fetch_add(1, std::memory_order_relaxed);
      g_xma_write_dropped.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    Tw2XmaWriteRegisterReal(g_xma_decoder.load(std::memory_order_acquire),
                            addr, value);
    return;
  }
#endif
  if (tw2_audio_clock::ShouldLogXmaCall(n)) {
    LOGI("[xma] WriteRegister call %llu addr 0x%08X value 0x%08X (dropped)",
         static_cast<unsigned long long>(n), addr, value);
  }
}

// Declared opaque: the vendored headers do not carry this enum, the archive's
// build does. Enumerators are never used here, only the count is answered.
enum XmaDiag : int;

int XmaDiagCount(XmaDiag kind) {
  (void)kind;
  return 0;
}

}  // namespace rex::audio
