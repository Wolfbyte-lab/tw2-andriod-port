/**
 * @file    gpu/d3d/hooks/device.cpp
 * @brief   Device lifecycle hooks: creation and release, the command ring,
 *          fences, command buffer recording and Swap.
 *
 * The command ring is a stub, as in reblue: m_pRing points at a scratch block
 * that KickOff simply rewinds, and none of the hooked D3D calls writes packets
 * (d3d_native.h). The renderer consumes D3D's API-level state instead (the
 * device's constant/packet shadows and the hooked state-setting and draw calls).
 *
 * The renderer runs on its own thread (render_thread.h). KickOff and Swap
 * queue the end of a batch of work and its fence, which completes once the
 * render thread has read the batch's data; D3D's fence waits wait for that
 * (BlockOnFence_hook), and Swap waits when the game gets a frame too far ahead.
 */
#include <rex/frame_latency.h>  // tw2de (2026-10-19)
#include "renut_engine/display_sync.h"
#include "renut_engine/frame_interval.h"  // tw2de (2026-10-25)
#include "renut_engine/frame_timing.h"    // tw2de (2026-11-05, tw2de_diag_vsync_timing)
#include "src/tw2_frame_timeline.h"  // work1001 frame timeline census (log-only)
#include "renut_engine/gpu/render/pipeline.h"  // tw2de (2026-10-20): SyncPipelineListLocked
#include "renut_engine/gpu/render/dynamic_resolution.h"  // tw2de (2026-11-07)
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdarg>  // tw2de (2026-12-15): PortLog
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <thread>
#include <fmt/format.h>  // tw2de (2026-10-24): ReportFenceWaits

#include <rex/hook.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>  // tw2de (2026-12-15): the object table, for the per-thread state dump
#include <rex/system/xthread.h>  // tw2de (2026-12-15): ThreadState, for the caller frame of a host thread's guest calls
#include <rex/system/function_dispatcher.h>  // tw2de (2026-12-15): SetFunction, for the dispatch stub

#include "renut_engine/gpu/tw2de_renut_tuning.h"  // tw2de: CountFenceQuery
#include "renut_engine/gpu/tw2de_renut_checks.h"  // tw2de (package 27c): QueueKickFlush
#include "renut_engine/gpu/tw2de_renut_select.h"
#include <rex/kernel/xboxkrnl/video.h>
#include <rex/ppc.h>
#include <rex/system/xvideo.h>
#include <rex/types.h>

#include "renut_engine/perf/frame_stats.h"
#include "profiler/profiler.h"
#include "renut_engine/gpu/guest/callbacks.h"
#include "renut_engine/gpu/guest/command_buffers.h"
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/d3d/d3d_native.h"
#include "renut_engine/gpu/render/draw.h"
#include "renut_engine/gpu/guest/guest_memory.h"
#include "renut_engine/gpu/guest/guest_records.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/backend/memory_report.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/render/surfaces.h"
#include "renut_engine/gpu/render/textures.h"
#include "renut_engine/gpu/backend/video.h"

#include <rex/cvar.h>
#include <rex/ppc/func.h>

// tw2de: the heartbeat's draw counters (render/draw.cpp).
extern std::atomic<uint64_t> g_tw2de_draws, g_tw2de_draws_dropped;
extern std::atomic<uint64_t> g_tw2de_hook_counts[6];  // tw2de (2026-10-26): d3d/hooks/draw.cpp
// tw2de (2026-12-18): the replay's own order, from guest/command_buffers.cpp.
extern "C" uint64_t TW2_DrawsExecuted();
extern "C" void TW2_ReplayTally(uint64_t *draws, uint64_t *clears, uint32_t *last_op, uint32_t *last_clear_black,
                                uint64_t *since_clear, uint64_t *at_resolve);
extern "C" bool TW2_FlagFilePresent(const char* name);
extern "C" double TW2_FlagFileTimeMs();  // naming build: flag_ms
#if defined(__ANDROID__) || defined(__linux__)
#include <sched.h>  // naming build: sched_getcpu for [move-root]
#endif
extern u32 g_tw2de_frame_resolve_dests[8];  // tw2de (2026-11-12): d3d/hooks/draw.cpp
extern u32 g_tw2de_frame_resolve_flags[8];  // tw2de (2026-12-23): resolve flags beside each dest
extern u32 g_tw2de_presented_va;            // tw2de (2026-12-21): the surface the last Swap presented
extern u32 g_tw2de_frame_resolves;
void FnxfXiiiLrDumpThreadStacks();  // src/tw2de_stall_dump.cpp

// tw2de (2026-10-20, from sa2-nx): the SDK's Switch core layout (sdk/src/system/xthread.cpp).
extern "C" uint32_t RexSetGuestThreadCoreLayout(int main_core, uint32_t others_mask, int others_preferred);
extern "C" bool RexGuestLayoutCallerIsMain();  // tw2de (2026-10-24)

// tw2de (2026-10-20, from sa2-nx's sa2_renut_core_layout): see D3DDevice_Swap_hook.
// TW2 (2026-11-12): the cores the other guest threads may run on (tw2de_renut_core_layout): 6 = cores 1-2 (as
// before), 7 = all three (core 0 too, which the render thread no longer fills with its idle poll:
// cpu/tw2de_render_frame.cpp tw2de_render_idle_sleep_us).
// TW2 (2026-11-12, stock clocks): 7 by default (see tw2de_render_idle_sleep_us).
REXCVAR_DEFINE_INT32(tw2de_core_layout_others_mask, 7, "Game/Enhancements",
                     "With tw2de_renut_core_layout: the cores (bit mask) of the guest threads other than the one "
                     "that calls Swap (pinned to core 0); 6 = cores 1-2, 7 = all three")
    .range(1, 7);
// tw2de (2026-12-19): the device-dispatch line, off by default.
//
// It was written to answer one question - whether the guest's own cache of a device state word agreed with the port -
// and it prints whenever the value changes. The game toggles that word constantly, so the guard stopped guarding:
// the 23:32 run of 3589596 wrote 85,382 of these in two minutes, 96% of a 15.9 MB log, each one a heap lookup, a
// formatted line and a flushed write on the guest thread that is drawing. The counters stay: the first eight calls and
// a call count every 600 still print, so the path is still visible in a log. The per-change line is back with this on.
REXCVAR_DEFINE_BOOL(tw2de_dispatch_state_log, false, "Game/Diagnostics",
                    "The device-dispatch state line on every changed value (off: first eight calls and a count every "
                    "600; on: every change, which the guest makes thousands of times a second while a movie plays)");
REXCVAR_DEFINE_BOOL(tw2de_diag_frames, false, "Game/Diagnostics",
                    "A log line a Swap: time since the last, draws, clears/resolves and their destinations, front "
                    "buffer (the black frames, 2026-11-12)");
