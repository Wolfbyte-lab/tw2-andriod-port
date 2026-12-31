// tw2de (2026-12-29, audio output slice): AAudio output device.
// See tw2_audio_output.h for the thread contract. In one line: the pump
// thread owns the stream lifecycle, SubmitFrame produces into a lock-free
// ring without ever blocking, the AAudio callback consumes without ever
// locking/logging/allocating, and any failure degrades to the existing
// silent virtual clock instead of stalling the guest.
//
// libaaudio is dlopen'd, not linked: AAudio needs API 26+, and a DT_NEEDED
// on libaaudio.so would stop the whole port library loading on older
// Android. dlopen failure is just "no output device", i.e. today's
// behaviour. Types/enums come from the NDK header when present so the
// constants cannot drift from the platform's; only function symbols are
// resolved at runtime.
#include "tw2_audio_output.h"

#include <android/log.h>
#include <dlfcn.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <semaphore>

#include "tw2_audio_clock.h"
#include "tw2_log.h"

extern "C" bool TW2_FlagFileRead(const char* name, char* buf, unsigned long cap);
extern "C" bool TW2_FlagFilePresent(const char* name);

#if __has_include(<aaudio/AAudio.h>)
#include <aaudio/AAudio.h>
#define TW2_HAVE_AAUDIO_HEADER 1
#else
// Minimal fallback declarations (values from aaudio/AAudio.h). Only used
// if the NDK header is absent; verify against the header before relying
// on this path, a wrong format constant would mean noise, not silence.
#define TW2_HAVE_AAUDIO_HEADER 0
typedef struct AAudioStreamStruct AAudioStream;
typedef struct AAudioStreamBuilderStruct AAudioStreamBuilder;
typedef int32_t aaudio_result_t;
typedef int32_t aaudio_direction_t;
typedef int32_t aaudio_sharing_mode_t;
typedef int32_t aaudio_performance_mode_t;
typedef int32_t aaudio_format_t;
typedef int32_t aaudio_data_callback_result_t;
enum {
  AAUDIO_OK = 0,
  AAUDIO_DIRECTION_OUTPUT = 0,
  AAUDIO_SHARING_MODE_SHARED = 1,
  AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12,
  AAUDIO_FORMAT_PCM_FLOAT = 2,
  AAUDIO_CALLBACK_RESULT_CONTINUE = 0,
  AAUDIO_CALLBACK_RESULT_STOP = 1,  // work1030c stale-callback guard
};
#endif

