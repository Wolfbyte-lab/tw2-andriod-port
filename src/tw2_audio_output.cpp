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
// watchdog window (disconnect, route change, wedged HAL). The guest
// clock then falls back to the virtual wall-clock schedule.
constexpr int64_t kCreditWaitMaxMs = 50;
constexpr int64_t kNoConsumptionMs = 500;

float g_ring[kRingFrames][2];
std::atomic<uint64_t> g_ring_tail{0};  // producer (SubmitGuestFrame)
std::atomic<uint64_t> g_ring_head{0};  // consumer (AAudio callback)
std::mutex g_producer_mutex;           // serialises producers; try-lock only

std::atomic<bool> g_active{false};
std::atomic<bool> g_error_pending{false};
std::atomic<bool> g_start_tried{false};
std::atomic<bool> g_pacing_disabled{false};
// Bounded restart (677 audit): attempts + last failure/disable time.
// Pump thread only writes these; atomics only for cheap reads.
std::atomic<int> g_restart_attempts{0};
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
std::atomic<int32_t> g_last_error{0};  // AAudio error callback code, named
std::atomic<uint64_t> g_bad_callbacks{0};  // null/<=0-frame data callbacks

// Wakeup for the pump's credit wait. The permit guard keeps release()
// inside the semaphore's max even if callbacks fire with no waiter.
std::counting_semaphore<64> g_credit_sem{0};
std::atomic<int> g_credit_permits{0};
// work918: landed-submit count at the previous WaitForCredit call.
// Pump thread only (Start/Stop/WaitForCredit all run there); the
// producer side only increments the atomic g_submitted it reads.
uint64_t g_credit_last_submitted = 0;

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
                                           void* /*user_data*/,
                                           void* audio_data,
                                           int32_t num_frames) {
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
  uint64_t underrun = 0;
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
  }
  g_ring_head.store(head, std::memory_order_release);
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
void ErrorCallback(AAudioStream* /*stream*/, void* /*user_data*/,
                   aaudio_result_t error) {
  // Record the code too (680 audit): disconnect vs invalid-state vs
  // timeout separate route change from wedged HAL in the disable line.
  g_last_error.store(static_cast<int32_t>(error),
                     std::memory_order_relaxed);
  g_error_pending.store(true, std::memory_order_release);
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
  LOGI("[audio-out] opening AAudio stream (pump thread, dlopen, header %d)",
       TW2_HAVE_AAUDIO_HEADER);
  if (!LoadApi()) {
    return false;
  }
  AAudioStreamBuilder* builder = nullptr;
  aaudio_result_t r = g_api.createStreamBuilder(&builder);
  if (r != AAUDIO_OK || builder == nullptr) {
    LOGI("[audio-out] createStreamBuilder failed %d (%s); virtual clock", r,
         ResultText(r));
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
  g_api.builder_setDataCallback(builder, &DataCallback, nullptr);
  g_api.builder_setErrorCallback(builder, &ErrorCallback, nullptr);
  r = g_api.builder_openStream(builder, &g_stream);
  g_api.deleteStreamBuilder(builder);
  if (r != AAUDIO_OK || g_stream == nullptr) {
    LOGI("[audio-out] openStream failed %d (%s); virtual clock", r,
         ResultText(r));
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
  r = g_api.stream_requestStart(g_stream);
  if (r != AAUDIO_OK) {
    LOGI("[audio-out] requestStart failed %d (%s); virtual clock", r,
         ResultText(r));
    g_api.stream_close(g_stream);
    g_stream = nullptr;
    return false;
  }
  g_last_error.store(0, std::memory_order_relaxed);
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
  const bool ok = StartOnce();
  if (!ok) {
    g_last_failure_ms.store(SteadyNowMs(), std::memory_order_relaxed);
  }
  return ok;
}

bool MaybeRestart(bool no_restart_escape) {
  if (Active() || !g_start_tried.load(std::memory_order_acquire) ||
      g_error_pending.load(std::memory_order_acquire)) {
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
  g_restart_gave_up_said.store(false, std::memory_order_relaxed);
  // Drain stale buffered audio: replaying seconds-old dialogue after a
  // route change is worse than a gap, and a full ring would make the
  // first paced rounds time out. Producer drops while inactive; a
  // producer already past its Active() check can only grow the tail,
  // so head <= tail is preserved.
  g_ring_head.store(g_ring_tail.load(std::memory_order_acquire),
                    std::memory_order_release);
  g_pacing_disabled.store(false, std::memory_order_release);
  g_error_pending.store(false, std::memory_order_release);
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
  g_error_pending.store(false, std::memory_order_release);
  if (g_stream != nullptr) {
    g_api.stream_requestStop(g_stream);
    g_api.stream_close(g_stream);
    g_stream = nullptr;
  }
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
    const int32_t last_error = g_last_error.load(std::memory_order_relaxed);
    LOGI("[audio-out] output disabled (%s, last aaudio error %d %s); silent "
         "virtual clock until a bounded restart reopens it",
         why != nullptr ? why : "?", last_error,
         last_error != 0 ? ResultText(last_error) : "none");
  }
  WakePump();
}

bool Active() { return g_active.load(std::memory_order_acquire); }

bool ErrorPending() { return g_error_pending.load(std::memory_order_acquire); }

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
  if (guest_samples == nullptr || !Active()) {
    g_dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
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
  static std::atomic<int> no_ramp_cached{-1};
  int no_ramp = no_ramp_cached.load(std::memory_order_relaxed);
  if (no_ramp < 0) {
    const char* env = std::getenv("TW2_AUDIO_NO_VOLUME_RAMP");
    no_ramp = ((env != nullptr &&
                (env[0] == '1' || env[0] == 'y' || env[0] == 'Y' ||
                 env[0] == 't' || env[0] == 'T')) ||
               TW2_FlagFilePresent("tw2-audio-no-volume-ramp.txt"))
                  ? 1
                  : 0;
    no_ramp_cached.store(no_ramp, std::memory_order_relaxed);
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
  uint64_t nonfinite = 0;
  float peak = 0.0f;
  for (int i = 0; i < kFramesPerQuantum; ++i) {
    float ch[kGuestChannels];
    for (int c = 0; c < kGuestChannels; ++c) {
      ch[c] = GuestSample(guest_samples, c, i, &nonfinite);
      const float a = tw2_audio_clock::CapPeakForStats(std::fabs(ch[c]));
      if (a > channel_peak[c]) channel_peak[c] = a;
    }
    buf[i][0] = ch[0] + kCentre * ch[2] + kCentre * ch[4] + kLfe * ch[3];
    buf[i][1] = ch[1] + kCentre * ch[2] + kCentre * ch[5] + kLfe * ch[3];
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
  };
  {
    static const bool no_census =
        TW2_FlagFilePresent("tw2-audio-no-black-census.txt");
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

  uint64_t n = 0;
  {
    // Producer serialisation. try-lock: a contended producer drops its
    // frame rather than ever blocking inside the guest mixer callback.
    std::unique_lock<std::mutex> lock(g_producer_mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
      g_dropped.fetch_add(1, std::memory_order_relaxed);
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
  if (n <= 8 || n % 1875 == 0) {
    float window_peak[kGuestChannels];
    for (int c = 0; c < kGuestChannels; ++c)
      window_peak[c] = WindowPeakTake(c);  // snapshot + reset, atomically
    const Stats s = GetStats();
    LOGI("[audio-out] submitted %llu dropped %llu consumed %llu underrun "
         "%llu occupancy %llu timeouts %llu nonfinite %llu clipped %llu "
         "peak-preclip %.3f | "
         "ch-peak FL %.3f FR %.3f C %.3f LFE %.3f SL %.3f SR %.3f | "
         "window-ch-peak FL %.3f FR %.3f C %.3f LFE %.3f SL %.3f SR %.3f "
         "(work736 census, escape tw2-audio-no-black-census.txt)",
         static_cast<unsigned long long>(s.submitted_frames),
         static_cast<unsigned long long>(s.dropped_frames),
         static_cast<unsigned long long>(s.consumed_frames),
         static_cast<unsigned long long>(s.underrun_frames),
         static_cast<unsigned long long>(s.ring_occupancy),
         static_cast<unsigned long long>(s.credit_timeouts),
         static_cast<unsigned long long>(s.nonfinite_samples),
         static_cast<unsigned long long>(s.clipped_samples), s.peak,
         channel_peak[0], channel_peak[1], channel_peak[2], channel_peak[3],
         channel_peak[4], channel_peak[5], window_peak[0],
         window_peak[1], window_peak[2],
         window_peak[3], window_peak[4],
         window_peak[5]);
  }
}

bool WaitForCredit(int64_t /*period_ns*/, bool last_round_submitted) {
  if (!Active() || g_pacing_disabled.load(std::memory_order_acquire)) {
    return false;
  }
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
    if (tw2_audio_clock::DecideNoConsumptionWatchdog(stale_ms,
                                                     kNoConsumptionMs)) {
      LOGI("[audio-out] no device consumption for %lld ms; disabling "
           "device pacing, virtual clock fallback",
           static_cast<long long>(stale_ms));
      g_error_pending.store(true, std::memory_order_release);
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
    if (g_error_pending.load(std::memory_order_acquire)) {
      return false;  // pump closes + falls back at the top of the loop
    }
    const int64_t now = SteadyNowMs();
    if (tw2_audio_clock::DecideNoConsumptionWatchdog(
            now - g_last_consumed_ms.load(std::memory_order_relaxed),
            kNoConsumptionMs)) {
      LOGI("[audio-out] no device consumption for %lld ms; disabling "
           "device pacing, virtual clock fallback",
           static_cast<long long>(now - g_last_consumed_ms.load(
                                            std::memory_order_relaxed)));
      g_error_pending.store(true, std::memory_order_release);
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

}  // namespace tw2_audio_output