REXCVAR_DEFINE_BOOL(tw2de_renut_core_layout, true, "Game/Enhancements",
                    "Renut's renderer on the Switch: at the first Swap the guest main thread (N&B's drawing thread, the "
                    "one that calls Direct3D) is pinned to core 0 and every other guest thread gets cores 1-2 "
                    "preferring 2 (the render thread is on core 1 at a higher priority), so no game thread time-slices "
                    "with it (Horizon slices a core's threads of one priority in 10 ms). sa2-nx: render thread 12.5 -> "
                    "11.5 ms and game thread 17.6 -> 17.3 ms with its other items. Off by default from package 36q (in "
                    "Ryujinx it hung the first Swap in 4 of 12 runs: RexSetGuestThreadCoreLayout re-masking running threads "
                    "under the object table's lock); on by default again since 2026-10-25 (the console runs of 2026-10-24/25 "
                    "with it on: no hang)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// tw2de (2026-11-05): see D3DDevice_Swap_hook's present closure.
REXCVAR_DEFINE_BOOL(tw2de_diag_bookkeeping_before_present, false, "Game/Diagnostics",
                    "Diagnostic: the render thread's frame bookkeeping (texture and stream-cache frames, resolution "
                    "latch, memory report) before the frame's present, as before 2026-11-05 (off: after it, while the GPU "
                    "draws the frame)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

using namespace renut::gpu;

bool FnxfXiiiLrLoadFadeHold();  // cpu/tw2de_load_fade_fix.cpp (tw2de_fix_load_fade)

// tw2de (2026-11-05): the render thread's per-frame bookkeeping (was inline before the present). Requires
// State().mutex.
static void FrameBookkeepingLocked() {
  namespace ft = tw2de::frame_timing;
  DrsFrameStartLocked();  // tw2de (2026-11-07): the frame's dynamic resolution, before FSR 3.1's jitter (below)
  PipelineFrameReportLocked(TextureFrameLocked());  // tw2de (2026-11-05): the frame just ended ([pipes])
  RenderWorkReportLocked(TextureFrameLocked(), render_thread::BusyMsThisFrame());  // tw2de (2026-11-05): [rtwork]
  AdvanceTextureFrameLocked();  // its parts timed inside (textures.cpp)
  AdvanceStreamCacheFrameLocked();  // likewise (draw.cpp)
  ft::PartScope part(ft::kPartLatch);
  LatchResolutionScaleLocked();
}

// Kernel exports the device code uses.
REX_IMPORT(__imp__rex_GetCurrentThreadId, GuestGetCurrentThreadId, u32());
REX_IMPORT(__imp__RtlInitializeCriticalSection, RtlInitializeCriticalSection, void(u32));
REX_IMPORT(__imp__KeQueryPerformanceFrequency, KeQueryPerformanceFrequency, u32());
REX_IMPORT(__imp__KeGetCurrentProcessType, KeGetCurrentProcessType, u32());
REX_IMPORT(__imp__VdGetCurrentDisplayGamma, VdGetCurrentDisplayGamma, void(u32, u32));

namespace {

// Scratch space packets go to: the inline writers in N&B's own code (D3D's
// header helpers), which reserve against m_pRingGuarantee. Large enough for
// the biggest single reservation; the guarantee margin is what inline writers
// assume is free without calling KickOff.
constexpr u32 kRingSinkSize = 4u << 20;
constexpr u32 kRingSinkGuaranteeMargin = 256u << 10;
// Scratch handed out for inline data (RingBufferDeviceAllocate), reused in a
// circle: nothing reads it either.
constexpr u32 kRingDataSize = 1u << 20;

// CDevice-private state Direct3D_CreateDevice (0x8264DF28) sets up, as byte
// offsets into the device allocation.
// Byte whose 0x80 bit marks a device without GPU hardware (its device-type-2
// path sets it); D3D's code skips hardware work for it.
constexpr u32 kDeviceOffsetFlags = 11068;
constexpr u8 kDeviceFlagNoHardware = 0x80;
// Byte whose 0x2 bit makes CDevice::SetFence (0x82278528) write each fence's
// completion value itself instead of waiting for the GPU to. The title device
// runs without it once created: its fences complete on the render thread.
constexpr u32 kDeviceOffsetFlags2 = 11069;
constexpr u8 kDeviceFlagImmediateFences = 0x02;
// Pointer to the completed-fence word IsFencePending / BlockOnFence read.
constexpr u32 kDeviceOffsetFenceCompletion = 11024;
// Nonzero while a KickOff is in progress (BlockOnFence does not kick then).
constexpr u32 kDeviceOffsetInKickOff = 13600;  // tw2de: XDK 20871 (tools/d3d_offsets_20871.py; N&B 13232)
// Side buffer (0x12C0 bytes) every device gets.
constexpr u32 kDeviceOffsetSideBuffer = 17136;  // tw2de (N&B 16728)
constexpr u32 kSideBufferSize = 0x12C0;
// Set to -1 by the device-type-2 path.
constexpr u32 kDeviceOffsetsMinusOne[] = {21968, 21972, 15340};  // tw2de (N&B 21560, 21564, 14936)
constexpr u32 kDeviceTypeNoHardware = 2;
// Copied from the global qword at 0x82F39B38 into every device.
constexpr u32 kDeviceOffsetGlobalQword = 11008;
constexpr u32 kGlobalQwordVa = 0x83555F38;  // TW2 (patched image, the constructor's ld at +0x20); LR 0x82F4C8F0 (N&B 0x82F39B38)
// Hardware-path fields: two critical sections, QueryPerformanceFrequency and
// its reciprocal as floats, and 41 words set to -1.
constexpr u32 kDeviceOffsetCriticalSection0 = 15348;  // tw2de (N&B 14944)
constexpr u32 kDeviceOffsetCriticalSection1 = 15376;  // tw2de (N&B 14972)
constexpr u32 kDeviceOffsetPerfFrequency = 21996;  // tw2de (N&B 21588)
constexpr u32 kDeviceOffsetTitleMinusOne = 23788;  // tw2de (N&B 23380)
// Import slot holding the address of the kernel's VdGlobalDevice variable.
constexpr u32 kVdGlobalDeviceImportSlot = 0x82000700;  // TW2 (all 27 uses in the matched D3D functions); LR 0x82000A70 (N&B 0x820007FC)

constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;

u32 g_ring_sink = 0;
}  // namespace
REXCVAR_DECLARE(bool, tw2de_diag_log);
REXCVAR_DECLARE(bool, log_diagnostics);  // tw2de (2026-10-24): sdk/src/system/xobject.cpp
REXCVAR_DEFINE_BOOL(tw2de_ring_scan, false, "Game/Renut",
                    "tw2de diagnostic: log the GPU packets the game's code writes into the ring stub itself (work the "
                    "renderer does not see: [ring] lines)");
namespace {
u32 g_ring_data = 0;
std::atomic<u32> g_ring_data_offset{0};

// Device blocks of released devices, for the next Direct3D_CreateDevice (the
// records heap never frees physical blocks). N&B creates and releases a pair
// of no-hardware devices around every section it loads.
std::mutex g_free_devices_mutex;
std::vector<u32> g_free_devices;

void WriteU32(u8 *device_bytes, u32 offset, u32 value) {
  *reinterpret_cast<be_u32 *>(device_bytes + offset) = value;
}

u32 LoadGuestU32(u32 va) {
  const auto *p = GuestPtr<const be_u32>(va);
  return p ? u32(*p) : 0;
}

// The newest fence queued for completion (the title device's).
std::atomic<u32> g_queued_fence{0};

// What CDevice::SetFence (0x82278528) does at a KickOff: the current fence
// covers the work issued so far, and the device moves on to the next. The
// fence completes when the render thread has read that work's data (and
// written its memexport results): until then the game must not reuse it.
// Without completing no resource tagged with a fence would stop being busy.
void KickFence(u8 *bytes) {
  const u32 fence = *reinterpret_cast<const be_u32 *>(bytes + d3d::kDeviceOffsetFenceTag);
  const u32 completion = *reinterpret_cast<const be_u32 *>(bytes + kDeviceOffsetFenceCompletion);
  WriteU32(bytes, d3d::kDeviceOffsetFenceTag, fence + 2);
  g_queued_fence.store(fence, std::memory_order_release);
  render_thread::QueueFenceCompletion(completion, fence, LastCallback());
}

// IsFencePending's test.
bool FencePending(const u8 *bytes, u32 fence) {
  const u32 tag = *reinterpret_cast<const be_u32 *>(bytes + d3d::kDeviceOffsetFenceTag);
  const u32 completion = *reinterpret_cast<const be_u32 *>(bytes + kDeviceOffsetFenceCompletion);
  const auto *word = GuestPtr<const be_u32>(completion);
  return word && tag - fence < tag - u32(*word);
}

// ---------------------------------------------------------------------------
// Device initialisation (N&B's D3D, natively)
// ---------------------------------------------------------------------------

#if 0  // tw2de: N&B's device initialisation, replaced by the game's own code (Direct3D_CreateDevice_hook)
// D3D::XenonGpu_Initialize (0x82663208): the register image's power-on
// values, everything dirty. (Its register writes go into the ring.)
void XenonGpuInitialize(native::Device d) {
  d.SetQ(0x2E30, 0x00000000FFFFFFFFull);
  for (u32 i = 0; i < 26; ++i)  // texture fetch constants: type 0
    d.SetW(native::off::TextureFetch + i * 24, d.W(native::off::TextureFetch + i * 24) & ~3u);
  for (u32 i = 0; i < 18; ++i) {  // vertex fetch constants: type 1
    const u32 offset = native::off::VertexFetch + i * 8;
    d.SetW(offset, (d.W(offset) & ~3u) | 1);
  }
  d.SetW(0x28BC, 0x20002000);
  d.SetW(0x29D4, 0xFF000);
  d.SetW(0x2A14, 0x10);
  d.SetW(native::off::ClipControl, d.W(native::off::ClipControl) | 0x80000);
  d.SetW(0x2984, 0xE);
  d.SetW(0x2A10, 0xE);
  d.SetW(0x296C, 8);
  d.SetW(0x29D8, 0xFF100);
  d.SetW(0x2954, 4);
  // PA_SU_SC_MODE_CNTL vtx_window_offset_enable: one-tile draws are in screen
  // space (see draw.cpp, ComputeViewport).
  d.SetW(native::off::ModeControl, d.W(native::off::ModeControl) | 0x10000);
  d.SetW(0x28CC, 0xFFFFFF);
  d.SetW(0x29C0, 4);
  d.SetW(0x2A48, 2);
  for (u32 word = 0; word < 5; ++word)
    d.SetPending(word, ~u64(0));
  d.SetW(0x2B24, 0xE);
}

// D3D::InitializeApiState (0x826597C8).
void InitializeApiState(native::Device d) {
  const u32 present_interval = d.W(0x351C);
  const u32 behavior_flags2 = d.W(0x5DAC);
  native::InitializeStateTables(d);
  d.SetW(0x2FA0, 5);
  d.SetW(0x2FA4, 1);
  native::SetScreenExtentQueryMode(d, 2);  // D3DSEQM_PRECLIP
  d.SetW(0x3090, 2);
  d.SetW(0x2FD8, 0x2A23B9);
  d.SetH(0x2FD4, 0);
  d.SetH(0x2FD6, 0);
  d.SetB(0x2FDC, 0);
  d.SetB(0x2FDD, 0);
  d.SetB(0x2FDE, 0);
  d.SetW(0x2FE4, ~0u);
  // Three zero bytes; N&B leaves the fourth from its stack.
  d.SetW(0x2FE8, 0);
  d.SetW(0x2FE0, 0x00FF0000);
  d.SetW(0x3084, 1);
  d.SetW(0x2FBC, 0);
  d.SetW(0x2FD0, 0);
  // The default vertex declaration is the device's own, at +0x2FA0.
  d.SetW(0x2E2C, d.va + 0x2FA0);
  d.Dirty(2, 0x80000);
  d.SetW(0x351C, present_interval);
  const u32 flags2 = d.W(0x5DAC);
  d.SetW(0x5DAC, (behavior_flags2 & 1) ? (flags2 | 1) : (flags2 & ~1u));
  d.SetW(native::off::PredicationSet, 0);
  native::UpdateTilePredicated(d);
  d.SetW(native::off::Predication, ~0u);
  d.SetW(native::off::RunPredicationState, 0);
  d.SetW(native::off::TilePredication, 0);
  d.SetW(native::off::RunPredication, 0);
  if (!(d.B(native::off::Flags) & native::kFlagsNoHardware))
    native::SetShaderGPRAllocation(d, 0, 0, 0);
}

// sub_8265F688: the scaler parameters (D3DPRESENT_PARAMETERS +0x60) the
// device keeps. N&B's code then derives the default scaling for the video
// mode and passes it to VdCallGraphicsNotificationRoutines: the display's.
void SetScalerParameters(native::Device d, const be_u32 *scaler) {
  u32 copy[14] = {};
  for (u32 i = 0; i < 6; ++i)
    copy[i] = scaler[i];
  copy[6] = copy[10] = scaler[6] ? 3 : 0;
  for (u32 i = 0; i < 14; ++i)
    d.SetW(0x3660 + i * 4, copy[i]);
  d.SetB(native::off::Flags2, d.B(native::off::Flags2) | 0x10);
}

void SetGammaRamp(native::Device d, const u16 *ramp);
void SetPWLGamma(native::Device d, const u16 *pwl);

// BOOL D3D::InitializePresentationParameters(CDevice*, D3DPRESENT_PARAMETERS*)
// [0x82659AA8]: the video mode, the automatic back/depth buffers and the
// presentation state. N&B's parameters (sub_823ED9E8) disable the automatic
// front buffer and depth buffer and ask for the back buffer.
bool InitializePresentationParameters(native::Device d, u32 parameters_va) {
  const auto *p = GuestPtr<const be_u32>(parameters_va);
  if (!p)
    return false;
  const u32 width = p[0];
  const u32 height = p[1];
  const u32 back_format = p[2];
  const u32 multisample = p[4];
  const u32 depth_format = p[10];
  u32 front_format = p[16];
  // The front buffer format, as the scanout reads it.
  if (front_format == 0 || front_format == 0x28280186u)
    front_format = 0x28280106u;
  else if (front_format == 0x18280186u)
    front_format = 0x18280106u;
  else if (front_format == 0x282801B6u)
    front_format = 0x28280136u;
  else if (front_format == 0x182801B6u)
    front_format = 0x18280136u;

  rex::system::X_VIDEO_MODE mode{};
  rex::kernel::xboxkrnl::VdQueryVideoMode(&mode);
  d.SetW(0x5428, u32(mode.display_width));
  d.SetW(0x5430, u32(mode.display_width));
  d.SetW(0x5434, u32(i64(float(mode.refresh_rate) + 0.5f)));
  d.SetW(0x542C, u32(mode.display_height));

  if (!p[15])  // DisableAutoFrontBuffer
    RGPU_ERROR("InitializePresentationParameters: an automatic front buffer is not supported");
  if (!p[14]) {  // DisableAutoBackBuffer
    const u32 surface = native::CreateSurface(width, height, back_format, multisample, 0);
    if (!surface)
      return false;
    d.SetW(native::off::AutoBackBuffer, surface);
    native::SetRenderTarget(d, 0, surface);
  }
  if (p[9]) {  // EnableAutoDepthStencil
    const u32 surface = native::CreateSurface(width, height, depth_format, multisample, 0);
    if (!surface)
      return false;
    d.SetW(native::off::AutoDepthStencil, surface);
    native::SetDepthStencilSurface(d, surface);
  }
  for (u32 i = 0; i < 0x7C / 4; ++i)
    d.SetW(0x35A8 + i * 4, p[i]);
  if ((front_format & 0x3FFC0000u) != 0x24900000u)
    d.SetW(0x3528, (front_format & 0x3F) | 0x28280100u);
  SetScalerParameters(d, p + 0x60 / 4);
  // The default gamma: linear, as a piecewise-linear ramp for the front
  // buffer formats 7 and 0x36 (0x32 counts as 6).
  u32 gamma_format = front_format & 0x3F;
  if (gamma_format == 0x32)
    gamma_format = 6;
  else if (gamma_format == 7)
    gamma_format = 0x36;
  u16 ramp[768];
  if (gamma_format == 7 || gamma_format == 0x36) {
    for (u32 k = 0; k < 128; ++k) {
      const u16 base = u16((0xFFFFu * k) / 0x7F);
      const u16 delta = u16((0xFFFFu * (k + 1)) / 0x7F - base);
      for (u32 c = 0; c < 3; ++c) {
        ramp[c * 256 + k * 2] = base;
        ramp[c * 256 + k * 2 + 1] = delta;
      }
    }
    SetPWLGamma(d, ramp);
  } else {
    for (u32 i = 0; i < 256; ++i) {
      const u16 value = u16((((0x3FFu * i) / 0xFF) & 0x3FF) << 6);
      ramp[i] = ramp[256 + i] = ramp[512 + i] = value;
    }
    SetGammaRamp(d, ramp);
  }
  d.SetW(0x4144, ~0u);
  return true;
}

// The hardware path (D3D__InitializeHardwareDevice 0x82659F30) minus the GPU:
// the device becomes the one D3D internals find through VdGlobalDevice, and
// gets the presentation state and per-device fields they read.
bool InitializeTitleDevice(native::Device d, u32 present_parameters) {
  RtlInitializeCriticalSection(d.va + kDeviceOffsetCriticalSection0);
  RtlInitializeCriticalSection(d.va + kDeviceOffsetCriticalSection1);
  d.SetW(16712, 0);

  // D3D reads the device through the kernel's VdGlobalDevice from any thread
  // (resource locks, blockers).
  if (const u32 global = LoadGuestU32(kVdGlobalDeviceImportSlot))
    *GuestPtr<be_u32>(global) = d.va;

  const float frequency = float(KeQueryPerformanceFrequency());
  const float period = frequency > 0.0f ? 1.0f / frequency : 0.0f;
  d.SetF(kDeviceOffsetPerfFrequency, frequency);
  d.SetF(kDeviceOffsetPerfFrequency + 4, period);
  for (u32 i = 0; i < 41; ++i)
    d.SetW(kDeviceOffsetTitleMinusOne + i * 4, 0xFFFFFFFFu);

  return !present_parameters || InitializePresentationParameters(d, present_parameters);
}

// D3D's CDevice teardown (0x8265A198) for our devices: they carry the
// no-hardware flag, which skips everything but unbinding. The side buffer is
// part of our device block, and N&B never gives a device a query block.
#endif
void UninitializeDevice(native::Device d);

// HRESULT Direct3D_CreateDevice(UINT Adapter, D3DDEVTYPE DeviceType, void *pUnused,
//     DWORD BehaviorFlags, D3DPRESENT_PARAMETERS *pPresentParameters,
//     IDirect3DDevice9 **ppReturnedDeviceInterface)   [the game 0x829CD638, XDK 2.0.9328]
// tw2de: the game's Direct3D initialises the device itself, in its "no hardware" mode (the device-type-2 path of
// the original: Flags bit 0x80), which skips every GPU access; only the hardware path's CPU-side state is added here.
// What the original does, in order (sub_82D07C58):
//   alloc 0x5F00 (sub_826CEB18) -> constructor sub_82D1D938 (ref count, global qword, thread id, title process,
//   side buffer) -> type 2: Flags |= 0x80, sub_82D14148 (ring = side buffer, Flags1 |= 0x20), sub_826D5BB8
//   (minus ones, XenonGpu_Initialize sub_82D1ECF8, InitializeApiState sub_82D1D280); otherwise
//   InitializeHardwareDevice sub_826D59A0 (critical sections, VdGlobalDevice, ring buffer, query blocks,
//   XenonGpu_Initialize, InitializePresentationParameters sub_82D1DC50, InitializeApiState, KickOff, the
//   performance frequency, D3D_ResetAllState sub_82D0BEF8).
// tw2de (2026-12-14): every one of these call targets was 0x1080 past the real entry in this image - the same
// shift the hook table itself had ("was sub_82D07C58, the table is 0x1080 high"). None of the old addresses is a
// function start here; each of the new ones is, and each old-minus-0x1080 lands exactly on its new one. The old
// addresses were in the tree at all only because tw2_manifest.toml declared them, which made the codegen emit a
// fragment at each: the one the hook called as the constructor (0x82D1D938) is thirty lines inside sub_82D1D8A0,
// a bitmap allocator, starting with a branch on registers it never sets and ending in blr. That is why device
// creation on the phone entered, ran, and never finished - it was running the middle of other functions.
// The vblank handler is the same story, and worse: 0x82D16430 is not a function start in this image and not even a
// branch target. It is the instruction after loc_82D1642C, inside sub_82D16278 (0x82D16278-0x82D169E0), and it was
// in the tree at all only because tw2_manifest.toml declared it, which made the codegen emit a fragment there. The
// vblank pump below now calls the real entry (see its comment); the declaration stays, because removing it changes
// the codegen config and the tree is a cache of that config, but nothing calls the fragment any more.
REX_EXTERN(__imp__sub_82D1C8B8);  // CDevice constructor (was 0x82D1D938)
REX_EXTERN(__imp__sub_82D130C8);  // ring = side buffer
REX_EXTERN(__imp__sub_82D1DC78);  // D3D::XenonGpu_Initialize
REX_EXTERN(__imp__sub_82D1CBD0);  // D3D::InitializePresentationParameters
REX_EXTERN(__imp__sub_82D1D280);  // D3D::InitializeApiState
REX_EXTERN(__imp__sub_82D0AE78);  // D3D::ResetAllState(CDevice*, BOOL)
REX_EXTERN(__imp__sub_82D068A8);  // D3DDevice_UnsetAll
REX_EXTERN(__imp__sub_82D21BE8);  // D3DDevice_SetPredication

extern "C" void* TW2_ResolveGuestFunction(uint32_t address);  // src/rex_boot.cpp: nullptr when the address is not callable
// tw2de (2026-12-17): what the title handed VdSetGraphicsInterruptCallback (src/tw2_import_overrides.cpp).
extern "C" uint32_t TW2_GraphicsInterruptCallback();
extern "C" uint32_t TW2_GraphicsInterruptContext();

// tw2de: the vertical blank. With no GPU there is no graphics interrupt (VdSetGraphicsInterruptCallback is a
// no-op without the SDK's graphics system), so a guest thread of the port's own makes the vblanks at 60 Hz: it
// counts them (+16952) and calls the title's vertical blank callback (device +16948, sub_827B10E0, which wakes the
// main thread at the vblank its frame limiter waits for). Its flip queue (+16908 / +16912) stays empty, because the
// hooked Swap presents itself, so it never touches the GPU registers.
//
// tw2de (2026-12-15): this used to call a "vblank handler" at 0x82D16430, and that address is the bug. The tree has
// no function start there and not even a branch target: it is the instruction after loc_82D1642C inside
// sub_82D16278, the function this port hooks as D3DDevice_Swap. Entering it there skips Swap's prologue, so its r31
// is whatever the host thread's context holds - zero - and Swap's own body ran with a null device: it called the
// ring buffer (sub_82D14DD8) with r3 = 0, every call was refused as "not a guest object", the guest body of each
// then dereferenced the 0 it had passed, and the recompiler's own null check trapped the process. That is the
// vblank thread's death three seconds in. The callback called below is the one the game registers for a vblank,
// and it gets the block the port's StartLateFrameNow already passes it: {vblank count, flips, 0}.
REXCVAR_DEFINE_INT32(tw2de_heartbeat_seconds, 5, "tw2de",
                     "Log swaps, draws and vblanks every N seconds while the renut renderer runs (0 = off)");
REXCVAR_DEFINE_BOOL(tw2de_stall_dump, true, "tw2de",
                    "PC: when no frame is presented for two heartbeats, log every thread's stack once (needs tw2de.pdb)");
// tw2de (2026-10-29, diagnostic): the game's vblanks from a 60 Hz timer of their own, as before 2026-10-27, instead
// of the display's refresh (A/B for the uneven frames of the prerendered movies).
REXCVAR_DEFINE_BOOL(tw2de_diag_vblank_timer, false, "Game/Diagnostics",
                    "tw2de diagnostic (2026-10-29): the game's vblanks from a 60 Hz timer, as before 2026-10-27, "
                    "not from the display's refresh");
// tw2de (2026-11-05): see StartVblankPump.
REXCVAR_DEFINE_INT32(tw2de_diag_vblank_lead_ms, 10, "Game/Diagnostics",
                     "Diagnostic: how many ms before the display's refresh the game's vblank comes (0: at the refresh, as "
                     "before 2026-11-05)");
std::atomic<uint64_t> g_tw2de_swaps{0}, g_tw2de_vblanks{0};

// tw2de (2026-11-10, FF XIII-2): the GPU callbacks (D3DDevice_InsertCallback) on a guest thread of their own as the
// render thread reaches them, as the console's GPU interrupt runs them. Before, only a guest thread entering a hook ran
// them (BlockOnFence, IsFencePending, Swap, draws), which FF XIII always did. FF XIII-2's frame (sub_82910538) inserts a
// callback that sets an event (sub_82A84D88: callback 828878C8, then a fence and a kick) and then waits on that event
// itself (sub_82A84DF8, KeWaitForSingleObject, no timeout): nobody entered a hook again, and the game stopped after
// its second frame (2026-11-10, rex_stall.log). Off: as before.
REXCVAR_DEFINE_BOOL(tw2de_renut_callback_thread, true, "Game/Enhancements",
                    "Renut's renderer: the game's GPU callbacks run on a thread of their own as soon as the GPU work "
                    "before them is done (FF XIII-2 waits for one without calling Direct3D again)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace {
// tw2de (2026-12-15): the caller frame a host thread has to leave for the guest code it calls.
//
// A host->guest call from these threads goes through rex::ppc::GuestToHostFunction, which sets the callee's r1 to this
// thread's r1 minus 0x70: linkage area and parameter save, nothing more. This thread's r1 is the TOP of its guest stack,
// so that 0x70 is the entire caller frame the game's code can write into - and the title's vblank callback (the
// vblank pump's call, device +16948) stores at 0xF0(r1). Every one of those stores lands above the top of the stack, in a page the runtime will not commit,
// and the guest re-executes it forever. That is the whole of the 02:32 log's 193 "write of guest 0x706F00F0" lines on
// thread 0xF80000DC, and it is the same store as the 00:42 run's 0x705100F0: enlarging the stack moved the top and left
// the overflow at exactly +0xF0. Reserving the frame once, when the thread starts, gives every guest call it makes the
// room its caller frame needs.
constexpr uint32_t kHostThreadCallerFrame = 0x2000;

// tw2de (2026-12-15): these lines go through the port's own logger, not the renderer's. The 03:22 export held only the
// port's tags for the live launch - not one line from [sys], [fs], [krnl] or [renut_gpu], all of which share the same
// file but arrive through the runtime's own sink - so a diagnostic on the renderer's logger cannot be trusted to appear
// in what he sends back. TW2_PortLog writes and flushes every line, and its output is always in the export.
extern "C" void TW2_PortLog(const char* msg);

std::atomic<uint64_t> g_vblank_handler_calls{0};

void PortLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void PortLog(const char* fmt, ...) {
  char line[512];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  TW2_PortLog(line);
}

void ReserveGuestCallerFrame(const char* who) {
  auto* ts = rex::runtime::ThreadState::Get();
  if (ts == nullptr) {
    PortLog("[%s] caller frame: no thread state on this thread; guest calls keep the 0x70 frame", who);
    return;
  }
  auto* ctx = ts->context();
  if (ctx == nullptr) {
    PortLog("[%s] caller frame: thread state has no guest context; guest calls keep the 0x70 frame", who);
    return;
  }
  const uint32_t before = ctx->r1.u32;
  // Only inside the guest stack heap: an r1 of 0 or of a host address means this thread has no guest stack yet, and
  // lowering it would write a wild value rather than reserve a frame.
  if (before < 0x70000000u || before >= 0x7F000000u) {
    PortLog("[%s] no guest stack to reserve a caller frame in (r1 0x%08X); guest calls keep the 0x70 frame", who, before);
    return;
  }
  ctx->r1.u32 = before - kHostThreadCallerFrame;
  PortLog("[%s] guest caller frame: r1 0x%08X -> 0x%08X (%u bytes below the top of the stack)", who, before,
          ctx->r1.u32, kHostThreadCallerFrame);
}

// tw2de (2026-12-15): the device's four dispatch slots, filled.
//
// The state setter sub_824756F0 reads a function pointer out of the device and calls it:
//     lwz  r3,0(r30)        ; the device
//     lwzx r11,r10,r9       ; table[index], the guest's own table at 0x8355B47C
//     lwz  r7,64(r11+r3)    ; device + table[index] + 64
//     mtcr r7 ; bctrl
// The 03:22 log printed that table: entries 0..3 are 0xD4, 0xD8, 0xDC, 0xE0, so the slots are device+0x114, 0x118,
// 0x11C and 0x120, and all four hold 0; entries 4..7 are 0, selecting device+0x40, which is 0 as well. Nothing in the
// game's own device constructor writes those four words - they are what the hardware-device initialiser the port
// replaces (sub_826D59A0) would have installed.
//
// tw2de (2026-12-16): the stub below used to answer 0 and drop the value. That is wrong twice over. The setter
// sub_824756F0 is a per-index state setter, not an error path: it maps the game's value (0, 1, 2, 3+) to the
// device's encoding (0, 0xF, 7, 0), calls the slot's function with (device, mapped value), and only after the call
// records the game's value in its own cache at obj[index + 9]. The call's result is never read - the store follows
// the bctrl directly - so answering 0 never "stopped" anything, but the state itself was thrown away: the guest
// recorded a state the device had never received, and every later reader of that state (the resolve maths among
// them) ran against a device that was never told. This records the value per slot, logs a line whenever a slot
// changes value (the first calls, and every 600th afterwards, so a title that sets state per frame cannot flood the
// log), and answers 1: nothing reads it, and 1 is the "handled" answer of the rest of this family, where 0 is
// failure. Reversible: it writes no guest memory, and the four slot words stay what they were.
constexpr uint32_t kDeviceDispatchSlots[] = {0x114, 0x118, 0x11C, 0x120};
constexpr uint32_t kDispatchStubAddress = 0x833D0000u;
std::atomic<uint64_t> g_dispatch_stub_calls{0};
// The state the game set, per slot, as the device received it (the mapped encoding, not the game's index).
std::atomic<uint32_t> g_dispatch_state[4] = {};

void DeviceDispatchStub(PPCContext& ctx, uint8_t* /*base*/) {
  const uint32_t device = static_cast<uint32_t>(ctx.r3.u32);
  const uint32_t value = static_cast<uint32_t>(ctx.r4.u32);
  const uint32_t index = static_cast<uint32_t>(ctx.r5.u32);
  const uint64_t n = g_dispatch_stub_calls.fetch_add(1, std::memory_order_relaxed) + 1;
  uint32_t previous = 0xFFFFFFFFu;
  bool changed = false;
  if (index < 4) {
    previous = g_dispatch_state[index].exchange(value, std::memory_order_relaxed);
    changed = previous != value;
  }
  if (n <= 8 || (changed && REXCVAR_GET(tw2de_dispatch_state_log)) || n % 600 == 0) {
    // The guest's own cache of this state (obj[index + 9], a word) is what it compares against next time; printing it
    // shows whether the guest and the port now agree.
    uint32_t cached = 0;
    const uint32_t cache_va = device + (index + 9) * 4;
    if (index < 16 && REX_KERNEL_MEMORY()->LookupHeap(cache_va) != nullptr)
      cached = u32(*GuestPtr<const be_u32>(cache_va));
    PortLog("[dispatch] state %llu: device 0x%08X slot %u (device+0x%X) value 0x%08X was 0x%08X, guest cache 0x%08X -> 1",
            static_cast<unsigned long long>(n), device, index, 0x114u + index * 4u, value, previous, cached);
  }
  ctx.r3.u64 = 1;
}

void StartCallbackThread(rex::system::KernelState *kernel) {
  if (!REXCVAR_GET(tw2de_renut_callback_thread))
    return;
  // tw2de (2026-12-15): a 64 KiB guest stack is not enough for the callbacks the game runs here - the 00:42 log
  // has the guest writing 0xF0 bytes past a stack that starts at 0x70500000, which is exactly the end of a 64 KiB
  // stack, and the same store repeats for the rest of the run. One megabyte, as a guest thread gets on the console.
  auto *thread = new rex::system::XHostThread(kernel, 1024 * 1024, 0, []() {
    tw2de::renut_gpu::PinCurrentThreadAndroid("callbacks", 1, 0);  // build 659: releases guest threads
    ReserveGuestCallerFrame("callbacks");
    for (;;) {
      // Asleep until a callback is inserted; then woken by the render thread's progress (a fence completed or a
      // callback reached) until none is left to run.
      if (!WaitForCallbacks(std::chrono::milliseconds(100)))
        continue;
      // Naming build: run what is already ready first; only wait for fence progress when
      // callbacks remain pending (the old order added up to 4+2 ms hold to ready ones).
      // Escape tw2-callback-old-order.txt restores the exact old order.
      static const bool callback_old_order =
          TW2_FlagFilePresent("tw2-callback-old-order.txt");
      if (callback_old_order) {
        if (!render_thread::WaitForFenceProgress(std::chrono::milliseconds(4)))
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        RunReadyCallbacks();
      } else {
        RunReadyCallbacks();
        if (CallbackPending() > 0) {
          // work690-cpu: WaitForCallbacks' predicate is "queue
          // non-empty", so with a callback pending but not reached
          // this loop re-enters at once; the only thing pacing it
          // was WaitForFenceProgress. When that returns false at
          // once (render thread not running / stopping) nothing
          // paced it at all and this thread spun on two mutexes
          // against the threads it waits for. Sleep 1 ms in
          // exactly that state; a reached callback is delayed by
          // at most that, and only while the render thread is
          // down. Escape restores the unpaced loop.
          static const bool no_idle_sleep =
              TW2_FlagFilePresent("tw2-no-callback-idle-sleep.txt");
          if (!render_thread::WaitForFenceProgress(
                  std::chrono::milliseconds(4)) &&
              !no_idle_sleep)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          RunReadyCallbacks();
        }
      }
    }
    return 0;
  });
  thread->set_name("tw2de GPU callbacks");
  thread->Create();
  RGPU_INFO("[callbacks] the game's GPU callbacks run on a thread of their own (tw2de_renut_callback_thread)");
}
}  // namespace

extern "C" void Tw2AudioMaybeStartPump() __attribute__((weak));  // renut_host_glue.cpp
extern "C" void Tw2MovieStallWatchdog() __attribute__((weak));  // tw2de_usm_ffmpeg.cpp
extern "C" void Tw2VulkanDrawCounters(uint64_t *out) __attribute__((weak));  // plume_vulkan.cpp

void StartVblankPump(u32 device_va) {
  static bool started = false;
  if (started)
    return;
  auto *kernel = rex::system::kernel_state();
  // work969: started latched before this check, so one call with no
  // kernel yet refused the vblank + callback threads for the whole
  // process. Latch only once they are actually being started.
  if (!kernel)
    return;
  started = true;
  StartCallbackThread(kernel);
  // tw2de (2026-10-27): the vblanks follow the display's refresh (its vsync event: display_sync.cpp WaitRefresh),
  // not a 60 Hz timer of our own. The game's limiter wakes its main thread at a vblank and the image shows at the next
  // refresh after it is done; on a timer, its phase to the real refresh slid as the two clocks drifted, so at 30 fps a
  // frame finished just after a refresh waited almost one more, and now and then one stayed three refreshes and the
  // next one (uneven frames). With no refresh for 1.5 periods (the display asleep, no vsync event) the timer ticks
  // instead, until a refresh comes again.
  tw2de::display_sync::Start();
  auto *thread = new rex::system::XHostThread(kernel, 1024 * 1024, 0, [device_va]() {
#if defined(__ANDROID__)
    // work1010c: this thread was the one pacing thread with no placement at
    // all (the Switch vsync thread runs at the render priority on the
    // background core): it floats across all eight cores, little included,
    // runs the guest vblank callback inline and does the 5 s heartbeat
    // logging in the same loop. Opt-in tier 1 / nice-4 under
    // tw2-sched-boost.txt; the [sched-census] line below prices the wake
    // and work spans before that is ever asked for.
    if (tw2de::renut_gpu::SchedBoostOn())
      tw2de::renut_gpu::PinCurrentThreadAndroid("vblank", 1, -4);
    else
      tw2de::renut_gpu::PrioCensusCurrentThread("vblank");  // work1013a census, log-only
#endif
    ReserveGuestCallerFrame("vblank");
    using clock = std::chrono::steady_clock;
    const auto period = std::chrono::nanoseconds(1000000000LL / 60);
    auto next = clock::now() + period;
    uint64_t seen = tw2de::display_sync::WaitRefresh(UINT64_MAX, 0);
    bool following = false;  // refreshes came lately
    // tw2de (2026-12-29, Android): the refresh time seen since the last guest vblank (see the tick below).
    constexpr int64_t kVblankPeriodNs = int64_t(1000000000ull / 60);
    int64_t vblank_credit_ns = 0;
    // work695-move: guest vblanks already earned by refreshes that arrived
    // while this thread was late waking, still to deliver. The old code
    // credited one refresh however many the count had jumped (the comment
    // below said so), so a wake later than one refresh period (8.3 ms at
    // 120 Hz: this thread also runs the guest vblank callback and the 5 s
    // heartbeat) silently dropped the other refreshes' time and the next
    // guest vblank landed a refresh late, stretching the game's limiter.
    // Now the whole jump is credited and any vblank beyond this turn's is
    // delivered on the next turns without waiting for another refresh
    // (capped, so a suspend does not burst). Escape
    // tw2-no-vblank-debt.txt restores crediting one refresh exactly.
    uint64_t vblank_debt = 0;
    uint64_t vblank_late_wakes = 0, vblank_extra = 0;
    // work1010c census (log-only, escape tw2-no-sched-census.txt): what this
    // thread's own scheduling costs -- turn work after the refresh wait
    // returns, the guest callback's inline duration, the heartbeat block's
    // duration, and the delivered tick interval's spread. One line per 300
    // ticks. Kill: work/callback/heartbeat p95-equivalents (max here, mean
    // beside it) all under 0.5 ms and tick interval within 16.7+-1 ms means
    // this thread's placement is not a movement lever; do not enable boost
    // for it. A heartbeat max over 4 ms names logging-on-the-pacing-thread
    // as its own defect whatever the means say.
    static const bool no_sched_census =
        TW2_FlagFilePresent("tw2-no-sched-census.txt");
    uint64_t census_ticks = 0, census_work_us = 0, census_work_max_us = 0;
    uint64_t census_cb_us = 0, census_cb_max_us = 0, census_cb_n = 0;
    uint64_t census_beat_us = 0, census_beat_max_us = 0, census_beat_n = 0;
    double census_tick_min_ms = 1e9, census_tick_max_ms = 0;
    clock::time_point census_prev_tick{};
    for (;;) {
      const auto now = clock::now();
      static const bool no_vblank_debt = TW2_FlagFilePresent("tw2-no-vblank-debt.txt");
      const bool from_debt = vblank_debt > 0 && !no_vblank_debt;
      // tw2de (2026-10-29): tw2de_diag_vblank_timer: no refresh is ever seen, the timer below ticks.
      const bool timer_only = REXCVAR_GET(tw2de_diag_vblank_timer);
      if (timer_only)
        following = false;
      const uint64_t count = from_debt || timer_only
                                 ? seen
                                 : tw2de::display_sync::WaitRefresh(
                                       seen, uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                          (following ? now + period * 3 / 2 : std::max(next, now)) -
                                                          now)
                                                          .count()));
      bool tick = true;  // this turn carries a guest vblank
      if (from_debt) {
        --vblank_debt;  // an earned vblank, delivered now (see above)
      } else if (count != seen) {
        const uint64_t refreshes = count - seen;  // >1 after a late wake
        seen = count;
        following = true;
        next = clock::now() + period;
        // tw2de (2026-12-29, Android): the guest's vblanks stay 60 Hz whatever the panel's refresh. The game's own
        // limiter counts them (its swap callback waits 2), so one vblank per refresh on a 120 Hz panel would ask for
        // 60 fps the game cannot reach, and its frames would land wherever they finished; one vblank every second
        // refresh keeps its 2-vblank frame at 4 refreshes, each frame starting on a refresh. Escape
        // tw2-no-vblank-scale.txt (a vblank per refresh, as before).
        static const bool no_vblank_scale = TW2_FlagFilePresent("tw2-no-vblank-scale.txt");
        if (!no_vblank_scale) {
          const uint64_t refresh_period = tw2de::display_sync::RefreshPeriodNs();
          if (refresh_period) {
            // work695-move: credit every refresh in the jump (one under
            // the escape, as before). Signed credit: the rounding below
            // can leave it negative, which the old unsigned arithmetic
            // only handled by wraparound.
            const uint64_t credited = no_vblank_debt ? 1 : refreshes;
            vblank_credit_ns += int64_t(credited * refresh_period);
            if (vblank_credit_ns + int64_t(refresh_period / 2) < kVblankPeriodNs) {
              tick = false;
            } else {
              uint64_t due = 1 + uint64_t(vblank_credit_ns + int64_t(refresh_period / 2) -
                                          kVblankPeriodNs) /
                                     uint64_t(kVblankPeriodNs);
              if (due > 3)
                due = 3;  // a suspend's worth of vblanks is not owed
              vblank_credit_ns -= int64_t(due) * kVblankPeriodNs;
              if (vblank_credit_ns > kVblankPeriodNs)
                vblank_credit_ns = kVblankPeriodNs;  // the cap above forgave the rest
              if (!no_vblank_debt && refreshes > 1) {
                ++vblank_late_wakes;
                vblank_extra += due - 1;
                if (vblank_late_wakes == 1 || vblank_late_wakes % 300 == 0)
                  PortLog("[vblank-debt] %llu late wakes (refresh count jumped by >1), %llu "
                          "extra guest vblanks delivered without waiting for another refresh "
                          "(escape tw2-no-vblank-debt.txt)",
                          (unsigned long long)vblank_late_wakes,
                          (unsigned long long)vblank_extra);
              }
              vblank_debt += due - 1;
            }
          }
        }
        // tw2de (2026-11-05): the game's vblank a little before the next refresh, not at this one. The game's limiter
        // starts a frame at a vblank and the display can show it 3 refreshes later (50 ms at 30 fps): in heavy scenes
        // its CPU frame (~44 ms) and the GPU's work left after the Swap (~11 ms) passed that by 3-8 ms, and every
        // second or third frame stayed a refresh longer (tw2de_diag_vsync_timing run 2c391440, 12:04: 39 drops in
        // 10 s, all "late: GPU" by +0.3..+8 ms). Starting the frame 10 ms before the refresh gives it 60 ms; the frames
        // still come every 2 refreshes, locked to the display (the time comes from its refresh), 10 ms more latency.
        int lead_ms = std::clamp(REXCVAR_GET(tw2de_diag_vblank_lead_ms), 0, 15);
#if defined(__ANDROID__)
        // tw2de (2026-12-29): the lead is a Switch tuning: it moves the vblank before the refresh the frame's image is
        // taken at, which buys that much jitter before a slot is missed, at one refresh of latency. The phase lock is
        // what the Android fix needs, and the frame starts on the refresh without it, so 0 here unless
        // tw2-vblank-lead.txt asks for the cvar's value.
        static const bool want_lead = TW2_FlagFilePresent("tw2-vblank-lead.txt");
        if (!want_lead)
          lead_ms = 0;
#endif
        if (tick && lead_ms > 0)
          std::this_thread::sleep_until(next - std::chrono::milliseconds(lead_ms));
      } else {
        following = false;
        vblank_credit_ns = 0;
        vblank_debt = 0;  // work695-move: the timer path owes nothing
        if (clock::now() < next)
          std::this_thread::sleep_until(next);
        next += period;
        if (clock::now() > next + period * 4)
          next = clock::now() + period;  // fell behind (debugger, suspend): no burst of vblanks
      }
      // work1010c: stamped after every wait/sleep leg above, so turn work
      // is callback + heartbeat + bookkeeping, never the refresh wait.
      const auto census_woke = clock::now();
      // tw2de (2026-12-16): the audio pump thread is created here, on this host thread, not inside the guest's
      // XAudioRegisterRenderDriverClient call (see renut_host_glue.cpp).
      Tw2AudioMaybeStartPump();
      // 2026-12-25 (572 loading): movie-finish watchdog, 1 Hz inside.
      // The player tick stops during loading; vblanks do not.
      if (Tw2MovieStallWatchdog)
        Tw2MovieStallWatchdog();
      if (tick && Video::GuestDevice() == device_va) {
        tw2de::frame_interval::NoteGameVblank();  // tw2de (2026-11-05, seen17): StartLateFrameNow's next vblank
        // tw2de (2026-12-15): the vblank itself: the device's count (+16952, what Swap's own interrupt keeps) and
        // the title's vertical blank callback (+16948) with the block StartLateFrameNow passes it.
        auto* vblank_count = GuestPtr<be_u32>(device_va + 16952);
        const u32 now = u32(*vblank_count) + 1;
        *vblank_count = now;
        // tw2de (2026-12-16): the title keeps its vertical blank callback in its own global, not in the device block
        // this port allocates. The image has exactly two stores of +0x4234: 0x830B3030 sets the callback there
        // (`stw r11, 0x4234(r10)` with r10 = 0x83770000, the value built by sub_82F7E978 with 0x8220FDC4), and
        // 0x8337AFD8 zeroes the same word. The 17:31 and 18:0x runs both show this pump ticking to 361 with
        // "callback 0x00000000" while the title had registered one, so read the title's global first and keep the
        // device field as the fallback for a title that writes it.
        // tw2de (2026-12-17): 0x83774234 is NOT the title's vblank callback, and reading it was wrong. The image
        // touches that word in exactly two places - a setter at 0x830B3030 that stores the result of
        // sub_82F7E978(0x8220FDC4) there, and a clear at 0x8337AFE0 - and nothing reads it with a direct base at all.
        // The descriptor at 0x8220FDC4 is UTF-16 game text ("MoveFPFollowPath", "MoveFPFollowNode", ...), so the word
        // belongs to the game's own globals at 0x83770000; its 0x19F is game data that happens to sit at the same
        // displacement as the device's +0x4234. What the title really registers is the graphics interrupt callback,
        // through the VdSetGraphicsInterruptCallback import, and the port used to drop it.
        const u32 device_callback = u32(*GuestPtr<const be_u32>(device_va + 16948));
        const u32 gfx_callback = TW2_GraphicsInterruptCallback();
        const u32 gfx_context = TW2_GraphicsInterruptContext();
        const u32 callback = device_callback != 0 ? device_callback : gfx_callback;
        static const u32 vblank_data = records::AllocPhysicalBlock(0x40);
        if (callback != 0 && vblank_data != 0) {
          auto* data = GuestPtr<be_u32>(vblank_data);
          data[0] = now;
          data[1] = u32(*GuestPtr<const be_u32>(device_va + 16976));
          data[2] = 0u;
          // The graphics interrupt callback takes the context the title handed to VdSetGraphicsInterruptCallback;
          // the device's own vblank callback takes the block StartLateFrameNow passes it.
          const u32 argument = device_callback != 0 ? vblank_data : gfx_context;
          // tw2de (2026-12-16, the 23:3x abort): through the port's resolver, not ResolveIndirectFunction. That one
          // answers rex::runtime::InvalidFunctionTrap - a non-null pointer - for every address it does not know, and
          // calling the trap is REX_FATAL -> std::abort: the run died on this thread with InvalidFunctionTrap at the
          // top of its chain. The resolver answers nullptr for an address that is neither a port stub nor a registered
          // function, and that case is said out loud once instead of being called.
          // work690-cpu: same address every vblank (60/s); cache the
          // resolution on this thread instead of taking the
          // dispatcher's mutex through GetFunction each tick.
          // Escape tw2-no-callback-resolve-cache.txt (shared with
          // callbacks.cpp / SwapInterrupt).
          static const bool no_resolve_cache =
              TW2_FlagFilePresent("tw2-no-callback-resolve-cache.txt");
          thread_local uint32_t cached_callback = 0;
          thread_local PPCFunc* cached_function = nullptr;
          PPCFunc* function = nullptr;
          if (!no_resolve_cache && cached_callback == callback) {
            function = cached_function;
          } else {
            function = reinterpret_cast<PPCFunc*>(
                TW2_ResolveGuestFunction(callback));
            if (!no_resolve_cache && function != nullptr) {
              cached_callback = callback;
              cached_function = function;
            }
          }
          if (function) {
            const auto census_cb_start = clock::now();
            rex::ppc::GuestToHostFunction<void>(function, argument);
            if (!no_sched_census) {
              const uint64_t us = uint64_t(
                  std::chrono::duration_cast<std::chrono::microseconds>(
                      clock::now() - census_cb_start)
                      .count());
              census_cb_us += us;
              census_cb_max_us = std::max(census_cb_max_us, us);
              ++census_cb_n;
            }
          } else {
            static std::atomic<u32> said{0};
            if (said.exchange(callback) != callback) {
              PortLog("[vblank] callback 0x%08X is not a registered guest function (no dispatch entry, no import "
                      "stub); it is not called",
                      callback);
            }
          }
        }
        g_tw2de_vblanks.fetch_add(1, std::memory_order_relaxed);
        // tw2de (2026-12-15): the proof that the reserved frame is in use, and that the callback is the one the
        // game registered. One line every 120 vblanks (about two seconds at 60 Hz) says how many this thread made,
        // the count it wrote, the callback it called and where r1 sits now. A run with a store past the top of the
        // stack would have stopped at the first violation instead.
        const uint64_t handled = g_vblank_handler_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        // tw2de (2026-12-16): the first three vblanks print too, so a run that dies early still says which callback
        // the title had installed and whether it resolved.
        if (handled <= 3 || handled % 120 == 1) {
          auto* ts = rex::runtime::ThreadState::Get();
          PortLog("[vblank] vblanks pumped: %llu, count %u, callback 0x%08X (device 0x%08X, graphics interrupt "
                  "0x%08X ctx 0x%08X), r1 now 0x%08X (frame of %u bytes below the top)",
                  static_cast<unsigned long long>(handled), now, callback, device_callback, gfx_callback, gfx_context,
                  ts && ts->context() ? ts->context()->r1.u32 : 0u, kHostThreadCallerFrame);
        }
        // tw2de (2026-11-05, tw2de_diag_vsync_timing): the device's vblank counter (+16756) after the handler.
        if (tw2de::frame_timing::On())
          tw2de::frame_timing::NoteVblank(u32(*GuestPtr<const be_u32>(device_va + 16952)));
      }
      const auto census_beat_start = clock::now();  // work1010c
      const int beat = REXCVAR_GET(tw2de_heartbeat_seconds);
      static auto last_beat = clock::now();
      static uint64_t last_swaps = 0, last_draws = 0, last_dropped = 0, last_vblanks = 0;
      if (beat > 0 && clock::now() - last_beat >= std::chrono::seconds(beat)) {
        last_beat = clock::now();
        const uint64_t swaps = g_tw2de_swaps.load(), draws = g_tw2de_draws.load(),
                       dropped = g_tw2de_draws_dropped.load(), vblanks = g_tw2de_vblanks.load();
        // tw2de (2026-10-26, diagnostic): the game's calls as the hooks saw them (totals).
        uint64_t h[6];
        for (int i = 0; i < 6; ++i)
          h[i] = g_tw2de_hook_counts[i].load(std::memory_order_relaxed);
        // tw2de (2026-12-15): through the port's own logger, and no longer behind the renderer's diagnostics cvar. The
        // run that survived twenty seconds came back with no heartbeat line at all, because that gate is off in the
        // phone's install - and this is the one line that says whether frames are being submitted at all.
        PortLog("[tw2de] last %d s: %llu swaps, %llu draws (%llu dropped), %llu vblanks; totals %llu swaps %llu draws "
                "| hooks: draws %llu (%llu skipped, %llu recorded), clears+resolves %llu (%llu skipped, %llu recorded); "
                "drawn %llu; renderer ready %d",
                beat, static_cast<unsigned long long>(swaps - last_swaps),
                static_cast<unsigned long long>(draws - last_draws),
                static_cast<unsigned long long>(dropped - last_dropped),
                static_cast<unsigned long long>(vblanks - last_vblanks), static_cast<unsigned long long>(swaps),
                static_cast<unsigned long long>(draws), static_cast<unsigned long long>(h[0]),
                static_cast<unsigned long long>(h[1]), static_cast<unsigned long long>(h[2]),
                static_cast<unsigned long long>(h[3]), static_cast<unsigned long long>(h[4]),
                static_cast<unsigned long long>(h[5]), static_cast<unsigned long long>(TW2_DrawsExecuted()),
                int(Video::HostReady()));
        // tw2de (2026-12-21): what plume actually recorded, next to what the hooks saw. The hook counters say what the
        // guest asked for; these say what reached the command buffer, how many vertices and indices it covered, and how
        // many draws were empty - a frame of zero-vertex draws is black and every other counter still climbs.
        if (Tw2VulkanDrawCounters != nullptr) {
          static uint64_t last_vk[6] = {};
          uint64_t vk[6] = {};
          Tw2VulkanDrawCounters(vk);
          PortLog("[tw2de] vulkan %d s: draws %llu (%llu empty, %llu vertices), indexed %llu (%llu empty, %llu indices)",
                  beat, static_cast<unsigned long long>(vk[0] - last_vk[0]),
                  static_cast<unsigned long long>(vk[2] - last_vk[2]),
                  static_cast<unsigned long long>(vk[1] - last_vk[1]),
                  static_cast<unsigned long long>(vk[3] - last_vk[3]),
                  static_cast<unsigned long long>(vk[5] - last_vk[5]),
                  static_cast<unsigned long long>(vk[4] - last_vk[4]));
          for (int i = 0; i < 6; ++i)
            last_vk[i] = vk[i];
        }
        // tw2de (2026-12-15): where every guest thread is, straight out of the kernel's own object table. A run that
        // survives and draws nothing has to say which thread is stuck and where: the runtime's access-violation line
        // names the address and the thread handle but not the guest's registers, and the host PC it prints cannot be
        // resolved from a log. This is the same fact from the other side, every heartbeat.
        // Perf (2026-12-25, 572 log): this dump was 2,862 of 17,052 lines
        // (every guest thread, every 5 s heartbeat, each line a logcat
        // write plus two fflush()ed files, one on FUSE). First three
        // beats and every 12th (60 s) keep the stuck-thread fact; a
        // stalled swap count still dumps via the quiet-beats path below.
        static int beat_count = 0;
        const bool dump_threads = (++beat_count <= 3) || (beat_count % 12 == 0) || swaps == last_swaps;
        if (dump_threads) {
        if (auto* kernel = rex::system::kernel_state()) {
          if (auto* table = kernel->object_table()) {
            for (auto& guest_thread : table->GetObjectsByType<rex::system::XThread>()) {
              if (!guest_thread)
                continue;
              auto* ts = guest_thread->thread_state();
              if (ts == nullptr || ts->context() == nullptr)
                continue;
              const auto& c = *ts->context();
              PortLog("[threads] guest %08X: lr 0x%08X r1 0x%08X r3 0x%08X r4 0x%08X",
                      static_cast<unsigned>(guest_thread->handle()), static_cast<unsigned>(c.lr), c.r1.u32,
                      static_cast<unsigned>(c.r3.u64), static_cast<unsigned>(c.r4.u64));
            }
          }
        }
        }
        // No frame for two beats in a row after the game has presented: log every thread's stack, once.
        static int quiet_beats = 0;
        static bool dumped = false;
        quiet_beats = (swaps == last_swaps && swaps > 0) ? quiet_beats + 1 : 0;
        if (quiet_beats >= 2 && !dumped && REXCVAR_GET(tw2de_stall_dump)) {
          dumped = true;
          FnxfXiiiLrDumpThreadStacks();
        }
        last_swaps = swaps; last_draws = draws; last_dropped = dropped; last_vblanks = vblanks;
        if (!no_sched_census) {
          const uint64_t us = uint64_t(
              std::chrono::duration_cast<std::chrono::microseconds>(
                  clock::now() - census_beat_start)
                  .count());
          census_beat_us += us;
          census_beat_max_us = std::max(census_beat_max_us, us);
          ++census_beat_n;
        }
      }
      // work1010c census accounting, once per delivered tick.
      if (!no_sched_census && tick) {
        const auto census_now = clock::now();
        const uint64_t work_us = uint64_t(
            std::chrono::duration_cast<std::chrono::microseconds>(
                census_now - census_woke)
                .count());
        census_work_us += work_us;
        census_work_max_us = std::max(census_work_max_us, work_us);
        if (census_prev_tick != clock::time_point{}) {
          const double ms =
              std::chrono::duration<double, std::milli>(census_now -
                                                        census_prev_tick)
                  .count();
          census_tick_min_ms = std::min(census_tick_min_ms, ms);
          census_tick_max_ms = std::max(census_tick_max_ms, ms);
        }
        census_prev_tick = census_now;
        if (++census_ticks >= 300) {
          PortLog("[sched-census] vblank 300 ticks: turn work mean %.3f ms "
                  "max %.3f, callback n %llu mean %.3f max %.3f, heartbeat "
                  "n %llu mean %.3f max %.3f, tick interval %.2f..%.2f ms "
                  "(escape tw2-no-sched-census.txt)",
                  double(census_work_us) / 300000.0,
                  double(census_work_max_us) / 1000.0,
                  (unsigned long long)census_cb_n,
                  census_cb_n ? double(census_cb_us) / double(census_cb_n) /
                                    1000.0
                              : 0.0,
                  double(census_cb_max_us) / 1000.0,
                  (unsigned long long)census_beat_n,
                  census_beat_n ? double(census_beat_us) /
                                      double(census_beat_n) / 1000.0
                                : 0.0,
                  double(census_beat_max_us) / 1000.0, census_tick_min_ms,
                  census_tick_max_ms);
          census_ticks = census_work_us = census_work_max_us = 0;
          census_cb_us = census_cb_max_us = census_cb_n = 0;
          census_beat_us = census_beat_max_us = census_beat_n = 0;
          census_tick_min_ms = 1e9;
          census_tick_max_ms = 0;
        }
      }
    }
    return 0;
  });
  thread->set_name("tw2de vblank");
  thread->Create();
}

u32 Direct3D_CreateDevice_hook(u32 /*adapter*/, u32 device_type, u32 /*unused*/,
                               u32 behavior_flags, u32 present_parameters,
                               mapped_u32 out_device) {
  // tw2de (2026-12-10): unconditional, because "did the guest reach device creation at all" is the first thing
  // a silent run has to answer, and this hook is the only place that can answer it. Nothing in the log above
  // says whether the guest ever called this.
  RGPU_INFO("[d3d] Direct3D_CreateDevice entered: type {} behavior flags {:#010x}", device_type, behavior_flags);
  if (out_device)
    *out_device = 0u;

  if (!records::Init())
    return kE_OUTOFMEMORY;

  // The device and its fence word share one block of our own guest memory (64 KiB aligned).
  static_assert(d3d::kDeviceAllocSize % d3d::kDeviceAlignment == 0);
  constexpr u32 kFenceOffset = d3d::kDeviceAllocSize + ((kSideBufferSize + 0x7F) & ~0x7Fu);
  constexpr u32 kBlockSize = kFenceOffset + 0x80;
  u32 block_va = 0;
  {
    std::lock_guard lock(g_free_devices_mutex);
    if (!g_free_devices.empty()) {
      block_va = g_free_devices.back();
      g_free_devices.pop_back();
    }
  }
  if (!block_va)
    block_va = records::AllocPhysicalBlock(kBlockSize);
  const u32 device_va = block_va;
  const u32 fence_va = block_va ? device_va + kFenceOffset : 0;
  if (!g_ring_sink)
    g_ring_sink = records::AllocPhysicalBlock(kRingSinkSize);
  if (!g_ring_data)
    g_ring_data = records::AllocPhysicalBlock(kRingDataSize);
  if (!device_va || !g_ring_sink || !g_ring_data) {
    RGPU_ERROR("Direct3D_CreateDevice: guest allocation failed");
    return kE_OUTOFMEMORY;
  }
  std::memset(GuestPtr<u8>(device_va), 0, kBlockSize);
  // tw2de (2026-12-14): read back what was just written. If this line is not all zeros the block the port
  // writes is not the block the guest reads, which is exactly what the 2026-12-14 16:55 log showed (0xFF
  // everywhere at creation while the constructor's own writes at +60 had landed).
  {
    const be_u32 *w = GuestPtr<const be_u32>(device_va);
    RGPU_INFO("device block at {:#010x} after memset: {} {} {} {} | {} {} {} {} (zeros mean the port and the guest "
              "agree on this memory)",
              device_va, u32(w[0]), u32(w[1]), u32(w[2]), u32(w[3]), u32(w[4]), u32(w[5]), u32(w[6]), u32(w[7]));
  }
  std::memset(GuestPtr<u8>(g_ring_sink), 0, kRingSinkSize);

  native::Device d = native::DeviceAt(device_va);
  auto *bytes = d.bytes;
  const bool title_device = device_type != kDeviceTypeNoHardware;

  // The original constructor: reference count 1, the global qword, the creating thread, the title-process flag and
  // the side buffer (from the game's heap).
  if (!rex::ppc::GuestToHostFunction<u32>(__imp__sub_82D1C8B8, device_va)) {
    RGPU_ERROR("Direct3D_CreateDevice: the device constructor failed");
    return kE_OUTOFMEMORY;
  }
  WriteU32(bytes, kDeviceOffsetFenceCompletion, fence_va);
  if (title_device) {
    if (!(behavior_flags & 0x100) && !(behavior_flags & 0x3F000000))
      behavior_flags |= 0xC000000;
    WriteU32(bytes, d3d::kDeviceOffsetBehaviorFlags, behavior_flags);
  }
  for (u32 offset : kDeviceOffsetsMinusOne)
    if (!title_device || offset != kDeviceOffsetsMinusOne[2])
      WriteU32(bytes, offset, 0xFFFFFFFFu);
  // Both kinds run without GPU hardware, and fences complete as they are written until the device is set up.
  bytes[kDeviceOffsetFlags] |= kDeviceFlagNoHardware;
  bytes[kDeviceOffsetFlags2] |= kDeviceFlagImmediateFences;
  rex::ppc::GuestToHostFunction<void>(__imp__sub_82D130C8, device_va);
  native::RewindRing(d);

  if (title_device) {
    // The CPU side of InitializeHardwareDevice (sub_826D59A0).
    RtlInitializeCriticalSection(d.va + kDeviceOffsetCriticalSection0);
    RtlInitializeCriticalSection(d.va + kDeviceOffsetCriticalSection1);
    d.SetB(native::off::Flags2, d.B(native::off::Flags2) | 4);
    d.SetW(17120, 0);  // sub_826D5898
    if (const u32 global = LoadGuestU32(kVdGlobalDeviceImportSlot))
      *GuestPtr<be_u32>(global) = d.va;
  }
  rex::ppc::GuestToHostFunction<void>(__imp__sub_82D1DC78, device_va);
  if (title_device && present_parameters &&
      !rex::ppc::GuestToHostFunction<u32>(__imp__sub_82D1CBD0, device_va, present_parameters)) {
    RGPU_ERROR("Direct3D_CreateDevice: InitializePresentationParameters failed");
    return kE_OUTOFMEMORY;
  }
  rex::ppc::GuestToHostFunction<void>(__imp__sub_82D1D280, device_va);
  if (title_device) {
    const float frequency = float(KeQueryPerformanceFrequency());
    d.SetF(kDeviceOffsetPerfFrequency, frequency);
    d.SetF(kDeviceOffsetPerfFrequency + 4, frequency > 0.0f ? 1.0f / frequency : 0.0f);
    for (u32 i = 0; i < 41; ++i)
      d.SetW(kDeviceOffsetTitleMinusOne + i * 4, 0xFFFFFFFFu);
    rex::ppc::GuestToHostFunction<void>(__imp__sub_82D0AE78, device_va, 0u);
  }
  native::RewindRing(d);
  if (title_device)
    bytes[kDeviceOffsetFlags2] &= u8(~kDeviceFlagImmediateFences);

  if (out_device)
    *out_device = device_va;
  if (title_device) {
    Video::SetGuestDevice(device_va);
    StartVblankPump(device_va);
  }
  // tw2de (2026-12-10): unconditional for the same reason as the entry line above: the absence of this line in a
  // silent run has to mean the guest never got here, not that a diagnostic flag was off.
  RGPU_INFO("Guest D3D device (type {}) created at {:#010x}", device_type, device_va);
  // tw2de (2026-12-14): the engine keeps its own big block behind the global at 0x838624C8 and addresses a
  // sub-object at +0xA2E14 of it. In the 18:07 run the crash's dispatch object was exactly device_va, which
  // would mean our block sits inside that one; this line says whether the two are close.
  // tw2de (2026-12-14): the three numbers that decide what the guest dispatches on, printed unconditionally -
  // the previous attempt put this behind "if (the global is non-zero)" and the line never appeared, which cost
  // a run. Every read is checked against the memory map first, so an unmapped address prints as unmapped
  // instead of faulting: this probe must never be able to stop the boot.
  {
    const auto mapped_read = [](u32 va) -> long long {
      if (!va)
        return -1;
      if (!REX_KERNEL_MEMORY()->LookupHeap(va))
        return -2;  // unmapped
      return static_cast<long long>(u32(*GuestPtr<const be_u32>(va)));
    };
    const u32 engine = LoadGuestU32(0x838624C8u);
    RGPU_INFO("PROBE engine base *(0x838624C8) = {:#010x} ({})", engine,
              engine ? "read" : "zero or unmapped");
    RGPU_INFO("PROBE base+0xA2E14 = {} , base+0xA2E18 = {} (-1 zero, -2 unmapped)",
              mapped_read(engine ? engine + 0xA2E14u : 0), mapped_read(engine ? engine + 0xA2E18u : 0));
    RGPU_INFO("PROBE device {:#010x}: word0 = {} word1 = {} ; base minus device = {}", device_va,
              mapped_read(device_va), mapped_read(device_va + 4),
              static_cast<long long>(engine) - static_cast<long long>(device_va));
  }
  // tw2de (2026-12-15): fill the four dispatch slots (see kDeviceDispatchSlots). Before the dump below, so the dump
  // shows them filled, and before the guest can call the setter.
  {
    auto* runtime = rex::Runtime::instance();
    auto* dispatcher = runtime != nullptr ? runtime->function_dispatcher() : nullptr;
    const bool registered = dispatcher != nullptr && dispatcher->SetFunction(kDispatchStubAddress, &DeviceDispatchStub);
    PortLog("[dispatch] stub at 0x%08X registered: %s", kDispatchStubAddress,
            dispatcher == nullptr ? "no function dispatcher" : (registered ? "ok" : "REFUSED"));
    if (registered) {
      for (u32 offset : kDeviceDispatchSlots) {
        const u32 before = u32(*GuestPtr<const be_u32>(device_va + offset));
        WriteU32(bytes, offset, kDispatchStubAddress);
        PortLog("[dispatch] device+0x%X: 0x%08X -> 0x%08X", offset, before, kDispatchStubAddress);
      }
    }
  }
  // tw2de (2026-12-14): the phone showed word 0 of this block as 0xFFFFFFFF and a virtual call through it landing on
  // 0x00000000. Nothing on the create path writes word 0, so this says what it holds the moment creation finishes.
  {
    const be_u32 *w = GuestPtr<const be_u32>(device_va);
    RGPU_INFO("Guest D3D device first words: {} {} {} {} {} {} {} {} | {} {} {} {} {} {} {} {}",
              u32(w[0]), u32(w[1]), u32(w[2]), u32(w[3]), u32(w[4]), u32(w[5]), u32(w[6]), u32(w[7]),
              u32(w[8]), u32(w[9]), u32(w[10]), u32(w[11]), u32(w[12]), u32(w[13]), u32(w[14]), u32(w[15]));
  }
  return 0;  // S_OK
}

void UninitializeDevice(native::Device d) {
  if (d.W(native::off::Ring))
    rex::ppc::GuestToHostFunction<void>(__imp__sub_82D068A8, d.va);  // D3DDevice_UnsetAll
}

// ULONG D3DDevice_Release(D3DDevice*) [0x8264E080]
// As the original, but on the last release the device block goes back to our
// free list instead of N&B's heap (the original frees the side buffer and the
// raw allocation Direct3D_CreateDevice kept at device - 4).
u32 D3DDevice_Release_hook(u32 device_va) {
  auto *device = GuestPtr<d3d::Device>(device_va);
  if (!device)
    return 0;
  const u32 count = device->m_ReferenceCount;
  if (count != 1) {
    device->m_ReferenceCount = count - 1;
    return count - 1;
  }
  FlushDeferredVertices(device_va);
  UninitializeDevice(native::DeviceAt(device_va));
  device->m_ReferenceCount = 0u;
  if (REXCVAR_GET(log_diagnostics)) RGPU_INFO("Guest D3D device at {:#010x} released", device_va);
  // The title device stays the renderer's until another replaces it.
  if (device_va != Video::GuestDevice()) {
    std::lock_guard lock(g_free_devices_mutex);
    g_free_devices.push_back(device_va);
  }
  return 0;
}

// The GPU starts on the kicked draws: the guest buffers they read are read
// then (FlushVertexFillsLocked), before the fence tells the game it may reuse
// them. Memexport results reach guest memory later, once the GPU has finished
// the frame (detail::CompleteMemExportsLocked); draws that read them sooner
// wait for them (DrawStateLocked).
void KickDevice(d3d::Device *device, u32 device_va) {
  FlushDeferredVertices(device_va);
  // tw2de (package 27c): the texture fills too (they were read at the submit, after this fence had let the game
  // rewrite them).
  tw2de::renut_gpu::checks::QueueKickFlush();
  KickFence(reinterpret_cast<u8 *>(device));
}

// PRING CDevice::KickOff() [0x82210AB0]: hand the ring to the GPU. Nothing
// consumes it here, so rewind it and return the new write pointer. A device
// recording a command buffer (N&B records on worker threads with no-hardware
// devices) would chain its segment into the buffer; its draws are recorded on
// the host (command_buffers.h), so it only rewinds.
u32 KickOff_hook(u32 device_va) {
  auto *device = GuestPtr<d3d::Device>(device_va);
  if (!device)
    return 0;
  if (!IsRecordingCommandBuffer(device_va)) {
    RunReadyCallbacks();
    KickDevice(device, device_va);
  }
  native::RewindRing(native::DeviceAt(device_va));
  return device->m_pRing;
}

// void CDevice::KickOffSegment() [0x822106C8]
void KickOffSegment_hook(u32 device_va) {
  auto *device = GuestPtr<d3d::Device>(device_va);
  if (!device)
    return;
  if (!IsRecordingCommandBuffer(device_va))
    KickDevice(device, device_va);
  native::RewindRing(native::DeviceAt(device_va));
}

// PRING CDevice::BeginRingBig(DWORD Count) [0x821F7C18]: room for Count
// dwords, kicking when the segment is full.
u32 BeginRingBig_hook(u32 device_va, u32 count) {
  const native::Device d = native::DeviceAt(device_va);
  if (!d)
    return 0;
  if (d.W(native::off::Ring) + count * 4 > d.W(native::off::RingLimit))
    native::RewindRing(d);
  return d.W(native::off::Ring);
}

// PRING CDevice::BeginRingManual() [0x82A11158]
u32 BeginRingManual_hook(u32 device_va) {
  const native::Device d = native::DeviceAt(device_va);
  return d ? d.W(native::off::Ring) : 0;
}

// Inline data space (vertex data of inline draws, clear rects): scratch that
// nothing reads, handed out in a circle.
u32 RingData(u32 bytes, u32 alignment) {
  if (!g_ring_data || bytes > kRingDataSize / 2)
    return 0;
  if (alignment < 4 || (alignment & (alignment - 1)))
    alignment = 4;
  u32 offset = g_ring_data_offset.fetch_add(bytes + alignment, std::memory_order_relaxed);
  offset %= kRingDataSize / 2;
  offset = (offset + alignment - 1) & ~(alignment - 1);
  return g_ring_data + offset;
}

// void *D3D::RingBufferDeviceAllocate(CDevice*, DWORD Flags, DWORD *pSize,
//     DWORD Alignment) [0x8222D3E0]
u32 RingBufferDeviceAllocate_hook(u32 /*device*/, u32 /*flags*/, mapped_u32 size, u32 alignment) {
  return size ? RingData(u32(*size), alignment) : 0;
}

// void *CDevice inline data allocation (sub_8222D240): from the ring, or from
// the allocator of the command buffer being recorded.
u32 AllocateInlineData_hook(u32 /*device*/, u32 dwords, u32 alignment) {
  return RingData(dwords * 4, alignment);
}

// HRESULT D3DDevice_SetRingBufferParameters(D3DDevice*,
//     const D3DRING_BUFFER_PARAMETERS*) [0x82657508]: would replace the ring
// (and our sink) with a freshly allocated one.
u32 D3DDevice_SetRingBufferParameters_hook(u32 /*device*/, u32 /*parameters*/) {
  return 0;  // S_OK
}

// void CDevice::BlockOnFence(DWORD Fence, CBlocker::Type, BOOL NoKick)
// [0x8228F558]: every fence wait (D3DDevice_BlockOnFence, resource locks and
// destruction, InvalidateConstants). As the original: kick the fence if no
// KickOff has covered it yet, then wait for it, here for the render thread to
// complete it (KickFence).
// The original polls through CBlocker::Check, which after 5 s without
// progress dumps the GPU's registers and traps.
// tw2de (2026-10-24): the game thread's fence waits by CBlocker::Type, which names the caller (from the generated code:
// 0 KickOff's ring wrap (sub_82D15C18), 3 sub_827F4938 / sub_82D172F8, 4 BlockUntilIdle (sub_826CB2E0, which the slow
// frames wait in), 6 sub_82D148C0, 7-15 sub_82D0D8C8's): how many waited, for how long, every 10 s in the log.
struct FenceWaitStats {
  std::atomic<uint32_t> waits{0};
  std::atomic<uint64_t> total_us{0};
  std::atomic<uint64_t> max_us{0};
};
FenceWaitStats g_fence_waits[32];

// tw2de (2026-10-24): the waits of each 10 s window that went past 20 ms, logged with that window's line (so the
// loading screens' waits do not use up the log before gameplay): how many, how long in all and by length, what the
// render thread was doing at 20 ms (the time of each kind), and the pictures of the 3 longest.
struct LongWaits {
  uint32_t count = 0;
  double total_ms = 0.0;
  uint32_t by_length[4] = {};       // 20-50, 50-100, 100-200, 200+ ms
  uint32_t by_state[3] = {};        // render thread idle, idle with fences held for a callback, busy
  double state_ms[3] = {};
  struct Top {
    double ms;
    std::string text;
  } top[3];
};
std::mutex g_long_waits_mutex;
LongWaits g_long_waits;

void ReportFenceWaits() {
  static std::atomic<int64_t> last_ms{0};
  const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t last = last_ms.load(std::memory_order_relaxed);
  if (last == 0) {
    last_ms.compare_exchange_strong(last, now_ms);
    return;
  }
  if (now_ms - last < 10000 || !last_ms.compare_exchange_strong(last, now_ms))
    return;
  if (!REXCVAR_GET(log_diagnostics))
    return;
  std::string line;
  for (uint32_t t = 0; t < 32; ++t) {
    const uint32_t n = g_fence_waits[t].waits.exchange(0, std::memory_order_relaxed);
    const uint64_t total = g_fence_waits[t].total_us.exchange(0, std::memory_order_relaxed);
    const uint64_t worst = g_fence_waits[t].max_us.exchange(0, std::memory_order_relaxed);
    if (n)
      line += fmt::format(" | type {}: {} waits, {:.1f} ms in all, longest {:.1f} ms", t, n, double(total) / 1000.0,
                          double(worst) / 1000.0);
  }
  if (!line.empty())
    RGPU_INFO("[renut] fence waits of the game thread in {:.0f} s{}", double(now_ms - last) / 1000.0, line);
  LongWaits lw;
  {
    std::lock_guard lock(g_long_waits_mutex);
    std::swap(lw, g_long_waits);
  }
  if (lw.count) {
    RGPU_INFO("[renut] fence waits past 20 ms in those 10 s: {} ({:.1f} ms in all); 20-50 ms {}, 50-100 ms {}, "
              "100-200 ms {}, 200+ ms {}; at 20 ms the render thread was idle in {} ({:.1f} ms), idle with fence "
              "completions held for a game callback in {} ({:.1f} ms), busy in {} ({:.1f} ms)",
              lw.count, lw.total_ms, lw.by_length[0], lw.by_length[1], lw.by_length[2], lw.by_length[3],
              lw.by_state[0], lw.state_ms[0], lw.by_state[1], lw.state_ms[1], lw.by_state[2], lw.state_ms[2]);
    for (const LongWaits::Top &t : lw.top)
      if (!t.text.empty())
        RGPU_INFO("[renut]   {}", t.text);
  }
}

u32 BlockOnFence_hook(u32 device_va, u32 fence, u32 type, u32 /*no_kick*/) {
  tw2de::renut_gpu::CountFenceQuery();  // tw2de (package 27c): the stream checks' design
  auto *bytes = GuestPtr<u8>(device_va);
  // tw2de (2026-10-25, tw2de_render_720p): BlockUntilIdle (sub_826CB2E0, type 4) waits for this fence, then spins
  // until the device's word at +11012 (0x2B04) is 0. Only EndTiling's ring segment (sub_82D23148 -> sub_826D45A8 ->
  // sub_826CAB90 with r7 1) raises it, and no CPU code lowers it again but the GPU-hang recovery (sub_826D50C8): the
  // console's GPU clears it when it has run the segment. Nothing here runs ring packets (Renut draws the tiles itself),
  // so it stayed 1 and the game hung at its first BlockUntilIdle after a tiled frame: at 1280x720 with 2x MSAA the
  // scene no longer fits in EDRAM and the game tiles it (tw2de_021.log, rex_stall.log: the main thread spinning in
  // sub_826CB2E0). Once the idle wait is over, everything queued has run, as on the console: the word is cleared then.
  struct ClearSegmentsWhenIdle {
    u8 *bytes;
    bool on;
    ~ClearSegmentsWhenIdle() {
      if (!on || !bytes)
        return;
      auto *word = reinterpret_cast<be_u32 *>(bytes + 0x2B90);
      if (u32(*word) == 0)
        return;
      static std::atomic<bool> logged{false};
      if (!logged.exchange(true))
        RGPU_INFO("[tiling] BlockUntilIdle: the device's pending tiling segments ({}) cleared after the idle wait "
                  "(as the console's GPU does when it has run them)", u32(*word));
      *word = 0u;
    }
  } clear_segments{bytes, type == 4};
  if (!bytes || !FencePending(bytes, fence))
    return 0;
  // Devices with immediate fences (the command buffer recorders) complete
  // theirs as they write them; the original returns at once for them too.
  if (bytes[kDeviceOffsetFlags2] & kDeviceFlagImmediateFences)
    return 0;
  const bool covered =
      int32_t(fence - g_queued_fence.load(std::memory_order_acquire)) <= 0;
  if (!covered) {
    if (*reinterpret_cast<const be_u32 *>(bytes + kDeviceOffsetInKickOff))
      return 0;
    KickOff_hook(device_va);
  }
  // The fence may wait for callbacks, which this thread runs as the render
  // thread reaches them.
  const auto waiting = std::chrono::steady_clock::now();
  // tw2de (2026-10-24): a wait past 20 ms takes a picture of both sides (the device's fence words and the render
  // thread's state) at that point, logged when it ends.
  std::string snapshot;
  render_thread::FenceWaitState state{};
  uint32_t rounds = 0;
  for (;;) {
    RunReadyCallbacks();
    if (!FencePending(bytes, fence))
      break;
    if (snapshot.empty() && REXCVAR_GET(log_diagnostics) && std::chrono::steady_clock::now() - waiting >= std::chrono::milliseconds(20)) {
      const u32 tag = *reinterpret_cast<const be_u32 *>(bytes + d3d::kDeviceOffsetFenceTag);
      const auto *word = GuestPtr<const be_u32>(*reinterpret_cast<const be_u32 *>(bytes + kDeviceOffsetFenceCompletion));
      snapshot = fmt::format("fence {:#x}, device tag {:#x}, completed {:#x}, newest queued {:#x}; {}", fence, tag,
                             word ? u32(*word) : 0u, g_queued_fence.load(std::memory_order_relaxed),
                             render_thread::DescribeForFenceWait(&state));
    }
    ++rounds;
    if (!render_thread::WaitForFenceProgress(std::chrono::milliseconds(2)))
      break;  // no render thread: nothing would complete it
  }
  const auto waited = std::chrono::steady_clock::now() - waiting;
  if (!snapshot.empty()) {
    const double ms = std::chrono::duration<double, std::milli>(waited).count();
    const int kind = !state.idle ? 2 : state.callback_held_fences ? 1 : 0;
    std::lock_guard lock(g_long_waits_mutex);
    LongWaits &lw = g_long_waits;
    lw.count++;
    lw.total_ms += ms;
    lw.by_length[ms < 50.0 ? 0 : ms < 100.0 ? 1 : ms < 200.0 ? 2 : 3]++;
    lw.by_state[kind]++;
    lw.state_ms[kind] += ms;
    // Into the 3 longest, kept longest first.
    for (int i = 0; i < 3; ++i) {
      if (ms > lw.top[i].ms) {
        for (int j = 2; j > i; --j)
          lw.top[j] = std::move(lw.top[j - 1]);
        lw.top[i] = {ms, fmt::format("type {}, {:.1f} ms, {} rounds; at 20 ms: {}", type, ms, rounds, snapshot)};
        break;
      }
    }
  }
  renut::frame_stats::OnGameThreadWait(std::chrono::duration<double, std::milli>(waited).count());
  {
    FenceWaitStats &st = g_fence_waits[type & 31];
    const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(waited).count());
    st.waits.fetch_add(1, std::memory_order_relaxed);
    st.total_us.fetch_add(us, std::memory_order_relaxed);
    uint64_t prev = st.max_us.load(std::memory_order_relaxed);
    while (us > prev && !st.max_us.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {
    }
  }
  ReportFenceWaits();
  return 0;
}

// tw2de (2026-10-22, the slow loads): a fence the game keeps asking about for a second or more is logged once
// (with what the device says: its newest tag, the completed word, the newest fence queued for completion).
void NoteLongPendingFence(const u8 *bytes, u32 fence, const char *how) {
  static std::mutex m;
  static u32 fence_seen = 0;
  static std::chrono::steady_clock::time_point since;
  static bool logged = false;
  std::lock_guard lock(m);
  const auto now = std::chrono::steady_clock::now();
  if (fence != fence_seen) {
    fence_seen = fence;
    since = now;
    logged = false;
    return;
  }
  if (!logged && now - since >= std::chrono::seconds(1)) {
    logged = true;
    const u32 tag = *reinterpret_cast<const be_u32 *>(bytes + d3d::kDeviceOffsetFenceTag);
    const u32 completion = *reinterpret_cast<const be_u32 *>(bytes + kDeviceOffsetFenceCompletion);
    RGPU_WARN("[fence] {}: fence {:08X} still pending after {} ms (device tag {:08X}, completed {:08X}, queued "
              "{:08X})", how, fence,
              std::chrono::duration_cast<std::chrono::milliseconds>(now - since).count(), tag, LoadGuestU32(completion),
              g_queued_fence.load(std::memory_order_relaxed));
  }
}

// BOOL D3DDevice_IsFencePending(DWORD Fence) [0x8228F650]: on the device D3D
// finds through VdGlobalDevice; the current fence is kicked first. Games
// poll it, and the fence may be waiting for callbacks only a guest thread can
// run.
u32 IsFencePending_hook(u32 fence) {
  tw2de::renut_gpu::CountFenceQuery();  // tw2de (package 27c): the stream checks' design
  RunReadyCallbacks();
  if (!fence)
    return 0;
  const u32 device_va = native::GlobalDevice();
  auto *bytes = GuestPtr<u8>(device_va);
  if (!bytes)
    return 0;
  if (fence == *reinterpret_cast<const be_u32 *>(bytes + d3d::kDeviceOffsetFenceTag))
    KickOff_hook(device_va);
  const bool pending = FencePending(bytes, fence);
  if (pending)
    NoteLongPendingFence(bytes, fence, "IsFencePending");
  return pending ? 1 : 0;
}

// BOOL CBlocker::Check() [0x8264DCD0]: one poll of a D3D wait for the GPU
// (ring space, fence markers, streaming). Fence waits no longer come here
// (BlockOnFence_hook); nothing on the host advances the others.
u32 CBlocker_Check_hook(u32 /*blocker*/) {
  return 0;
}

// ---------------------------------------------------------------------------
// Command buffers
// ---------------------------------------------------------------------------

// D3DCommandBuffer fields.
constexpr u32 kBufferFence = 0x08;
constexpr u32 kBufferInheritTags = 0x18;  // D3DTAGCOLLECTION
constexpr u32 kBufferSetTags = 0x40;      // its copy
constexpr u32 kBufferFlags = 0x6C;        // low nibble: state (2 recording, 1 done, 7 out of memory)
constexpr u32 kBufferFixedMemory = 0x98;  // memory the caller gave it, or 0 for its allocator
constexpr u32 kBufferAllocatorSize = 0xA8;

// D3D::ConfigureForOnePassZPass(CDevice*, BOOL, DWORD TileCount, DWORD Width)
// [0x82658818]: the EDRAM layout of a buffer recorded for a one-pass Z pass.
void ConfigureForOnePassZPass(native::Device d, bool flag, u32 tile_count, u32 width) {
  u8 flags3 = d.B(native::off::Flags3) | 0x20;
  if (flag)
    flags3 |= 0x10;
  d.SetB(native::off::Flags3, flags3);
  const u32 msaa = d.H(native::off::SurfaceInfo) & 3;
  u32 tile_height = 8, tile_width = 32, unit = 80;
  if (msaa == 0) {
    tile_height = 16;
  } else if (msaa != 1) {
    tile_width = 16;
    unit = 40;
  }
  const u32 pitch = (tile_width + width - 1) & ~(tile_width - 1);
  const u32 tiles_per_row = pitch / tile_width;
  for (u32 i = 0; i < tile_count; ++i) {
    const u32 x = d.W(native::off::TileOrigins + i * 8);
    const u32 y = d.W(native::off::TileOrigins + i * 8 + 4);
    d.SetW(0x3338 + i * 4, (y / tile_height) * tiles_per_row + x / tile_width);
  }
  d.SetW(0x343C, pitch);
  d.SetW(native::off::SurfaceInfo, native::Insert(d.W(native::off::SurfaceInfo), pitch, 18, 14));
  d.Dirty(2, 0x100);
  d.SetW(0x3378, ((unit + width - 1) / unit) * unit);
  u64 predicated = d.Q(native::off::PredicatedPending2);
  if ((d.B(native::off::Flags3) & 0x20) || (d.W(0x2E4C) & 0xE0000) != 0x40000)
    predicated |= 0x100;
  else
    predicated &= ~u64(0x100);
  d.SetQ(native::off::PredicatedPending2, predicated);
}

// HRESULT D3DDevice_BeginCommandBuffer(D3DDevice*, D3DCommandBuffer*, DWORD Flags,
//     const D3DTAGCOLLECTION *pInheritTags, ..., const D3DRECT *pTilingRects,
//     DWORD TileCount) [0x82657CB0]
// The device records into the buffer: the draws on the host (command_buffers.h),
// so the buffer's segments and the reset of their allocator are left out.
u32 D3DDevice_BeginCommandBuffer_hook(u32 device_va, u32 command_buffer, u32 flags,
                                      u32 inherit_tags, u32 /*unused*/, u32 tiling_rects,
                                      u32 tile_count) {
  // A Begin*Vertices draw recorded into the previous buffer.
  FlushDeferredVertices(device_va);
  native::Device d = native::DeviceAt(device_va);
  auto *buffer = GuestPtr<be_u32>(command_buffer);
  if (!d || !buffer)
    return 0;
  auto bw = [buffer](u32 offset) -> be_u32 & { return buffer[offset / 4]; };
  bw(kBufferFlags) = native::Insert(bw(kBufferFlags), 2, 0, 4);
  if (const u32 fence = bw(kBufferFence)) {
    native::BlockOnFence(native::GlobalDevice(), fence);
    bw(kBufferFence) = 0u;
  }
  d.SetW(native::off::CommandBuffer, command_buffer);
  bw(kBufferFlags) = u32(bw(kBufferFlags)) & ~0x70u;
  for (u32 offset : {0x7Cu, 0x80u, 0x84u, 0x70u, 0x90u, 0x74u, 0x78u})
    bw(offset) = 0u;
  d.SetW(0x3A50, 8);
  d.SetB(native::off::Flags1, d.B(native::off::Flags1) & 0xDF);
  d.SetW(0x3A44, 0);
  d.SetW(0x3A40, bw(kBufferAllocatorSize));
  for (u32 offset = 0x3590; offset <= 0x34E4; offset += 4)
    d.SetW(offset, 0);
  native::RewindRing(d);

  // The tags the buffer inherits (none set unless given) and its copy.
  auto *tags = GuestPtr<const be_u64>(inherit_tags);
  auto *own = reinterpret_cast<be_u64 *>(reinterpret_cast<u8 *>(buffer) + kBufferInheritTags);
  auto *own_copy = reinterpret_cast<be_u64 *>(reinterpret_cast<u8 *>(buffer) + kBufferSetTags);
  for (u32 i = 0; i < 5; ++i) {
    own[i] = tags ? u64(tags[i]) : 0;
    own_copy[i] = u64(own[i]);
  }
  u32 buffer_flags = bw(kBufferFlags);
  buffer_flags &= ~0x80u;
  buffer_flags &= ~0x8000u;
  buffer_flags |= (((flags << 3) & 0x100) | ((flags >> 4) & 1)) << 7;
  if (flags & 8) {
    d.SetW(native::off::CommandBufferTagMask, ~0u);
    buffer_flags |= 0x400;
  } else {
    d.SetW(native::off::CommandBufferTagMask, 0x400000);
    buffer_flags &= ~0x400u;
  }
  bw(0x78) = 0u;
  buffer_flags &= ~0x21800u;
  bw(kBufferFlags) = buffer_flags;
  d.SetQ(native::off::PredicatedPending2, 0);
  d.SetB(native::off::Flags3, d.B(native::off::Flags3) & 0xCF);
  d.SetB(native::off::Flags, d.B(native::off::Flags) & 0x87);

  if (flags & 3) {
    if (flags & 2) {
      bw(kBufferFlags) = u32(bw(kBufferFlags)) | 0x800;
      d.SetB(native::off::Flags, d.B(native::off::Flags) | 8);
    } else {
      // Its ring allocation list (0x33C0) is the GPU's.
      bw(kBufferFlags) = u32(bw(kBufferFlags)) | 0x1000;
    }
    d.SetW(native::off::TileCount, tile_count);
    d.SetB(native::off::Flags, d.B(native::off::Flags) | 0x30);
    u32 extent_x = 0, extent_y = 0;
    const auto *rects = GuestPtr<const be_u32>(tiling_rects);
    for (u32 i = 0; rects && i < tile_count; ++i) {
      const u32 x1 = rects[i * 4], y1 = rects[i * 4 + 1];
      const u32 x2 = rects[i * 4 + 2], y2 = rects[i * 4 + 3];
      if (extent_x <= x2)
        extent_x = x2;
      if (extent_y <= y2)
        extent_y = y2;
      d.SetW(native::off::TileRects + i * 16, x1);
      d.SetW(native::off::TileRects + i * 16 + 4, y1);
      d.SetW(native::off::TileRects + i * 16 + 8, x2);
      d.SetW(native::off::TileRects + i * 16 + 12, y2);
      d.SetW(native::off::TileOrigins + i * 8, x1 & ~31u);
      d.SetW(native::off::TileOrigins + i * 8 + 4, y1 & ~31u);
    }
    d.SetW(native::off::TilingExtent, extent_x);
    d.SetW(native::off::TilingExtent + 4, extent_y);
    d.SetW(0x3384, 0);
    d.SetW(0x3278, 2);
    if (flags & 0x40) {
      ConfigureForOnePassZPass(d, (flags >> 7) & 1, tile_count, extent_x);
      bw(kBufferFlags) = u32(bw(kBufferFlags)) | 0x20000;
    }
  }
  if (flags & 4) {
    d.SetB(native::off::Flags, d.B(native::off::Flags) | 0x40);
    d.SetW(0x3268, native::Extract(d.W(native::off::DepthControl), 4, 3));
    if (d.B(native::off::Flags3) & 0x20) {
      u64 predicated = d.Q(native::off::PredicatedPending2) | (u64(1) << 37);
      if (d.W(0x3378) != (d.W(native::off::SurfaceInfo) & 0x3FFF))
        predicated |= u64(1) << 57;
      d.SetQ(native::off::PredicatedPending2, predicated);
    }
  }
  d.SetW(native::off::PredicationSet, 0);
  native::UpdateTilePredicated(d);
  d.SetW(native::off::Predication, ~0u);
  d.SetW(native::off::RunPredicationState, 0);
  d.SetW(native::off::TilePredication, 0);
  d.SetW(native::off::RunPredication, 0);
  // The buffer starts with no fetch constants, and dirty in everything it does
  // not inherit.
  std::memset(d.bytes + native::off::TextureFetch, 0, 0x300);
  for (u32 i = 0; i < 5; ++i)
    d.SetPending(i, ~u64(own[i]));

  BeginRecording(device_va, command_buffer);
  return 0;
}

// HRESULT D3DDevice_EndCommandBuffer(D3DDevice*) [0x826582A0]
// The state left dirty would be written into the buffer (Flags bit 5 at
// Begin); then everything is unbound, and the device is pointed at its side
// buffer until the next Begin.
u32 D3DDevice_EndCommandBuffer_hook(u32 device_va) {
  FlushDeferredVertices(device_va);
  EndRecordingNote(device_va);  // tw2de (2026-11-08, diagnostic)
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return 0;
  auto *buffer = GuestPtr<be_u32>(d.W(native::off::CommandBuffer));
  if (buffer && (u32(buffer[kBufferFlags / 4]) & 0x8000)) {
    for (u32 i = 0; i < 5; ++i)
      d.SetPending(i, 0);
  }
  native::UnsetAll(d);
  // A buffer in fixed memory reports running out of it here; recorded on the
  // host, it does not.
  if (buffer) {
    if (u32(buffer[kBufferFlags / 4]) & 0x1000)
      buffer[0x78 / 4] = 0u;  // its ring allocation list: none
  }
  d.SetW(native::off::CommandBuffer, 0);
  if (buffer) {
    const u32 end = d.W(native::off::Ring) + 4;
    buffer[0x88 / 4] = end;
    buffer[0x8C / 4] = d.W(native::off::RingLimit);
    buffer[0x90 / 4] = native::GpuAddress(end) - 0x40000000u;
  }
  const bool out_of_memory = (d.B(native::off::Flags1) & 0x20) != 0;
  if (buffer)
    buffer[kBufferFlags / 4] = native::Insert(buffer[kBufferFlags / 4], out_of_memory ? 7 : 1, 0, 4);
  // CDevice::MarkAsOutOfMemory: the device writes nowhere until the next Begin.
  native::RewindRing(d);
  d.SetB(native::off::Flags1, d.B(native::off::Flags1) | 0x20);
  return out_of_memory ? kE_OUTOFMEMORY : 0;
}

// void D3DDevice_RunCommandBuffer(D3DDevice*, D3DCommandBuffer*,
//     DWORD PredicationSelect) [0x82222888]
// Replaces the original, which would send the buffer's packets to the GPU
// (and on a no-hardware device append to a buffer being recorded).
void D3DDevice_RunCommandBuffer_hook(u32 device_va, u32 command_buffer,
                                     u32 /*predication_select*/) {
  if (!command_buffer)
    return;
  if (IsRecordingCommandBuffer(device_va)) {
    RecordRun(device_va, command_buffer);
  } else {
    RunReadyCallbacks();
    QueueRunCommandBuffer(device_va, command_buffer);
  }
}

// void D3DDevice_Swap(D3DDevice *pDevice, D3DBaseTexture *pFrontBuffer,
//     const D3DVIDEO_SCALER_PARAMETERS *pParameters) [0x82287590]
// The frame goes to the render thread, which presents it; the game thread
// goes on with the next one, waiting only when it is more than
// render_thread::kMaxFramesAhead ahead.
// TW2 (2026-11-14): the stand-in for the pacing the GPU gave the original Swap (D3DRS_PRESENTINTERVAL, device
// +0x36B0: PaceSwap held each Swap to that many refreshes) is removed. TW2 has no frame limiter of its own
// (checked on the console: 60.0 fps in its movies and menus with a display interval of 1); the display's swap
// interval (frame_interval.cpp SwapInterval: deko3d's, 2 = 30 fps) is the only one.

// tw2de (2026-11-05, seen17, tw2de_frame_interval): a frame that missed its vblank starts the next one at once.
// The game's swap callback (sub_827B1060) sets the vblank its main thread waits for (frame +5560) to the last frame's
// start (+5564) plus its interval (+5536, GameVblanks: 2); when that vblank has passed already (the frame ran long) it
// sets the NEXT one (now + 1), and its vblank callback (sub_827B10E0, from the vblank pump) wakes the main thread there.
// So a frame of 34-40 ms of work became 50 ms (3 vblanks) and the next one started only then: the 20 fps stretches
// (runs 941c2ca4 / 029ae411: CPU frames 48.7-51 ms one after another, main 31% of those frames in that wait, the render
// thread under 1 ms and the GPU 3 ms). With the lock off (the boot menu's frame interval) the display's swap interval
// shows each image that many refreshes anyway (frame_interval.cpp SwapInterval), so the wait for a vblank the frame
// already missed only throws the time away: here the target becomes the current vblank and the game's own vblank
// callback runs at once (its spinlock, its wake of the main thread, the start it records: +5564 = now, so the frame
// after it counts its interval from here). A frame on time is left to the game as before (no queue: the game is slower
// than the display whenever this runs, so nothing waits in front of the display and the input is as fresh as before).
// Two things the wait did besides waiting are kept: the game's resource manager loads before the main thread waits,
// until a vblank has come (sub_821F1FE0, tw2de_slot_wait_diag.cpp): it may still load until the vblank the frame
// would have waited for (frame_interval LateLoadDeadlineUs), so a frame waits now only while there is loading to do;
// and the game's frame step, rounded to whole vblanks (FrameStepAfterLimiter below), carries its rounding over.
// Off with the game's own lock (frame interval 0) and while a prerendered movie plays (the game's own pacing).
// tw2de (2026-11-10): LR's frame object and its fields (FF XIII's pointer 0x82C0D328 and +5536 ... were left here:
// every swap wrote the interval into an unrelated object, and the late start never ran). LR's swap callback sub_82A853B0
// (FF XIII-2's sub_82887D98, the same instructions): the pointer at 0x8313F78C; the spinlock +6984, the vblank the main
// thread waits for +6992 (-1: none), the last frame's start +6996, its own count +7000, the interval +6968 (copied each
// frame, sub_82A85660), the "count from the swap data" flag byte +3078. Every offset is FF XIII-2's + 112.
constexpr u32 kFrameObjectPointer = 0;  // TW2 (2026-11-12): none yet (LR's 0x8313F78C is Crystal Tools'): off
constexpr u32 kFrameInterval = 6968, kFrameLock = 6984, kFrameWake = 6992, kFrameStart = 6996, kFrameCount = 7000,
              kFrameFromSwap = 3078;

void StartLateFrameNow(u8 *device) {
  if constexpr (kFrameObjectPointer == 0)
    return;
  if (tw2de::frame_interval::MoviePlaying())
    return;
  const u32 frame = *GuestPtr<const be_u32>(kFrameObjectPointer);
  const u32 vblank_callback = u32(*reinterpret_cast<const be_u32 *>(device + 16948));
  if (!frame || !vblank_callback)
    return;
  auto field = [frame](u32 offset) -> be_u32 & { return *GuestPtr<be_u32>(frame + offset); };
  const u32 now = u32(*reinterpret_cast<const be_u32 *>(device + 16952));
  // The callback's "now": the swap data's vblank (+2838 set) or the frame's own count (+5568).
  const bool from_swap = *GuestPtr<const u8>(frame + kFrameFromSwap) != 0;
  const u32 cur = from_swap ? now : u32(field(kFrameCount));
  const u32 start = u32(field(kFrameStart)), interval = u32(field(kFrameInterval));
  const u32 wake = u32(field(kFrameWake));
  // Late: the callback found its vblank (start + interval) passed and asked for the next one (cur + 1).
  if (wake == 0xFFFFFFFFu || wake != cur + 1 || cur < start + interval)
    return;
  // The target set to the current vblank under the game's own spinlock (+5552, taken as sub_827B1060 takes it).
  auto *lock = GuestPtr<std::atomic<u32>>(frame + kFrameLock);
  for (u32 expected = 0; !lock->compare_exchange_weak(expected, __builtin_bswap32(1u), std::memory_order_acquire);
       expected = 0) {
  }
  if (u32(field(kFrameWake)) == wake)
    field(kFrameWake) = now;
  lock->store(0, std::memory_order_release);
  // The game's vblank callback as the vblank handler (sub_82D16430) calls it: {vblank count, flips, 0}.
  static const u32 data_va = records::AllocPhysicalBlock(0x40);
  auto *data = data_va ? GuestPtr<be_u32>(data_va) : nullptr;
  PPCFunc *function = rex::runtime::ResolveIndirectFunction(vblank_callback);
  if (!data || !function)
    return;
  data[0] = now;
  data[1] = u32(*reinterpret_cast<const be_u32 *>(device + 16976));
  data[2] = 0u;
  // Before the wake: the resource manager's time (it loads before the main thread's wait, until a vblank is seen) and
  // the frame step's rounding (FrameStepAfterLimiter below) for the frame this starts.
  tw2de::frame_interval::NoteLateStart();
  rex::ppc::GuestToHostFunction<void>(function, data_va);
  static std::atomic<uint64_t> started{0};
  const uint64_t n = started.fetch_add(1, std::memory_order_relaxed) + 1;
  if (REXCVAR_GET(log_diagnostics) && (n <= 3 || n % 300 == 0))
    RGPU_INFO("[interval] a frame that missed its vblank: the next one started at once ({} so far)", n);
}

// tw2de (2026-11-05, seen17): the game's frame step after its limiter (sub_82AC0CD0(out r3, pacer r4)). After its
// wait it takes dt, the time between the last two wakes (the pacer's ring of four 64-bit stamps at +8, index +40, in
// its clock's units; used when 0 < dt < 1000000, else a constant), as raw = dt * 300000 / 1000000 and rounds it to whole
// vblanks: p = trunc(f32 [0x8200196C] / f32 [pacer +0]), out +0 = ((raw + p/2) / p) * p. Its frames start at vblanks,
// so that was exact; a frame StartLateFrameNow started between vblanks lasts a fraction more or less, and rounding
// each one alone would run the game slow (a 36 ms frame stepped 33.3 ms) or fast (a 42 ms frame 50 ms). For those
// frames the rounding's remainder is carried to the next ones (whole vblanks still: 2, 2, 3, 2 ...), so game time
// keeps to real time; it is reset once two frames in a row started at their vblanks. The game's own value is checked
// against the same formula first: anything else (its constant path, another layout) is left alone.
// TW2 (2026-11-12): LR's frame step (sub_82AC0CD0) is Crystal Tools code with no counterpart in TW2: not hooked.
#if 0
REX_EXTERN(__imp__sub_82AC0CD0);
extern "C" REX_FUNC(sub_82AC0CD0) {
  const u32 out = ctx.r3.u32, pacer = ctx.r4.u32;
  __imp__sub_82AC0CD0(ctx, base);
  static int64_t carry = 0;
  static bool late_before = false;
  // This frame started early, or the one before did (this one then woke at its vblank, but counted from the vblank
  // before the early start: between one and two vblanks after it).
  const bool late = tw2de::frame_interval::TakeLateStart();
  const bool carrying = late || late_before;
  late_before = late;
  if (!carrying) {
    carry = 0;
    return;
  }
  auto be32 = [](u32 va) { return u32(*GuestPtr<const be_u32>(va)); };
  auto f32 = [&](u32 va) {
    const u32 w = be32(va);
    float f;
    std::memcpy(&f, &w, 4);
    return f;
  };
  const u32 index = be32(pacer + 40);
  auto stamp = [&](u32 k) {
    const u32 at = pacer + ((((index - k - 1u) & 3u) + 1u) << 3);
    return (uint64_t(be32(at)) << 32) | be32(at + 4);
  };
  const int32_t dt = int32_t(u32(stamp(0) - stamp(1)));
  const float fps = f32(pacer + 0);
  if (dt <= 0 || dt >= 1000000 || !(fps > 0.0f)) {
    carry = 0;
    return;
  }
  const float q = float(double(f32(0x8200196Cu)) / double(fps));
  const int32_t p = int32_t(q);
  if (p <= 1) {
    carry = 0;
    return;
  }
  const int32_t raw = int32_t(int64_t(dt) * 300000 / 1000000);
  int32_t step = ((raw + p / 2) / p) * p;
  if (u32(step) != be32(out)) {
    carry = 0;  // not the formula above: leave the game's value
    return;
  }
  carry += int64_t(raw) - step;
  if (2 * carry >= p) {
    step += p;
    carry -= p;
  } else if (2 * carry <= -p && step > p) {
    step -= p;
    carry += p;
  }
  *GuestPtr<be_u32>(out) = u32(step);
}
#endif

// tw2de: the GPU's swap interrupt (the game's handler sub_826CF2A0), which the hooked Swap no longer gets. It counts
// the swap (+16772), works out the vblank the swap shows at (+16764) and calls the title's swap callback
// (D3DDevice_SetSwapCallback, +16748) with D3DSWAPDATA. The game's frame limiter depends on it: its swap callback sets
// the vblank its vblank callback (+16752, run by StartVblankPump) waits for to wake the main thread. The flip is
// counted done at once (+16776): the hooked Swap presents itself, so there is no flip queue.
void SwapInterrupt(u8 *device, u32 front_buffer) {
  auto word = [device](u32 offset) -> be_u32 & { return *reinterpret_cast<be_u32 *>(device + offset); };
  const u32 interval = 0;  // TW2 (2026-11-14): no presentation interval (D3DRS_PRESENTINTERVAL, +0x36B0, is not used)
  word(16972) = u32(word(16972)) + 1;
  const u32 now = word(16952);
  const u32 last = word(16960);
  u32 target = last + interval;
  if (target <= now)
    target = now;
  // tw2de (2026-10-25, tw2de_frame_interval): the game's own frame limiter is not D3D's presentation interval but
  // its swap callback (sub_827B1060): it sets the vblank its main thread waits for to the last one plus the game's
  // frame interval, word +5536 of its frame object (the pointer at 0x82C0D328), which sub_82925210 copies each frame
  // from +5532, set by sub_827B0E40 (2 in play: 30 fps; 1 in some menus). Read nowhere else (the game's step does not
  // depend on it). With the lock off it is tw2de_frame_interval's (2026-10-27: was 1, with the display's swap interval
  // setting the rate, which let frames queue up: frame_interval.cpp). A movie keeps the game's own value.
  if (kFrameObjectPointer) {  // TW2: off (no frame object yet)
    if (const u32 frame = *GuestPtr<const be_u32>(kFrameObjectPointer)) {
      auto &game_interval = *GuestPtr<be_u32>(frame + kFrameInterval);
      static std::atomic<bool> logged{false};
      const u32 want = tw2de::frame_interval::GameVblanks();
      if (u32(game_interval) != want && !logged.exchange(true))
        RGPU_INFO("[interval] the game's frame limiter asked for {} vblanks a frame: {} (tw2de_frame_interval)",
                  u32(game_interval), want);
      game_interval = want;
    }
  }
  if (const u32 callback = word(16944)) {
    static const u32 data_va = records::AllocPhysicalBlock(0x80);
    if (auto *data = data_va ? GuestPtr<be_u32>(data_va) : nullptr) {
      data[0] = front_buffer != 0 ? 1u : 0u;
      data[1] = u32(word(16972));
      data[2] = now;
      data[3] = last;
      data[4] = 1u;  // percent of the frame gone since the vblank
      data[5] = target;
      // work690-cpu: nullptr-safe port resolver, cached per thread
      // by address (see the vblank pump). ResolveIndirectFunction
      // answers InvalidFunctionTrap for an unregistered address --
      // non-null, calling it aborts -- so the else below was dead
      // code for exactly the case it was written for, on the guest
      // Swap thread, every swap.
      static const bool no_resolve_cache =
          TW2_FlagFilePresent("tw2-no-callback-resolve-cache.txt");
      thread_local uint32_t cached_callback = 0;
      thread_local PPCFunc *cached_function = nullptr;
      PPCFunc *function = nullptr;
      if (!no_resolve_cache && cached_callback == callback) {
        function = cached_function;
      } else {
        function = reinterpret_cast<PPCFunc *>(
            TW2_ResolveGuestFunction(callback));
        if (!no_resolve_cache && function != nullptr) {
          cached_callback = callback;
          cached_function = function;
        }
      }
      if (function) {
        rex::ppc::GuestToHostFunction<void>(function, data_va);
        target = data[5];
      } else {
        static std::atomic<u32> logged{0};
        if (logged.exchange(callback, std::memory_order_relaxed) != callback)
          PortLog("[swap] callback 0x%08X is not a registered guest "
                  "function; not called",
                  callback);
      }
    }
  }
  word(16960) = target;
  word(16976) = u32(word(16976)) + 1;
  tw2de::frame_timing::NoteTarget(rex::latency::SwapCount(), target);  // tw2de (2026-11-05)
  StartLateFrameNow(device);  // tw2de (2026-11-05, seen17)
}

// tw2de: the scaler's source rect, the part of the front buffer the video hardware scans out (and stretches to the
// screen). The game renders below 720p and passes no parameters to Swap: the device's own (+0x3618, which
// D3DDevice_Swap compares the given ones with: D3DVIDEO_SCALER_PARAMETERS, a D3DRECT then ScaledOutputWidth / Height
// and FilterProfile) apply. Without it the whole front buffer was shown, the frame in a corner of the window.
struct ScalerSource {
  i32 x1 = 0, y1 = 0, x2 = 0, y2 = 0;
};
ScalerSource ReadScalerSource(const u8 *device, u32 parameters) {
  ScalerSource r;
  const be_u32 *p = parameters ? GuestPtr<const be_u32>(parameters)
                               : (device ? reinterpret_cast<const be_u32 *>(device + 0x36DC) : nullptr);
  if (!p)
    return r;
  r.x1 = i32(u32(p[0]));
  r.y1 = i32(u32(p[1]));
  r.x2 = i32(u32(p[2]));
  r.y2 = i32(u32(p[3]));
  return r;
}

// Naming build [move-root] (log-only, escape tw2-no-move-root.txt): per-swap movement
// naming line sampled 1-in-4 once a heavy swap has been seen, plus a 10 s summary with
// medians/p90. pose_proxy is a labelled proxy (front VA / resolve-dest set / draws>5%
// changed vs previous heavy swap), never ground truth. gpu_wall_ms is the last completed
// slot frame's GPU timestamp sum (Video::LastGpuWallMs), -1 before the first. Record
// split: record_ms = rtw kDraw; hash/bind/journal/lock/flag are sub-buckets (lock = the
// present closure's State().mutex wait; flag = TW2_FlagFilePresent wall), other_rec is
// the remainder. Render thread only (present closure). Logging is capped/sampled so it
// does not change timing materially; that risk is stated in the delivery odds.
struct MoveRootSample {
  double guest_dt = 0, record = 0, hash = 0, gpu_wall = 0, present_dt = 0;
};
void MoveRootEmit(uint64_t swap_ordinal, int cls, uint64_t draws, double guest_dt,
                  u32 front_buffer, u32 resolves, const std::array<u32, 8> &resolve_dests,
                  double queue_ms, int cpu_guest) {
  // Build 665: default OFF (see draw.cpp OnInit); opt in tw2-move-root.txt.
  static const bool move_root_on = TW2_FlagFilePresent("tw2-move-root.txt") &&
                                   !TW2_FlagFilePresent("tw2-no-move-root.txt");
  if (!move_root_on)
    return;
  static bool header_said = false;
  if (!header_said) {
    header_said = true;
    PortLog("[move-root] engaged (tw2-move-root.txt; escape tw2-no-move-root.txt) pose_proxy=proxy "
            "gpu_wall_ms=gpu_timestamp_sum_last_completed lock_ms=present_mutex_wait "
            "flag_ms=flag_file_wall");
  }
  static bool heavy_seen = false;
  if (cls == 1)
    heavy_seen = true;
  static u32 prev_front = 0;
  static std::array<u32, 8> prev_dests{};
  static uint64_t prev_heavy_draws = 0;
  int pose_proxy = 0;
  if (cls == 1) {
    bool dests_changed = resolve_dests != prev_dests;
    bool draws_changed =
        prev_heavy_draws &&
        (draws > prev_heavy_draws + prev_heavy_draws / 20 ||
         draws + prev_heavy_draws / 20 < prev_heavy_draws);
    pose_proxy = (front_buffer != prev_front || dests_changed || draws_changed) ? 1 : 0;
    prev_front = front_buffer;
    prev_dests = resolve_dests;
    prev_heavy_draws = draws;
  }
  static auto prev_present = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  const double present_dt =
      std::chrono::duration<double, std::milli>(now - prev_present).count();
  prev_present = now;
  const double record_ms = rtw::g_ms[rtw::kDraw];
  const double hash_ms = rtw::g_ms[rtw::kHash];
  const double bind_ms = rtw::g_ms[rtw::kBind];
  const double journal_ms = rtw::g_ms[rtw::kJournal];
  const double lock_ms = rtw::g_ms[rtw::kLockWait];
  static double prev_flag_ms = 0;
  const double flag_total = TW2_FlagFileTimeMs();
  const double flag_ms = flag_total >= prev_flag_ms ? flag_total - prev_flag_ms : 0;
  prev_flag_ms = flag_total;
  const double named = hash_ms + bind_ms + journal_ms + lock_ms + flag_ms;
  const double other_rec = record_ms > named ? record_ms - named : 0;
  const double gpu_wall = Video::LastGpuWallMs();
  static uint64_t prev_rebinds = 0, prev_avoided = 0, prev_pipe_skips = 0;
  const uint64_t rebinds = rtw::g_rebinds - prev_rebinds;
  const uint64_t avoided = rtw::g_rebinds_avoided - prev_avoided;
  const uint64_t pipe_skips = rtw::g_pipe_skips - prev_pipe_skips;
  prev_rebinds = rtw::g_rebinds;
  prev_avoided = rtw::g_rebinds_avoided;
  prev_pipe_skips = rtw::g_pipe_skips;
  uint64_t cb_buckets[6] = {};
  uint64_t cb_count = 0;
  double cb_total = 0;
  CallbackHoldStats(cb_buckets, &cb_count, &cb_total);
  static uint64_t prev_cb_buckets[6] = {};
  static uint64_t prev_cb_count = 0;
  uint64_t cb_delta[6] = {};
  for (int i = 0; i < 6; ++i) {
    cb_delta[i] = cb_buckets[i] - prev_cb_buckets[i];
    prev_cb_buckets[i] = cb_buckets[i];
  }
  const uint64_t cb_ready = cb_count - prev_cb_count;
  prev_cb_count = cb_count;
  // cb hold p50 bucket edge (ms) from this swap's delta histogram.
  double cb_p50 = 0;
  if (cb_ready) {
    const double edges[6] = {0.5, 1, 2, 4, 8, 16};
    uint64_t acc = 0;
    for (int i = 0; i < 6; ++i) {
      acc += cb_delta[i];
      if (acc * 2 >= cb_ready) {
        cb_p50 = edges[i];
        break;
      }
    }
  }
#if defined(__ANDROID__) || defined(__linux__)
  const int cpu_render = sched_getcpu();
#else
  const int cpu_render = -1;
#endif
  if (heavy_seen && swap_ordinal % 4 == 0) {
    PortLog("[move-root] swap %llu class %s draws %llu guest_dt %.1f present_dt %.1f "
            "pose_proxy %d front %08X resolves %u record_ms %.1f hash_ms %.1f bind_ms %.1f "
            "journal_ms %.1f lock_ms %.1f flag_ms %.1f other_rec_ms %.1f render_busy %.1f "
            "render_wait %.1f gpu_wall_ms %.1f queue_ms %.1f cb_hold_p50 %.2f cb_ready %llu "
            "rebinds %llu rebinds_avoided %llu pipe_skips %llu cpu_render %d cpu_guest %d",
            (unsigned long long)swap_ordinal, cls ? "heavy" : "light",
            (unsigned long long)draws, guest_dt, present_dt, pose_proxy, front_buffer,
            resolves, record_ms, hash_ms, bind_ms, journal_ms, lock_ms, flag_ms, other_rec,
            render_thread::BusyMsThisFrame(), render_thread::WaitedMsThisFrame(), gpu_wall,
            queue_ms, cb_p50, (unsigned long long)cb_ready, (unsigned long long)rebinds,
            (unsigned long long)avoided, (unsigned long long)pipe_skips, cpu_render,
            cpu_guest);
  }
  // 10 s summary: medians/p90 split heavy vs light, pose rate, cb histogram, cpu hist.
  struct Window {
    std::vector<MoveRootSample> heavy, light;
    uint64_t heavy_n = 0, light_n = 0, pose_n = 0, rebinds = 0, avoided = 0;
    uint64_t cb[6] = {};
    uint32_t cpu_render_hist[16] = {}, cpu_guest_hist[16] = {};
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  };
  static Window win;
  MoveRootSample sample{guest_dt, record_ms, hash_ms, gpu_wall, present_dt};
  auto &vec = cls ? win.heavy : win.light;
  if (vec.size() < 512)
    vec.push_back(sample);
  if (cls) {
    ++win.heavy_n;
    win.pose_n += uint64_t(pose_proxy);
  } else {
    ++win.light_n;
  }
  win.rebinds += rebinds;
  win.avoided += avoided;
  for (int i = 0; i < 6; ++i)
    win.cb[i] += cb_delta[i];
  if (cpu_render >= 0 && cpu_render < 16)
    ++win.cpu_render_hist[cpu_render];
  if (cpu_guest >= 0 && cpu_guest < 16)
    ++win.cpu_guest_hist[cpu_guest];
  if (heavy_seen && now - win.start >= std::chrono::seconds(10)) {
    auto stat = [](std::vector<MoveRootSample> v, double MoveRootSample::*field,
                   double q) {
      if (v.empty())
        return 0.0;
      std::vector<double> xs;
      xs.reserve(v.size());
      for (auto &s : v)
        xs.push_back(s.*field);
      std::sort(xs.begin(), xs.end());
      size_t idx = size_t(q * double(xs.size() - 1) + 0.5);
      return xs[idx];
    };
    char cpu_hist[160] = "";
    size_t used = 0;
    for (int i = 0; i < 16; ++i)
      if (win.cpu_render_hist[i] || win.cpu_guest_hist[i])
        used += size_t(std::snprintf(cpu_hist + used, sizeof(cpu_hist) - used,
                                     " cpu%d:r%u/g%u", i, win.cpu_render_hist[i],
                                     win.cpu_guest_hist[i]));
    PortLog("[move-root-10s] heavy %llu light %llu pose_proxy_rate %.2f "
            "guest_dt_med heavy %.1f light %.1f record_med heavy %.1f light %.1f "
            "record_p90 heavy %.1f hash_med heavy %.1f gpu_wall_med heavy %.1f "
            "present_dt_med heavy %.1f light %.1f cb_hold_buckets %llu/%llu/%llu/%llu/"
            "%llu/%llu rebinds_per_heavy %.1f avoided_per_heavy %.1f cpu_hist%s",
            (unsigned long long)win.heavy_n, (unsigned long long)win.light_n,
            win.heavy_n ? double(win.pose_n) / double(win.heavy_n) : 0.0,
            stat(win.heavy, &MoveRootSample::guest_dt, 0.5),
            stat(win.light, &MoveRootSample::guest_dt, 0.5),
            stat(win.heavy, &MoveRootSample::record, 0.5),
            stat(win.light, &MoveRootSample::record, 0.5),
            stat(win.heavy, &MoveRootSample::record, 0.9),
            stat(win.heavy, &MoveRootSample::hash, 0.5),
            stat(win.heavy, &MoveRootSample::gpu_wall, 0.5),
            stat(win.heavy, &MoveRootSample::present_dt, 0.5),
            stat(win.light, &MoveRootSample::present_dt, 0.5),
            (unsigned long long)win.cb[0], (unsigned long long)win.cb[1],
            (unsigned long long)win.cb[2], (unsigned long long)win.cb[3],
            (unsigned long long)win.cb[4], (unsigned long long)win.cb[5],
            win.heavy_n ? double(win.rebinds) / double(win.heavy_n) : 0.0,
            win.heavy_n ? double(win.avoided) / double(win.heavy_n) : 0.0, cpu_hist);
    win = Window{};
    win.start = now;
  }
}

void D3DDevice_Swap_hook(u32 device_va, u32 front_buffer, u32 parameters) {
  // tw2de (2026-12-10, Android port): unconditional proof that the guest's own call reached this hook. No cvar, no
  // Active() branch, nothing that can be configured wrong: if this line never appears in a run where the game has
  // loaded its scripts, the guest is not calling the hooked address at all and the call path is the bug, not the
  // renderer. Ten calls, then silent.
  {
    static std::atomic<uint32_t> tw2_trace{0};
    const uint32_t n = tw2_trace.fetch_add(1, std::memory_order_relaxed);
    if (n < 10) RGPU_INFO("[tw2trace] D3DDevice_Swap reached the hook (call {}, device {:08X})", n + 1, device_va);
  }
  NoteSwapForCommandBuffers();  // tw2de (2026-11-08, diagnostic)
  // tw2de (2026-11-09, tw2de_fix_load_fade): a frame drawn from the field's unplaced camera after a loaded save's
  // chapter screen is shown black (cpu/tw2de_load_fade_fix.cpp).
  const bool black = FnxfXiiiLrLoadFadeHold();
  // tw2de (2026-10-20, from sa2-nx, tw2de_renut_core_layout, the Switch): once, the guest main thread alone on core 0,
  // the other guest threads on cores 1-2 (preferring 2: the render thread is pinned to core 1 at a higher priority).
  // Before, every guest thread could run on any core, time-sliced at their priority (0x3B).
  static bool core_layout_done = false;
  if (!core_layout_done) {
    core_layout_done = true;
#if defined(__ANDROID__)
    // tw2de (build 659): the one guest thread reachable from here (the Swap caller, the guest main
    // thread) onto the prime+big set. Guest job/streaming threads are created inside the SDK lib
    // and cannot be pinned from this tree; with render+main on big cores and background work on
    // little cores, the big cluster is mostly theirs. Escape: tw2-no-thread-pin.txt.
    // work1010c: opt-in nice-2 under tw2-sched-boost.txt (below render's
    // -4, above the floating guest job threads); default exactly as shipped.
    tw2de::renut_gpu::PinCurrentThreadAndroid(
        "guest-main", 2, tw2de::renut_gpu::SchedBoostOn() ? -2 : 0);
#endif
#if REX_PLATFORM_SWITCH
    if (REXCVAR_GET(tw2de_renut_core_layout)) {
      const uint32_t moved = RexSetGuestThreadCoreLayout(0, uint32_t(REXCVAR_GET(tw2de_core_layout_others_mask)) & 7u, 2);
      if (REXCVAR_GET(log_diagnostics)) RGPU_INFO("[renut] tw2de_renut_core_layout: the thread that calls Swap on core 0 (the module's main thread: {}), "
                "the other guest threads on the cores of mask {:X} ({} threads set)",
                RexGuestLayoutCallerIsMain() ? "yes" : "no", REXCVAR_GET(tw2de_core_layout_others_mask) & 7, moved);
    }
#endif
  }
  renut::frame_stats::OnGameFrame();
  tw2de::profiler::FrameBoundary();  // tw2de (2026-10-24): the CPU profiler's frame markers (slow-frame reports)
  g_tw2de_swaps.fetch_add(1, std::memory_order_relaxed);
  // Root-fix movement (post-647) decisive instrument, riding inside the fix:
  // classify this Swap heavy/light by guest draws since the last Swap and
  // correlate entry gap (guest dt between Swaps), QueueFrame wait and
  // vblanks elapsed, aggregated over 300 swaps ([swap-cadence] below, after
  // QueueFrame). One guest thread calls Swap, so the statics need no lock.
  // It also names the guest limiter state the port cannot see: the swap /
  // vblank callback words (zero all of 647) and the present-interval words.
  struct Cadence {
    uint64_t count = 0, draws = 0, vblanks = 0;
    double gap_ms = 0, wait_ms = 0;
  };
  static Cadence cadence[2];  // [0] light, [1] heavy
  static uint64_t cadence_swaps = 0, cadence_prev_draws = 0;
  static u32 cadence_prev_vblank = 0;
  static std::chrono::steady_clock::time_point cadence_prev_entry{};
  const auto cadence_entry = std::chrono::steady_clock::now();
  const uint64_t cadence_draws_now = g_tw2de_hook_counts[0].load(std::memory_order_relaxed);
  const uint64_t cadence_frame_draws = cadence_draws_now - cadence_prev_draws;
  cadence_prev_draws = cadence_draws_now;
  const u32 cadence_vblank_now =
      device_va ? u32(*GuestPtr<const be_u32>(device_va + 16952)) : cadence_prev_vblank;
  const int cadence_class = cadence_frame_draws > 400 ? 1 : 0;
  render_thread::NoteSwapDraws(cadence_frame_draws);
  {
    Cadence &c = cadence[cadence_class];
    ++c.count;
    c.draws += cadence_frame_draws;
    c.vblanks += u32(cadence_vblank_now - cadence_prev_vblank);
    if (cadence_prev_entry != std::chrono::steady_clock::time_point{})
      c.gap_ms += std::chrono::duration<double, std::milli>(cadence_entry - cadence_prev_entry).count();
  }
  // Naming build [move-root]: per-swap guest dt + guest cpu, carried into the closure.
  static std::chrono::steady_clock::time_point move_root_prev_entry{};
  const double move_root_guest_dt =
      move_root_prev_entry == std::chrono::steady_clock::time_point{}
          ? 0.0
          : std::chrono::duration<double, std::milli>(cadence_entry - move_root_prev_entry)
                .count();
  move_root_prev_entry = cadence_entry;
#if defined(__ANDROID__) || defined(__linux__)
  const int move_root_cpu_guest = sched_getcpu();
#else
  const int move_root_cpu_guest = -1;
#endif
  const int64_t timeline_vblank_delta =
      int64_t(u32(cadence_vblank_now - cadence_prev_vblank));
  cadence_prev_vblank = cadence_vblank_now;
  cadence_prev_entry = cadence_entry;
  ++cadence_swaps;
  rex::latency::NoteGuestSwap();  // tw2de (2026-10-19, input latency): the probe
  const uint64_t swap_ordinal = rex::latency::SwapCount();
  // work1001: guest leg entry (wall + guest-thread CPU; log-only).
  tw2_timeline::OnSwapEntry(swap_ordinal, cadence_class == 1,
                            cadence_frame_draws, timeline_vblank_delta);
  tw2de::frame_timing::Mark(swap_ordinal, tw2de::frame_timing::kSwap);  // tw2de (2026-11-05)
  // tw2de (2026-11-12, tw2de_diag_frames): the frame's guest work, a line a Swap (the black frames).
  if (REXCVAR_GET(tw2de_diag_frames)) {
    static uint64_t prev[6] = {};
    static auto prev_time = std::chrono::steady_clock::now();
    static uint32_t lines = 0;
    uint64_t h[6];
    for (int i = 0; i < 6; ++i)
      h[i] = g_tw2de_hook_counts[i].load(std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - prev_time).count();
    std::string dests;
    for (u32 i = 0; i < std::min<u32>(g_tw2de_frame_resolves, 8u); ++i)
      dests += fmt::format(" {:08X}", g_tw2de_frame_resolve_dests[i]);
    if (lines++ < 30000)
      RGPU_INFO("[frames] swap {} +{:.1f} ms: draws {} (recorded {}), clears+resolves {} (recorded {}), resolves {}:{}; "
                "front buffer {:08X}",
                swap_ordinal, ms, h[0] - prev[0], h[2] - prev[2], h[3] - prev[3], h[5] - prev[5],
                g_tw2de_frame_resolves, dests, front_buffer);
    std::memcpy(prev, h, sizeof(prev));
    prev_time = now;
  }
  // tw2de (2026-12-23, black menu): snapshot this frame's resolve destinations for the present
  // closure below, before the reset. The closure runs on the render thread and used to read
  // g_tw2de_frame_resolves/dests directly: by then the game thread had reset the counter and
  // was already recording the NEXT frame's resolves into the same globals, so the fallback
  // could pick a wrong-frame (or no) destination - a data race on top of the wrong identity.
  const u32 frame_resolves = g_tw2de_frame_resolves;
  std::array<u32, 8> frame_resolve_dests{};
  std::array<u32, 8> frame_resolve_flags{};
  for (u32 i = 0; i < 8; ++i) {
    frame_resolve_dests[i] = g_tw2de_frame_resolve_dests[i];
    frame_resolve_flags[i] = g_tw2de_frame_resolve_flags[i];
  }
  g_tw2de_frame_resolves = 0;
  FlushDeferredVertices(device_va);
  SnapshotDeltasNewFrame();  // tw2de (2026-10-20, from sa2-nx, tw2de_renut_snapshot_deltas)

  // What the original does after handing the frame to the video hardware:
  // count the swap, record the frame's fence tag, and end the frame with a
  // KickOff, whose fence completes once the render thread gets there.
  auto *device = GuestPtr<u8>(device_va);
  if (device) {
    auto word = [device](u32 offset) -> be_u32 & {
      return *reinterpret_cast<be_u32 *>(device + offset);
    };
    word(d3d::kDeviceOffsetSwapCount) = u32(word(d3d::kDeviceOffsetSwapCount)) + 1;
    const u32 fence_tag = word(d3d::kDeviceOffsetFenceTag);
    word(d3d::kDeviceOffsetSwapFenceTag) = fence_tag;
    word(d3d::kDeviceOffsetPresentFenceTag) = fence_tag;
    device[d3d::kDeviceOffsetSwapFlags] &= u8(~d3d::kSwapFlagPending);
    // tw2de (package 27c): the frame's last vertex and texture fills are read here, before the Swap's fence
    // completes. They were read at the present, after it: the game, told the frame was done, could rewrite a dynamic
    // buffer for the next frame first, and the frame's last draws (the composite, the HUD) took the new bytes.
    tw2de::renut_gpu::checks::QueueKickFlush();
    KickFence(device);
    SwapInterrupt(device, front_buffer);
    // tw2de (2026-10-20, tw2de_renut_game_gamma): the device's gamma ramp (StoreGamma's +0x3A9C) for the present.
    Video::NoteGameGamma(device + 0x3C30);  // tw2de (N&B 0x3A9C)
  }

  const ScalerSource scaler = ReadScalerSource(GuestPtr<u8>(device_va), parameters);
  {
    static ScalerSource last{-1, -1, -1, -1};
    if (REXCVAR_GET(tw2de_diag_log) && std::memcmp(&last, &scaler, sizeof(scaler)) != 0) {
      last = scaler;
      std::string words;  // tw2de (2026-11-10): the front buffer's header words (FF XIII-2's black screen)
      if (const auto *h = GuestPtr<const be_u32>(front_buffer))
        for (int i = 0; i < 13; ++i)
          words += fmt::format(" {:08X}", u32(h[i]));
      RGPU_INFO("[tw2de] Swap: front buffer {:08X}, scaler source ({},{})-({},{}){};{}", front_buffer, scaler.x1,
                scaler.y1, scaler.x2, scaler.y2, parameters ? " (given)" : " (the device's)", words);
    }
  }
  // tw2de (2026-11-05): the frame's bookkeeping (texture and stream-cache frames, the resolution latch, the memory
  // report) after the present: the frame goes to the GPU and the display first, the bookkeeping runs while the GPU
  // draws it (run 3 of tw2de_diag_vsync_timing: 15-37 ms spikes in it held the submit back, and the frame missed
  // its refresh). It still comes before the next frame's commands (one render thread). The diagnostic cvar puts it back
  // before the present.
  const bool bookkeeping_first = REXCVAR_GET(tw2de_diag_bookkeeping_before_present);
  // tw2de (2026-12-20): the surface the port scans out, in the frame's operation ring, so a log can compare it with the
  // destinations the guest resolves into (R:<dest>). If the guest's last resolve is not this address, the picture it
  // builds never reaches the surface the port presents, and that is the black frame.
  tw2de::renut_gpu::NoteFrameOp('S', front_buffer, 0);
  const auto cadence_queue_t0 = std::chrono::steady_clock::now();
  render_thread::QueueFrame(
      [front_buffer, swap_ordinal, scaler, bookkeeping_first, black,
                             frame_resolves, frame_resolve_dests, frame_resolve_flags,
                             cadence_class, cadence_frame_draws, move_root_guest_dt,
                             move_root_cpu_guest, cadence_entry] {
    const double move_root_queue_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                  cadence_entry)
            .count();
    if (rtw::On())
      rtw::g_frame_item_t0 = std::chrono::steady_clock::now();  // tw2de (2026-11-05, [rtwork]): this item so far
    tw2de::frame_timing::Mark(swap_ordinal, tw2de::frame_timing::kRenderBegin);  // tw2de (2026-11-05)
    if (tw2de::frame_timing::On())
      tw2de::frame_timing::NoteRenderThread(swap_ordinal, render_thread::BusyMsThisFrame(),
                                               render_thread::WaitedMsThisFrame());
    PresentImage image;
    {
      // Naming build: lock_ms = this mutex wait ([move-root]).
      const auto lock_t0 = std::chrono::steady_clock::now();
      std::lock_guard lock(State().mutex);
      rtw::g_ms[rtw::kLockWait] +=
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                    lock_t0)
              .count();
      tw2de::frame_timing::Mark(swap_ordinal, tw2de::frame_timing::kRenderLocked);  // tw2de (2026-11-05)
      std::optional<tw2de::frame_timing::PartScope> front_part(std::in_place, tw2de::frame_timing::kPartFrontBuffer);
      image = FrontBufferImageLocked(front_buffer, scaler.x1, scaler.y1, scaler.x2, scaler.y2);
      // tw2de (diagnostic, the black frames): a front buffer the GPU did not write this far is shown from guest
      // memory (black), or not at all.
      {
        static u32 last_va = 0, logged = 0, unwritten = 0, changes = 0, port_logged = 0;
        if (!image.texture || !FrontBufferWrittenLocked(front_buffer)) {
          ++unwritten;
          if (logged++ < 16)
            RGPU_WARN("[tw2de] Swap {}: front buffer {:08X} {} ({} such swaps)", swap_ordinal, front_buffer,
                      image.texture ? "not written by the GPU" : "has no host texture", unwritten);
          // tw2de (2026-12-18): the same fact through the port logger. The RGPU_* line above never reaches the
          // exported log - a 24 MB run with diagnostics on carries no [renut] or [gpu] line at all - so the one
          // warning that says the guest image was not there has been invisible every time it mattered.
          if (port_logged++ < 8 || (unwritten % 300) == 0)
            PortLog("[tw2de] Swap %u: front buffer %08X %s (%u such swaps) | texture %ux%u, scan region %ux%u, "
                    "scaler (%d,%d)-(%d,%d)",
                    u32(swap_ordinal), front_buffer,
                    image.texture ? "not written by the GPU" : "has no host texture", unwritten, image.width,
                    image.height, image.source_width, image.source_height, scaler.x1, scaler.y1, scaler.x2, scaler.y2);
        }
        if (front_buffer != last_va) {
          if (REXCVAR_GET(tw2de_diag_log) && changes++ < 16)
            RGPU_INFO("[tw2de] Swap {}: front buffer {:08X} -> {:08X} ({}x{} texture, scanned {}x{})", swap_ordinal,
                      last_va, front_buffer, image.width, image.height, image.source_width, image.source_height);
          last_va = front_buffer;
        }
      }
      // tw2de (2026-12-18): experiment B, now the default. When the guest's front-buffer address has no host texture,
      // nothing is shown and the output is cleared black. The last resolve destination is shown instead, which is the
      // surface the guest actually drew into: if that has a picture, the address lookup for the front buffer is what
      // was wrong, not what the game drew. It can only turn a black frame into a picture - a front buffer with a host
      // texture is used exactly as before - and tw2-present-last-resolve-off.txt puts the old behaviour back.
      // tw2de (2026-12-21): with tw2-front-clear-magenta.txt the same run also says, once a second, which surface the
      // port presents and which surfaces the guest resolved into this frame. If the front buffer's address is not one
      // of the resolve destinations, the picture the game builds goes somewhere else and the black frame is that.
      if (TW2_FlagFilePresent("tw2-front-clear-magenta.txt")) {
        static auto last_front = std::chrono::steady_clock::now();
        const auto now_front = std::chrono::steady_clock::now();
        if (now_front - last_front >= std::chrono::seconds(1)) {
          last_front = now_front;
          PortLog("[tw2de] front 1s: buffer %08X texture %p %ux%u (scan %ux%u) | resolves %u: %08X %08X %08X %08X",
                  front_buffer, static_cast<void *>(image.texture), image.width, image.height,
                  image.source_width, image.source_height, u32(frame_resolves),
                  frame_resolve_dests[0], frame_resolve_dests[1], frame_resolve_dests[2],
                  frame_resolve_dests[3]);
        }
      }
      u32 presented_va = front_buffer;  // tw2de (2026-12-21): the surface the screen gets (see the fallback below)
      // tw2de (2026-12-21): the present choice. The front buffer's own host texture is what the console's scan-out reads,
      // but in this port it is often a texture nothing wrote this frame: the game resolves its picture into a surface of
      // its own, and presenting the front buffer shows an image that was never drawn. The 19:10 run's pink flash said
      // exactly that - magenta on the swaps where the fallback showed a resolve destination, black on the swaps that
      // showed the front buffer. So a front buffer that was not written this frame gives way to the last resolve
      // destination that was. tw2-present-written-resolve-off.txt restores the old choice without a rebuild.
      u32 written_dest = 0;
      if (!TW2_FlagFilePresent("tw2-present-written-resolve-off.txt")) {
        for (u32 i = std::min<u32>(frame_resolves, 8u); i > 0; --i) {
          const u32 va = frame_resolve_dests[i - 1];
          // tw2de (2026-12-23, present fallback): a depth resolve ((flags & 7) == 4) is not a
          // picture; offering its destination as the fallback candidate is how the log claimed to
          // show 44CE5310 while the front buffer was presented every time.
          if ((frame_resolve_flags[i - 1] & 7u) == 4u)
            continue;
          if (va != 0 && va != front_buffer && FrontBufferWrittenLocked(va)) {
            written_dest = va;
            break;
          }
        }
      }
      // tw2de (2026-12-21): tw2-present-resolve-dest.txt presents the game's own resolve destination even when the front
      // buffer was written this frame - the 19:10 run showed the front buffer written every frame and black, and the
      // flash proved the 1280x672 destination's content does reach the screen through it, so this shows that surface
      // itself (the present path scales it to the output).
      // tw2de (2026-12-23, present fallback): the "showing written resolve" line used to print
      // here, before the front-written check decided anything - it claimed a fallback that never
      // engaged (front 400EFBA0 was shown all run). It now prints inside the replacement branch.
      const bool prefer_resolve = TW2_FlagFilePresent("tw2-present-resolve-dest.txt");
      const bool front_had_texture = image.texture;
      const bool front_written = front_had_texture && FrontBufferWrittenLocked(front_buffer) && !prefer_resolve;
      // Batch 3 E2: the fallback is only ever a destination FrontBufferWrittenLocked accepts
      // (written_dest is searched newest-first over the last 8 resolves). The old dests[0]
      // fallback could present a surface nothing wrote this frame; with no written dest the
      // front buffer is presented as-is instead.
      const u32 fallback_va = written_dest;
      // Build 624 (F1): a held last-complete frame is the picture on
      // purpose; the resolve-destination fallback must not replace it
      // with this frame's incomplete resolve.
      if (!image.held_last_good && !front_written &&
          !TW2_FlagFilePresent("tw2-present-last-resolve-off.txt") && fallback_va != 0) {
        // BT3 (audit BT rank 8): only replace the front image when the
        // fallback lookup actually has a texture. The written-check and the
        // image lookup use different keys, so the fallback can come back
        // empty; assigning it unconditionally discarded a usable front
        // texture (last frame's picture) for a black clear. The fallback
        // overload also leaves the remembered scaler rect alone.
        const PresentImage fallback = FrontBufferFallbackImageLocked(fallback_va);
        static uint32_t shown = 0;
        const uint32_t n = shown++;
        if (fallback.texture) {
          image = fallback;
          presented_va = fallback_va;
          if (frame_resolves != 0 &&
              fallback_va != frame_resolve_dests[std::min<u32>(frame_resolves, 8u) - 1]) {
            static uint32_t not_last_said = 0;
            if (not_last_said++ < 16)
              PortLog("[tw2de] present fallback: showing written resolve %08X, not the frame's last "
                      "resolve %08X (resolves %u, front %08X)",
                      fallback_va, frame_resolve_dests[std::min<u32>(frame_resolves, 8u) - 1],
                      u32(frame_resolves), front_buffer);
          }
          if (n < 8 || n % 300 == 0)
            PortLog("[tw2de] Swap %u: front buffer %08X %s; showing resolve destination %08X instead (%s)%s",
                    u32(swap_ordinal), front_buffer,
                    front_had_texture ? "not written this frame" : "has no host texture", fallback_va,
                    "that one has a host texture", ", the last one written this frame");
        } else if (n < 8 || n % 300 == 0) {
          PortLog("[bt3] Swap %u: front buffer %08X %s; resolve destination %08X has no host texture "
                  "either, keeping the front buffer",
                  u32(swap_ordinal), front_buffer,
                  front_had_texture ? "not written this frame" : "has no host texture", fallback_va);
        }
      }
      if (image.texture)
        State().last_front_buffer = front_buffer;
      // tw2de (2026-12-21): which surface the screen got, for the resolve probe (draw.cpp). Its paint only reaches the
      // screen when the resolve it painted the source of is the one presented, and the 19:10 run showed a flash: the
      // fallback below engages on some swaps and not others.
      g_tw2de_presented_va = image.texture ? presented_va : 0;
      front_part.reset();
      if (bookkeeping_first)
        FrameBookkeepingLocked();
    }
    if (bookkeeping_first) {
      tw2de::frame_timing::PartScope part(tw2de::frame_timing::kPartMemoryReport);
      MaybeReportMemory();
    }
    // The front buffer is the texture the game resolved the frame into.
    Video::NotePresentingSwap(swap_ordinal);  // tw2de (2026-10-20): the probe's "input -> GPU done"
    tw2de::frame_timing::SetPresenting(swap_ordinal);  // tw2de (2026-11-05)
    tw2de::frame_timing::Mark(swap_ordinal, tw2de::frame_timing::kRenderReady);
    {
      // tw2de (2026-12-18): what the replay executed since the last report, and whether the last thing it did was a
      // clear. A frame that is black while the guest draws thousands of times looks exactly like a clear landing after
      // the draws, and this line says whether the stream looks like that.
      // tw2de (2026-12-19): this counts Replay() alone - the recorded command buffers. TW2 records none: the 02:39 run
      // replayed 0 draws and 0 clears every second while all 40 of its clears and all 30 of its resolves took the
      // queued path, which is executed on the render thread and never passes through Replay(). Read on their own,
      // these two lines said "0 draws since the last clear, never resolved" about a game that was drawing and
      // resolving, so they now say what they measure and stay silent while nothing is recorded.
      static auto last_report = std::chrono::steady_clock::now();
      static uint64_t last_draws = 0, last_clears = 0;
      const auto now_t = std::chrono::steady_clock::now();
      if (now_t - last_report >= std::chrono::seconds(1)) {
        uint64_t d = 0, c = 0, since_clear = 0, at_resolve = UINT64_MAX;
        uint32_t last_op = 0, last_clear_black = 0;
        TW2_ReplayTally(&d, &c, &last_op, &last_clear_black, &since_clear, &at_resolve);
        if (d != last_draws || c != last_clears) {
          PortLog("[tw2de] replay 1s (recorded buffers only): %llu draws, %llu clears; the last op was a %s, the last "
                  "clear was %s | front buffer %08X",
                  static_cast<unsigned long long>(d - last_draws), static_cast<unsigned long long>(c - last_clears),
                  last_op == 1 ? "CLEAR" : last_op == 2 ? "resolve" : "draw",
                  last_clear_black ? "black" : "not black", front_buffer);
          PortLog("[tw2de] replay gap (recorded buffers only): %llu draws since the last colour clear; at the last "
                  "resolve it was %s",
                  static_cast<unsigned long long>(since_clear),
                  at_resolve == UINT64_MAX ? "never resolved in a recorded buffer"
                                           : (at_resolve == 0 ? "0, so the clear came after the draws"
                                                              : "non-zero, the draws came after the clear"));
        }
        last_report = now_t;
        last_draws = d;
        last_clears = c;
      }
    }
    rtw::Timed(rtw::kPresent, [&] { Video::Present(image.texture && !black ? &image : nullptr); });
    // work1001: old GPU field beside the plume timestamp sum (sanity gate).
    tw2_timeline::OnGpuField(swap_ordinal, Video::LastGpuWallMs());
    MoveRootEmit(swap_ordinal, cadence_class, cadence_frame_draws, move_root_guest_dt,
                 front_buffer, frame_resolves, frame_resolve_dests, move_root_queue_ms,
                 move_root_cpu_guest);  // naming build, before bookkeeping resets rtw
    tw2de::frame_timing::NotePresentIndex(swap_ordinal, Video::PresentCount());
    rex::latency::NotePresented(swap_ordinal);  // tw2de (2026-10-19, input latency)
    tw2de::display_sync::NotePresented(swap_ordinal);  // tw2de (2026-10-19, latency batch 3)
    {
      std::lock_guard lock(State().mutex);
      ::renut::gpu::SyncPipelineListLocked();  // tw2de (2026-10-20): the list's new records to the card
      if (!bookkeeping_first)
        FrameBookkeepingLocked();
    }
    if (!bookkeeping_first) {
      tw2de::frame_timing::PartScope part(tw2de::frame_timing::kPartMemoryReport);
      MaybeReportMemory();
    }
    tw2de::frame_timing::TakeParts(swap_ordinal);  // tw2de (2026-11-05, tw2de_diag_vsync_timing)
      },
      cadence_class == 0,  // mandate 1231d: light swap releases guest ahead 1
      swap_ordinal, cadence_class == 1);  // work1001 timeline identity
  {
    const double timeline_qframe_wait_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cadence_queue_t0)
            .count();
    // work1001: guest exit stamp; next entry's production span starts here.
    tw2_timeline::OnSwapExit(swap_ordinal, timeline_qframe_wait_ms);
    cadence[cadence_class].wait_ms += timeline_qframe_wait_ms;
    if (cadence_swaps % 300 == 0) {
      auto avg = [](double sum, uint64_t n) { return n ? sum / double(n) : 0.0; };
      // Guest limiter words: swap callback +16944, vblank callback +16948
      // (both 0 all of 647), present interval +0x36B0 / +0x351C, and any
      // guest-code pointer in the side-buffer window the +408 offset family
      // would put the callbacks in (17140..17184) if the offsets are wrong.
      char scan[96] = "";
      if (device) {
        size_t used = 0;
        for (u32 off = 17140; off <= 17184 && used + 16 < sizeof(scan); off += 4) {
          const u32 w = u32(*reinterpret_cast<const be_u32 *>(device + off));
          if ((w >> 24) == 0x82 || (w >> 24) == 0x83)
            used += size_t(std::snprintf(scan + used, sizeof(scan) - used, " +%u:%08X", off, w));
        }
      }
      PortLog("[swap-cadence] swaps %llu heavy %llu (draws %.0f gap %.1fms wait %.1fms vb %.2f) "
              "light %llu (draws %.0f gap %.1fms wait %.1fms vb %.2f) | cb swap %08X vblank %08X "
              "interval %u/%u scan%s",
              (unsigned long long)cadence_swaps, (unsigned long long)cadence[1].count,
              avg(double(cadence[1].draws), cadence[1].count), avg(cadence[1].gap_ms, cadence[1].count),
              avg(cadence[1].wait_ms, cadence[1].count), avg(double(cadence[1].vblanks), cadence[1].count),
              (unsigned long long)cadence[0].count,
              avg(double(cadence[0].draws), cadence[0].count), avg(cadence[0].gap_ms, cadence[0].count),
              avg(cadence[0].wait_ms, cadence[0].count), avg(double(cadence[0].vblanks), cadence[0].count),
              device ? u32(*reinterpret_cast<const be_u32 *>(device + 16944)) : 0,
              device ? u32(*reinterpret_cast<const be_u32 *>(device + 16948)) : 0,
              device ? u32(*reinterpret_cast<const be_u32 *>(device + 0x36B0)) : 0,
              device ? u32(*reinterpret_cast<const be_u32 *>(device + 0x351C)) : 0, scan);
      cadence[0] = Cadence{};
      cadence[1] = Cadence{};
    }
  }
  RunReadyCallbacks();

  if (device) {
    native::RewindRing(native::DeviceAt(device_va));
    rex::ppc::GuestToHostFunction<void>(__imp__sub_82D0AE78, device_va, 0u);  // D3D::ResetAllState
  }
}

