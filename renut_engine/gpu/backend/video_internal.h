/**
 * @file    gpu/backend/video_internal.h
 * @brief   Frame-ring helpers shared by video.cpp and present.cpp.
 *          All require State().mutex to be held.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "renut_engine/gpu/backend/video.h"

namespace renut::gpu {
// tw2de (2026-10-30, tw2de_memexport_zero_copy): right before a list of the current slot is submitted: the CPU's
// lines of the slot's pending export windows cleaned to memory, since the kernels write guest memory itself (draw.cpp;
// render/draw.h declares it as well).
void CleanPendingExportsForGpuLocked();
}  // namespace renut::gpu

// 599 (device-lost containment): plume_vulkan.cpp owns the VK_ERROR_DEVICE_LOST
// latch; these weak hooks read it without a link dependency on the Vulkan
// backend (a deko3d/D3D-only build leaves them null and containment inert).
// Same weak pattern present.cpp already uses for the USM hand-off.
extern "C" __attribute__((weak)) bool Tw2VulkanDeviceLost();
extern "C" __attribute__((weak)) void Tw2VulkanNoteBreadcrumb(uint32_t slot, uint32_t frame_draws,
                                                                uint32_t pieces, uint32_t textures_in_use);

namespace renut::gpu::detail {

// Retire-cap latch: set when fence-timeout retirements hit their cap (video.cpp),
// so repeated timeouts contain exactly like a device loss instead of leaking
// one retired slot set per frame forever (the 598 phase-2 loop).
inline std::atomic<bool> &RetireCapLatch() {
  static std::atomic<bool> latch{false};
  return latch;
}
inline bool DeviceLostLatched() { return Tw2VulkanDeviceLost && Tw2VulkanDeviceLost(); }
inline bool Contained() {
  return DeviceLostLatched() || RetireCapLatch().load(std::memory_order_acquire);
}
inline void NoteSubmitBreadcrumb(uint32_t slot, uint32_t frame_draws, uint32_t pieces,
                                 uint32_t textures_in_use) {
  if (Tw2VulkanNoteBreadcrumb)
    Tw2VulkanNoteBreadcrumb(slot, frame_draws, pieces, textures_in_use);
}

// (Re)builds swapchain framebuffers and per-image present semaphores.
bool BuildSwapChainTargets(VideoState &s);

// Frees everything retired into 'slot' and rewinds its upload ring. Only once
// the slot's fence has been waited.
void DrainSlot(VideoState &s, uint32_t slot);

// Waits every submitted slot's fence (resize / shutdown).
void WaitAllSubmitted(VideoState &s);

// Ends and submits the open list for the current slot, then moves to the next
// slot, waiting its fence and draining it.
void SubmitAndAdvance(VideoState &s, plume::RenderCommandSemaphore *wait,
                      plume::RenderCommandSemaphore *signal);

// Build 639 (movement pacing): the two halves of SubmitAndAdvance, split so
// the present can be enqueued between them. SubmitCurrentLocked ends and
// submits the current slot's list (signalling 'signal'); AdvanceSlotLocked
// then moves to the next slot and waits/drains it as SubmitAndAdvance did.
// The slot fence wait (the previous frame's GPU completion) no longer sits
// between the scan-out submit and vkQueuePresentKHR.
void SubmitCurrentLocked(VideoState &s, plume::RenderCommandSemaphore *wait,
                         plume::RenderCommandSemaphore *signal);
void AdvanceSlotLocked(VideoState &s);
// work654-move (deferred advance): performs a pending AdvanceSlotLocked
// (move to the next slot, wait its fence, replay the descriptor journal,
// drain, harvest) if one is pending; `site` names the completing entry
// for the [deferred-advance] measurement line. No-op when not pending.
void CompleteAdvanceLocked(VideoState &s, const char *site);

// Completes draw work recorded ahead of its data (draw.cpp) and closes any
// open render pass state before the list is ended.
void FinishRecordingLocked(VideoState &s);

// Submits the open list, waits for the GPU to finish it and opens a new list
// in the same slot: for results the CPU needs before recording goes on.
void SubmitAndWaitLocked(VideoState &s);

// Waits for a slot's submitted list, if it has one (its fence is waited only
// once), ahead of the slot's reuse.
void WaitSlotLocked(VideoState &s, uint32_t slot);

// tw2de (2026-10-20, input latency, tw2de_deko3d_latency_trim): after the frame's present, holds the render thread
// until the GPU has finished all but the frame's last part (video.cpp); its 10 s report line (empty when off).
void LatencyTrimLocked(VideoState &s);
std::string LatencyTrimReport();  // atomics: any thread

// Once a slot's lists have finished: writes the results of its memexport
// draws to guest memory (draw.cpp).
void CompleteMemExportsLocked(uint32_t slot);
// tw2de (2026-10-28, tw2de_renut_deferred_results): the same, in the render thread's idle time and at the latest
// when something needs them (draw.cpp).
void DeferMemExportsLocked(uint32_t slot);

// Once a slot's lists have finished: the cached vertex and index copies freed
// while it recorded can be reused (draw.cpp).
void ReleaseCacheCopiesLocked(uint32_t slot);

// A new descriptor set for stream_convert_cs (its buffers unset).
std::unique_ptr<plume::RenderDescriptorSet> CreateStreamConvertSet(VideoState &s);
// A new descriptor set for target_readback_cs's words buffer (unset).
std::unique_ptr<plume::RenderDescriptorSet> CreateTargetReadbackSet(VideoState &s);
// Build 625 (utility pipelines off the render thread): the lazy utility
// pipelines (resolve copy / exp-bias copy / EDRAM carry / mip levels /
// frame-content compute) used to compile synchronously at first use on the
// render thread under State().mutex -- the wedge shape build 623 removed for
// generic pipelines, left in miniature. Default on for Vulkan: first use
// queues the compile on a utility worker and returns Pending (nullptr); the
// caller takes its existing fallback for that frame (byte-copy resolve, live
// scan-out, skipped carry/mips/sample), so guest ordering is unchanged and
// the next use finds the pipeline ready. Steady state is identity: the same
// desc, built once, cached by key. tw2-sync-pipelines.txt (the build 623
// escape) restores synchronous creation whole; non-Vulkan is always
// synchronous, as before. All Locked entry points require State().mutex.
enum UtilityPipelineKind : uint64_t {
  kUtilityResolveCopy = 1,
  kUtilityResolveExp = 2,
  kUtilityEdramCarry = 3,
  kUtilityMip = 4,
  kUtilityFrameContent = 5,
  kUtilityFrameContentMs = 6,
};
inline uint64_t UtilityPipelineKey(uint64_t kind, uint64_t sub) {
  return (kind << 56) | (sub & ((uint64_t(1) << 56) - 1));
}
enum class UtilityPipelineResult { Ready, Pending, Failed };
// Ready: the pipeline (registry-owned). Pending/Failed: nullptr.
plume::RenderPipeline *UtilityGraphicsPipelineLocked(
    VideoState &s, uint64_t key, const plume::RenderGraphicsPipelineDesc &desc, const char *name,
    UtilityPipelineResult *result = nullptr);
// The ready pipeline for 'key', or nullptr; never queues or compiles.
plume::RenderPipeline *UtilityPipelinePeekLocked(VideoState &s, uint64_t key);
// Compute variant that transfers ownership to 'out' once ready (the
// frame-content pipelines live in VideoState, as before).
UtilityPipelineResult UtilityComputePipelineLocked(
    VideoState &s, uint64_t key, const plume::RenderComputePipelineDesc &desc, const char *name,
    std::unique_ptr<plume::RenderPipeline> &out);
// Queue the known first-use utility pipelines on the workers (device init,
// State().mutex held). Escape: tw2-no-utility-prewarm.txt (demand-async
// stays on). No-op when synchronous creation is in force.
void PrewarmUtilityPipelinesLocked(VideoState &s);
// Drop queued utility compiles and discard in-flight results. Never waits:
// a hung compile must not hang shutdown either.
void StopUtilityPipelines();

// Frame-content measurement: lazy pipeline/buffer init (video.cpp), harvest
// of the sample whose fence just completed (present.cpp).
bool EnsureFrameContentLocked(VideoState &s);
void FrameContentHarvestLocked(VideoState &s, uint32_t slot);

// Build 626 AO/shadow/exposure content measurement (rides the frame-content
// compute + harvest above; present.cpp records/harvests, draw.cpp captures).
// The lighting PS binds AO at fetch 7 and the shadow atlas at fetch 4, the
// tonemap PS binds exposure at fetch 1; draw.cpp notes the latest such bind
// (identity + descriptor slot + directional constants c53/c54/c71) and
// present.cpp texelFetch-reduces one kind per sample, rotating, into the
// frame-content buffer's spare block. No new submit, no fence wait: the
// dispatch rides the present list and harvests at the ring's existing wait.
enum AoContentKind : uint32_t {
  kAoContentAo = 0,        // lighting fetch 7 (640x336 fmt6 gpu_written)
  kAoContentExposure = 1,  // tonemap fetch 1 (1x1 fmt24 gpu_written)
  kAoContentShadow = 2,    // lighting fetch 4 (768x2304 atlas)
  kAoContentNormalInput = 3,   // build 627: lighting fetch 1 (GBuffer normal)
  kAoContentDepthPyramid = 4,  // build 627: AO final/down fetch 0 (fmt36 640x336)
  // Build 639: the AO final's other three inputs, so AO-black with lit
  // normals names its input in one run. fmt36 is R32_FLOAT linear depth:
  // the clamp01 reduction saturates it by construction (values are
  // metres), so depth-pyr 255 is an instrument artefact, not a verdict;
  // the fmt6/fmt36 inputs below are the decidable ones.
  kAoContentAo320 = 5,       // AO final (9AA5D944) fetch 1 (320x168 AO)
  kAoContentNormalDown = 6,  // AO final fetch 2 (normal down, in-place s7)
  kAoContentDepth320 = 7,    // AO final fetch 3 (fmt36 320x168)
  // Build 653: taps (69018B8C) fetch 2 normal320, bind-time snapshot only
  // (its destination is overwritten by the taps output before present).
  kAoContentNormal320 = 8,
  kAoContentKinds = 9,
};
struct AoContentCandidate {
  bool valid = false;
  uint32_t kind = 0;
  uint32_t va = 0, fetch_slot = 0, desc_slot = 0;
  uint32_t guest_fmt = 0, width = 0, height = 0, eff_swizzle = 0;
  bool gpu_written = false;
  uint64_t census_gen = 0, capture_frame = 0, ps_hash = 0;
  float consts[3][4] = {};  // lighting c53, c54, c71 (has_consts only)
  bool has_consts = false;
  // Build 653 bind-time snapshot: desc_slot is a snapshot texture copied
  // in the guest command list at the taps/final draw, before the in-place
  // destination is overwritten; present-time capture of the live dest
  // (normal-down) only ever reads the AO output that replaced it.
  bool bind_snapshot = false;
  uint64_t snapshot_seq = 0;
};
// Render thread, State().mutex held (draw.cpp bind capture).
void NoteAoContentCandidateLocked(const AoContentCandidate &candidate);
// Right after the current list begins / before it ends: its GPU timestamps.
void BeginListTiming(VideoState &s);
void EndListTiming(VideoState &s, bool last_in_frame);

} // namespace renut::gpu::detail