#define LOG_TAG "Witcher2Audio"
#define LOGI(...) TW2_LOG(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace tw2_audio_output {
namespace {

// Ring: 8192 stereo frames = 170 ms of headroom for bursts/stalls.
// Pacing target is much lower (1024 frames = 21 ms) so steady-state
// latency stays small; the extra capacity only absorbs jitter.
constexpr uint64_t kRingFrames = 8192;
constexpr uint64_t kRingMask = kRingFrames - 1;
constexpr uint64_t kTargetOccupancy = 1024;
// work953: live pacing target, raised to cover a whole device
// callback when burst/observed callback frames exceed the fixed
// target (DecidePacingTargetFrames). Pump thread sets it from the
// burst at (re)start; the data callback only ever raises it.
std::atomic<uint64_t> g_pacing_target{kTargetOccupancy};
// Pump never waits longer than this for ring space in one round, and
// gives up on device pacing entirely if nothing is consumed for the
// watchdog window (disconnect, route change, wedged HAL; threshold
// work1031c DecideNoConsumptionThresholdMs - 500 ms steady, 2000 ms
// until first consumption on a just-started stream). The guest
// clock then falls back to the virtual wall-clock schedule.
constexpr int64_t kCreditWaitMaxMs = 50;

float g_ring[kRingFrames][2];
std::atomic<uint64_t> g_ring_tail{0};  // producer (SubmitGuestFrame)
std::atomic<uint64_t> g_ring_head{0};  // consumer (AAudio callback)
std::mutex g_producer_mutex;           // serialises producers; try-lock only

std::atomic<bool> g_active{false};
// work1039c: generation-packed error pending (see
// DecideErrorPublish); a plain bool let a mid-flight error
// callback disable the reopen that replaced its stream.
std::atomic<uint64_t> g_error_state{0};
std::atomic<bool> g_start_tried{false};
std::atomic<bool> g_pacing_disabled{false};
// Bounded restart (677 audit): attempts + last failure/disable time.
// Pump thread only writes these; atomics only for cheap reads.
std::atomic<int> g_restart_attempts{0};
// work1020c: census dev_restarts read g_restart_attempts, which
// StopAndDisable resets after a >=60 s stream (fresh budget), so
// the census could read restarts 0 in the gap after a long-lived
// stream died - a restart history erased exactly when it matters.
// Total reopen attempts never reset; attempts stays the budget.
std::atomic<uint64_t> g_restart_total{0};
std::atomic<int64_t> g_last_failure_ms{0};
std::atomic<bool> g_restart_gave_up_said{false};

std::atomic<uint64_t> g_submitted{0};
std::atomic<uint64_t> g_dropped{0};
std::atomic<uint64_t> g_consumed{0};
std::atomic<uint64_t> g_underrun{0};
std::atomic<uint64_t> g_credit_timeouts{0};
std::atomic<uint64_t> g_nonfinite{0};
std::atomic<uint64_t> g_clipped{0};
std::atomic<bool> g_hard_clamp{false};
std::atomic<int64_t> g_active_since_ms{0};
std::atomic<uint32_t> g_peak_bits{0};  // float bits of max |sample|
// work736 census: per-channel peak over the heartbeat window (producer
// thread only). The heartbeat ch-peak was one frame's values, so a
// silent heartbeat frame could hide audible audio and vice versa;
// window peaks split "mixer submits silence" from "AAudio route".
// work819: atomic bits, not plain floats. SubmitGuestFrame's producer
// mutex is try-lock (a contended second producer is contemplated), but
// the window update/reset ran outside it, so two producers raced these.
std::atomic<uint32_t> g_window_channel_peak_bits[kGuestChannels] = {};
// work1002 ADX PCM counters (work996): classify every scanned
// guest frame by its PRE-GAIN channel peak. Downmix peak alone
// could not split "mixer submits silence" from "panel gain low"
// and reset on the stats heartbeat; these totals never reset, so
// one census line says whether ADX PCM ever reached SubmitFrame.
// A few relaxed atomics per quantum (187.5/s), producer thread.
std::atomic<uint64_t> g_pcm_scanned{0};
std::atomic<uint64_t> g_pcm_silent{0};
std::atomic<uint64_t> g_pcm_faint{0};
std::atomic<uint64_t> g_pcm_audible{0};
std::atomic<int64_t> g_pcm_first_audible_ms{0};
std::atomic<int64_t> g_pcm_last_audible_ms{0};
std::atomic<uint32_t> g_pcm_peak_bits{0};
// work1008: RMS + never-reset post-gain peak (g_peak_bits is
// exchanged/reset by the ~10 s heartbeat GetStats, so the census
// "peak" window was ambiguous; this one only grows).
std::atomic<uint64_t> g_pcm_rms_audible{0};
// work1017b: per-channel audible counts, DC frames, dropped split
// (see Audio996PcmCensus). Producer thread, relaxed atomics.
std::atomic<uint64_t> g_pcm_ch_audible[kGuestChannels] = {};
std::atomic<uint64_t> g_pcm_dc_frames{0};
std::atomic<uint32_t> g_pcm_dc_max_bits{0};
std::atomic<uint64_t> g_dropped_inactive{0};
std::atomic<uint64_t> g_dropped_trylock{0};
std::atomic<uint64_t> g_dropped_overrun{0};
std::atomic<uint64_t> g_dropped_null{0};  // work1021c, see census
// work1017b AAudio presentation snapshot, written only on the pump
// thread (WaitForCredit), read by the census. -1 = unavailable.
std::atomic<int64_t> g_dev_state{-1};
std::atomic<int64_t> g_dev_xrun{-1};
std::atomic<int64_t> g_dev_frames_read{-1};
std::atomic<int64_t> g_dev_ts_frame{-1};
std::atomic<int64_t> g_dev_ts_result{-1};
std::atomic<int64_t> g_dev_snap_ms{0};
// work1020c: the presentation snapshot is per-stream, but nothing
// reset it across stop/restart: WaitForCredit's null-stream branch
// cleared only dev_state and still stamped snap_ms fresh, so the
// census read the dead stream's frames_read/ts_frame/xrun with a
// ~0 snap-age while inactive, and a restarted stream inherited
// them until the next 1 Hz snapshot - a dead route could read as
// presenting, the split the snapshot exists to make. Reset every
// field to unavailable (-1, snap-age -1) at each stream epoch
// boundary; last_error is deliberately kept (it names why the
// previous stream died) and is overwritten by the next failure.
void ResetDevSnapshot() {
  g_dev_state.store(-1, std::memory_order_relaxed);
  g_dev_xrun.store(-1, std::memory_order_relaxed);
  g_dev_frames_read.store(-1, std::memory_order_relaxed);
  g_dev_ts_frame.store(-1, std::memory_order_relaxed);
  g_dev_ts_result.store(-1, std::memory_order_relaxed);
  g_dev_snap_ms.store(0, std::memory_order_relaxed);
}
std::atomic<uint32_t> g_pcm_rms_max_bits{0};
std::atomic<uint32_t> g_post_peak_max_bits{0};
void NoteMaxBits(std::atomic<uint32_t>& slot, float v) {
  uint32_t cur = slot.load(std::memory_order_relaxed);
  while (std::bit_cast<float>(cur) < v &&
         !slot.compare_exchange_weak(cur, std::bit_cast<uint32_t>(v),
                                     std::memory_order_relaxed)) {
  }
}

void WindowPeakNote(int channel, float peak) {
  const uint32_t want = std::bit_cast<uint32_t>(peak);
  uint32_t cur =
      g_window_channel_peak_bits[channel].load(std::memory_order_relaxed);
  while (std::bit_cast<float>(cur) < peak &&
         !g_window_channel_peak_bits[channel].compare_exchange_weak(
             cur, want, std::memory_order_relaxed)) {
  }
}
float WindowPeakTake(int channel) {
  return std::bit_cast<float>(g_window_channel_peak_bits[channel].exchange(
      0, std::memory_order_relaxed));
}
std::atomic<int64_t> g_last_consumed_ms{0};
std::atomic<uint32_t> g_master_gain_bits{0x3F19999Au};  // 0.6f default
std::atomic<uint32_t> g_applied_gain_bits{0x3F19999Au};  // ramped toward it
// work1040c: no separate last-error atomic; the code rides in
// g_error_state's packed value (see PackErrorState), so pending
// and code publish in one CAS or neither.
std::atomic<uint64_t> g_bad_callbacks{0};  // null/<=0-frame data callbacks
// work1030c stale-callback guard (see DecideStaleAaudioCallback):
// one token per stream generation, passed as callback user_data.
// Tokens live in static storage (a late callback can never
// dangle); the ring of 16 means a callback delayed across 16
// restarts could read a reused token's new generation and pass
// -- restarts back off >=2 s, so that is a >32 s in-flight
// callback, named here rather than solved with allocation in
// the callback path. Generation is atomic so token reuse is
// not a data race against a still-running stale callback.
struct CallbackToken {
  std::atomic<uint64_t> generation{0};
};
CallbackToken g_callback_tokens[16];
std::atomic<uint64_t> g_current_generation{0};  // 0 = no live stream
std::atomic<bool> g_stale_guard_enabled{true};
std::atomic<uint64_t> g_stale_data_callbacks{0};
std::atomic<uint64_t> g_stale_error_callbacks{0};
// work1038d: AAudio callback-output content census (see
// Audio996PcmCensus::cb_*). Written only in DataCallback with
// relaxed atomics; no lock/log/alloc added to the RT callback.
std::atomic<uint64_t> g_cb_callbacks{0};
std::atomic<uint64_t> g_cb_audible{0};
std::atomic<uint64_t> g_cb_silent{0};
std::atomic<uint32_t> g_cb_peak_bits{0};
std::atomic<int64_t> g_cb_last_audible_ms{0};
// work1039c mid-flight stale publishes refused (see clock header).
std::atomic<uint64_t> g_stale_mid_data_callbacks{0};
std::atomic<uint64_t> g_stale_mid_error_callbacks{0};
// work1040c pre-activation error publishes landed (see census).
std::atomic<uint64_t> g_early_error_callbacks{0};
// work1032c lifecycle timing (see DecideLifecycleStall): pump
// thread writes, census reads; never reset.
std::atomic<uint64_t> g_lifecycle_stalls{0};
std::atomic<int64_t> g_lifecycle_max_ms{0};
std::atomic<int64_t> g_lifecycle_last_ms{0};
// work1033c dev-snapshot getter timing (DecideHostCallStall).
std::atomic<uint64_t> g_snapshot_stalls{0};
std::atomic<int64_t> g_snapshot_max_ms{0};
// work1034c deferred submit heartbeat (DecideSubmitLogHeartbeat):
// producer snapshots, pump drains in WaitForCredit between
// rounds. Fields written before the release-store of pending;
// drain acquire-exchanges pending first, then reads fields.
std::atomic<bool> g_submit_log_pending{false};
std::atomic<uint64_t> g_submit_log_n{0};
std::atomic<uint64_t> g_submit_log_submitted{0};
std::atomic<uint64_t> g_submit_log_dropped{0};
std::atomic<uint64_t> g_submit_log_consumed{0};
std::atomic<uint64_t> g_submit_log_underrun{0};
std::atomic<uint64_t> g_submit_log_occupancy{0};
std::atomic<uint64_t> g_submit_log_timeouts{0};
std::atomic<uint64_t> g_submit_log_nonfinite{0};
std::atomic<uint64_t> g_submit_log_clipped{0};
std::atomic<uint32_t> g_submit_log_peak_bits{0};
std::atomic<uint32_t> g_submit_log_ch_peak_bits[kGuestChannels] = {};
std::atomic<uint32_t> g_submit_log_window_peak_bits[kGuestChannels] = {};
std::atomic<uint64_t> g_submit_log_stalls{0};
std::atomic<int64_t> g_submit_log_max_ms{0};
std::atomic<uint64_t> g_submit_log_coalesced{0};
// work1034c primed submit-path escape flags (-1 unread). Start()
// primes on the pump thread so the first mixer callback does no
// flag-mutex/FUSE read; lazy prime keeps the exact old values if
// a submit somehow precedes Start().
std::atomic<int> g_no_ramp_cached{-1};
std::atomic<int> g_no_black_census_cached{-1};
bool EnvFlagOnLocal(const char* name) {
  const char* env = std::getenv(name);
  return env != nullptr &&
         (env[0] == '1' || env[0] == 'y' || env[0] == 'Y' ||
          env[0] == 't' || env[0] == 'T');
}
void PrimeSubmitFlags() {
  if (g_no_ramp_cached.load(std::memory_order_relaxed) < 0) {
    g_no_ramp_cached.store(
        (EnvFlagOnLocal("TW2_AUDIO_NO_VOLUME_RAMP") ||
         TW2_FlagFilePresent("tw2-audio-no-volume-ramp.txt"))
            ? 1
            : 0,
        std::memory_order_relaxed);
  }
  if (g_no_black_census_cached.load(std::memory_order_relaxed) < 0) {
    g_no_black_census_cached.store(
        TW2_FlagFilePresent("tw2-audio-no-black-census.txt") ? 1 : 0,
        std::memory_order_relaxed);
  }
}
uint64_t CallbackGeneration(void* user_data) {
  return user_data != nullptr
             ? static_cast<CallbackToken*>(user_data)
                   ->generation.load(std::memory_order_acquire)
             : 0;
}
bool IsStaleCallback(void* user_data) {
  return tw2_audio_clock::DecideStaleAaudioCallback(
      CallbackGeneration(user_data),
      g_current_generation.load(std::memory_order_acquire),
      g_stale_guard_enabled.load(std::memory_order_relaxed));
}
// work1039c: publish error-pending for `generation` only while
// it is still the packed and current generation (CAS loop; a
// reopen's packed value makes a preempted publish fail and then
// refuse). Returns whether pending now names this generation.
// work1040c: `code` publishes in the same CAS (first code for
// an already-pending generation wins); keep_existing_code is
// the watchdog leg, which has no AAudio code of its own and
// must not erase the disconnect code that preceded it.
bool PublishErrorPending(uint64_t generation, int32_t code,
                         bool keep_existing_code = false) {
  const bool guard =
      g_stale_guard_enabled.load(std::memory_order_relaxed);
  uint64_t packed = g_error_state.load(std::memory_order_acquire);
  for (;;) {
    if (!tw2_audio_clock::DecideErrorPublish(
            tw2_audio_clock::ErrorStateGeneration(packed), generation,
            g_current_generation.load(std::memory_order_acquire),
            guard)) {
      return false;
    }
    if (guard && tw2_audio_clock::ErrorStatePending(packed) &&
        tw2_audio_clock::ErrorStateGeneration(packed) == generation) {
      return true;  // first code wins (see PackErrorState)
    }
    const int32_t want_code =
        keep_existing_code &&
                tw2_audio_clock::ErrorStateGeneration(packed) ==
                    generation
            ? tw2_audio_clock::ErrorStateCode(packed)
            : code;
    const uint64_t want =
        tw2_audio_clock::PackErrorState(generation, true, want_code);
    if (packed == want) return true;
    if (g_error_state.compare_exchange_weak(
            packed, want, std::memory_order_acq_rel)) {
      return true;
    }
  }
}
// work1040c: failure with no live generation (dlopen/builder/
// open/negotiate/start): retire pending, keep the code for the
// census exactly as the old separate atomic did.
void StoreFailureCode(int32_t code) {
  g_error_state.store(
      tw2_audio_clock::PackErrorState(0, false, code),
      std::memory_order_release);
}
int32_t LastErrorCode() {
  return tw2_audio_clock::ErrorStateCode(
      g_error_state.load(std::memory_order_acquire));
}
bool ErrorPendingNow() {
  return tw2_audio_clock::DecideErrorPending(
      g_error_state.load(std::memory_order_acquire),
      g_current_generation.load(std::memory_order_acquire),
      g_stale_guard_enabled.load(std::memory_order_relaxed));
}

// Wakeup for the pump's credit wait. The permit guard keeps release()
// inside the semaphore's max even if callbacks fire with no waiter.
std::counting_semaphore<64> g_credit_sem{0};
std::atomic<int> g_credit_permits{0};
// work918: landed-submit count at the previous WaitForCredit call.
// Pump thread only (Start/Stop/WaitForCredit all run there); the
// producer side only increments the atomic g_submitted it reads.
uint64_t g_credit_last_submitted = 0;
// work1031c: consumed total snapshotted at StartOnce entry (pump
// thread only, like g_credit_last_submitted) so WaitForCredit can
// tell "no callback yet on this stream" (start grace) from "was
// consuming, now wedged" (steady threshold). Snapshot before open,
// so a callback racing requestStart still counts as this stream's
// first consumption. g_first_consumption_seen latches the one
// log line pricing a slow start; reset at every StartOnce entry.
uint64_t g_consumed_at_start = 0;
bool g_first_consumption_seen = true;

void WakePump() {
  if (g_credit_permits.fetch_add(1, std::memory_order_relaxed) < 64) {
    g_credit_sem.release();
  } else {
    g_credit_permits.fetch_sub(1, std::memory_order_relaxed);
  }
}

int64_t SteadyNowMs() {
  return int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now().time_since_epoch())
                     .count());
}

// work1032c: record one lifecycle call's pump-thread cost; log
// only a stall (>=50 ms, ~9 quanta of guest clock), so a healthy
// route adds no lines. Pump thread only, never a callback.
void NoteLifecycle(const char* kind, int64_t started_ms) {
  const int64_t duration_ms = SteadyNowMs() - started_ms;
  g_lifecycle_last_ms.store(duration_ms, std::memory_order_relaxed);
  int64_t cur = g_lifecycle_max_ms.load(std::memory_order_relaxed);
  while (cur < duration_ms &&
         !g_lifecycle_max_ms.compare_exchange_weak(
             cur, duration_ms, std::memory_order_relaxed)) {
  }
  if (tw2_audio_clock::DecideLifecycleStall(duration_ms)) {
    g_lifecycle_stalls.fetch_add(1, std::memory_order_relaxed);
    LOGI("[audio-out] lifecycle %s took %lld ms on the pump/clock "
         "thread (~%lld guest quanta with no mixer callback; "
         "work1032c, census lifecycle1032)",
         kind, static_cast<long long>(duration_ms),
         static_cast<long long>(duration_ms * 1000 /
                                (tw2_audio_clock::kQuantumNs / 1000)));
  }
}