// void D3DDevice_InsertCallback(D3DDevice*, D3DCALLBACKTYPE, D3DCALLBACK pCallback,
//                               DWORD Context) [0x821FB688]
// The GPU would call pCallback(Context) on reaching this point in the ring,
// and the caller may reuse whatever the preceding work reads once it runs: it
// runs once the render thread has read that work's data (callbacks.h). N&B's
// callers: EndTiling (D3D's WorkerDpc) and the XMV renderer
// (CCalVideoRenderer::Render 0x82A0D9E8, which counts frames in flight until
// IXMediaXmvPlayer_Resume and frees itself after the last).
void D3DDevice_InsertCallback_hook(u32 device, u32 /*type*/, u32 callback, u32 context) {
  if (!callback)
    return;
  FlushDeferredVertices(device);
  RunReadyCallbacks();
  InsertCallback(callback, context);
}

// ---------------------------------------------------------------------------
// Device queries, thread ownership, presentation state
// ---------------------------------------------------------------------------

constexpr u32 kDeviceOffsetReferenceCount = 0x3C;
constexpr u32 kDeviceOffsetOwnerThread = 0x2B08;
constexpr u32 kDeviceCapsVa = 0x82183B00;  // N&B's constant D3DCAPS9
constexpr u32 kDeviceCapsSize = 0x130;
constexpr u32 kFusionVa = 0x82F597B4;      // non-zero on a Fusion GPU

