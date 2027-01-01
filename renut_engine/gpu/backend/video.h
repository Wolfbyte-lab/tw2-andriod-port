/**
 * @file    gpu/backend/video.h
 * @brief   The native renderer's device, frame ring and shared GPU state.
 *
 * Threading: the render thread (render_thread.h) records draws and presents
 * the work the game's threads queue.
 * Every mutation of VideoState happens under VideoState::mutex.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <plume_render_interface.h>

#include "renut_engine/gpu/backend/frame_content.h"
#include "renut_engine/gpu/render/upload_ring.h"

namespace renut::gpu {

constexpr uint32_t kFramesInFlight = 2;
constexpr uint32_t kTextureDescriptorCount = 8192;
constexpr uint32_t kSamplerDescriptorCount = 256;
constexpr uint32_t kInvalidDescriptor = UINT32_MAX;

// Fixed bindless slots. The table is shared by the 2D, 3D and cube arrays the
// recompiled shaders declare, so each dimension has its own null texture.
constexpr uint32_t kNullTextureSlot = 0;        // 2D, transparent black; retired slots point here
constexpr uint32_t kNullTexture3DSlot = 1;
constexpr uint32_t kNullTextureCubeSlot = 2;
constexpr uint32_t kFirstDynamicTextureSlot = 3;
constexpr uint32_t kLinearClampSamplerSlot = 0;
constexpr uint32_t kPointClampSamplerSlot = 1;
constexpr uint32_t kFirstDynamicSamplerSlot = 2;

// Depth resolve outputs (shaders/host/depth_resolve.hlsli): the destination
// texture, and the guest words for 8_8_8_8 textures over its memory.
constexpr plume::RenderFormat kDepthResolveFormat = plume::RenderFormat::R32_FLOAT;
constexpr plume::RenderFormat kDepthResolveWordsFormat = plume::RenderFormat::R8G8B8A8_UNORM;

// Matches UtilityPush in shaders/host/utility.hlsli.
struct UtilityPush {
  float scale[2];
  float translate[2];
  uint32_t texture_index;
  uint32_t sampler_index;
  float param0;
  float param1;
};
static_assert(sizeof(UtilityPush) == 32);

// Matches StreamConvertPush in shaders/host/stream_convert_cs.hlsl.
constexpr uint32_t kStreamConvertMaxElements = 8;
struct StreamConvertPush {
  uint32_t source;
  uint32_t source_offset;
  uint32_t dest_offset;
  uint32_t vertices;
  uint32_t guest_stride_words;
  uint32_t host_stride_words;
  uint32_t element_count;
  uint32_t pad;
  uint32_t elements[2 * kStreamConvertMaxElements];
};
static_assert(sizeof(StreamConvertPush) == 96);
// stream_convert_cs: the export buffers of the slots come first in its set.
constexpr uint32_t kStreamConvertBuffers = kFramesInFlight + 1;
constexpr uint32_t kStreamConvertMaxStrideWords = 255;

// Matches TargetReadbackPush in shaders/host/target_readback_cs.hlsl.
struct TargetReadbackPush {
  uint32_t texture_index;
  uint32_t width;  // guest pixels
  uint32_t height;
  uint32_t scale_numerator;
  uint32_t scale_denominator;
  uint32_t pad[3];
};
static_assert(sizeof(TargetReadbackPush) == 32);

// Frame-content measurement target metadata (frame_content.h): what the
// primary scan-out image is, and the alternate image it bypassed (front
// buffer when presenting the direct RT, the MSAA RT when presenting its
// staging copy, the front's own texture on hand-over).
enum class PresentTargetKind : uint32_t {
  kUnknown = 0,
  kDirectRt,
  kDirectRtMsaaStaging,
  kDirectRtMsaa,
  kFront,
  kFrontHandover,
  kOverride,
  kResolveSource,  // tw2de: surface that last resolved into the front buffer
};
struct PresentTarget {
  plume::RenderTexture *texture = nullptr;
  plume::RenderTextureLayout *layout = nullptr;
  uint32_t descriptor = kInvalidDescriptor;      // slot scan-out uses (variants A/B)
  uint32_t raw_descriptor = kInvalidDescriptor;  // variant C slot; invalid = fresh identity slot
  plume::RenderTextureView *raw_view = nullptr;  // identity view for raw_descriptor / fresh slot
  plume::RenderFormat format = plume::RenderFormat::UNKNOWN;
  uint32_t width = 0, height = 0;                // full texture size
  uint32_t source_width = 0, source_height = 0;  // region (0 = whole)
  uint32_t guest_va = 0;
  uint64_t generation = 0, writes = 0;
  uint32_t samples = 1;
  PresentTargetKind kind = PresentTargetKind::kUnknown;
};

// What Present scans out: a sampleable host texture and its tracked layout.
struct PresentImage {
  plume::RenderTexture *texture = nullptr;
  plume::RenderTextureLayout *layout = nullptr;  // updated by Present's barriers
  uint32_t descriptor = kInvalidDescriptor;
  uint32_t width = 0;   // full texture size
  uint32_t height = 0;
  uint32_t source_width = 0;   // region to scan out (0 = whole texture)
  uint32_t source_height = 0;
  float gamma = 0.0f;  // tw2de (tw2de_renut_diag_show_texture): the scan-out's exponent, 0 = the output gamma
  PresentTarget primary;  // metadata mirror of the fields above
  PresentTarget alt;
  bool has_alt = false;
  PresentTarget alt2;  // resolve source, frame-content measurement only
  bool has_alt2 = false;
  // Build 624 (F1): this image is the held last complete frame (a
  // critical draw's pipeline is still building). The Swap present choice
  // must not replace it with a resolve-destination fallback.
  bool held_last_good = false;
};


struct VideoState {
  std::unique_ptr<plume::RenderInterface> render_interface;
  std::unique_ptr<plume::RenderDevice> device;
  std::unique_ptr<plume::RenderCommandQueue> queue;
  std::string backend_description;

  // Frame ring. command_list aliases command_lists[frame] while one is open.
  std::unique_ptr<plume::RenderCommandList> command_lists[kFramesInFlight];
  std::unique_ptr<plume::RenderCommandFence> fences[kFramesInFlight];
  std::unique_ptr<plume::RenderCommandSemaphore> acquire_semaphores[kFramesInFlight];
  bool submitted[kFramesInFlight] = {};
  UploadRing uploads[kFramesInFlight];
  uint32_t frame = 0;
  // work654-move (deferred advance, Vulkan only): AdvanceSlotLocked left the
  // move to the next slot pending instead of waiting its fence inside the
  // Swap item. While pending, `frame` still names the slot just submitted
  // (nothing is recorded yet, so every slot-indexed reader sees the same
  // slot it would have seen before the advance); CompleteAdvanceLocked
  // performs the move + fence wait + journal replay + drain at the first
  // recording entry of the next frame. Escape
  // tw2-no-deferred-advance.txt restores the inline advance exactly.
  bool advance_pending = false;
  uint64_t advance_pending_since_ns = 0;
  plume::RenderCommandList *command_list = nullptr;
  bool list_open = false;
  // tw2de (2026-10-19, tw2de_deko3d_kick_submit): a slot's frame may record into more lists, submitted at the
  // game's kicks: the list the slot records into now (command_lists[slot] or one of kick_lists[slot]), the kick lists
  // taken in the slot's frame, the list ended at the last kick and not yet submitted (with the cleaner's ticket for
  // its memory), and the draws recorded into the open list.
  static constexpr uint32_t kKickLists = 6;  // tw2de (2026-11-05): pieces of a frame (progressive submit)
  std::unique_ptr<plume::RenderCommandList> kick_lists[kFramesInFlight][kKickLists];
  plume::RenderCommandList *slot_list[kFramesInFlight] = {};
  uint32_t kick_lists_used[kFramesInFlight] = {};
  plume::RenderCommandList *pending_list = nullptr;
  uint64_t pending_ticket = 0;
  uint32_t list_draws = 0;
  uint32_t pending_draws = 0;  // tw2de (2026-11-05, progressive submit): the draws in pending_list
  // tw2de (2026-11-05, progressive submit): the frame being recorded: its draws, the draws already sent to the GPU
  // in pieces, its kicks, its pieces sent, the render thread's time submitting; and the previous frame's draws (the
  // piece size).
  uint32_t frame_draws = 0, frame_draws_sent = 0, frame_kicks = 0, frame_pieces = 0, last_frame_draws = 0;
  uint64_t frame_submit_ns = 0;
  // Bumped each time a command list begins; bound state cached against an
  // older value has to be set again.
  uint64_t list_generation = 0;

  // GPU time for the frame statistics: a timestamp pair around each command list a
  // slot submits in its frame (memexport flushes submit mid-frame), summed
  // once the slot's fence has been waited. Null without query pool support.
  static constexpr uint32_t kTimedLists = 32;
  std::unique_ptr<plume::RenderQueryPool> timestamps[kFramesInFlight];
  uint32_t timed_lists[kFramesInFlight] = {};  // pairs begun in the slot's frame
  bool timing_open = false;                    // the open list wrote its first timestamp
  // Swapchain; present semaphores are per swapchain image (a binary semaphore
  // can only be re-signalled once its image has been re-acquired).
  std::unique_ptr<plume::RenderSwapChain> swap_chain;
  // tw2de (2026-12-08): the format the swapchain's images actually have. The window may not offer the format asked
  // for (this Adreno 640's offers none of B8G8R8A8_UNORM), so plume picks the closest it does and the engine reads it
  // back here: every pipeline that draws into a swapchain image must be built with this format.
  plume::RenderFormat swap_chain_format = plume::RenderFormat::B8G8R8A8_UNORM;
  std::vector<std::unique_ptr<plume::RenderFramebuffer>> swap_framebuffers;
  std::vector<std::unique_ptr<plume::RenderCommandSemaphore>> present_semaphores;
  std::atomic<bool> resize_requested{false};

  // Bindless tables, shared by every pipeline layout.
  // tw2de (2026-12-23, descriptor journal): on Vulkan there is one copy of each set per frame
  // slot (descriptor_copies == kFramesInFlight): while frame N records into slot B, frame N-1
  // may still execute on slot A, and this device has no VK_EXT_descriptor_indexing, so writing
  // the set frame N-1 bound is spec UB. A slot write updates the canonical shadow below and
  // the current frame's copy only; the other copy is journalled dirty and replayed
  // (ReplayDescriptorJournalLocked) after its fence wait, before DrainSlot. deko3d / D3D12
  // keep one copy (their descriptor models differ), as does Vulkan with the kill-switch flag
  // file tw2-single-draw-set.txt present at device init. Only copy [0] exists then.
  uint32_t descriptor_copies = 1;
  std::unique_ptr<plume::RenderDescriptorSet> texture_sets[kFramesInFlight];
  std::unique_ptr<plume::RenderDescriptorSet> sampler_sets[kFramesInFlight];
  // tw2de (2026-12-08): the draw layout's heap set (set 0): the four texture heaps at bindings 0-3 and the sampler heap
  // at binding 4, in one set. This device binds at most four descriptor sets, so the draw layout cannot keep one set per
  // heap as the utility layout does. Every texture and sampler write is mirrored here (WriteTextureSlot /
  // WriteSamplerSlot), so the two views of the heaps never disagree.
  std::unique_ptr<plume::RenderDescriptorSet> draw_sets[kFramesInFlight];
  // The canonical CPU shadow of the heaps: what every copy must hold, generation-tracked so a
  // replay emits a slot's latest state once however often it changed while journalled. The
  // raw texture/view/sampler pointers must outlive their descriptor in both copies: slot
  // freeing nulls the shadow at DrainSlot and journals the null to the other copy, replayed
  // after that copy's fence wait (the same lifetime the single set already required).
  struct TextureSlotShadow {
    plume::RenderTexture *texture = nullptr;
    plume::RenderTextureView *view = nullptr;
    uint32_t heap = 0;
    uint32_t generation = 0;
  };
  TextureSlotShadow texture_shadow[kTextureDescriptorCount];
  struct SamplerSlotShadow {
    const plume::RenderSampler *sampler = nullptr;
    uint32_t generation = 0;
  };
  SamplerSlotShadow sampler_shadow[kSamplerDescriptorCount];
  uint32_t texture_applied[kFramesInFlight][kTextureDescriptorCount] = {};
  uint32_t sampler_applied[kFramesInFlight][kSamplerDescriptorCount] = {};
  std::vector<uint32_t> texture_dirty[kFramesInFlight];
  std::vector<uint32_t> sampler_dirty[kFramesInFlight];
  uint64_t texture_dirty_queued[kFramesInFlight][(kTextureDescriptorCount + 63) / 64] = {};
  uint64_t sampler_dirty_queued[kFramesInFlight][(kSamplerDescriptorCount + 63) / 64] = {};
  uint64_t descriptor_replay_writes = 0;  // descriptor writes replayed into a non-current copy
  uint64_t descriptor_replay_count = 0;   // replays that wrote at least one slot
  // tw2de (2026-12-24, descriptor rebind-after-write): no
  // UPDATE_AFTER_BIND on this device (plume strips it, Adreno 640 has
  // no descriptor indexing), yet FillTextures writes brand-new
  // texture/sampler slots mid-recording into the draw heap set an
  // earlier draw of the segment already bound. Spec lets the driver
  // consume contents at vkCmdBindDescriptorSets; Turnip prefetches
  // descriptors via CP_LOAD_STATE6 and prefetched descriptors need
  // invalidation when they change, which only a recorded rebind
  // provokes. Every actual slot/storage emit sets the dirty flag;
  // the next guest draw re-records the heap bind if the segment
  // already bound it, then clears the flag. Steady-state slots are
  // write-once (identical-rewrite early-out emits nothing), so the
  // cost is one extra bind per streaming draw, zero otherwise.
  bool draw_descriptor_dirty = false;
  uint64_t descriptor_slot_writes = 0;  // actual emits (not early-outs)
  uint64_t descriptor_rebinds = 0;      // extra heap binds recorded
  // tw2de (2026-12-23, real SSBO): bindings 5/6/7 hold real buffers on Vulkan by default
  // (opt-out flag file tw2-no-real-ssbo.txt, checked once in BuildUtilityLayout; dummy
  // stand-ins otherwise, as before). Binding 5 is one stable fetch-window buffer per frame
  // slot: every vertex-fetch copy of the frame lands in it at a linear region offset (word
  // 560), wrapping with a barrier instead of changing buffer identity mid-frame, which a
  // per-frame descriptor set cannot express (descriptor contents are read at execution).
  bool real_ssbo = false;
  std::unique_ptr<plume::RenderBuffer> fetch_window_buffer[kFramesInFlight];
  uint64_t fetch_window_capacity[kFramesInFlight] = {};
  uint64_t fetch_window_used[kFramesInFlight] = {};
  uint64_t fetch_window_last_used[kFramesInFlight] = {};  // the slot's previous frame (grow policy)
  // What each copy's storage bindings 5/6/7 currently hold (identity cache): a bind writes
  // the current copy only when buffer or range changed, so steady state is pointer compares.
  const plume::RenderBuffer *draw_ssbo_buffer[kFramesInFlight][3] = {};
  uint64_t draw_ssbo_range[kFramesInFlight][3] = {};
  uint32_t frame_fetch_draws = 0;   // fetch draws recorded this frame (identity-change log)
  uint32_t frame_export_draws = 0;  // export draws recorded this frame
  uint64_t fetch_copy_draws = 0;    // real-SSBO fetch draws so far (counter log)
  uint64_t fetch_copy_bytes = 0;    // bytes actually copied into the fetch window so far
  // tw2de (2026-12-23, batch 6 H3/H4/H8): fetch-window dedupe epoch per slot (bumped
  // at DrainSlot and on wrap/grow/create, so a deduped region is never read after
  // the window moved under it), grow-failure backoff, and cumulative counters for
  // the capped [ssbo] logs (memory report).
  uint64_t fetch_window_epoch[kFramesInFlight] = {};
  uint64_t fetch_window_retry_frame[kFramesInFlight] = {};
  uint64_t ssbo_identity_changes = 0;
  uint64_t ssbo_range_capped = 0;
  uint64_t fetch_window_wraps = 0;
  uint64_t fetch_dropped_draws = 0;
  uint64_t fetch_dedupe_hits = 0;
  uint64_t fetch_dedupe_bytes = 0;  // copy bytes the dedupe saved
  uint64_t last_fetch_new_bytes = 0;     // the last fetch draw's copied bytes
  uint32_t last_fetch_reused_copies = 0; // and its deduped copies
  std::vector<bool> texture_slot_used;
  // work736: drained texture slots ready to reuse, so allocation is O(1)
  // instead of rescanning the used prefix of the 8192-slot table (a
  // vector<bool>) from slot 3 on every allocation. A slot enters only at
  // DrainSlot, after its null write, never at FreeTextureSlotLocked.
  std::vector<uint32_t> texture_slot_free;
  uint32_t texture_slots_in_use = 0;  // dynamic slots taken (TextureSlotsInUseLocked)
  std::vector<bool> sampler_slot_used;
  std::unique_ptr<plume::RenderTexture> null_texture;
  std::unique_ptr<plume::RenderTextureView> null_texture_view;
  std::unique_ptr<plume::RenderTexture> null_texture_3d;
  std::unique_ptr<plume::RenderTextureView> null_texture_3d_view;
  std::unique_ptr<plume::RenderTexture> null_texture_cube;
  std::unique_ptr<plume::RenderTextureView> null_texture_cube_view;
  // tw2de (2026-12-23, black menu): the 2D-array heap's null (binding 3). Without it every slot's
  // array-heap descriptor held a 2D/3D/cube view, a view-type mismatch in a statically declared,
  // dynamically indexed array with no PARTIALLY_BOUND.
  std::unique_ptr<plume::RenderTexture> null_texture_array;
  std::unique_ptr<plume::RenderTextureView> null_texture_array_view;
  // tw2de (2026-12-23, black menu): a zeroed stand-in written into draw_set's storage bindings
  // 5/6/7 (fetch window / memexport / memexport flags) at creation, so the bound set holds no
  // unwritten descriptor. The fetch-window flag path overwrites binding 5 with the real buffer.
  std::unique_ptr<plume::RenderBuffer> dummy_storage_buffer;
  // tw2de: tw2de_renut_diag_poison_slots' magenta texture, which slots given back point at (null without the key).
  std::unique_ptr<plume::RenderTexture> poison_texture;
  std::unique_ptr<plume::RenderTextureView> poison_texture_view;
  // Naming build: the AO force-one diagnostic's white 1x1 (tw2-ao-force-one.txt, opt-in,
  // default OFF). The null slot is zero-filled and must never serve as AO=1.
  std::unique_ptr<plume::RenderTexture> ao_white_texture;
  std::unique_ptr<plume::RenderTextureView> ao_white_view;
  uint32_t ao_white_slot = UINT32_MAX;
  bool ao_white_uploaded = false;
  bool null_texture_initialized = false;
  std::unique_ptr<plume::RenderSampler> linear_clamp_sampler;
  std::unique_ptr<plume::RenderSampler> point_clamp_sampler;

  // Renderer-owned pipelines (present, compile notice).
  std::unique_ptr<plume::RenderPipelineLayout> utility_layout;
  std::unique_ptr<plume::RenderShader> present_vs;
  std::unique_ptr<plume::RenderShader> present_ps;
  std::unique_ptr<plume::RenderPipeline> present_pipeline;
  // tw2de (2026-11-07): the scan-out with Lanczos-2 or FSR 1's EASU (the boot menu's Upscaler), when it upscales
  // (a 1280x720 scene to a 1920x1080 output); optional.
  std::unique_ptr<plume::RenderShader> present_lanczos_ps, present_easu_ps;
  std::unique_ptr<plume::RenderPipeline> present_lanczos_pipeline, present_easu_pipeline;
  // tw2de (2026-12-30, present-rcas): FSR 1 EASU+RCAS fused scan-out
  // (present_fsr1_rcas_ps.glsl), Vulkan only and built only when opted in
  // (tw2-present-rcas.txt); nullptr elsewhere, and present.cpp then falls
  // back to plain EASU exactly.
  std::unique_ptr<plume::RenderShader> present_fsr1_rcas_ps;
  std::unique_ptr<plume::RenderPipeline> present_fsr1_rcas_pipeline;
  float output_gamma = 1.0f;
  // The guest texture the last Swap scanned out; stall presents (the guest not
  // presenting for a while) show it again rather than a black frame.
  uint32_t last_front_buffer = 0;
  // Depth resolves (draw.cpp): [0] single-sampled source, [1] multisampled.
  std::unique_ptr<plume::RenderShader> depth_resolve_ps[2];
  std::unique_ptr<plume::RenderShader> resolve_copy_ps;  // tw2de (2026-10-18): DrawResolveCopy
  std::unique_ptr<plume::RenderShader> resolve_copy_ms_ps;  // tw2de: DrawResolveCopy of one sample
  std::unique_ptr<plume::RenderShader> resolve_exp_ps;  // exp-bias resolve conversion (DrawResolveExpCopy)
  // tw2de (2026-10-25, tw2de_renut_upscale_filter): Renut's upscalers, the pixel shader of the game's upscale draw
  // instead of the game's (draw.cpp): Lanczos-2 (shaders/deko3d/lanczos2_ps.glsl) and the fit of the game's filter
  // (upscale_l15_ps.glsl). deko3d only; nullptr elsewhere.
  std::unique_ptr<plume::RenderShader> lanczos2_ps;
  // TW2 (2026-11-12): a depth target filled from another's depth plane (render/draw.cpp HalfDepthFillLocked).
  std::unique_ptr<plume::RenderShader> depth_downsample_ps;
  std::unique_ptr<plume::RenderShader> upscale_l15_ps;
  std::unique_ptr<plume::RenderShader> fsr1_easu_ps;
  std::unique_ptr<plume::RenderShader> upscale_bilinear_ps;  // tw2de (2026-10-25): plain bilinear (filter 4)  // tw2de (2026-10-25): FSR 1's EASU (filter 3)
  // Build 625: resolve-copy pipelines live in the utility registry
  // (video.cpp, detail::UtilityGraphicsPipelineLocked); this map is legacy
  // and stays empty.
  std::unordered_map<uint32_t, std::unique_ptr<plume::RenderPipeline>> resolve_copy_pipelines;  // by format
  std::unique_ptr<plume::RenderPipeline> depth_resolve_pipeline[2];
  // tw2de (2026-10-19, tw2de_renut_depth_words_lazy): the same with the words target's writes masked off.
  std::unique_ptr<plume::RenderPipeline> depth_resolve_float_pipeline[2];
  // Host mip levels of scaled resolve destinations (textures.cpp); null when
  // it failed to build, which leaves them single-level.
  std::unique_ptr<plume::RenderShader> texture_mip_ps;
  // Expands rectangle-list draws (pipeline.cpp); null without geometry shader
  // support, which leaves them drawn as triangle lists.
  std::unique_ptr<plume::RenderShader> rectangle_list_gs;
  // Expands point-list draws into point sprites (pipeline.cpp); null like
  // rectangle_list_gs, which leaves them single-pixel points.
  std::unique_ptr<plume::RenderShader> point_sprite_gs;

  // Layout of the recompiled guest shaders (see pipeline.h).
  std::unique_ptr<plume::RenderPipelineLayout> draw_layout;
  // Memexport (see draw.cpp), per slot: the buffer shader exports store to
  // (root UAV / device address), and the readback buffer their results are
  // copied into. A slot's results reach guest memory once its fence is waited.
  std::unique_ptr<plume::RenderBuffer> memexport_buffer[kFramesInFlight];
  uint64_t memexport_capacity[kFramesInFlight] = {};
  std::unique_ptr<plume::RenderBuffer> memexport_readback[kFramesInFlight];
  uint64_t memexport_readback_capacity[kFramesInFlight] = {};
  // Seeds from the slot's own earlier windows pass through here (a buffer
  // cannot be copied into itself); allocated linearly through the slot's frame.
  std::unique_ptr<plume::RenderBuffer> memexport_scratch[kFramesInFlight];
  uint64_t memexport_scratch_capacity[kFramesInFlight] = {};
  uint64_t memexport_scratch_used[kFramesInFlight] = {};
  // Vertex streams built on the GPU from export windows (stream_convert_cs;
  // draw.cpp): null when the pipeline could not be made, and draws wait for
  // the exports instead. The set is replaced, never rewritten, when the
  // buffers change (earlier dispatches of the slot still use it).
  std::unique_ptr<plume::RenderPipelineLayout> stream_convert_layout;
  std::unique_ptr<plume::RenderShader> stream_convert_cs;
  std::unique_ptr<plume::RenderPipeline> stream_convert_pipeline;
  std::unique_ptr<plume::RenderDescriptorSet> stream_convert_set;
  const plume::RenderBuffer *stream_convert_set_buffers[kStreamConvertBuffers] = {};
  std::unique_ptr<plume::RenderBuffer> exported_streams[kFramesInFlight];
  uint64_t exported_streams_capacity[kFramesInFlight] = {};
  uint64_t exported_streams_used[kFramesInFlight] = {};
  // Vertex fetch data (vfetchMemory / vfetchBound) some of whose buffers are
  // copied from export windows on the GPU (UploadVertexFetchData).
  std::unique_ptr<plume::RenderBuffer> gpu_fetch_data[kFramesInFlight];
  uint64_t gpu_fetch_data_capacity[kFramesInFlight] = {};
  uint64_t gpu_fetch_data_used[kFramesInFlight] = {};
  // Render target readback for the CPU (target_readback_cs; draw.cpp
  // ReadRenderTargetLocked): null when it could not be made.
  std::unique_ptr<plume::RenderPipelineLayout> target_readback_layout;
  std::unique_ptr<plume::RenderShader> target_readback_cs;
  std::unique_ptr<plume::RenderPipeline> target_readback_pipeline;
  // Frame-content measurement (present.cpp record/harvest, video.cpp init):
  // compute reduction over the presented image + alternate, riding the
  // frame's own command list, harvested at the ring's existing fence wait.
  // Vulkan only; built lazily on first sample.
  std::unique_ptr<plume::RenderPipelineLayout> frame_content_layout;
  std::unique_ptr<plume::RenderShader> frame_content_cs, frame_content_ms_cs;
  std::unique_ptr<plume::RenderPipeline> frame_content_pipeline, frame_content_ms_pipeline;
  std::unique_ptr<plume::RenderBuffer> frame_content_buffer[kFramesInFlight];
  std::unique_ptr<plume::RenderDescriptorSet> frame_content_set[kFramesInFlight];
  bool frame_content_init_tried = false, frame_content_ready = false;
  // Build 625: layout + shaders made, compute pipelines queued on a utility
  // worker; buffers/sets are made when the pipelines land.
  bool frame_content_stage1 = false;

  // Destruction deferred until the slot's fence has been waited.
  std::vector<std::unique_ptr<plume::RenderTexture>> retired_textures[kFramesInFlight];
  std::vector<std::unique_ptr<plume::RenderTextureView>> retired_views[kFramesInFlight];
  std::vector<std::unique_ptr<plume::RenderBuffer>> retired_buffers[kFramesInFlight];
  std::vector<std::unique_ptr<plume::RenderFramebuffer>> retired_framebuffers[kFramesInFlight];
  std::vector<std::unique_ptr<plume::RenderDescriptorSet>> retired_sets[kFramesInFlight];
  std::vector<uint32_t> retired_texture_slots[kFramesInFlight];
  // tw2de (2026-12-23, batch 6 H6): retired views/textures held one extra slot
  // cycle when descriptor_copies > 1: at DrainSlot the null is written into the
  // drained slot's copy and journalled to the other, which still descriptors the
  // view until its replay; destruction waits for the other slot's next drain.
  std::vector<std::unique_ptr<plume::RenderTexture>> deferred_retired_textures[kFramesInFlight];
  std::vector<std::unique_ptr<plume::RenderTextureView>> deferred_retired_views[kFramesInFlight];


  // tw2de (2026-12-07): recursive, so the fault recovery can hand back the lock
  // that a siglongjmp abandoned (CreateHostDevice's lock_guard never ran its
  // destructor). With a plain mutex that left every later caller blocked on the
  // main thread, which is why the v43 build fell back and then drew nothing.
  std::recursive_mutex mutex;
  std::atomic<bool> host_creating{false};  // a device build is on the stack
  bool host_ready = false;   // device + swapchain + utility pipelines
  // tw2de Tier 2/3 host repro (2026-12-24): TW2_RENUT_HEADLESS=1 creates the
  // device with no window/swapchain and Present scans out into an offscreen
  // target + readback instead. Env-gated, inert on the phone (never set).
  bool headless = false;
  uint32_t headless_width = 1280, headless_height = 720;
  std::unique_ptr<plume::RenderTexture> headless_target;
  std::unique_ptr<plume::RenderFramebuffer> headless_framebuffer;
  std::unique_ptr<plume::RenderBuffer> headless_readback;
  uint32_t headless_row_texels = 0;
  bool guest_ready = false;  // guest D3D device created on top of it
  std::atomic<uint32_t> guest_device{0};
  // steady_clock milliseconds of the last guest Swap presentation.
  std::atomic<int64_t> last_guest_present_ms{0};
  std::atomic<bool> shutting_down{false};
};

// The renderer's state (constructed on first use). tw2de (2026-10-19): inline, a pointer load after the first call.
extern VideoState *g_state;
VideoState &StateSlow();
inline VideoState &State() {
  VideoState *s = g_state;
  return s ? *s : StateSlow();
}

// tw2de (2026-12-08): built on first use (draw.cpp), not at device init.
namespace detail {
void EnsureTargetReadbackPipeline(VideoState &s);
}

class Video {
public:
  // UI thread. Creates the plume device, swapchain and renderer pipelines.
  // Idempotent; safe before the guest runtime exists.
  static bool CreateHostDevice();
  static bool HostReady();

  // Stops recording/presenting. Resources are intentionally leaked at exit.
  static void BeginShutdown();
  // tw2de (2026-12-07): after a fault inside CreateHostDevice: hand back the lock
  // the siglongjmp abandoned and drop the half-built objects without destroying
  // them, so the legacy renderer can run instead of the main thread hanging.
  static void AbandonDevice();

  static plume::RenderDevice *Device();

  // Called from the UI thread on window resize; applied at the next present.
  static void RequestResize();


  // Guest D3DDevice_Swap: scan out 'image' (nullptr = no guest image this
  // frame), submit and present.
  static void Present(const PresentImage *image);
  // tw2de (2026-10-20, tw2de_renut_game_gamma): the device's corrected gamma ramp at a Swap (768 big-endian words,
  // red, green, blue: the 10-bit entry << 6, d3d/hooks/device.cpp StoreGamma); the present applies it when the key is
  // on. Any thread.
  static void NoteGameGamma(const uint8_t *ramp);
  // tw2de (2026-10-20, input latency): the guest Swap the next present ends (the render thread, right before it),
  // and tw2de_deko3d_latency_trim's 10 s report line (empty when off).
  static void NotePresentingSwap(uint64_t swap);
  static std::string LatencyTrimReport();
  // tw2de (2026-10-19, latency batch 3, renut_engine/display_sync.cpp): the guest presents so far, and whether the
  // GPU has finished the frame of the 'index'-th (1-based): 1 yes, 0 not yet, -1 unknown (no such present, or a back
  // end without fence copies). Any thread; PresentDone never waits.
  static uint64_t PresentCount();
  // tw2de (2026-12-10): the graphics self-test presents visible frames instead of black ones. 0 restores black.
  static void SetSelfTestClear(uint32_t rgba);
  static int PresentDone(uint64_t index);
  // tw2de (2026-11-05, tw2de_diag_vsync_timing): waits for that frame's GPU end; false when it is not known.
  static bool WaitPresentDone(uint64_t index);

  // tw2de (2026-10-22): the swapchain's size at the last present (0 x 0 before one), any thread.
  static bool LastOutputSize(uint32_t &width, uint32_t &height);

  // The guest D3DDevice (guest VA) created by the Direct3D_CreateDevice hook.
  static void SetGuestDevice(uint32_t device_va);
  static uint32_t GuestDevice();

  // --- Callers must hold State().mutex for everything below. ---

  // Opens the current frame's command list if it is not open yet.
  static bool EnsureCommandListLocked();
  // work654-move: completes a deferred slot advance (see advance_pending
  // above) if one is pending; a no-op otherwise. Called at every entry
  // that records into, submits, or drains a slot, and by QueueKickFlush
  // before its fills touch the upload ring.
  static void CompleteAdvanceLocked(const char *site = "kick-flush");
  // tw2de (2026-10-19, tw2de_deko3d_kick_submit / tw2de_deko3d_ring_cleaner): the game kicked its ring and its
  // fills are done (QueueKickFlush): the upload ring written so far goes to the cleaner, the list ended at the last
  // kick to the GPU, and the open list ends here when it holds enough draws. And a draw recorded into the open list.
  // work653-move: synthetic=true is a host-made kick at a draw boundary
  // (Vulkan progressive submit, backend/video.cpp); false is the guest's.
  static void KickLocked(bool synthetic = false);
  // Mandate 1231c perf: true only when a synthetic KickLocked would actually
  // split+submit a piece now (same gate as KickLocked's split below). The
  // draw tail used to flush vertex/texture fills on EVERY draw with
  // list_draws >= 300 until the piece threshold (max(300, last/4) = ~432
  // heavy) -- ~400 empty flushes a heavy frame, each bumping the queued-
  // stream/fetch-copy generations and the exact-streams flush serial, so
  // queued-stream reuse and proven-copy intervals died per draw in that
  // window, plus two steady_clocks in FlushTextureFillsLocked. Escape
  // tw2-no-kick-gate.txt restores flush-at-300 exactly.
  static bool KickPieceReadyLocked();
  static void NoteDrawLocked();
  static plume::RenderCommandList *CommandListLocked();
  static UploadRing &UploadsLocked();

  static uint32_t AllocateTextureSlotLocked();
  // 'heap' is the draw_set texture heap the view's dimension belongs to (0 2D, 1 3D, 2 cube,
  // 3 2D array/stacked); the other heaps get their dimension-correct null view at this slot.
  static void SetTextureSlotLocked(uint32_t slot, plume::RenderTexture *texture,
                                   plume::RenderTextureView *view, uint32_t heap = 0);
  // Rewritten to the null texture once the in-flight frames are done with it.
  static void FreeTextureSlotLocked(uint32_t slot);
  // Naming build ([ao-bind-id]): what a descriptor slot's shadow holds and which generation
  // the current descriptor copy has applied. False when the slot is out of range.
  static bool TextureSlotIdentityLocked(uint32_t slot, void **texture, void **view,
                                        uint32_t *heap, uint32_t *generation,
                                        uint32_t *applied_generation);
  // Naming build (tw2-ao-force-one.txt opt-in diagnostic): the white 1x1 slot, created and
  // uploaded on first use; kInvalidDescriptor until the upload lands (retry next draw).
  static uint32_t AoForceOneSlotLocked();
  // Naming build ([move-root] gpu_wall_ms): the last completed slot frame's GPU timestamp
  // sum (CollectGpuTime), -1 before the first. Any thread.
  static double LastGpuWallMs();
  // The bindless texture slots taken (freed ones count until the in-flight
  // frames are done with them).
  static uint32_t TextureSlotsInUseLocked();

  static void RetireLocked(std::unique_ptr<plume::RenderTexture> texture);
  static void RetireLocked(std::unique_ptr<plume::RenderTextureView> view);
  static void RetireLocked(std::unique_ptr<plume::RenderBuffer> buffer);
  static void RetireLocked(std::unique_ptr<plume::RenderFramebuffer> framebuffer);
  static void RetireLocked(std::unique_ptr<plume::RenderDescriptorSet> set);

  // Records an RGBA8 upload into 'texture' (mip 0) through the frame's upload ring.
  static bool UploadRGBA8Locked(plume::RenderTexture *texture, uint32_t width,
                                uint32_t height, const uint8_t *rgba);
};

// tw2de (2026-12-08): the draw layout's heap set (set 0): bindings 0-3 are the 2D, 3D, cube and 2D-array texture heaps,
// binding 4 the sampler heap. The utility layout keeps the single-binding texture_set/sampler_set; these two write a
// slot into both, so the two sets never disagree.
constexpr uint32_t kDrawHeapSet = 0;
constexpr uint32_t kDrawHeapTextureBindings = 4;
void WriteTextureSlot(VideoState &s, uint32_t slot, plume::RenderTexture *texture,
                      plume::RenderTextureView *view, uint32_t heap = 0);
void WriteSamplerSlot(VideoState &s, uint32_t slot, const plume::RenderSampler *sampler);

// tw2de (2026-12-23, descriptor journal): the copy the current frame records with (copy 0
// when there is only one). Every bind site goes through these, never a named copy.
inline uint32_t DescriptorCopyLocked(const VideoState &s) {
  return s.descriptor_copies == 1 ? 0 : s.frame;
}
inline plume::RenderDescriptorSet *DrawSetLocked(VideoState &s) {
  return s.draw_sets[DescriptorCopyLocked(s)].get();
}
inline plume::RenderDescriptorSet *UtilityTextureSetLocked(VideoState &s) {
  return s.texture_sets[DescriptorCopyLocked(s)].get();
}
inline plume::RenderDescriptorSet *UtilitySamplerSetLocked(VideoState &s) {
  return s.sampler_sets[DescriptorCopyLocked(s)].get();
}
// Writes every journalled slot's latest shadow state into 'copy' (batched, one
// setDescriptors per set). Call only once 'copy' is proven idle (its fence waited); in
// SubmitAndAdvance that is immediately after WaitSlotLocked and before DrainSlot, so
// DrainSlot's null/poison rewrites have the final word and no replay resurrects a view
// DrainSlot is about to destroy.
void ReplayDescriptorJournalLocked(VideoState &s, uint32_t copy);
// Replays the journal into every copy (device init, after the null texture and samplers are
// written, before the first submit): both copies start identical and fully written.
void SyncAllDescriptorSetsLocked(VideoState &s);
// tw2de (2026-12-23, real SSBO): point draw-set storage binding 5/6/7 at 'buffer' (range
// capped at 128 MiB, offset 0: offsets live in SharedConstants as the GLSL expects), writing
// the current frame's copy only when the identity/range changed. A change after fetch/export
// draws of this frame already recorded is logged capped: those draws read the descriptor at
// execution, so they see the new buffer.
void BindDrawStorageLocked(VideoState &s, uint32_t binding, const plume::RenderBuffer *buffer,
                           uint64_t range);

// Tier 2/3 headless repro: the last headless Present's scan-out, RGBA8 rows
// tightly packed. False until a headless present has completed.
bool LastHeadlessFrame(std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height);
// Last harvested frame-content sample (host-repro test accessor; false until
// a sample harvests). stats[target][variant], target 0 = primary, 1 = alt.
bool LastFrameContentStats(frame_content::BlockStats stats[frame_content::kTargets][frame_content::kVariants],
                           bool &has_alt, uint32_t &seq);

} // namespace renut::gpu