void NotePeak(float v) {
  uint32_t want = std::bit_cast<uint32_t>(v);
  uint32_t cur = g_peak_bits.load(std::memory_order_relaxed);
  while (std::bit_cast<float>(cur) < v &&
         !g_peak_bits.compare_exchange_weak(cur, want,
                                            std::memory_order_relaxed)) {
  }
}

// ---- dlopen'd AAudio -------------------------------------------------------
struct Api {
  aaudio_result_t (*createStreamBuilder)(AAudioStreamBuilder**);
  void (*deleteStreamBuilder)(AAudioStreamBuilder*);
  void (*builder_setDirection)(AAudioStreamBuilder*, aaudio_direction_t);
  void (*builder_setSharingMode)(AAudioStreamBuilder*, aaudio_sharing_mode_t);
  void (*builder_setPerformanceMode)(AAudioStreamBuilder*,
                                     aaudio_performance_mode_t);
  void (*builder_setSampleRate)(AAudioStreamBuilder*, int32_t);
  void (*builder_setChannelCount)(AAudioStreamBuilder*, int32_t);
  void (*builder_setFormat)(AAudioStreamBuilder*, aaudio_format_t);
  void (*builder_setBufferCapacityInFrames)(AAudioStreamBuilder*, int32_t);
  void (*builder_setFramesPerDataCallback)(AAudioStreamBuilder*, int32_t);
  void (*builder_setDataCallback)(AAudioStreamBuilder*,
                                  aaudio_data_callback_result_t (*)(
                                      AAudioStream*, void*, void*, int32_t),
                                  void*);
  void (*builder_setErrorCallback)(AAudioStreamBuilder*,
                                   void (*)(AAudioStream*, void*,
                                            aaudio_result_t),
                                   void*);
  aaudio_result_t (*builder_openStream)(AAudioStreamBuilder*, AAudioStream**);
  aaudio_result_t (*stream_requestStart)(AAudioStream*);
  aaudio_result_t (*stream_requestStop)(AAudioStream*);
  aaudio_result_t (*stream_close)(AAudioStream*);
  int32_t (*stream_getSampleRate)(AAudioStream*);
  int32_t (*stream_getChannelCount)(AAudioStream*);
  aaudio_format_t (*stream_getFormat)(AAudioStream*);
  int32_t (*stream_getFramesPerBurst)(AAudioStream*);
  int32_t (*stream_setBufferSizeInFrames)(AAudioStream*, int32_t);
  int32_t (*stream_getBufferSizeInFrames)(AAudioStream*);
  int32_t (*stream_getXRunCount)(AAudioStream*);  // optional
  // work1017b optional presentation proof (see census fields).
  aaudio_result_t (*stream_getTimestamp)(AAudioStream*, int32_t,
                                         int64_t*, int64_t*);
  int64_t (*stream_getFramesRead)(AAudioStream*);
  int32_t (*stream_getState)(AAudioStream*);
  const char* (*convertResultToText)(aaudio_result_t);  // optional
  void (*builder_setUsage)(AAudioStreamBuilder*, int32_t);       // optional, API 28+
  void (*builder_setContentType)(AAudioStreamBuilder*, int32_t); // optional, API 28+
};

Api g_api{};
AAudioStream* g_stream = nullptr;  // pump thread only

template <typename Fn>
bool Resolve(void* lib, const char* name, Fn* out, bool required) {
  *out = reinterpret_cast<Fn>(::dlsym(lib, name));
  if (*out == nullptr && required) {
    LOGI("[audio-out] libaaudio missing %s; output disabled, virtual clock",
         name);
    return false;
  }
  return true;
}

bool LoadApi() {
  void* lib = ::dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);
  if (lib == nullptr) {
    LOGI("[audio-out] dlopen libaaudio.so failed (%s); virtual clock",
         ::dlerror() != nullptr ? ::dlerror() : "?");
    return false;
  }
  bool ok = true;
  ok &= Resolve(lib, "AAudio_createStreamBuilder", &g_api.createStreamBuilder, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_delete", &g_api.deleteStreamBuilder, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setDirection", &g_api.builder_setDirection, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setSharingMode", &g_api.builder_setSharingMode, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setPerformanceMode", &g_api.builder_setPerformanceMode, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setSampleRate", &g_api.builder_setSampleRate, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setChannelCount", &g_api.builder_setChannelCount, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setFormat", &g_api.builder_setFormat, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setBufferCapacityInFrames", &g_api.builder_setBufferCapacityInFrames, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setFramesPerDataCallback", &g_api.builder_setFramesPerDataCallback, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setDataCallback", &g_api.builder_setDataCallback, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_setErrorCallback", &g_api.builder_setErrorCallback, true);
  ok &= Resolve(lib, "AAudioStreamBuilder_openStream", &g_api.builder_openStream, true);
  ok &= Resolve(lib, "AAudioStream_requestStart", &g_api.stream_requestStart, true);
  ok &= Resolve(lib, "AAudioStream_requestStop", &g_api.stream_requestStop, true);
  ok &= Resolve(lib, "AAudioStream_close", &g_api.stream_close, true);
  ok &= Resolve(lib, "AAudioStream_getSampleRate", &g_api.stream_getSampleRate, true);
  ok &= Resolve(lib, "AAudioStream_getChannelCount", &g_api.stream_getChannelCount, true);
  ok &= Resolve(lib, "AAudioStream_getFormat", &g_api.stream_getFormat, true);
  ok &= Resolve(lib, "AAudioStream_getFramesPerBurst", &g_api.stream_getFramesPerBurst, true);
  ok &= Resolve(lib, "AAudioStream_setBufferSizeInFrames", &g_api.stream_setBufferSizeInFrames, true);
  ok &= Resolve(lib, "AAudioStream_getBufferSizeInFrames", &g_api.stream_getBufferSizeInFrames, true);
  Resolve(lib, "AAudioStream_getXRunCount", &g_api.stream_getXRunCount, false);
  Resolve(lib, "AAudioStream_getTimestamp", &g_api.stream_getTimestamp, false);
  Resolve(lib, "AAudioStream_getFramesRead", &g_api.stream_getFramesRead, false);
  Resolve(lib, "AAudioStream_getState", &g_api.stream_getState, false);
  Resolve(lib, "AAudio_convertResultToText", &g_api.convertResultToText, false);
  Resolve(lib, "AAudioStreamBuilder_setUsage", &g_api.builder_setUsage, false);
  Resolve(lib, "AAudioStreamBuilder_setContentType", &g_api.builder_setContentType, false);
  return ok;
}

const char* ResultText(aaudio_result_t r) {
  return g_api.convertResultToText != nullptr ? g_api.convertResultToText(r)
                                              : "?";
}