// ULONG D3DDevice_AddRef(D3DDevice*) [0x8264E068]
u32 D3DDevice_AddRef_hook(u32 device_va) {
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return 0;
  const u32 count = d.W(kDeviceOffsetReferenceCount) + 1;
  d.SetW(kDeviceOffsetReferenceCount, count);
  return count;
}

// void D3DDevice_AcquireThreadOwnership(D3DDevice*) [0x8264E0D8]
void D3DDevice_AcquireThreadOwnership_hook(u32 device_va) {
  native::Device d = native::DeviceAt(device_va);
  if (d)
    d.SetW(kDeviceOffsetOwnerThread, GuestGetCurrentThreadId());
}

// void D3DDevice_ReleaseThreadOwnership(D3DDevice*) [0x8264E118]
void D3DDevice_ReleaseThreadOwnership_hook(u32 device_va) {
  native::Device d = native::DeviceAt(device_va);
  std::atomic_thread_fence(std::memory_order_seq_cst);  // eieio
  if (d)
    d.SetW(kDeviceOffsetOwnerThread, 0);
}

// void D3DDevice_GetDeviceCaps(D3DDevice*, D3DCAPS9*) [0x82658948]
void D3DDevice_GetDeviceCaps_hook(u32 /*device*/, u32 caps_va) {
  auto *caps = GuestPtr<u8>(caps_va);
  const auto *source = GuestPtr<const u8>(kDeviceCapsVa);
  if (caps && source)
    std::memcpy(caps, source, kDeviceCapsSize);
}

// void D3DDevice_GetDisplayMode(D3DDevice*, UINT iSwapChain, D3DDISPLAYMODE*)
// [0x82658960]: width, height, refresh rate, format.
void D3DDevice_GetDisplayMode_hook(u32 device_va, u32 /*swap_chain*/, mapped_u32 mode) {
  const native::Device d = native::DeviceAt(device_va);
  if (!d || !mode)
    return;
  mode[0] = d.W(0x367C);
  mode[1] = d.W(0x3680);
  mode[2] = d.W(0x55CC);
  mode[3] = d.W(0x35C0);
}

// void D3DDevice_BlockOnFence(DWORD Fence) [0x8228F3B0]: on the device D3D
// finds through VdGlobalDevice.
void D3DDevice_BlockOnFence_hook(u32 fence) {
  if (fence)
    native::BlockOnFence(native::GlobalDevice(), fence);
}

// void D3D::SynchronizeToPresentationInterval(CDevice*, BOOL) [0x8228A748]:
// its swap callback (SwapCallback) and the waits around it go into the ring;
// the swap is then pending.
void D3D_SynchronizeToPresentationInterval_hook(u32 device_va, u32 /*immediate*/) {
  native::Device d = native::DeviceAt(device_va);
  if (!d)
    return;
  rex::ppc::GuestToHostFunction<void>(__imp__sub_82D21BE8, device_va, 0u);  // tw2de: D3DDevice_SetPredication
  d.SetB(native::off::Flags1, d.B(native::off::Flags1) | d3d::kSwapFlagPending);
}