// AAudio data callback (consumer). No lock/alloc/log/guest call.
aaudio_data_callback_result_t DataCallback(AAudioStream* /*stream*/,
                                           void* user_data,
                                           void* audio_data,
                                           int32_t num_frames) {
  // work1030c: a data callback from a closed/superseded stream
  // must not consume the new stream's ring or refresh its
  // consumption watchdog (see DecideStaleAaudioCallback).
  if (IsStaleCallback(user_data)) {
    g_stale_data_callbacks.fetch_add(1, std::memory_order_relaxed);
    return AAUDIO_CALLBACK_RESULT_STOP;
  }
  // 682 audit: never trust the frame count/buffer (see
  // DecideDataCallbackFrames) - a negative count corrupted the consumed
  // total and masked the no-consumption watchdog.
  if (tw2_audio_clock::DecideDataCallbackFrames(num_frames,
                                                audio_data != nullptr) == 0) {
    g_bad_callbacks.fetch_add(1, std::memory_order_relaxed);
    WakePump();
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }
  // work953: framesPerDataCallback is a hint; if the HAL actually
  // takes more than the pacing target holds, raise the target so
  // the ring is paced to a whole callback (atomic store only, the
  // callback still never locks/logs/allocates).
  {
    const uint64_t want =
        tw2_audio_clock::DecidePacingTargetFrames(num_frames);
    if (want > g_pacing_target.load(std::memory_order_relaxed)) {
      g_pacing_target.store(want, std::memory_order_relaxed);
    }
  }
  float* out = static_cast<float*>(audio_data);
  const uint64_t tail = g_ring_tail.load(std::memory_order_acquire);
  uint64_t head = g_ring_head.load(std::memory_order_relaxed);
  const uint64_t entry_head = head;  // work1039c publish CAS base
  uint64_t underrun = 0;
  float cb_peak = 0.0f;  // work1038d: peak written to this buffer
  for (int32_t i = 0; i < num_frames; ++i) {
    if (head < tail) {
      out[2 * i] = g_ring[head & kRingMask][0];
      out[2 * i + 1] = g_ring[head & kRingMask][1];
      ++head;
    } else {
      out[2 * i] = 0.0f;
      out[2 * i + 1] = 0.0f;
      ++underrun;
    }
    const float al = std::fabs(out[2 * i]);
    const float ar = std::fabs(out[2 * i + 1]);
    const float a = al > ar ? al : ar;
    if (a > cb_peak) cb_peak = a;
  }
  // work1039c publish: recheck staleness and CAS head from the
  // entry snapshot before counting anything (see
  // DecideDataPublish). A refused publish leaves the ring frames
  // for the current stream and counts no consumed/underrun/cb.
  {
    const bool guard =
        g_stale_guard_enabled.load(std::memory_order_relaxed);
    uint64_t expected = entry_head;
    const bool publish = tw2_audio_clock::DecideDataPublish(
        IsStaleCallback(user_data), entry_head,
        g_ring_head.load(std::memory_order_acquire), guard);
    if (!publish ||
        (guard && !g_ring_head.compare_exchange_strong(
                      expected, head, std::memory_order_acq_rel))) {
      g_stale_mid_data_callbacks.fetch_add(1,
                                           std::memory_order_relaxed);
      WakePump();
      return AAUDIO_CALLBACK_RESULT_STOP;
    }
    if (!guard) {
      g_ring_head.store(head, std::memory_order_release);
    }
  }
  // work1038d tally: a few relaxed atomics per callback (~187/s
  // at 256 frames, less at larger bursts); the max-bits CAS only
  // contends when the peak actually grows. SteadyNowMs is already
  // called unconditionally below for g_last_consumed_ms.
  g_cb_callbacks.fetch_add(1, std::memory_order_relaxed);
  if (tw2_audio_clock::DecideCallbackAudible(cb_peak)) {
    g_cb_audible.fetch_add(1, std::memory_order_relaxed);
    g_cb_last_audible_ms.store(SteadyNowMs(),
                               std::memory_order_relaxed);
  } else {
    g_cb_silent.fetch_add(1, std::memory_order_relaxed);
  }
  NoteMaxBits(g_cb_peak_bits,
              tw2_audio_clock::CapPeakForStats(cb_peak));
  g_consumed.fetch_add(static_cast<uint64_t>(num_frames),
                       std::memory_order_relaxed);
  if (underrun != 0) {
    g_underrun.fetch_add(underrun, std::memory_order_relaxed);
  }
  g_last_consumed_ms.store(SteadyNowMs(), std::memory_order_relaxed);
  WakePump();
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

// AAudio error callback: record only. Closing/restarting from here is
// explicitly unsafe; the pump thread does it on its next round.
void ErrorCallback(AAudioStream* /*stream*/, void* user_data,
                   aaudio_result_t error) {
  // work1030c: a late error callback from a closed stream must
  // not disable the healthy reopen that replaced it (see
  // DecideStaleAaudioCallback).
  if (IsStaleCallback(user_data)) {
    g_stale_error_callbacks.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  // work1039c: generation-packed publish; a callback preempted
  // past a reopen is refused here instead of disabling the new
  // stream. work1040c: the code publishes in the same CAS, so
  // a refused (or preempted-then-refused) stale error cannot
  // overwrite the new stream's code either (680 audit:
  // disconnect vs invalid-state vs timeout). A publish landing
  // before activation is the early leg: the generation is now
  // published before openStream, so a disconnect in OPEN state
  // lands here instead of reading stale and being dropped.
  if (!PublishErrorPending(CallbackGeneration(user_data),
                           static_cast<int32_t>(error))) {
    g_stale_mid_error_callbacks.fetch_add(1,
                                          std::memory_order_relaxed);
    WakePump();
    return;
  }
  if (tw2_audio_clock::DecideEarlyErrorCallback(
          true, g_active.load(std::memory_order_acquire))) {
    g_early_error_callbacks.fetch_add(1,
                                      std::memory_order_relaxed);
  }
  WakePump();
}

float GuestSample(const uint8_t* base, int channel, int frame,
                  uint64_t* nonfinite) {
  uint32_t be = 0;
  std::memcpy(&be,
              base + (static_cast<size_t>(channel) * kFramesPerQuantum +
                      frame) *
                         sizeof(float),
              sizeof(be));
  const float v = std::bit_cast<float>(__builtin_bswap32(be));
  if (!std::isfinite(v)) {
    ++*nonfinite;
    return 0.0f;
  }
  return v;
}

bool StartOnce() {
  if (g_start_tried.exchange(true, std::memory_order_acq_rel)) {
    return g_active.load(std::memory_order_acquire);
  }
  ResetDevSnapshot();  // work1020c: new stream epoch (see above)
  // work1031c: first-consumption epoch for the start grace (see
  // g_consumed_at_start); a failed open re-snapshots next attempt.
  g_consumed_at_start = g_consumed.load(std::memory_order_relaxed);
  g_first_consumption_seen = false;
  LOGI("[audio-out] opening AAudio stream (pump thread, dlopen, header %d)",
       TW2_HAVE_AAUDIO_HEADER);
  if (!LoadApi()) {
    StoreFailureCode(-1);  // work1040c: no AAudio code
    return false;
  }
  AAudioStreamBuilder* builder = nullptr;
  aaudio_result_t r = g_api.createStreamBuilder(&builder);
  if (r != AAUDIO_OK || builder == nullptr) {
    LOGI("[audio-out] createStreamBuilder failed %d (%s); virtual clock", r,
         ResultText(r));
    StoreFailureCode(r);  // work1040c
    return false;
  }
  g_api.builder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
  g_api.builder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
  g_api.builder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  g_api.builder_setSampleRate(builder, kSampleRateHz);
  g_api.builder_setChannelCount(builder, 2);
  g_api.builder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
  g_api.builder_setBufferCapacityInFrames(builder, 4096);
  g_api.builder_setFramesPerDataCallback(builder, kFramesPerQuantum);
  // Opt-in only (680 audit): default usage/content stay exactly as
  // before (implicit media/music). If a device log ever shows consumed +
  // peak>0 but inaudible, tw2-audio-usage-game.txt is the zero-download
  // A/B for routing/volume-stream (AAUDIO_USAGE_GAME=14,
  // AAUDIO_CONTENT_TYPE_MUSIC=2; setters are API 28+, resolved optional).
  {
    const char* env = std::getenv("TW2_AUDIO_USAGE_GAME");
    const bool usage_game =
        (env != nullptr && (env[0] == '1' || env[0] == 'y' || env[0] == 'Y' ||
                            env[0] == 't' || env[0] == 'T')) ||
        TW2_FlagFilePresent("tw2-audio-usage-game.txt");
    if (usage_game) {
      if (g_api.builder_setUsage != nullptr &&
          g_api.builder_setContentType != nullptr) {
        g_api.builder_setUsage(builder, 14);
        g_api.builder_setContentType(builder, 2);
        LOGI("[audio-out] usage=game content=music (tw2-audio-usage-game.txt "
             "opt-in; default is implicit media/music)");
      } else {
        LOGI("[audio-out] tw2-audio-usage-game.txt set but setUsage/"
             "setContentType unavailable (API <28?); implicit usage kept");
      }
    }
  }
  // work1030c: claim this stream's generation token before the
  // callbacks are registered. Pump thread only (StartOnce),
  // statics need no lock. The escape is read here, never in a
  // callback. work1040c: publish the generation and arm the
  // packed error state HERE, before openStream -- not before
  // requestStart as work1030c/1039c had it. The data callback
  // only runs after requestStart (AAudio docs), but the error
  // callback fires on disconnect with no state restriction: a
  // route change between openStream and requestStart read as
  // stale (generation unpublished), was counted and dropped,
  // and StartOnce activated a disconnected stream that only
  // the 2 s start-grace watchdog retired. Arming early makes
  // that publish land (early1040 census); the pump then stops
  // the stream on its next round exactly as for a started one,
  // and every failure path below retires the generation.
  static size_t next_token_slot = 0;
  static uint64_t next_generation = 0;
  CallbackToken* token =
      &g_callback_tokens[next_token_slot++ % 16];
  const uint64_t generation = ++next_generation;
  token->generation.store(generation, std::memory_order_release);
  g_stale_guard_enabled.store(
      !TW2_FlagFilePresent("tw2-audio-no-stale-callback-guard.txt"),
      std::memory_order_relaxed);
  g_current_generation.store(generation, std::memory_order_release);
  g_error_state.store(
      tw2_audio_clock::PackErrorState(generation, false),
      std::memory_order_release);
  g_api.builder_setDataCallback(builder, &DataCallback, token);
  g_api.builder_setErrorCallback(builder, &ErrorCallback, token);
  r = g_api.builder_openStream(builder, &g_stream);
  g_api.deleteStreamBuilder(builder);
  if (r != AAUDIO_OK || g_stream == nullptr) {
    LOGI("[audio-out] openStream failed %d (%s); virtual clock", r,
         ResultText(r));
    g_current_generation.store(0, std::memory_order_release);
    StoreFailureCode(r);  // work1040c: retire gen, keep code
    g_stream = nullptr;
    return false;
  }
  // Refuse anything but exactly what we asked for: feeding 48 kHz float
  // stereo into a stream that negotiated something else is pitch-shifted
  // noise at best. Shared mode should honour the request (resampling in
  // the HAL); if it does not, silent virtual clock beats wrong sound.
  const int32_t rate = g_api.stream_getSampleRate(g_stream);
  const int32_t channels = g_api.stream_getChannelCount(g_stream);
  const aaudio_format_t format = g_api.stream_getFormat(g_stream);
  const int32_t burst = g_api.stream_getFramesPerBurst(g_stream);
  if (rate != kSampleRateHz || channels != 2 ||
      format != AAUDIO_FORMAT_PCM_FLOAT) {
    LOGI("[audio-out] stream negotiated rate %d ch %d format %d, want "
         "%d/2/float; closing, virtual clock",
         rate, channels, static_cast<int>(format), kSampleRateHz);
    // work1040c: generation was published before openStream;
    // retire it before closing so an in-flight error callback
    // for this stream reads stale, code kept for the census.
    g_current_generation.store(0, std::memory_order_release);
    StoreFailureCode(-1);  // negotiated shape
    g_api.stream_close(g_stream);
    g_stream = nullptr;
    return false;
  }
  // work953: never ask for more than the builder capacity (4096);
  // an over-capacity ask can only error or clamp, and the log then
  // named a buffer the stream never had.
  const int32_t want_buffer =
      burst > 2048 ? 4096 : (burst > 256 ? burst * 2 : 512);
  g_pacing_target.store(tw2_audio_clock::DecidePacingTargetFrames(burst),
                        std::memory_order_relaxed);
  const int32_t buffer = g_api.stream_setBufferSizeInFrames(g_stream, want_buffer);
  g_last_consumed_ms.store(SteadyNowMs(), std::memory_order_relaxed);
  // work1040c: generation published + error state armed before
  // openStream above; an early disconnect may already be
  // pending here. requestStart on it either fails (below) or
  // succeeds into a stream the pump stops next round on
  // ErrorPending -- never a silently dead active stream.
  r = g_api.stream_requestStart(g_stream);
  if (r != AAUDIO_OK) {
    LOGI("[audio-out] requestStart failed %d (%s); virtual clock", r,
         ResultText(r));
    g_current_generation.store(0, std::memory_order_release);
    StoreFailureCode(r);  // work1040c
    g_api.stream_close(g_stream);
    g_stream = nullptr;
    return false;
  }
  // work1040c: clear the code by CAS only while armed and not
  // pending (DecideClearErrorCode); a plain store here erased
  // an early error publish that landed during requestStart.
  {
    uint64_t packed = g_error_state.load(std::memory_order_acquire);
    while (tw2_audio_clock::DecideClearErrorCode(packed, generation) &&
           !g_error_state.compare_exchange_weak(
               packed,
               tw2_audio_clock::PackErrorState(generation, false),
               std::memory_order_acq_rel)) {
    }
  }
  g_active_since_ms.store(SteadyNowMs(), std::memory_order_relaxed);
  // work918: a (re)start is a new census/gain epoch. Before, the
  // pre-clip peak and per-channel window peaks survived a restart
  // until the next landed-submit heartbeat reset them, so the first
  // pump-stats/black-census lines after a route change could name
  // the previous session's audible peak for a now-silent mixer; and
  // the ramped applied gain kept its pre-stop value, so a live
  // volume change to 0 followed by a restart played the first
  // quanta ramping down from the old gain. Nothing is playing in
  // the restart gap, so snap applied to target exactly as
  // SetMasterGain does while inactive. The credit baseline resets
  // too, so a submit landed before the stop cannot make the first
  // post-restart round device-paced when nothing new landed.
  g_peak_bits.store(0, std::memory_order_relaxed);
  for (int c = 0; c < kGuestChannels; ++c) {
    g_window_channel_peak_bits[c].store(0, std::memory_order_relaxed);
  }
  g_applied_gain_bits.store(
      g_master_gain_bits.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  g_credit_last_submitted = g_submitted.load(std::memory_order_relaxed);
  // work953: consumption age runs from activation, not from before
  // requestStart, or a slow start makes the entry watchdog fire on
  // a stream whose first callback is merely late.
  g_last_consumed_ms.store(SteadyNowMs(), std::memory_order_relaxed);
  g_active.store(true, std::memory_order_release);
  LOGI("[audio-out] AAudio started: %d Hz stereo float, burst %d, buffer %d "
       "(asked %d), ring %llu frames, pace target %llu",
       rate, burst, buffer, want_buffer,
       static_cast<unsigned long long>(kRingFrames),
       static_cast<unsigned long long>(
           g_pacing_target.load(std::memory_order_relaxed)));
  return true;
}

}  // namespace

bool Start() {
  const int64_t started_ms = SteadyNowMs();  // work1032c
  PrimeSubmitFlags();  // work1034c: flag/FUSE reads off the mixer
  const bool ok = StartOnce();
  NoteLifecycle("start(open+requestStart)", started_ms);
  if (!ok) {
    g_last_failure_ms.store(SteadyNowMs(), std::memory_order_relaxed);
  }
  return ok;
}

bool MaybeRestart(bool no_restart_escape) {
  if (Active() || !g_start_tried.load(std::memory_order_acquire) ||
      ErrorPendingNow()) {  // work1039c generation-packed
    return Active();
  }
  const int attempts = g_restart_attempts.load(std::memory_order_relaxed);
  const int64_t since_failure =
      SteadyNowMs() - g_last_failure_ms.load(std::memory_order_relaxed);
  if (!tw2_audio_clock::DecideRecoveryRetry(attempts, since_failure,
                                            no_restart_escape)) {
    if (!no_restart_escape &&
        attempts >= tw2_audio_clock::kMaxRecoveryAttempts &&
        !g_restart_gave_up_said.exchange(true, std::memory_order_relaxed)) {
      // Truthful wording: DecideRecoveryRetry re-arms after 60 s even
      // past the budget, so this is a pause, not a session-long give-up.
      LOGI("[audio-out] restart budget exhausted (%d); silent virtual "
           "clock, one retry per minute from here (escape "
           "tw2-audio-no-restart.txt makes it permanent)",
           attempts);
    }
    return false;
  }
  g_restart_attempts.store(attempts + 1, std::memory_order_relaxed);
  g_restart_total.fetch_add(1, std::memory_order_relaxed);  // work1020c
  g_restart_gave_up_said.store(false, std::memory_order_relaxed);
  // Drain stale buffered audio: replaying seconds-old dialogue after a
  // route change is worse than a gap, and a full ring would make the
  // first paced rounds time out. Producer drops while inactive; a
  // producer already past its Active() check can only grow the tail,
  // so head <= tail is preserved.
  g_ring_head.store(g_ring_tail.load(std::memory_order_acquire),
                    std::memory_order_release);
  g_pacing_disabled.store(false, std::memory_order_release);
  StoreFailureCode(LastErrorCode());  // work1040c: pending off, code kept
  g_start_tried.store(false, std::memory_order_release);
  LOGI("[audio-out] reopening AAudio stream (restart %d/%d after %lld ms "
       "inactive; escape tw2-audio-no-restart.txt)",
       attempts + 1, tw2_audio_clock::kMaxRecoveryAttempts,
       static_cast<long long>(since_failure));
  return Start();
}

void StopAndDisable(const char* why) {
  // Inactive first: SubmitGuestFrame drops from here on, exactly the
  // pre-output behaviour, while the stream is torn down.
  const bool was_active = g_active.exchange(false, std::memory_order_acq_rel);
  g_pacing_disabled.store(true, std::memory_order_release);
  // work1040c: retire pending but keep the code in the packed
  // value; storing 0 here erased it before the log/census read
  // it (the old separate atomic survived this store).
  StoreFailureCode(LastErrorCode());
  // work1030c: retire the generation BEFORE requestStop/close,
  // so callbacks already in flight from this stream read stale
  // and cannot act on the next stream (see
  // DecideStaleAaudioCallback).
  g_current_generation.store(0, std::memory_order_release);
  if (g_stream != nullptr) {
    const int64_t started_ms = SteadyNowMs();  // work1032c
    g_api.stream_requestStop(g_stream);
    g_api.stream_close(g_stream);
    g_stream = nullptr;
    NoteLifecycle("stop(requestStop+close)", started_ms);
  }
  ResetDevSnapshot();  // work1020c: dead stream presents nothing
  if (was_active) {
    const int64_t now_ms = SteadyNowMs();
    // A stream up for a minute proved its route: fresh restart budget,
    // so failures spread over a session cannot exhaust recovery.
    if (tw2_audio_clock::DecideResetRecoveryAttempts(
            now_ms - g_active_since_ms.load(std::memory_order_relaxed))) {
      g_restart_attempts.store(0, std::memory_order_relaxed);
      g_restart_gave_up_said.store(false, std::memory_order_relaxed);
    }
    g_last_failure_ms.store(now_ms, std::memory_order_relaxed);
    const int32_t last_error = LastErrorCode();  // work1040c
    LOGI("[audio-out] output disabled (%s, last aaudio error %d %s); silent "
         "virtual clock until a bounded restart reopens it",
         why != nullptr ? why : "?", last_error,
         last_error != 0 ? ResultText(last_error) : "none");
  }
  WakePump();
}

bool Active() { return g_active.load(std::memory_order_acquire); }

bool ErrorPending() { return ErrorPendingNow(); }  // work1039c

void SetHardClamp(bool hard_clamp) {
  g_hard_clamp.store(hard_clamp, std::memory_order_relaxed);
  LOGI("[audio-out] downmix clip %s", hard_clamp ? "hard (escape)" : "soft knee 0.9");
}

uint64_t Occupancy() {
  return tw2_audio_clock::RingOccupancy(
      g_ring_tail.load(std::memory_order_acquire),
      g_ring_head.load(std::memory_order_acquire));
}

void SetMasterGain(float gain) {
  if (!(gain >= 0.0f)) gain = 0.0f;  // NaN/negative -> silence, never UB
  if (gain > 1.5f) gain = 1.5f;
  g_master_gain_bits.store(std::bit_cast<uint32_t>(gain),
                           std::memory_order_relaxed);
  // 681 audit: the ramped applied gain starts at the 0.6 default, so a
  // panel volume of 0 set before Start() still played the first ~30
  // quanta ramping 0.6 -> 0 (an audible blip at volume 0), and a loud
  // setting ramped up from the wrong place. While output is inactive
  // there is nothing to click, so snap applied to target; live changes
  // while active keep the 680 ramp exactly.
  const bool snap = !g_active.load(std::memory_order_acquire);
  if (snap) {
    g_applied_gain_bits.store(std::bit_cast<uint32_t>(gain),
                              std::memory_order_relaxed);
  }
  LOGI("[audio-out] master gain %.2f%s", gain,
       snap ? " (applied snapped: output inactive)" : " (ramping live)");
}

void SubmitGuestFrame(const uint8_t* guest_samples) {
  if (guest_samples == nullptr) {
    // work1021c: null is not inactive (see dropped_null); a
    // null-submit mixer while AAudio was up read as a dead
    // route in the dropped split.
    g_dropped.fetch_add(1, std::memory_order_relaxed);
    g_dropped_null.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  // work1019b: an inactive output no longer returns before the
  // PCM scan below. The caller gated on Active() and this
  // function did too, so while AAudio was down (start failure,
  // restart gap, virtual mode) scanned/silent/audible froze at
  // zero and dropped-inactive could never count -- a dead route
  // read exactly like a dead mixer in the census, the split the
  // census exists to make. Scan/downmix first (read-only guest
  // memory, the same pointer the active path reads), then drop
  // inactive before the producer lock; nothing is queued, the
  // guest clock and ring are untouched.
  // Downmix on the stack first (no lock held while reading guest memory).
  // L = FL + 0.707*C + 0.707*SL + 0.25*LFE, mirrored for R, master 0.6,
  // soft-clipped above 0.9 (escape tw2-audio-hard-clamp.txt). Peak and
  // clipped counts are PRE-clip, so the log names clipping demand the
  // old post-clamp peak (capped at 1.0) hid.
  const bool hard_clamp = g_hard_clamp.load(std::memory_order_relaxed);
  uint64_t clipped = 0;
  constexpr float kCentre = 0.70710678f;
  constexpr float kLfe = 0.25f;
  // Ramp applied gain toward the target (680 audit): live panel volume
  // used to step instantly, a click in dialogue. <=0.02/quantum, escape
  // tw2-audio-no-volume-ramp.txt (cached; producer thread only in
  // practice, atomic store keeps a second producer benign).
  int no_ramp = g_no_ramp_cached.load(std::memory_order_relaxed);
  if (no_ramp < 0) {  // work1034c: normally primed in Start()
    PrimeSubmitFlags();
    no_ramp = g_no_ramp_cached.load(std::memory_order_relaxed);
  }
  // work969: the ramp step is decided inside the producer lock at
  // ring insertion, not snapshotted here. work953 moved the applied
  // store into the lock, but the gain itself was still computed from
  // a pre-downmix snapshot: two producers (the try-lock contemplates
  // them) computed the same step, and a producer preempted during
  // the downmix landed after the other had advanced the ramp
  // several quanta - its frame entered the ring scaled by the stale
  // gain and its applied store regressed the ramp, the click the
  // ramp exists to prevent, in ring order. The downmix below is
  // therefore unscaled; gain + soft clip run in the lock (256
  // frames, no guest-memory reads there). A dropped frame still
  // counts peak/clipped, with a provisional step read at drop time
  // for stats only - it never stores applied.
  float buf[kFramesPerQuantum][2];
  float channel_peak[kGuestChannels] = {};
  double sumsq = 0.0;  // work1008 pre-gain RMS, capped samples
  double sample_sum = 0.0;  // work1017b frame mean (DC split)
  uint64_t nonfinite = 0;
  float peak = 0.0f;
  for (int i = 0; i < kFramesPerQuantum; ++i) {
    float ch[kGuestChannels];
    for (int c = 0; c < kGuestChannels; ++c) {
      ch[c] = GuestSample(guest_samples, c, i, &nonfinite);
      const float a = tw2_audio_clock::CapPeakForStats(std::fabs(ch[c]));
      if (a > channel_peak[c]) channel_peak[c] = a;
      sumsq += double(a) * double(a);
      // work1021c: capped like the peak scan (CapSampleForStats);
      // raw finite-huge samples drove dc_max to Inf for the run.
      sample_sum += double(tw2_audio_clock::CapSampleForStats(ch[c]));
    }
    buf[i][0] = ch[0] + kCentre * ch[2] + kCentre * ch[4] + kLfe * ch[3];
    buf[i][1] = ch[1] + kCentre * ch[2] + kCentre * ch[5] + kLfe * ch[3];
  }
  {
    // work1002: count this frame once, here, so try-lock/overrun
    // drops below still name the PCM the guest produced.
    float guest_peak = 0.0f;
    for (int c = 0; c < kGuestChannels; ++c)
      if (channel_peak[c] > guest_peak) guest_peak = channel_peak[c];
    g_pcm_scanned.fetch_add(1, std::memory_order_relaxed);
    const float rms = float(std::sqrt(
        sumsq / double(kFramesPerQuantum * kGuestChannels)));
    NoteMaxBits(g_pcm_rms_max_bits, rms);
    if (tw2_audio_clock::DecidePcmRmsAudible(rms)) {
      g_pcm_rms_audible.fetch_add(1, std::memory_order_relaxed);
    }
    // work1017b: which channels carried signal, and DC vs audio.
    for (int c = 0; c < kGuestChannels; ++c) {
      if (channel_peak[c] > 0.01f) {
        g_pcm_ch_audible[c].fetch_add(1, std::memory_order_relaxed);
      }
    }
    const float frame_mean = float(
        sample_sum / double(kFramesPerQuantum * kGuestChannels));
    NoteMaxBits(g_pcm_dc_max_bits,
                tw2_audio_clock::CapPeakForStats(std::fabs(frame_mean)));
    if (tw2_audio_clock::DecidePcmDcFrame(frame_mean)) {
      g_pcm_dc_frames.fetch_add(1, std::memory_order_relaxed);
    }
    uint32_t want = std::bit_cast<uint32_t>(guest_peak);
    uint32_t cur = g_pcm_peak_bits.load(std::memory_order_relaxed);
    while (std::bit_cast<float>(cur) < guest_peak &&
           !g_pcm_peak_bits.compare_exchange_weak(
               cur, want, std::memory_order_relaxed)) {
    }
    switch (tw2_audio_clock::DecidePcmFrameKind(guest_peak)) {
      case tw2_audio_clock::PcmFrameKind::kSilent:
        g_pcm_silent.fetch_add(1, std::memory_order_relaxed);
        break;
      case tw2_audio_clock::PcmFrameKind::kFaint:
        g_pcm_faint.fetch_add(1, std::memory_order_relaxed);
        break;
      case tw2_audio_clock::PcmFrameKind::kAudible: {
        g_pcm_audible.fetch_add(1, std::memory_order_relaxed);
        const int64_t now_ms = SteadyNowMs();
        int64_t expected = 0;
        g_pcm_first_audible_ms.compare_exchange_strong(
            expected, now_ms, std::memory_order_relaxed);
        g_pcm_last_audible_ms.store(now_ms, std::memory_order_relaxed);
        break;
      }
    }
  }
  auto apply_gain = [&](float gain) {
    for (int i = 0; i < kFramesPerQuantum; ++i) {
      const float l_pre = buf[i][0] * gain;
      const float r_pre = buf[i][1] * gain;
      if (std::fabs(l_pre) > 1.0f) ++clipped;
      if (std::fabs(r_pre) > 1.0f) ++clipped;
      buf[i][0] = tw2_audio_clock::SoftClipSample(l_pre, hard_clamp);
      buf[i][1] = tw2_audio_clock::SoftClipSample(r_pre, hard_clamp);
      const float a = tw2_audio_clock::CapPeakForStats(
          std::fabs(l_pre) > std::fabs(r_pre) ? std::fabs(l_pre)
                                              : std::fabs(r_pre));
      if (a > peak) peak = a;
    }
  };
  auto provisional_gain = [&]() {
    return tw2_audio_clock::DecideGainRamp(
        std::bit_cast<float>(
            g_applied_gain_bits.load(std::memory_order_relaxed)),
        std::bit_cast<float>(
            g_master_gain_bits.load(std::memory_order_relaxed)),
        no_ramp == 1);
  };
  auto note_stats = [&]() {
    if (nonfinite != 0) {
      g_nonfinite.fetch_add(nonfinite, std::memory_order_relaxed);
    }
    if (clipped != 0) {
      g_clipped.fetch_add(clipped, std::memory_order_relaxed);
    }
    NotePeak(peak);
    NoteMaxBits(g_post_peak_max_bits, peak);  // work1008
  };
  {
    int no_census_cached =
        g_no_black_census_cached.load(std::memory_order_relaxed);
    if (no_census_cached < 0) {  // work1034c: primed in Start()
      PrimeSubmitFlags();
      no_census_cached =
          g_no_black_census_cached.load(std::memory_order_relaxed);
    }
    const bool no_census = no_census_cached == 1;
    for (int c = 0; c < kGuestChannels; ++c) {
      // Escape: window mirrors the single frame (pre-work736 reading).
      if (no_census) {
        g_window_channel_peak_bits[c].store(
            std::bit_cast<uint32_t>(channel_peak[c]),
            std::memory_order_relaxed);
      } else {
        WindowPeakNote(c, channel_peak[c]);
      }
    }
  }

  if (!Active()) {
    // work1019b: scanned above, dropped here (see entry comment).
    g_dropped.fetch_add(1, std::memory_order_relaxed);
    g_dropped_inactive.fetch_add(1, std::memory_order_relaxed);
    apply_gain(provisional_gain());  // stats only, frame dropped
    note_stats();
    return;
  }
  uint64_t n = 0;
  {
    // Producer serialisation. try-lock: a contended producer drops its
    // frame rather than ever blocking inside the guest mixer callback.
    std::unique_lock<std::mutex> lock(g_producer_mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
      g_dropped.fetch_add(1, std::memory_order_relaxed);
      g_dropped_trylock.fetch_add(1, std::memory_order_relaxed);
      apply_gain(provisional_gain());  // stats only, frame dropped
      note_stats();
      return;
    }
    const uint64_t tail = g_ring_tail.load(std::memory_order_relaxed);
    const uint64_t head = g_ring_head.load(std::memory_order_acquire);
    if (tail - head + kFramesPerQuantum > kRingFrames) {
      // Overrun: drop the newest frame. Dropping the oldest would mean
      // the producer moving the consumer's head - an SPSC race.
      g_dropped.fetch_add(1, std::memory_order_relaxed);
      g_dropped_overrun.fetch_add(1, std::memory_order_relaxed);
      apply_gain(provisional_gain());  // stats only, frame dropped
      note_stats();
      return;
    }
    // work969: ramp step from the applied gain as of insertion, so
    // ring order and gain order are the same order (see above).
    const float kMaster = provisional_gain();
    apply_gain(kMaster);
    for (int i = 0; i < kFramesPerQuantum; ++i) {
      g_ring[(tail + i) & kRingMask][0] = buf[i][0];
      g_ring[(tail + i) & kRingMask][1] = buf[i][1];
    }
    g_ring_tail.store(tail + kFramesPerQuantum, std::memory_order_release);
    g_applied_gain_bits.store(std::bit_cast<uint32_t>(kMaster),
                              std::memory_order_relaxed);
    n = g_submitted.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  note_stats();
  // First frames name the content (silent mixer vs real PCM vs wrong
  // planar/channel order); then a ~10 s heartbeat. Producer thread only,
  // never the AAudio callback.
  if (tw2_audio_clock::DecideSubmitLogHeartbeat(n)) {
    // work1034c: snapshot only -- no LOGI (log mutex + FUSE
    // fflush) inside the guest mixer callback. WaitForCredit
    // drains the identical line between rounds on the pump.
    float window_peak[kGuestChannels];
    for (int c = 0; c < kGuestChannels; ++c)
      window_peak[c] = WindowPeakTake(c);  // snapshot + reset, atomically
    const Stats s = GetStats();
    if (g_submit_log_pending.load(std::memory_order_relaxed)) {
      g_submit_log_coalesced.fetch_add(1, std::memory_order_relaxed);
    }
    g_submit_log_n.store(n, std::memory_order_relaxed);
    g_submit_log_submitted.store(s.submitted_frames,
                                 std::memory_order_relaxed);
    g_submit_log_dropped.store(s.dropped_frames,
                               std::memory_order_relaxed);
    g_submit_log_consumed.store(s.consumed_frames,
                                std::memory_order_relaxed);
    g_submit_log_underrun.store(s.underrun_frames,
                                std::memory_order_relaxed);
    g_submit_log_occupancy.store(s.ring_occupancy,
                                 std::memory_order_relaxed);
    g_submit_log_timeouts.store(s.credit_timeouts,
                                std::memory_order_relaxed);
    g_submit_log_nonfinite.store(s.nonfinite_samples,
                                 std::memory_order_relaxed);
    g_submit_log_clipped.store(s.clipped_samples,
                               std::memory_order_relaxed);
    g_submit_log_peak_bits.store(std::bit_cast<uint32_t>(s.peak),
                                 std::memory_order_relaxed);
    for (int c = 0; c < kGuestChannels; ++c) {
      g_submit_log_ch_peak_bits[c].store(
          std::bit_cast<uint32_t>(channel_peak[c]),
          std::memory_order_relaxed);
      g_submit_log_window_peak_bits[c].store(
          std::bit_cast<uint32_t>(window_peak[c]),
          std::memory_order_relaxed);
    }
    g_submit_log_pending.store(true, std::memory_order_release);
  }
}

bool WaitForCredit(int64_t /*period_ns*/, bool last_round_submitted) {
  // work1034c: drain the deferred submit heartbeat between
  // rounds (pump thread), timed as submit1034. Same line the
  // mixer callback used to LOGI inline; healthy drains add no
  // extra lines beyond that heartbeat itself.
  if (g_submit_log_pending.exchange(false,
                                    std::memory_order_acq_rel)) {
    const int64_t drain_start_ms = SteadyNowMs();
    float ch_peak[kGuestChannels];
    float window_peak[kGuestChannels];
    for (int c = 0; c < kGuestChannels; ++c) {
      ch_peak[c] = std::bit_cast<float>(
          g_submit_log_ch_peak_bits[c].load(
              std::memory_order_relaxed));
      window_peak[c] = std::bit_cast<float>(
          g_submit_log_window_peak_bits[c].load(
              std::memory_order_relaxed));
    }
    LOGI("[audio-out] submitted %llu dropped %llu consumed %llu underrun "
         "%llu occupancy %llu timeouts %llu nonfinite %llu clipped %llu "
         "peak-preclip %.3f | "
         "ch-peak FL %.3f FR %.3f C %.3f LFE %.3f SL %.3f SR %.3f | "
         "window-ch-peak FL %.3f FR %.3f C %.3f LFE %.3f SL %.3f SR %.3f "
         "(work736 census, escape tw2-audio-no-black-census.txt; "
         "work1034c deferred out of the mixer callback)",
         static_cast<unsigned long long>(
             g_submit_log_submitted.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(
             g_submit_log_dropped.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(
             g_submit_log_consumed.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(
             g_submit_log_underrun.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(
             g_submit_log_occupancy.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(
             g_submit_log_timeouts.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(
             g_submit_log_nonfinite.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(
             g_submit_log_clipped.load(std::memory_order_relaxed)),
         static_cast<double>(std::bit_cast<float>(
             g_submit_log_peak_bits.load(
                 std::memory_order_relaxed))),
         static_cast<double>(ch_peak[0]),
         static_cast<double>(ch_peak[1]),
         static_cast<double>(ch_peak[2]),
         static_cast<double>(ch_peak[3]),
         static_cast<double>(ch_peak[4]),
         static_cast<double>(ch_peak[5]),
         static_cast<double>(window_peak[0]),
         static_cast<double>(window_peak[1]),
         static_cast<double>(window_peak[2]),
         static_cast<double>(window_peak[3]),
         static_cast<double>(window_peak[4]),
         static_cast<double>(window_peak[5]));
    const int64_t drain_ms = SteadyNowMs() - drain_start_ms;
    int64_t cur = g_submit_log_max_ms.load(std::memory_order_relaxed);
    while (cur < drain_ms &&
           !g_submit_log_max_ms.compare_exchange_weak(
               cur, drain_ms, std::memory_order_relaxed)) {
    }
    if (tw2_audio_clock::DecideHostCallStall(drain_ms)) {
      g_submit_log_stalls.fetch_add(1, std::memory_order_relaxed);
      LOGI("[audio-out] deferred submit heartbeat drain took %lld ms "
           "between rounds (work1034c, census submit1034; this cost "
           "used to sit inside the guest mixer callback)",
           static_cast<long long>(drain_ms));
    }
  }
  // work1017b: ~1 Hz AAudio presentation snapshot on this (pump)
  // thread, the stream's owner; the census only reads atomics, so
  // it can never race StopAndDisable closing the stream. Clock id
  // 1 = CLOCK_MONOTONIC. getTimestamp is only valid while Started;
  // its result code is recorded instead of trusting stale frames.
  {
    const int64_t now_snap = SteadyNowMs();
    static int64_t last_snap_ms = 0;  // pump thread only
    if (now_snap - last_snap_ms >= 1000) {
      last_snap_ms = now_snap;
      if (g_stream != nullptr) {
        if (g_api.stream_getState != nullptr) {
          g_dev_state.store(g_api.stream_getState(g_stream),
                            std::memory_order_relaxed);
        }
        if (g_api.stream_getXRunCount != nullptr) {
          g_dev_xrun.store(g_api.stream_getXRunCount(g_stream),
                           std::memory_order_relaxed);
        }
        if (g_api.stream_getFramesRead != nullptr) {
          g_dev_frames_read.store(g_api.stream_getFramesRead(g_stream),
                                  std::memory_order_relaxed);
        }
        if (g_api.stream_getTimestamp != nullptr) {
          int64_t ts_frame = -1;
          int64_t ts_ns = 0;
          const aaudio_result_t ts_r = g_api.stream_getTimestamp(
              g_stream, 1 /*CLOCK_MONOTONIC*/, &ts_frame, &ts_ns);
          g_dev_ts_result.store(ts_r, std::memory_order_relaxed);
          // work1021c: store on error too (-1, DecideDevTsFrame);
          // success-only storing kept the last good frame beside
          // a fresh snap-age after the stream left Started.
          g_dev_ts_frame.store(
              tw2_audio_clock::DecideDevTsFrame(ts_r, ts_frame),
              std::memory_order_relaxed);
        }
      } else {
        ResetDevSnapshot();  // work1020c: all fields, not just state
      }
      // work1025c: stamp only a taken snapshot; the unconditional
      // store re-freshened snap-age over the reset above, so a
      // null stream read snap-age ~0 beside all--1 fields.
      g_dev_snap_ms.store(
          tw2_audio_clock::DecideDevSnapStampMs(g_stream != nullptr,
                                               now_snap),
          std::memory_order_relaxed);
      // work1033c: price the getters above (see
      // DecideHostCallStall); healthy routes add no lines.
      const int64_t snap_ms = SteadyNowMs() - now_snap;
      int64_t snap_cur =
          g_snapshot_max_ms.load(std::memory_order_relaxed);
      while (snap_cur < snap_ms &&
             !g_snapshot_max_ms.compare_exchange_weak(
                 snap_cur, snap_ms, std::memory_order_relaxed)) {
      }
      if (tw2_audio_clock::DecideHostCallStall(snap_ms)) {
        g_snapshot_stalls.fetch_add(1, std::memory_order_relaxed);
        LOGI("[audio-out] dev snapshot getters took %lld ms on "
             "the pump/clock thread (~%lld guest quanta with no "
             "mixer callback; work1033c, census snapshot1033)",
             static_cast<long long>(snap_ms),
             static_cast<long long>(
                 snap_ms * 1000 /
                 (tw2_audio_clock::kQuantumNs / 1000)));
      }
    }
  }
  if (!Active() || g_pacing_disabled.load(std::memory_order_acquire)) {
    return false;
  }
  // work1031c: start grace until first consumption on this stream
  // (see DecideNoConsumptionThresholdMs); escape cached, pump
  // thread only, never read in a callback.
  static std::atomic<int> no_start_grace_cached{-1};
  int no_start_grace = no_start_grace_cached.load(
      std::memory_order_relaxed);
  if (no_start_grace < 0) {
    const char* env = std::getenv("TW2_AUDIO_NO_START_GRACE");
    no_start_grace =
        ((env != nullptr &&
          (env[0] == '1' || env[0] == 'y' || env[0] == 'Y' ||
           env[0] == 't' || env[0] == 'T')) ||
         TW2_FlagFilePresent("tw2-audio-no-start-grace.txt"))
            ? 1
            : 0;
    no_start_grace_cached.store(no_start_grace,
                                std::memory_order_relaxed);
  }
  auto no_consumption_threshold_ms = [&]() {
    const bool consumed_since_start =
        g_consumed.load(std::memory_order_relaxed) >
        g_consumed_at_start;
    if (consumed_since_start && !g_first_consumption_seen) {
      g_first_consumption_seen = true;
      const int64_t age_ms =
          SteadyNowMs() -
          g_active_since_ms.load(std::memory_order_relaxed);
      if (age_ms > tw2_audio_clock::kNoConsumptionSteadyMs) {
        // Prices the shape in one line: this stream's first
        // consumption was only observed past the old flat
        // watchdog, which would have disabled it as wedged.
        LOGI("[audio-out] first device consumption observed %lld ms "
             "after activation, past the old %lld ms watchdog; "
             "start grace kept this stream (escape "
             "tw2-audio-no-start-grace.txt)",
             static_cast<long long>(age_ms),
             static_cast<long long>(
                 tw2_audio_clock::kNoConsumptionSteadyMs));
      }
    }
    return tw2_audio_clock::DecideNoConsumptionThresholdMs(
        consumed_since_start, no_start_grace == 1);
  };
  // work953: evaluate the no-consumption watchdog at entry, before
  // the anti-spin return. It used to live only in the
  // occupancy>=target wait loop below, so a wedged stream with
  // zero/null/dropped submits (occupancy never reaching target)
  // was never disabled or restarted; see
  // DecideNoConsumptionWatchdog. A live stream's callback refreshes
  // consumption every burst whether the guest submits or not.
  {
    const int64_t stale_ms =
        SteadyNowMs() - g_last_consumed_ms.load(std::memory_order_relaxed);
    if (tw2_audio_clock::DecideNoConsumptionWatchdog(
            stale_ms, no_consumption_threshold_ms())) {
      LOGI("[audio-out] no device consumption for %lld ms; disabling "
           "device pacing, virtual clock fallback",
           static_cast<long long>(stale_ms));
      PublishErrorPending(
          g_current_generation.load(std::memory_order_acquire), 0,
          /*keep_existing_code=*/true);  // work1039c/1040c
      g_pacing_disabled.store(true, std::memory_order_release);
      return false;
    }
  }
  // work918: last_round_submitted counts guest SubmitFrame calls,
  // not frames that landed in this ring. A mixer submitting null
  // samples (or a frame dropped by the producer try-lock) every
  // round therefore satisfied the anti-spin test while occupancy
  // stayed under target: this returned true at once, the quantum
  // floor had no cushion to floor on, and the pump busy-looped the
  // guest mixer at callback cost with no sleep at all - guest
  // audio clock unbounded, stats/log rounds at the same rate.
  // Device pacing is only meaningful when a frame actually landed
  // since the previous call; otherwise wall-clock pace this round
  // exactly like a zero-submit round. A frame dropped on ring
  // overrun also takes the wall path for one round, by which time
  // the device has drained a quantum and the next landed frame
  // re-enters device pacing.
  const uint64_t submitted_now =
      g_submitted.load(std::memory_order_relaxed);
  const bool landed_since_last_call =
      submitted_now != g_credit_last_submitted;
  g_credit_last_submitted = submitted_now;
  if (!last_round_submitted || !landed_since_last_call) {
    // Anti-spin: a round that produced nothing must not busy-loop the
    // guest mixer just because the ring is empty. Wall-clock pace this
    // round; device pacing resumes as soon as frames flow again.
    return false;
  }
  // Wait only as long as the buffered excess needs to drain (+ slack),
  // not a flat 50 ms: a longer wait cannot be consumption and only
  // delays the guest clock by whole quanta. Stale semaphore permits
  // from callbacks that fired before this wait are drained first, or
  // try_acquire_for returns instantly and this loop busy-spins a core
  // against the render/record threads for the whole wait.
  const uint64_t target =
      g_pacing_target.load(std::memory_order_relaxed);
  const uint64_t occupancy_at_entry =
      Occupancy();
  const int64_t wait_ms = tw2_audio_clock::DecideCreditWaitMs(
      occupancy_at_entry, target);
  const int64_t deadline =
      SteadyNowMs() + (wait_ms < kCreditWaitMaxMs ? wait_ms
                                                  : kCreditWaitMaxMs);
  while (g_credit_permits.load(std::memory_order_relaxed) > 0 &&
         g_credit_sem.try_acquire()) {
    g_credit_permits.fetch_sub(1, std::memory_order_relaxed);
  }
  for (;;) {
    const uint64_t occupancy =
        Occupancy();
    if (occupancy < target) {
      return true;  // device consumed enough; next round may run
    }
    if (ErrorPendingNow()) {  // work1039c
      return false;  // pump closes + falls back at the top of the loop
    }
    const int64_t now = SteadyNowMs();
    if (tw2_audio_clock::DecideNoConsumptionWatchdog(
            now - g_last_consumed_ms.load(std::memory_order_relaxed),
            no_consumption_threshold_ms())) {
      LOGI("[audio-out] no device consumption for %lld ms; disabling "
           "device pacing, virtual clock fallback",
           static_cast<long long>(now - g_last_consumed_ms.load(
                                            std::memory_order_relaxed)));
      PublishErrorPending(
          g_current_generation.load(std::memory_order_acquire), 0,
          /*keep_existing_code=*/true);  // work1039c/1040c
      g_pacing_disabled.store(true, std::memory_order_release);
      return false;
    }
    if (now >= deadline) {
      // Device is consuming but slower than the guest (or a burst is
      // late). Proceed anyway: the ring drops newest on overrun, and
      // the guest clock must never wait on audio indefinitely.
      g_credit_timeouts.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    if (g_credit_sem.try_acquire_for(std::chrono::milliseconds(5))) {
      g_credit_permits.fetch_sub(1, std::memory_order_relaxed);
    }
  }
}

Counters GetCounters() {
  Counters c;
  c.submitted_frames = g_submitted.load(std::memory_order_relaxed);
  c.dropped_frames = g_dropped.load(std::memory_order_relaxed);
  c.consumed_frames = g_consumed.load(std::memory_order_relaxed);
  c.underrun_frames = g_underrun.load(std::memory_order_relaxed);
  c.clipped_samples = g_clipped.load(std::memory_order_relaxed);
  c.credit_timeouts = g_credit_timeouts.load(std::memory_order_relaxed);
  c.peak = std::bit_cast<float>(g_peak_bits.load(std::memory_order_relaxed));
  c.bad_callbacks = g_bad_callbacks.load(std::memory_order_relaxed);
  return c;
}

Stats GetStats() {
  Stats s;
  s.submitted_frames = g_submitted.load(std::memory_order_relaxed);
  s.dropped_frames = g_dropped.load(std::memory_order_relaxed);
  s.consumed_frames = g_consumed.load(std::memory_order_relaxed);
  s.underrun_frames = g_underrun.load(std::memory_order_relaxed);
  s.credit_timeouts = g_credit_timeouts.load(std::memory_order_relaxed);
  s.nonfinite_samples = g_nonfinite.load(std::memory_order_relaxed);
  s.clipped_samples = g_clipped.load(std::memory_order_relaxed);
  s.ring_occupancy = Occupancy();
  s.peak = std::bit_cast<float>(
      g_peak_bits.exchange(0, std::memory_order_relaxed));
  return s;
}

// work1002 census accessor (see tw2_audio_clock::Audio996PcmCensus).
extern "C" void TW2_AudioPcmCensus(
    tw2_audio_clock::Audio996PcmCensus* out) {
  if (out == nullptr) return;
  out->scanned = g_pcm_scanned.load(std::memory_order_relaxed);
  out->silent = g_pcm_silent.load(std::memory_order_relaxed);
  out->faint = g_pcm_faint.load(std::memory_order_relaxed);
  out->audible = g_pcm_audible.load(std::memory_order_relaxed);
  out->first_audible_ms =
      g_pcm_first_audible_ms.load(std::memory_order_relaxed);
  out->last_audible_ms =
      g_pcm_last_audible_ms.load(std::memory_order_relaxed);
  out->peak = std::bit_cast<float>(
      g_pcm_peak_bits.load(std::memory_order_relaxed));
  out->rms_audible = g_pcm_rms_audible.load(std::memory_order_relaxed);
  out->rms_max = std::bit_cast<float>(
      g_pcm_rms_max_bits.load(std::memory_order_relaxed));
  out->master_gain = std::bit_cast<float>(
      g_master_gain_bits.load(std::memory_order_relaxed));
  out->applied_gain = std::bit_cast<float>(
      g_applied_gain_bits.load(std::memory_order_relaxed));
  out->post_peak_max = std::bit_cast<float>(
      g_post_peak_max_bits.load(std::memory_order_relaxed));
  out->nonfinite = g_nonfinite.load(std::memory_order_relaxed);
  for (int c = 0; c < kGuestChannels && c < 6; ++c) {
    out->ch_audible[c] = g_pcm_ch_audible[c].load(std::memory_order_relaxed);
  }
  out->dc_frames = g_pcm_dc_frames.load(std::memory_order_relaxed);
  out->dc_max =
      std::bit_cast<float>(g_pcm_dc_max_bits.load(std::memory_order_relaxed));
  out->dropped_inactive =
      g_dropped_inactive.load(std::memory_order_relaxed);
  out->dropped_trylock = g_dropped_trylock.load(std::memory_order_relaxed);
  out->dropped_overrun = g_dropped_overrun.load(std::memory_order_relaxed);
  out->dropped_null = g_dropped_null.load(std::memory_order_relaxed);
  out->dev_state = g_dev_state.load(std::memory_order_relaxed);
  out->dev_xrun = g_dev_xrun.load(std::memory_order_relaxed);
  out->dev_frames_read = g_dev_frames_read.load(std::memory_order_relaxed);
  out->dev_ts_frame = g_dev_ts_frame.load(std::memory_order_relaxed);
  out->dev_ts_result = g_dev_ts_result.load(std::memory_order_relaxed);
  {
    const int64_t snap = g_dev_snap_ms.load(std::memory_order_relaxed);
    out->dev_snap_age_ms = snap == 0 ? -1 : SteadyNowMs() - snap;
  }
  out->dev_last_error = LastErrorCode();  // work1040c packed code
  out->dev_restarts = g_restart_total.load(std::memory_order_relaxed);
  out->bad_callbacks = g_bad_callbacks.load(std::memory_order_relaxed);
  out->credit_timeouts = g_credit_timeouts.load(std::memory_order_relaxed);
  out->stale_data_callbacks =
      g_stale_data_callbacks.load(std::memory_order_relaxed);
  out->stale_error_callbacks =
      g_stale_error_callbacks.load(std::memory_order_relaxed);
  out->lifecycle_stalls =
      g_lifecycle_stalls.load(std::memory_order_relaxed);
  out->lifecycle_max_ms =
      g_lifecycle_max_ms.load(std::memory_order_relaxed);
  out->lifecycle_last_ms =
      g_lifecycle_last_ms.load(std::memory_order_relaxed);
  out->snapshot_stalls =
      g_snapshot_stalls.load(std::memory_order_relaxed);
  out->snapshot_max_ms =
      g_snapshot_max_ms.load(std::memory_order_relaxed);
  out->submit_log_stalls =
      g_submit_log_stalls.load(std::memory_order_relaxed);
  out->submit_log_max_ms =
      g_submit_log_max_ms.load(std::memory_order_relaxed);
  out->submit_log_coalesced =
      g_submit_log_coalesced.load(std::memory_order_relaxed);
  out->cb_callbacks = g_cb_callbacks.load(std::memory_order_relaxed);
  out->cb_audible = g_cb_audible.load(std::memory_order_relaxed);
  out->cb_silent = g_cb_silent.load(std::memory_order_relaxed);
  out->cb_peak_max =
      std::bit_cast<float>(g_cb_peak_bits.load(std::memory_order_relaxed));
  out->cb_last_audible_ms =
      g_cb_last_audible_ms.load(std::memory_order_relaxed);
  out->stale_mid_data_callbacks =
      g_stale_mid_data_callbacks.load(std::memory_order_relaxed);
  out->stale_mid_error_callbacks =
      g_stale_mid_error_callbacks.load(std::memory_order_relaxed);
  out->early_error_callbacks =
      g_early_error_callbacks.load(std::memory_order_relaxed);
}

}  // namespace tw2_audio_output