// void D3DResource_GetDevice(D3DResource*, D3DDevice**) [0x82654D50]: the
// device D3D finds through VdGlobalDevice, referenced.
void D3DResource_GetDevice_hook(u32 /*resource*/, mapped_u32 out_device) {
  const u32 device = native::GlobalDevice();
  if (device)
    D3DDevice_AddRef_hook(device);
  if (out_device)
    *out_device = device;
}

// BOOL D3D::IsFusion() [0x82B6BF60]
u32 D3D_IsFusion_hook() {
  return LoadGuestU32(kFusionVa) != 0 ? 1 : 0;
}

// D3D's gamma tables (sub_82659140, _Gamma_sRGB 0x82659090): 1024 entries
// taking a 10-bit value through the display's gamma (VdGetCurrentDisplayGamma).
// Inverse goes from the display's curve to linear. D3D caches the table per
// display gamma (unk_82FB2558); it is computed per call here.
float Fmsubs(float a, float b, float c) {
  return std::fmaf(a, b, -c);
}

float Bits(u32 bits) {
  return std::bit_cast<float>(bits);
}

float GammaSRGB(float v, bool inverse) {
  if (inverse) {
    return v > 0.04045 ? float(std::pow(double((v + Bits(0x3D6147AE)) * Bits(0x3F72A76F)), 2.4000000953674316))
                       : v * Bits(0x3D9E8391);
  }
  return v > 0.0031308 ? Fmsubs(float(std::pow(double(v), 0.4166666567325592)), Bits(0x3F870A3D),
                                Bits(0x3D6147AE))
                       : v * Bits(0x414EB852);
}

std::array<u16, 1024> GammaTable(bool inverse) {
  // Guest words for the kernel's outputs.
  static const u32 scratch = [] {
    void *host = records::AllocRaw(8);
    return host ? REX_KERNEL_MEMORY()->HostToGuestVirtual(host) : 0u;
  }();
  u32 type = 0;
  float gamma = 0.0f;
  if (scratch) {
    VdGetCurrentDisplayGamma(scratch, scratch + 4);
    type = LoadGuestU32(scratch);
    gamma = std::bit_cast<float>(LoadGuestU32(scratch + 4));
  }
  std::array<u16, 1024> table{};
  for (u32 i = 0; i < 1024; ++i) {
    float v = float(i) * Bits(0x3A802008);  // flt_8219F708, 1 / 1023
    if (!inverse) {
      v = v > 0.04045 ? float(std::pow(double((v + Bits(0x3D6147AE)) * Bits(0x3F72A76F)), 2.4000000953674316))
                      : v * Bits(0x3D9E8391);
    }
    float out;
    if (type == 1) {
      out = GammaSRGB(v, inverse);
    } else if (type == 3) {
      out = float(std::pow(double(v), double(inverse ? gamma : 1.0f / gamma)));
    } else if (inverse) {
      out = v < 0.0812 ? v * Bits(0x3E638E39)
                       : float(std::pow(double((v + Bits(0x3DCAC083)) * Bits(0x3F68F065)), 2.222222328186035));
    } else {
      out = v < 0.018 ? v * 4.5f
                      : Fmsubs(float(std::pow(double(v), 0.44999998807907104)), Bits(0x3F8CAC08),
                               Bits(0x3DCAC083));
    }
    if (inverse) {
      out = out > 0.0031308 ? Fmsubs(float(std::pow(double(out), 0.4166666567325592)), Bits(0x3F870A3D),
                                     Bits(0x3D6147AE))
                            : out * Bits(0x414EB852);
    }
    const i32 value = native::TruncateToI32(std::fma(double(out), 1023.0, 0.5));
    table[i] = u16(std::clamp(value, 0, 0x3FF));
  }
  return table;
}

// The device's gamma (+0x3A9C, red, green, blue: 256 words each) for the
// display to pick up; the renderer presents without it.
constexpr u32 kDeviceOffsetGammaRamp = 0x3C30;  // tw2de (N&B 0x3A9C)

void StoreGamma(native::Device d, const be_u16 (&corrected)[768]) {
  if (std::memcmp(corrected, d.bytes + kDeviceOffsetGammaRamp, sizeof(corrected)) == 0)
    return;
  if (KeGetCurrentProcessType() != 2) {
    // The display's pending copy takes the previous ramp first.
    const u32 pending = d.W(0x5F2C);
    if (pending && !(d.W(0x5F30) & 0x80000000u)) {
      if (auto *dest = GuestPtr<u8>(pending))
        std::memcpy(dest, d.bytes + kDeviceOffsetGammaRamp, sizeof(corrected));
    }
    d.SetW(0x5F30, d.W(0x5F30) | 0x80000000u);
  }
  std::memcpy(d.bytes + kDeviceOffsetGammaRamp, corrected, sizeof(corrected));
  d.SetW(0x42DC, d.W(0x42DC) | 2);
}

// D3DDevice_SetGammaRamp's work: the ramp (D3DGAMMARAMP, 3 x 256 words)
// through the gamma table (GammaRampCorrected 0x826593F8).
void SetGammaRamp(native::Device d, const u16 *ramp) {
  const std::array<u16, 1024> table = GammaTable(false);
  be_u16 corrected[768];
  for (u32 i = 0; i < 768; ++i)
    corrected[i] = u16((table[ramp[i] >> 6] & 0x3FF) << 6);
  StoreGamma(d, corrected);
}

// D3DDevice_SetPWLGamma's: D3DPWLGAMMA (3 x 128 {base, delta}) through the
// table (sub_82659490), each segment's end clamped to 0x3FF.
void SetPWLGamma(native::Device d, const u16 *pwl) {
  const std::array<u16, 1024> table = GammaTable(false);
  be_u16 corrected[768];
  for (u32 c = 0; c < 3; ++c) {
    for (u32 i = 0; i < 128; ++i) {
      const u32 at = c * 256 + i * 2;
      const u32 base = pwl[at] >> 6;
      const u32 end = std::min(base + (pwl[at + 1] >> 6), 0x3FFu);
      corrected[at] = u16((table[base] & 0x3FF) << 6);
      corrected[at + 1] = u16(((table[end] - table[base]) & 0x3FF) << 6);
    }
  }
  StoreGamma(d, corrected);
}

void ReadRamp(u32 ramp_va, u16 (&ramp)[768]) {
  const auto *guest = GuestPtr<const be_u16>(ramp_va);
  for (u32 i = 0; i < 768; ++i)
    ramp[i] = guest ? u16(guest[i]) : 0;
}

// void D3DDevice_SetGammaRamp(D3DDevice*, DWORD Flags, const D3DGAMMARAMP*)
// [0x8264D948]
void D3DDevice_SetGammaRamp_hook(u32 device_va, u32 /*flags*/, u32 ramp_va) {
  native::Device d = native::DeviceAt(device_va);
  if (!d || !ramp_va)
    return;
  u16 ramp[768];
  ReadRamp(ramp_va, ramp);
  SetGammaRamp(d, ramp);
}

// void D3DDevice_SetPWLGamma(D3DDevice*, DWORD Flags, const D3DPWLGAMMA*)
// [0x8264DA18]
void D3DDevice_SetPWLGamma_hook(u32 device_va, u32 /*flags*/, u32 pwl_va) {
  native::Device d = native::DeviceAt(device_va);
  if (!d || !pwl_va)
    return;
  u16 pwl[768];
  ReadRamp(pwl_va, pwl);
  SetPWLGamma(d, pwl);
}

// The D3D internals Direct3D_CreateDevice and D3DDevice_Release run, for any
// other caller.
#if 0  // tw2de: not hooked (the game's own code runs)
void D3D_XenonGpu_Initialize_hook(u32 device) {
  XenonGpuInitialize(native::DeviceAt(device));
}
void D3D_InitializeApiState_hook(u32 device) {
  InitializeApiState(native::DeviceAt(device));
}
u32 D3D_InitializePresentationParameters_hook(u32 device, u32 parameters) {
  return InitializePresentationParameters(native::DeviceAt(device), parameters) ? 1 : 0;
}
void D3D_CDevice_Uninitialize_hook(u32 device) {
  UninitializeDevice(native::DeviceAt(device));
}

#endif
} // namespace

// tw2de (2026-12-10): the line a renamed hook writes before renut's hook runs (see TW2DE_RENUT_DEVICE_HOOK in
// tw2de_renut_select.h). Bounded by the caller, so this only formats.
namespace tw2de::renut_gpu {
void NoteHook(const char* hook, const char* symbol, const char* what, unsigned long long n, void* ctx_ptr) {
  const auto& ctx = *static_cast<const PPCContext*>(ctx_ptr);
  // tw2de (2026-12-15): lr and r1 as well. The guest sets lr to the return address of the call it is making, so the
  // line names the exact guest address that continues after this hook returns - which is where the traps that end a
  // run fire, and the trap line itself carries no address at all.
  RGPU_INFO("[hook] {} on {} {} (call {}): r3={:#010x} r4={:#010x} r5={:#010x} r6={:#010x} r7={:#010x} r8={:#010x} "
            "lr={:#010x} r1={:#010x}",
            hook, symbol, what, n, static_cast<uint32_t>(ctx.r3.u64), static_cast<uint32_t>(ctx.r4.u64),
            static_cast<uint32_t>(ctx.r5.u64), static_cast<uint32_t>(ctx.r6.u64), static_cast<uint32_t>(ctx.r7.u64),
            static_cast<uint32_t>(ctx.r8.u64), static_cast<uint32_t>(ctx.lr), static_cast<uint32_t>(ctx.r1.u32));
}
}  // namespace tw2de::renut_gpu

namespace renut::gpu::native {

// tw2de (diagnostic, tw2de_ring_scan): what the game's own code wrote into the ring stub since the last rewind.
// The hooked D3D calls write nothing there; any packet is GPU work the renderer never sees (a draw, a resolve, a
// memory write, a command buffer call issued without a hooked function), which the original renderer does execute.
// Logged: every type-3 packet of a kind not seen before (with its first words), a draw's or a copy's every time
// (limited), and a summary every 10 s.
void ScanRingSink(u32 begin, u32 end) {
  if (!REXCVAR_GET(tw2de_ring_scan) || end <= begin || end - begin > kRingSinkSize)
    return;
  const auto *w = GuestPtr<const be_u32>(begin);
  if (!w)
    return;
  static uint64_t type3[128] = {}, type0_writes = 0, words_total = 0;
  static uint32_t reg_hits[0x8000 / 64] = {};
  static uint32_t logged = 0;
  static auto last = std::chrono::steady_clock::now();
  const u32 n = (end - begin) / 4;
  words_total += n;
  for (u32 i = 0; i < n;) {
    const u32 h = w[i];
    const u32 type = h >> 30;
    if (type == 0) {
      const u32 count = ((h >> 16) & 0x3FFF) + 1, reg = h & 0x7FFF;
      ++type0_writes;
      ++reg_hits[reg / 64];
      if ((reg >= 0x2318 && reg <= 0x231F) && logged++ < 200) {  // RB_COPY_*: a resolve set up by hand
        std::string words;
        for (u32 k = 0; k < count && k < 8 && i + 1 + k < n; ++k)
          words += fmt::format(" {:08X}", u32(w[i + 1 + k]));
        RGPU_INFO("[ring] type0 reg {:04X} x{}:{}", reg, count, words);
      }
      i += 1 + count;
    } else if (type == 3) {
      const u32 op = (h >> 8) & 0x7F, count = ((h >> 16) & 0x3FFF) + 1;
      const bool first = type3[op]++ == 0;
      const bool interesting = op == 0x22 || op == 0x36 || op == 0x3F || op == 0x37 || op == 0x3D || op == 0x46 ||
                               op == 0x58 || op == 0x59 || op == 0x45;
      if ((first || interesting) && logged++ < 200) {
        std::string words;
        for (u32 k = 0; k < count && k < 8 && i + 1 + k < n; ++k)
          words += fmt::format(" {:08X}", u32(w[i + 1 + k]));
        RGPU_INFO("[ring] type3 op {:02X} x{}:{}", op, count, words);
      }
      i += 1 + count;
    } else if (type == 2) {
      i += 1;
    } else {
      i += 3;
    }
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - last >= std::chrono::seconds(10)) {
    last = now;
    std::string ops;
    for (u32 op = 0; op < 128; ++op)
      if (type3[op])
        ops += fmt::format(" {:02X}:{}", op, type3[op]);
    std::string regs;
    for (u32 r = 0; r < 0x8000 / 64; ++r)
      if (reg_hits[r])
        regs += fmt::format(" {:04X}:{}", r * 64, reg_hits[r]);
    RGPU_INFO("[ring] 10 s: {} words; type0 writes {} (by 64-register block:{}); type3 ops:{}", words_total,
              type0_writes, regs, ops);
  }
}

void RewindRing(Device device) {
  if (!device || !g_ring_sink)
    return;
  ScanRingSink(g_ring_sink, device.W(off::Ring));  // tw2de
  device.SetW(off::Ring, g_ring_sink);
  device.SetW(off::RingLimit, g_ring_sink + kRingSinkSize);
  device.SetW(off::RingGuarantee, g_ring_sink + kRingSinkSize - kRingSinkGuaranteeMargin);
}

u32 KickOff(u32 device_va) {
  return KickOff_hook(device_va);
}

void BlockOnFence(u32 device_va, u32 fence) {
  BlockOnFence_hook(device_va, fence, 0, 0);
}

u32 GlobalDevice() {
  const u32 global = LoadGuestU32(kVdGlobalDeviceImportSlot);
  return global ? LoadGuestU32(global) : 0;
}

void Swap(u32 device_va, u32 front_buffer, u32 parameters) {
  D3DDevice_Swap_hook(device_va, front_buffer, parameters);
}

// CDevice::SetFence (0x82278528): with immediate fences the device writes the
// completion itself (unless +0x541C is set); otherwise the fence completes on
// the render thread, as a KickOff's. A device recording a command buffer
// would put it into the buffer, which runs on the host.
void SetFence(u32 device_va) {
  auto *bytes = GuestPtr<u8>(device_va);
  if (!bytes)
    return;
  if (bytes[kDeviceOffsetFlags2] & kDeviceFlagImmediateFences) {
    Device d = DeviceAt(device_va);
    const u32 fence = d.W(off::FenceTag);
    if (!d.W(0x55B4)) {  // tw2de (N&B 0x541C)
      if (auto *completion = GuestPtr<be_u32>(d.W(off::FenceCompletion))) {
        completion[0] = fence;
        completion[1] = (d.W(0x3BDC) & 3) | d.W(off::Ring);  // tw2de (N&B 0x3A48)
      }
    }
    d.SetW(off::FenceTag, fence + 2);
    return;
  }
  if (!IsRecordingCommandBuffer(device_va))
    KickDevice(GuestPtr<d3d::Device>(device_va), device_va);
}

} // namespace renut::gpu::native

TW2DE_RENUT_DEVICE_HOOK(sub_82D14EC8, D3DDevice_InsertCallback_hook)  /* tw2de: was sub_82D15F48, the table is 0x1080 high */  /* N&B sub_821FB688 */;  // D3DDevice_InsertCallback
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_8264E068, D3DDevice_AddRef_hook);  // D3DDevice_AddRef
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_8264E0D8, D3DDevice_AcquireThreadOwnership_hook);  // D3DDevice_AcquireThreadOwnership
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_8264E118, D3DDevice_ReleaseThreadOwnership_hook);  // D3DDevice_ReleaseThreadOwnership
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_82658948, D3DDevice_GetDeviceCaps_hook);  // D3DDevice_GetDeviceCaps
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_82658960, D3DDevice_GetDisplayMode_hook);  // D3DDevice_GetDisplayMode
TW2DE_RENUT_DEVICE_HOOK(sub_82D13840, D3DDevice_BlockOnFence_hook)  /* tw2de: was sub_82D148C0, the table is 0x1080 high */  /* N&B sub_8228F3B0 */;  // D3DDevice_BlockOnFence
// tw2de: not hooked (only Swap and Present call it, and Swap is replaced): D3D_SynchronizeToPresentationInterval_hook
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_82654D50, D3DResource_GetDevice_hook);  // D3DResource_GetDevice
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_82B6BF60, D3D_IsFusion_hook);  // D3D_IsFusion
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_8264D948, D3DDevice_SetGammaRamp_hook);  // D3DDevice_SetGammaRamp
// tw2de: not hooked (the game's own code runs): D3DDevice_SetPWLGamma_hook
TW2DE_RENUT_HOOK_LOGGED(sub_82D06BD8, Direct3D_CreateDevice_hook)  /* tw2de: was sub_82D07C58, the table is 0x1080 high */  /* N&B sub_8264DF28 */;  // Direct3D_CreateDevice
TW2DE_RENUT_DEVICE_HOOK(sub_82D06618, D3DDevice_Release_hook)  /* tw2de: was sub_82D07698, the table is 0x1080 high */  /* N&B sub_8264E080 */;  // D3DDevice_Release
// tw2de: not hooked (the game's own code runs): D3D_XenonGpu_Initialize_hook
// tw2de: not hooked (the game's own code runs): D3D_InitializeApiState_hook
// tw2de: not hooked (the game's own code runs): D3D_InitializePresentationParameters_hook
// tw2de: not hooked (the game's own code runs): D3D_CDevice_Uninitialize_hook
TW2DE_RENUT_DEVICE_HOOK(sub_82D14B98, KickOff_hook)  /* tw2de: was sub_82D15C18, the table is 0x1080 high */  /* N&B sub_82210AB0 */;  // D3D_CDevice_KickOff
TW2DE_RENUT_DEVICE_HOOK(sub_82D14810, KickOffSegment_hook)  /* tw2de: was sub_82D15890, the table is 0x1080 high */  /* N&B sub_822106C8 */;  // D3D_CDevice_KickOffSegment
TW2DE_RENUT_DEVICE_HOOK(sub_82D14DD8, BeginRingBig_hook)  /* tw2de: was sub_82D15E58, the table is 0x1080 high */  /* N&B sub_821F7C18 */;  // D3D_CDevice_BeginRingBig
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_82A11158, BeginRingManual_hook);  // D3D_CDevice_BeginRingManual
TW2DE_RENUT_DEVICE_HOOK(sub_82D13540, RingBufferDeviceAllocate_hook)  /* tw2de: was sub_82D145C0, the table is 0x1080 high */  /* N&B sub_8222D3E0 */;  // D3D_RingBufferDeviceAllocate
TW2DE_RENUT_DEVICE_HOOK(sub_82D13988, AllocateInlineData_hook)  /* tw2de: was sub_82D14A08, the table is 0x1080 high */  /* N&B sub_8222D240 */;  // D3D_CDevice_AllocateInlineData
TW2DE_RENUT_DEVICE_HOOK(sub_82D14F20, D3DDevice_SetRingBufferParameters_hook)  /* tw2de: was sub_82D15FA0, the table is 0x1080 high */  /* N&B sub_82657508 */;  // D3DDevice_SetRingBufferParameters
TW2DE_RENUT_DEVICE_HOOK(sub_82D16278, D3DDevice_Swap_hook)  /* tw2de: was sub_82D172F8, the table is 0x1080 high */  /* N&B sub_82287590 */;  // D3DDevice_Swap
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK_SHARED(sub_82657CB0, D3DDevice_BeginCommandBuffer_hook);  // D3DDevice_BeginCommandBuffer
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK(sub_826582A0, D3DDevice_EndCommandBuffer_hook);  // D3DDevice_EndCommandBuffer
// tw2de: not hooked (no match in the game): TW2DE_RENUT_HOOK_SHARED(sub_82222888, D3DDevice_RunCommandBuffer_hook);  // D3DDevice_RunCommandBuffer
TW2DE_RENUT_DEVICE_HOOK(sub_82D13770, BlockOnFence_hook)  /* tw2de: was sub_82D147F0, the table is 0x1080 high */  /* N&B sub_8228F558 */;  // D3D_CDevice_BlockOnFence
TW2DE_RENUT_DEVICE_HOOK(sub_82D06298, CBlocker_Check_hook)  /* tw2de: was sub_82D07318, the table is 0x1080 high */  /* N&B sub_8264DCD0 */;  // D3D_CBlocker_Check
TW2DE_RENUT_DEVICE_HOOK(sub_82D14CD8, IsFencePending_hook)  /* tw2de: was sub_82D15D58, the table is 0x1080 high */  /* N&B sub_8228F650 */;  // D3DDevice_IsFencePending

// tw2de (2026-12-10): the entry point renut_engine/gpu/tw2de_guest_probes.cpp uses when it decides a call to the
// real entry point of sub_82D07C18 is device creation. The hook's own address (0x82D07C58) is not a function in
// this image: it is a label inside a max-value loop in that function, so the hook has never been entered. Kept
// here, next to the hook, so the hook's argument types stay in this translation unit and the probe file needs only
// a C boundary.
extern "C" int TW2_RenutDeviceCreateFromContext(PPCContext& ctx, uint8_t* base) {
  if (!::tw2de::renut_gpu::Active())
    return 0;
  ::rex::ppc::HostToGuestFunction<Direct3D_CreateDevice_hook>(ctx, base);
  return 1;
}
