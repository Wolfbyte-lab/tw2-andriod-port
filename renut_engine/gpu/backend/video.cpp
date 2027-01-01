/**
 * @file    gpu/backend/video.cpp
 * @brief   Device creation, bindless tables, resource retirement and command
 *          list management for the native renderer.
 */
#include "renut_engine/gpu/render/draw.h"  // tw2de (2026-11-05): rtw ([rtwork])
#include "renut_engine/gpu/render/surfaces.h"  // mandate 1231c perf: scene-proof build counts
#include "renut_engine/gpu/backend/video.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <vector>
#include <atomic>
#include <chrono>  // tw2de (2026-10-20): tw2de_deko3d_latency_trim
#include <string>
#include <thread>  // build 625: utility pipeline workers
#include <fmt/format.h>

#if defined(_WIN32)
#include <io.h>
#include <share.h>
#endif

#include <plume_render_interface.h>
#include <plume_render_interface_builders.h>

#include "renut_engine/perf/frame_stats.h"
#include "renut_engine/gpu/backend/backend.h"
#include "renut_engine/gpu/backend/compile_notice.h"  // tw2de (2026-10-22)
#include "renut_engine/gpu/backend/achievement_popup.h"  // tw2de (2026-10-23)
#include "renut_engine/gpu/backend/gpu_profile.h"
#include "renut_engine/gpu/log.h"

// tw2de (2026-12-07): the Android port's log file. plume and this file print their
// failures to stderr, which Android discards; this hook puts the port's own step
// markers in the one file that can be read back from the phone.
extern "C" void TW2_PortLog(const char* msg);
// tw2de (2026-12-23, descriptor journal): the kill-switch flag file, checked once at device
// init in BuildUtilityLayout (cf. present.cpp).
extern "C" bool TW2_FlagFilePresent(const char *name);
// tw2de (2026-12-07): logs whether the Vulkan entry points the next stage calls are
// loaded, so a null function pointer names itself instead of a bare pc=0x0.
extern "C" void TW2_AuditVulkanEntryPoints(void);
#include "renut_engine/gpu/backend/native_window.h"
#include "renut_engine/gpu/render/pipeline.h"
#include "renut_engine/gpu/render/shader_library.h"  // batch 8 M3: StartHostShaderPrefetch
#include "renut_engine/gpu/render/dynamic_resolution.h"  // tw2de (2026-11-07)
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/video_internal.h"
#include "renut_engine/gpu/tw2de_renut_tuning.h"
#include "renut_engine/gpu/tw2de_renut_record.h"  // tw2de (package 28b): tw2de_renut_record_worker
#include <rex/frame_latency.h>  // tw2de (2026-10-20): the latency probe's "input -> GPU done"
#include "renut_engine/frame_timing.h"  // tw2de (2026-11-05): the frame's pieces (tw2de_diag_vsync_timing)

namespace renut::gpu {
void NoteGpuWaitMsLocked(double ms);  // tw2de (2026-10-27): render/draw.cpp, the [burst] line
}
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>  // tw2de (2026-10-20, tw2de_deko3d_latency_trim): fence copies
#endif

#if !defined(PLUME_DEKO3D)  // tw2de (2026-10-23): the Switch has the GLSL only (shaders/deko3d)
#include "host_shaders/depth_resolve_ms_ps.spirv.h"
#include "host_shaders/depth_resolve_ps.spirv.h"
#include "host_shaders/present_ps.spirv.h"
#include "host_shaders/present_vs.spirv.h"
#include "host_shaders/rectangle_list_gs.spirv.h"
#include "host_shaders/point_sprite_gs.spirv.h"
#include "host_shaders/stream_convert_cs.spirv.h"
#include "host_shaders/target_readback_cs.spirv.h"
#include "host_shaders/texture_mip_ps.spirv.h"
#include "host_shaders/resolve_copy_ps.spirv.h"
#include "host_shaders/resolve_copy_ms_ps.spirv.h"
#if defined(__has_include)
#if __has_include("host_shaders/resolve_exp_ps.spirv.h")
#include "host_shaders/resolve_exp_ps.spirv.h"
#define TW2_RESOLVE_EXP_SPIRV 1
#endif
#if __has_include("host_shaders/frame_content_cs.spirv.h")
#include "host_shaders/frame_content_cs.spirv.h"
#include "host_shaders/frame_content_ms_cs.spirv.h"
#define TW2_FRAME_CONTENT_SPIRV 1
#endif
#if __has_include("host_shaders/present_lanczos_ps.spirv.h")
#include "host_shaders/present_lanczos_ps.spirv.h"  // tw2de (2026-12-29, present-lanczos)
#define TW2_PRESENT_LANCZOS_SPIRV 1
#endif
#if __has_include("host_shaders/present_easu_ps.spirv.h")
#include "host_shaders/present_easu_ps.spirv.h"  // tw2de (2026-12-30, present-fsr1 EASU)
#define TW2_PRESENT_EASU_SPIRV 1
#endif
#if __has_include("host_shaders/present_fsr1_rcas_ps.spirv.h")
#include "host_shaders/present_fsr1_rcas_ps.spirv.h"  // tw2de (2026-12-30, present-rcas EASU+RCAS)
#define TW2_PRESENT_FSR1_RCAS_SPIRV 1
#endif
#endif
#endif
#if defined(PLUME_DEKO3D)  // tw2de (2026-10-17): the deko3d back end's (2026-10-23: GLSL, gpu.cmake renut_host_shader)
#include "host_shaders/depth_resolve_ms_ps.deko3d.h"
#include "host_shaders/depth_resolve_ps.deko3d.h"
#include "host_shaders/present_ps.deko3d.h"
#include "host_shaders/present_vs.deko3d.h"
#include "host_shaders/rectangle_list_gs.deko3d.h"
#include "host_shaders/point_sprite_gs.deko3d.h"
#include "host_shaders/stream_convert_cs.deko3d.h"
#include "host_shaders/target_readback_cs.deko3d.h"
#include "host_shaders/texture_mip_ps.deko3d.h"
#include "host_shaders/resolve_copy_ps.deko3d.h"
#include "host_shaders/resolve_copy_ms_ps.deko3d.h"
#include "host_shaders/lanczos2_ps.deko3d.h"  // tw2de (2026-10-25): tw2de_renut_upscale_filter
#include "host_shaders/depth_downsample_ps.deko3d.h"  // TW2 (2026-11-12): render/draw.cpp HalfDepthFillLocked
#include "host_shaders/upscale_l15_ps.deko3d.h"
#include "host_shaders/fsr1_easu_ps.deko3d.h"  // tw2de (2026-10-25)
#include "host_shaders/upscale_bilinear_ps.deko3d.h"
#include "host_shaders/present_lanczos_ps.deko3d.h"  // tw2de (2026-11-07)
#include "host_shaders/present_easu_ps.deko3d.h"
#endif
#if defined(_WIN32)
#include "host_shaders/depth_resolve_ms_ps.dxil.h"
#include "host_shaders/depth_resolve_ps.dxil.h"
#include "host_shaders/present_ps.dxil.h"
#include "host_shaders/present_vs.dxil.h"
#include "host_shaders/rectangle_list_gs.dxil.h"
#include "host_shaders/point_sprite_gs.dxil.h"
#include "host_shaders/stream_convert_cs.dxil.h"
#include "host_shaders/target_readback_cs.dxil.h"
#include "host_shaders/texture_mip_ps.dxil.h"
#include "host_shaders/resolve_copy_ps.dxil.h"
#include "host_shaders/resolve_copy_ms_ps.dxil.h"
#endif

namespace renut::gpu {

// tw2de (2026-10-19, CPU proposal 5): State() is inline (video.h): a load of this pointer, set by the first call.
VideoState *g_state = nullptr;

VideoState &StateSlow() {
  static VideoState s;
  g_state = &s;
  return s;
}

namespace {

constexpr plume::RenderFormat kSwapChainFormat = plume::RenderFormat::B8G8R8A8_UNORM;

// BS4 (audit BS rank 8): the init prefill helpers, defined with the descriptor
// journal below (they need TextureSlotWrites/Mark*Dirty). BuildSamplers and
// BuildNullTexture call them so the ~16.9k individual vkUpdateDescriptorSets
// calls of the old per-slot prefill become 4 batched setDescriptors calls
// (utility+draw for samplers, utility+draw for textures); SyncAll's replay
// into the second copy was already batched.
void PrefillSamplerSlotsLocked(VideoState &s);
void PrefillNullTextureSlotsLocked(VideoState &s);

bool BuildUtilityLayout(VideoState &s) {
  plume::RenderDescriptorSetBuilder textures;
  textures.begin();
  textures.addTexture(0, kTextureDescriptorCount);
  textures.end(true, kTextureDescriptorCount);

  plume::RenderDescriptorSetBuilder samplers;
  samplers.begin();
  samplers.addSampler(0, kSamplerDescriptorCount);
  samplers.end(true, kSamplerDescriptorCount);

  // tw2de (2026-12-23, descriptor journal): one copy of each set per frame slot on Vulkan
  // (video.h), so a slot write during frame N never touches the set frame N-1 may still be
  // executing with (no VK_EXT_descriptor_indexing on this device). deko3d / D3D12 keep one
  // copy, and tw2-single-draw-set.txt restores the single set on Vulkan for A/B.
  s.descriptor_copies =
      (IsVulkan() && !TW2_FlagFilePresent("tw2-single-draw-set.txt")) ? kFramesInFlight : 1;
  // tw2de (2026-12-23, real SSBO): decided after the second-copy fallback below
  // (batch 6 H1): real bindings 5/6/7 are written per frame slot, so with one
  // descriptor copy they would alternate slot buffers in the live set while the
  // previous frame may still execute with it - the in-flight update the journal
  // exists to remove. The kill-switch therefore restores the whole pre-batch-4
  // configuration (single set + dummy stand-ins), a known-good A/B.
  // The two bindless tables are created once and shared by every layout that
  // includes them (plume's D3D12 backend draws sets from one global heap).
  for (uint32_t copy = 0; copy < s.descriptor_copies; ++copy) {
    s.texture_sets[copy] = textures.create(s.device.get());
    s.sampler_sets[copy] = samplers.create(s.device.get());
  }
  TW2_PortLog(s.texture_sets[0] ? "device: utility layout: texture set ok" : "device: utility layout: texture set NULL");
  TW2_PortLog(s.sampler_sets[0] ? "device: utility layout: sampler set ok" : "device: utility layout: sampler set NULL");
  if (!s.texture_sets[0] || !s.sampler_sets[0]) {
    RGPU_ERROR("Bindless descriptor set creation failed");
    return false;
  }
  // tw2de (2026-12-08): the draw layout's heap set (video.h): the same heaps in one set, four texture bindings then the
  // sampler heap, the order the shaders' bindings 0-4 are declared in (shader_common_glsl.h).
  plume::RenderDescriptorSetBuilder draw_heaps;
  draw_heaps.begin();
  draw_heaps.addTexture(0, kTextureDescriptorCount);  // g_Tex2DHeap
  draw_heaps.addTexture(1, kTextureDescriptorCount);  // g_Tex3DHeap
  draw_heaps.addTexture(2, kTextureDescriptorCount);  // g_TexCubeHeap
  draw_heaps.addTexture(3, kTextureDescriptorCount);  // g_Tex2DArrayHeap
  draw_heaps.addSampler(4, kSamplerDescriptorCount);  // g_SmpHeap
  // tw2de (2026-12-08): the same three storage bindings the draw layout declares (pipeline.cpp), so the set and the
  // layout agree.
  draw_heaps.addStructuredBuffer(5);
  draw_heaps.addStructuredBuffer(6);
  draw_heaps.addStructuredBuffer(7);
  draw_heaps.end();
  for (uint32_t copy = 0; copy < s.descriptor_copies; ++copy)
    s.draw_sets[copy] = draw_heaps.create(s.device.get());
  TW2_PortLog(s.draw_sets[0] ? "device: draw heap set ok" : "device: draw heap set NULL");
  if (!s.draw_sets[0]) {
    RGPU_ERROR("Draw descriptor set creation failed");
    return false;
  }
  // A second copy the driver would not make is not fatal: fall back to the single set
  // (today's behaviour) rather than no renderer.
  if (s.descriptor_copies > 1 &&
      (!s.texture_sets[1] || !s.sampler_sets[1] || !s.draw_sets[1])) {
    TW2_PortLog("device: second descriptor copy FAILED, falling back to a single draw set");
    s.texture_sets[1].reset();
    s.sampler_sets[1].reset();
    s.draw_sets[1].reset();
    s.descriptor_copies = 1;
  }
  TW2_PortLog(s.descriptor_copies > 1
                  ? "device: descriptor sets per frame: 2 copies (draw+utility), journal replay on"
                  : "device: descriptor sets per frame: 1 copy (single-set flag tw2-single-draw-set.txt or backend)");
  // Batch 6 H1: real SSBO only with per-frame copies (see above), decided here,
  // after the fallback, and logged here so the log never claims it for a
  // single-copy run.
  s.real_ssbo = IsVulkan() && s.descriptor_copies > 1 &&
                !TW2_FlagFilePresent("tw2-no-real-ssbo.txt");
  TW2_PortLog(s.real_ssbo
                  ? "device: real storage bindings 5/6/7 on (opt-out tw2-no-real-ssbo.txt)"
                  : "device: real storage bindings 5/6/7 off (tw2-no-real-ssbo.txt, single "
                    "descriptor copy, or backend)");
  // tw2de (2026-12-23, black menu): storage bindings 5/6/7 (g_DkAddressWindow / g_DkMemExport /
  // g_DkMemExportFlags) were declared in the layout and the set but never written on Vulkan (no
  // PARTIALLY_BOUND), so every shader declaring them bound a set with unwritten descriptors.
  // Write a zeroed dummy into all three now, in every copy; the real-SSBO path
  // (BindDrawStorageLocked) overwrites them with the real buffers on identity change, and the
  // dummy stays binding 7's stand-in without zero-copy. Flat indices: the four texture
  // heaps and the sampler heap come first (4 * 8192 + 256, then 5/6/7 in declaration order).
  s.dummy_storage_buffer = s.device->createBuffer(
      plume::RenderBufferDesc::UploadBuffer(4096, plume::RenderBufferFlag::STORAGE));
  if (s.dummy_storage_buffer) {
    if (void *mapped = s.dummy_storage_buffer->map()) {
      std::memset(mapped, 0, 4096);
      s.dummy_storage_buffer->unmap();
    }
    for (uint32_t copy = 0; copy < s.descriptor_copies; ++copy)
      for (uint32_t b = 0; b < 3; ++b) {
        s.draw_sets[copy]->setBuffer(kDrawHeapTextureBindings * kTextureDescriptorCount +
                                         kSamplerDescriptorCount + b,
                                     s.dummy_storage_buffer.get(), 4096);
        s.draw_ssbo_buffer[copy][b] = s.dummy_storage_buffer.get();
        s.draw_ssbo_range[copy][b] = 4096;
      }
    TW2_PortLog("device: dummy storage buffers written into draw_set bindings 5/6/7");
  } else {
    // BS7 (audit BS rank 8): fail device init, as null-texture/sampler
    // creation failure already does. Continuing left binding 7 unwritten
    // forever (draw.cpp's stand-in is `else if (s.dummy_storage_buffer)`)
    // with no PARTIALLY_BOUND -- the exact unwritten-descriptor class the
    // dummy exists to remove. A 4 KiB allocation failing at init means the
    // process is dying anyway; say so at init, not as a black menu.
    TW2_PortLog("device: dummy storage buffer creation FAILED (bindings 5/6/7 would be unwritten); "
                "failing device init");
    RGPU_ERROR("Dummy storage buffer creation failed");
    return false;
  }
  s.texture_slot_used.assign(kTextureDescriptorCount, false);
  s.texture_slot_free.clear();  // work736: no drained slots survive a re-init
  s.sampler_slot_used.assign(kSamplerDescriptorCount, false);
  s.texture_slot_used[kNullTextureSlot] = true;
  s.sampler_slot_used[kLinearClampSamplerSlot] = true;
  s.sampler_slot_used[kPointClampSamplerSlot] = true;

  plume::RenderPipelineLayoutBuilder layout;
  layout.begin(false, true);
  layout.addDescriptorSet(textures);  // set 0 -> t0, space0
  layout.addDescriptorSet(samplers);  // set 1 -> s0, space1
  // tw2de (2026-10-18): the bindless table again, read as uint (the depth resolve's stencil views).
  layout.addDescriptorSet(textures);  // set 2 -> t0, space2
  layout.addPushConstant(0, 2, sizeof(UtilityPush),
                         plume::RenderShaderStageFlag::VERTEX |
                             plume::RenderShaderStageFlag::PIXEL);  // b0, space2
  layout.end();
  TW2_PortLog("device: utility layout: creating the layout");
  s.utility_layout = layout.create(s.device.get());
  TW2_PortLog(s.utility_layout ? "device: utility layout ok" : "device: utility layout NULL");
  if (!s.utility_layout) {
    RGPU_ERROR("Utility pipeline layout creation failed");
    return false;
  }
  return true;
}

bool BuildSamplers(VideoState &s) {
  plume::RenderSamplerDesc linear;
  linear.minFilter = plume::RenderFilter::LINEAR;
  linear.magFilter = plume::RenderFilter::LINEAR;
  linear.mipmapMode = plume::RenderMipmapMode::LINEAR;
  linear.addressU = linear.addressV = linear.addressW = plume::RenderTextureAddressMode::CLAMP;
  s.linear_clamp_sampler = s.device->createSampler(linear);

  plume::RenderSamplerDesc point = linear;
  point.minFilter = plume::RenderFilter::NEAREST;
  point.magFilter = plume::RenderFilter::NEAREST;
  point.mipmapMode = plume::RenderMipmapMode::NEAREST;
  s.point_clamp_sampler = s.device->createSampler(point);

  if (!s.linear_clamp_sampler || !s.point_clamp_sampler) {
    RGPU_ERROR("Sampler creation failed");
    return false;
  }
  // tw2de (2026-12-23, black menu): through WriteSamplerSlot, so slots 0/1 are mirrored into the
  // draw set's sampler heap (binding 4) as well as the utility set. Written only into sampler_set,
  // the two slots every default fetch reads were unwritten descriptors in draw_set (no
  // PARTIALLY_BOUND), which drivers may sample as black. draw_set exists by now
  // (BuildUtilityLayout runs before BuildSamplers).
  // tw2de (2026-12-23, black menu): prefill every remaining sampler slot with the linear-clamp
  // sampler. Only allocated slots were written, leaving up to 254 unwritten descriptors in the
  // bound set's g_SmpHeap[256] (no PARTIALLY_BOUND); dynamic samplers overwrite their slot when
  // created (textures.cpp SamplerSlotLocked). Same for the utility sampler set.
  // BS4: one batched write per set instead of 256 WriteSamplerSlot calls; the
  // shadow/generation/journal state left behind is identical.
  PrefillSamplerSlotsLocked(s);
  TW2_PortLog(DrawSetLocked(s) ? "device: sampler slots 0/1 mirrored into draw_set, all 256 sampler slots prefilled"
                               : "device: sampler slots 0/1 NOT mirrored (no draw_set)");
  return true;
}

bool BuildNullTexture(VideoState &s) {
  constexpr auto kFormat = plume::RenderFormat::R8G8B8A8_UNORM;
  s.null_texture = s.device->createTexture(plume::RenderTextureDesc::Texture2D(1, 1, 1, kFormat));
  s.null_texture_3d =
      s.device->createTexture(plume::RenderTextureDesc::Texture3D(1, 1, 1, 1, kFormat));
  s.null_texture_cube = s.device->createTexture(plume::RenderTextureDesc::Texture(
      plume::RenderTextureDimension::TEXTURE_2D, 1, 1, 1, 1, 6, kFormat,
      plume::RenderTextureFlag::CUBE));
  // tw2de (2026-12-23, black menu): the 2D-array null (two layers, so plume makes a 2D_ARRAY view
  // of it: plume_vulkan toImageViewType takes arraySize > 1), for heap 3 (stacked fetches).
  s.null_texture_array = s.device->createTexture(plume::RenderTextureDesc::Texture(
      plume::RenderTextureDimension::TEXTURE_2D, 1, 1, 1, 1, 2, kFormat));
  if (!s.null_texture || !s.null_texture_3d || !s.null_texture_cube || !s.null_texture_array) {
    RGPU_ERROR("Null texture creation failed");
    return false;
  }
  s.null_texture->setName("renut null texture");
  s.null_texture_3d->setName("renut null texture 3d");
  s.null_texture_cube->setName("renut null texture cube");
  s.null_texture_array->setName("renut null texture 2d array");
  s.null_texture_view =
      s.null_texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(kFormat));
  s.null_texture_3d_view =
      s.null_texture_3d->createTextureView(plume::RenderTextureViewDesc::Texture3D(kFormat));
  s.null_texture_cube_view =
      s.null_texture_cube->createTextureView(plume::RenderTextureViewDesc::TextureCube(kFormat));
  s.null_texture_array_view =
      s.null_texture_array->createTextureView(plume::RenderTextureViewDesc::Texture2D(kFormat));
  if (!s.null_texture_view || !s.null_texture_3d_view || !s.null_texture_cube_view ||
      !s.null_texture_array_view)
    return false;
  // Every slot starts pointing at the 2D one, so a stale index still reads a
  // live (zero) descriptor. Contents are uploaded on the first command list.
  // BS4: one batched write per set instead of 8194 WriteTextureSlot calls
  // (slots 1/2 still end as the 3D/cube nulls in their own heaps, with the
  // second generation bump the overwrite used to give them).
  PrefillNullTextureSlotsLocked(s);
  TW2_PortLog("device: texture heaps dimension-correct (real view in its heap, null views elsewhere)");
  s.texture_slot_used[kNullTexture3DSlot] = true;
  s.texture_slot_used[kNullTextureCubeSlot] = true;
  // tw2de (2026-10-17): tw2de_renut_diag_poison_slots, a test of the eviction rules.
  if (tw2de::renut_gpu::PoisonSlotsOn()) {
    s.poison_texture = s.device->createTexture(plume::RenderTextureDesc::Texture2D(1, 1, 1, kFormat));
    if (s.poison_texture) {
      s.poison_texture->setName("tw2de poison texture");
      s.poison_texture_view =
          s.poison_texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(kFormat));
    }
    if (!s.poison_texture_view)
      s.poison_texture.reset();
  }
  return true;
}

// Zero-fills the null textures (every subresource is a single texel).
bool InitializeNullTextures(VideoState &s) {
  UploadAllocation zero = s.uploads[s.frame].Allocate(256, 512);
  if (!zero)
    return false;
  std::memset(zero.cpu, 0, 256);
  plume::RenderCommandList *cmd = s.command_list;
  plume::RenderTexture *textures[] = {s.null_texture.get(), s.null_texture_3d.get(),
                                      s.null_texture_cube.get(), s.null_texture_array.get()};
  const uint32_t slices[] = {1, 1, 6, 2};
  for (uint32_t t = 0; t < 4; ++t) {
    cmd->barriers(plume::RenderBarrierStage::COPY,
                  plume::RenderTextureBarrier(textures[t], plume::RenderTextureLayout::COPY_DEST));
    for (uint32_t slice = 0; slice < slices[t]; ++slice) {
      cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(textures[t], 0, slice),
                             plume::RenderTextureCopyLocation::PlacedFootprint(
                                 zero.ref.ref, plume::RenderFormat::R8G8B8A8_UNORM, 1, 1, 1, 64,
                                 zero.ref.offset));
    }
    cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                  plume::RenderTextureBarrier(textures[t], plume::RenderTextureLayout::SHADER_READ));
  }
  // tw2de: the poison texture's one texel, magenta and opaque.
  if (s.poison_texture) {
    UploadAllocation magenta = s.uploads[s.frame].Allocate(256, 512);
    if (!magenta)
      return false;
    const uint8_t texel[4] = {0xFF, 0x00, 0xFF, 0xFF};
    std::memset(magenta.cpu, 0, 256);
    std::memcpy(magenta.cpu, texel, sizeof(texel));
    cmd->barriers(plume::RenderBarrierStage::COPY,
                  plume::RenderTextureBarrier(s.poison_texture.get(), plume::RenderTextureLayout::COPY_DEST));
    cmd->copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(s.poison_texture.get(), 0, 0),
                           plume::RenderTextureCopyLocation::PlacedFootprint(
                               magenta.ref.ref, plume::RenderFormat::R8G8B8A8_UNORM, 1, 1, 1, 64,
                               magenta.ref.offset));
    cmd->barriers(plume::RenderBarrierStage::GRAPHICS,
                  plume::RenderTextureBarrier(s.poison_texture.get(), plume::RenderTextureLayout::SHADER_READ));
  }
  return true;
}

bool BuildPresentPipeline(VideoState &s) {
  s.present_vs = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(present_vs), "present_vs");
  s.present_ps = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(present_ps), "present_ps");
  if (!s.present_vs || !s.present_ps)
    return false;

  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.utility_layout.get();
  desc.vertexShader = s.present_vs.get();
  desc.pixelShader = s.present_ps.get();
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.renderTargetCount = 1;
  desc.renderTargetFormat[0] = s.swap_chain_format;
  desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
  desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
  s.present_pipeline = s.device->createGraphicsPipeline(desc);
  if (!s.present_pipeline) {
    RGPU_ERROR("Present pipeline creation failed");
    return false;
  }
  s.present_pipeline->setName("renut present");
#if defined(PLUME_DEKO3D)
  // tw2de (2026-11-07): the upscaling scan-outs (optional: without them the bilinear one).
  s.present_lanczos_ps = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(present_lanczos_ps), "present_lanczos_ps");
  s.present_easu_ps = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(present_easu_ps), "present_easu_ps");
  if (s.present_lanczos_ps) {
    desc.pixelShader = s.present_lanczos_ps.get();
    s.present_lanczos_pipeline = s.device->createGraphicsPipeline(desc);
  }
  if (s.present_easu_ps) {
    desc.pixelShader = s.present_easu_ps.get();
    s.present_easu_pipeline = s.device->createGraphicsPipeline(desc);
  }
#endif
#if defined(TW2_PRESENT_LANCZOS_SPIRV)
  // tw2de (2026-12-29, present-lanczos): the Vulkan back end's Lanczos-2 scan-out. Optional in the same way as the
  // deko3d one above: without it (or if the pipeline fails) the scan-out stays the bilinear present_ps, and
  // present.cpp only picks this one when it exists. Default-on there, escape tw2-no-present-lanczos.txt.
  s.present_lanczos_ps = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(present_lanczos_ps), "present_lanczos_ps");
  if (s.present_lanczos_ps) {
    desc.pixelShader = s.present_lanczos_ps.get();
    s.present_lanczos_pipeline = s.device->createGraphicsPipeline(desc);
    if (s.present_lanczos_pipeline)
      s.present_lanczos_pipeline->setName("renut present lanczos");
    TW2_PortLog(s.present_lanczos_pipeline ? "device: scan-out Lanczos-2 pipeline ok"
                                           : "device: scan-out Lanczos-2 pipeline FAILED (bilinear scan-out)");
  } else {
    TW2_PortLog("device: scan-out Lanczos-2 shader FAILED (bilinear scan-out)");
  }
#endif
#if defined(TW2_PRESENT_EASU_SPIRV)
  // tw2de (2026-12-30, present-fsr1): FSR 1's EASU scan-out for Vulkan, the
  // pipeline present_easu_pipeline already existed for deko3d. Optional in
  // the same way: built always (one pipeline compile at device init), but
  // present.cpp only selects it opt-in (tw2-present-fsr1.txt, escape
  // tw2-no-present-fsr1.txt) or via the boot menu's Upscaler cvar = 3.
  // Failure leaves Lanczos/bilinear exactly as before.
  s.present_easu_ps = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(present_easu_ps), "present_easu_ps");
  if (s.present_easu_ps) {
    desc.pixelShader = s.present_easu_ps.get();
    s.present_easu_pipeline = s.device->createGraphicsPipeline(desc);
    if (s.present_easu_pipeline)
      s.present_easu_pipeline->setName("renut present fsr1 easu");
    TW2_PortLog(s.present_easu_pipeline ? "device: scan-out FSR1 EASU pipeline ok (opt-in tw2-present-fsr1.txt)"
                                        : "device: scan-out FSR1 EASU pipeline FAILED (Lanczos/bilinear scan-out)");
  } else {
    TW2_PortLog("device: scan-out FSR1 EASU shader FAILED (Lanczos/bilinear scan-out)");
  }
#endif
#if defined(TW2_PRESENT_FSR1_RCAS_SPIRV)
  // tw2de (2026-12-30, present-rcas): FSR 1's EASU+RCAS fused scan-out for
  // Vulkan. Unlike EASU above it is built only when opted in
  // (tw2-present-rcas.txt, escapes tw2-no-present-rcas.txt /
  // tw2-no-present-fsr1.txt): the fused shader is five inlined EASU
  // evaluations, so its pipeline compile is not charged to every boot for
  // an option most runs never select. Toggling therefore needs a restart,
  // like the other present flags. Failure (or no opt-in) leaves plain EASU
  // / Lanczos / bilinear exactly as before; present.cpp only picks this
  // pipeline when it exists.
  if (TW2_FlagFilePresent("tw2-present-rcas.txt") &&
      !TW2_FlagFilePresent("tw2-no-present-rcas.txt") &&
      !TW2_FlagFilePresent("tw2-no-present-fsr1.txt")) {
    const HostShaderBlob blob{g_present_fsr1_rcas_ps_spirv,
                              sizeof(g_present_fsr1_rcas_ps_spirv), nullptr, 0};
    s.present_fsr1_rcas_ps = CreateHostShader(s.device.get(), blob, "present_fsr1_rcas_ps");
    if (s.present_fsr1_rcas_ps) {
      desc.pixelShader = s.present_fsr1_rcas_ps.get();
      s.present_fsr1_rcas_pipeline = s.device->createGraphicsPipeline(desc);
      if (s.present_fsr1_rcas_pipeline)
        s.present_fsr1_rcas_pipeline->setName("renut present fsr1 easu+rcas");
      TW2_PortLog(s.present_fsr1_rcas_pipeline
                      ? "device: scan-out FSR1 EASU+RCAS pipeline ok (opt-in tw2-present-rcas.txt)"
                      : "device: scan-out FSR1 EASU+RCAS pipeline FAILED (plain EASU scan-out)");
    } else {
      TW2_PortLog("device: scan-out FSR1 EASU+RCAS shader FAILED (plain EASU scan-out)");
    }
  }
#endif
  return true;
}

// See depth_resolve.hlsli; present_vs draws the fullscreen triangle.
bool BuildDepthResolvePipelines(VideoState &s) {
  // tw2de (2026-10-18): the colour resolves drawn on deko3d (DrawResolveCopy); optional.
  s.resolve_copy_ps = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(resolve_copy_ps), "resolve_copy_ps");
  s.resolve_copy_ms_ps =
      CreateHostShader(s.device.get(), RENUT_HOST_SHADER(resolve_copy_ms_ps), "resolve_copy_ms_ps");  // tw2de
#if defined(TW2_RESOLVE_EXP_SPIRV)
  {
    const HostShaderBlob blob{g_resolve_exp_ps_spirv, sizeof(g_resolve_exp_ps_spirv), nullptr, 0};
    s.resolve_exp_ps = CreateHostShader(s.device.get(), blob, "resolve_exp_ps");
  }
#endif
#if defined(PLUME_DEKO3D)
  // tw2de (2026-10-25, tw2de_renut_upscale_filter): optional; without them the game's own upscale shader draws.
  s.lanczos2_ps = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(lanczos2_ps), "lanczos2_ps");
  s.depth_downsample_ps =
      CreateHostShader(s.device.get(), RENUT_HOST_SHADER(depth_downsample_ps), "depth_downsample_ps");
  s.upscale_l15_ps = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(upscale_l15_ps), "upscale_l15_ps");
  s.fsr1_easu_ps = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(fsr1_easu_ps), "fsr1_easu_ps");
  s.upscale_bilinear_ps =
      CreateHostShader(s.device.get(), RENUT_HOST_SHADER(upscale_bilinear_ps), "upscale_bilinear_ps");
#endif
  s.depth_resolve_ps[0] =
      CreateHostShader(s.device.get(), RENUT_HOST_SHADER(depth_resolve_ps), "depth_resolve_ps");
  s.depth_resolve_ps[1] = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(depth_resolve_ms_ps),
                                           "depth_resolve_ms_ps");
  for (uint32_t i = 0; i < 2; ++i) {
    if (!s.depth_resolve_ps[i])
      return false;
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = s.utility_layout.get();
    desc.vertexShader = s.present_vs.get();
    desc.pixelShader = s.depth_resolve_ps[i].get();
    desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = plume::RenderCullMode::NONE;
    desc.renderTargetCount = 2;
    desc.renderTargetFormat[0] = kDepthResolveFormat;
    desc.renderTargetFormat[1] = kDepthResolveWordsFormat;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.renderTargetBlend[1] = plume::RenderBlendDesc::Copy();
    desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
    s.depth_resolve_pipeline[i] = s.device->createGraphicsPipeline(desc);
    if (!s.depth_resolve_pipeline[i]) {
      RGPU_ERROR("Depth resolve pipeline creation failed");
      return false;
    }
    s.depth_resolve_pipeline[i]->setName(i ? "renut depth resolve (msaa)" : "renut depth resolve");
    // tw2de (2026-10-19, tw2de_renut_depth_words_lazy): the depth only (the words target bound, not written).
    desc.renderTargetBlend[1].renderTargetWriteMask = 0;
    s.depth_resolve_float_pipeline[i] = s.device->createGraphicsPipeline(desc);
    if (s.depth_resolve_float_pipeline[i])
      s.depth_resolve_float_pipeline[i]->setName(i ? "renut depth resolve, depth only (msaa)"
                                                   : "renut depth resolve, depth only");
  }
  return true;
}

// Optional: without geometry shaders rectangle lists stay triangle lists and
// point sprites single pixels.
void BuildRectangleListShader(VideoState &s) {
  if (!s.device->getCapabilities().geometryShader) {
    RGPU_WARN("No geometry shader support; rectangle lists are drawn as triangle lists and "
              "point sprites as points");
    return;
  }
  s.rectangle_list_gs =
      CreateHostShader(s.device.get(), RENUT_HOST_SHADER(rectangle_list_gs), "rectangle_list_gs");
  s.point_sprite_gs =
      CreateHostShader(s.device.get(), RENUT_HOST_SHADER(point_sprite_gs), "point_sprite_gs");
}

// See shaders/host/stream_convert_cs.hlsl.
plume::RenderDescriptorSetBuilder StreamConvertSetBuilder() {
  plume::RenderDescriptorSetBuilder buffers;
  buffers.begin();
  buffers.addReadWriteByteAddressBuffer(0, kStreamConvertBuffers);  // u0, space0
  buffers.end();
  return buffers;
}

// Optional: without it, draws that read memexport results as vertices wait
// for them on the CPU.
void BuildStreamConvertPipeline(VideoState &s) {
  plume::RenderPipelineLayoutBuilder layout;
  layout.begin(false, false);
  layout.addDescriptorSet(StreamConvertSetBuilder());
  layout.addPushConstant(0, 1, sizeof(StreamConvertPush), plume::RenderShaderStageFlag::COMPUTE);
  layout.end();
  s.stream_convert_layout = layout.create(s.device.get());
  s.stream_convert_cs =
      CreateHostShader(s.device.get(), RENUT_HOST_SHADER(stream_convert_cs), "stream_convert_cs");
  if (s.stream_convert_layout && s.stream_convert_cs) {
    s.stream_convert_pipeline = s.device->createComputePipeline(plume::RenderComputePipelineDesc(
        s.stream_convert_layout.get(), s.stream_convert_cs.get(), 64, 1, 1));
  }
  if (!s.stream_convert_pipeline) {
    RGPU_WARN("Stream conversion pipeline creation failed; draws reading memexport results as "
              "vertices wait for them");
    return;
  }
  s.stream_convert_pipeline->setName("renut stream convert");
}

// See shaders/host/target_readback_cs.hlsl.
plume::RenderDescriptorSetBuilder TargetReadbackSetBuilder() {
  plume::RenderDescriptorSetBuilder buffers;
  buffers.begin();
  buffers.addReadWriteByteAddressBuffer(0, 1);  // u0, space1
  buffers.end();
  return buffers;
}

// Optional: without it, render targets the game reads back on the CPU (photo
// mode's photos, guest/photo_capture.cpp) are not read back.
void BuildTargetReadbackPipeline(VideoState &s) {
  plume::RenderDescriptorSetBuilder textures;  // the bindless table, as BuildUtilityLayout's
  textures.begin();
  textures.addTexture(0, kTextureDescriptorCount);
  textures.end(true, kTextureDescriptorCount);

  plume::RenderPipelineLayoutBuilder layout;
  layout.begin(false, false);
  layout.addDescriptorSet(textures);                    // set 0 -> t0, space0
  layout.addDescriptorSet(TargetReadbackSetBuilder());  // set 1 -> u0, space1
  layout.addPushConstant(0, 2, sizeof(TargetReadbackPush),
                         plume::RenderShaderStageFlag::COMPUTE);  // b0, space2
  layout.end();
  s.target_readback_layout = layout.create(s.device.get());
  s.target_readback_cs = CreateHostShader(s.device.get(), RENUT_HOST_SHADER(target_readback_cs),
                                          "target_readback_cs");
  if (s.target_readback_layout && s.target_readback_cs) {
    s.target_readback_pipeline = s.device->createComputePipeline(plume::RenderComputePipelineDesc(
        s.target_readback_layout.get(), s.target_readback_cs.get(), 8, 8, 1));
  }
  if (!s.target_readback_pipeline) {
    RGPU_WARN("Render target readback pipeline creation failed; photos stay black");
    return;
  }
  s.target_readback_pipeline->setName("renut target readback");
}

} // namespace

// tw2de (2026-12-08): a texture or sampler slot is written into the utility layout's single-binding heap set and into
// the draw layout's heap set (the four texture heaps at bindings 0-3, the sampler heap at binding 4, one set), so the
// two views of the heaps never disagree.
// tw2de (2026-12-23, descriptor journal): with per-frame copies (video.h) the write lands in
// the canonical shadow and the current frame's copy only; the other copy is journalled dirty
// and replayed after its fence wait (ReplayDescriptorJournalLocked). With one copy this is
// exactly the old writes plus the shadow store.
namespace {

// The descriptor writes one texture slot makes: one into the utility texture set, four into
// the draw set's heaps. 'utility' takes 1 write, 'draw' kDrawHeapTextureBindings.
void TextureSlotWrites(VideoState &s, uint32_t slot, const VideoState::TextureSlotShadow &shadow,
                       plume::RenderDescriptorWrite *utility, plume::RenderDescriptorWrite *draw) {
  utility[0].descriptorIndex = slot;
  // tw2de (2026-12-23, batch 5a G4/E6): the utility set is a single texture2D[8192]
  // binding; cube/3D/array views written into it are the same view-type mismatch
  // batch 1 removed from draw_set. Utility consumers (present scan-out, resolve
  // copy, mip gen, depth words, readback) name 2D slots by construction, so a
  // non-2D slot's utility entry is the 2D null (real view only before the nulls
  // exist, mirroring the draw_set branch below).
  if (shadow.heap == 0 || !s.null_texture || !s.null_texture_view) {
    utility[0].texture = shadow.texture;
    utility[0].textureView = shadow.view;
  } else {
    utility[0].texture = s.null_texture.get();
    utility[0].textureView = s.null_texture_view.get();
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 4) {
      char line[160];
      std::snprintf(line, sizeof(line),
                    "utility texture_set: slot %u heap %u written as 2D null (utility set is texture2D only)",
                    slot, shadow.heap);
      TW2_PortLog(line);
    }
  }
  // tw2de (2026-12-23, black menu): the real view only into its own heap (0 2D, 1 3D, 2 cube,
  // 3 2D array), the dimension-correct null view into the other three. Mirroring one view into
  // all four heaps left e.g. ~8190 2D views in the texture3D heap: a view-type mismatch in a
  // statically declared, dynamically indexed array with no PARTIALLY_BOUND, which a driver may
  // resolve as black for the whole draw. Before the nulls exist (BuildNullTexture's own writes
  // are after they are made) a missing null falls back to the real view, as before.
  plume::RenderTexture *null_textures[kDrawHeapTextureBindings] = {
      s.null_texture.get(), s.null_texture_3d.get(), s.null_texture_cube.get(),
      s.null_texture_array.get()};
  plume::RenderTextureView *null_views[kDrawHeapTextureBindings] = {
      s.null_texture_view.get(), s.null_texture_3d_view.get(), s.null_texture_cube_view.get(),
      s.null_texture_array_view.get()};
  for (uint32_t b = 0; b < kDrawHeapTextureBindings; ++b) {
    const bool own = b == shadow.heap || !null_textures[b] || !null_views[b];
    draw[b].descriptorIndex = b * kTextureDescriptorCount + slot;
    draw[b].texture = own ? shadow.texture : null_textures[b];
    draw[b].textureView = own ? shadow.view : null_views[b];
  }
}

void EmitTextureSlot(VideoState &s, uint32_t copy, uint32_t slot) {
  plume::RenderDescriptorWrite utility[1];
  plume::RenderDescriptorWrite draw[kDrawHeapTextureBindings];
  TextureSlotWrites(s, slot, s.texture_shadow[slot], utility, draw);
  if (s.texture_sets[copy])
    s.texture_sets[copy]->setDescriptors(utility, 1);
  if (s.draw_sets[copy])
    s.draw_sets[copy]->setDescriptors(draw, kDrawHeapTextureBindings);
}

void EmitSamplerSlot(VideoState &s, uint32_t copy, uint32_t slot) {
  plume::RenderDescriptorWrite utility[1];
  utility[0].descriptorIndex = slot;
  utility[0].sampler = s.sampler_shadow[slot].sampler;
  if (s.sampler_sets[copy])
    s.sampler_sets[copy]->setDescriptors(utility, 1);
  plume::RenderDescriptorWrite draw[1];
  draw[0].descriptorIndex = kDrawHeapTextureBindings * kTextureDescriptorCount + slot;
  draw[0].sampler = s.sampler_shadow[slot].sampler;
  if (s.draw_sets[copy])
    s.draw_sets[copy]->setDescriptors(draw, 1);
}

void MarkTextureDirty(VideoState &s, uint32_t copy, uint32_t slot) {
  uint64_t &word = s.texture_dirty_queued[copy][slot >> 6];
  const uint64_t bit = 1ull << (slot & 63);
  if (!(word & bit)) {
    word |= bit;
    s.texture_dirty[copy].push_back(slot);
  }
}

void MarkSamplerDirty(VideoState &s, uint32_t copy, uint32_t slot) {
  uint64_t &word = s.sampler_dirty_queued[copy][slot >> 6];
  const uint64_t bit = 1ull << (slot & 63);
  if (!(word & bit)) {
    word |= bit;
    s.sampler_dirty[copy].push_back(slot);
  }
}

uint32_t NextGeneration(uint32_t generation) {
  ++generation;
  return generation ? generation : 1;  // 0 means "never applied" in the applied tables
}

} // namespace

void WriteTextureSlot(VideoState &s, uint32_t slot, plume::RenderTexture *texture,
                      plume::RenderTextureView *view, uint32_t heap) {
  if (!s.texture_sets[0] || slot >= kTextureDescriptorCount)
    return;
  // Batch 6 H7: a null texture would emit an all-null descriptor write, which
  // both writers skip while shadow/applied claimed it landed - the other copy
  // would keep the stale descriptor forever. Treat it as the null texture.
  if (!texture && s.null_texture && s.null_texture_view) {
    texture = s.null_texture.get();
    view = s.null_texture_view.get();
    heap = 0;
  }
  VideoState::TextureSlotShadow &shadow = s.texture_shadow[slot];
  // Batch 6 H7: an identical rewrite (scratch/level0/mip slots rewritten per
  // use) journalled replay work every frame for no change. Early-out only when
  // the current copy already holds this generation; the other copy's journal
  // entry from the first write still replays it there.
  // BS3 (audit BS rank 8): this pointer-identity early-out is safe ONLY under
  // the write-once discipline -- a slot's texture/view pair is written once,
  // nulled at DrainSlot before the slot is reused, and the retired objects
  // outlive both copies' descriptors. A caller that rewrites a live slot with
  // a different object must null the slot first (or pass no view, as the FSR
  // motion slot does): a destroyed object reallocated at the same address
  // would otherwise read as "already written" over a destroyed Vk handle.
  if (view && shadow.generation && shadow.texture == texture && shadow.view == view &&
      shadow.heap == heap &&
      s.texture_applied[DescriptorCopyLocked(s)][slot] == shadow.generation)
    return;
  shadow.texture = texture;
  shadow.view = view;
  shadow.heap = heap;
  shadow.generation = NextGeneration(shadow.generation);
  s.draw_descriptor_dirty = true;  // rebind-after-write (video.h)
  ++s.descriptor_slot_writes;
  const uint32_t current = DescriptorCopyLocked(s);
  EmitTextureSlot(s, current, slot);
  s.texture_applied[current][slot] = shadow.generation;
  for (uint32_t copy = 0; copy < s.descriptor_copies; ++copy)
    if (copy != current)
      MarkTextureDirty(s, copy, slot);
  // tw2de census (2026-12-23): descriptor identity must fail loud, not
  // sample black silently. First writes and every null write are logged
  // with slot/heap/generation/copy so a stale or null slot is named.
  {
    static std::atomic<unsigned> census{0};
    const bool is_null = s.null_texture && texture == s.null_texture.get();
    // Perf (2026-12-25): null writes recur every frame (571 log: 169 slot
    // lines, slots 56/76 alternating); first 64 in full, then 1 in 600.
    const unsigned census_n = census.fetch_add(1, std::memory_order_relaxed);
    if (census_n < 64 || (is_null && census_n % 600 == 0)) {
      char line[220];
      std::snprintf(line, sizeof(line),
                    "[descriptor] slot %u heap %u gen %u copy %u applied %u null %u texture %p view %p",
                    slot, heap, shadow.generation, current,
                    s.texture_applied[current][slot], is_null ? 1u : 0u,
                    static_cast<void *>(texture), static_cast<void *>(view));
      TW2_PortLog(line);
    }
  }
}

void WriteSamplerSlot(VideoState &s, uint32_t slot, const plume::RenderSampler *sampler) {
  if (!s.sampler_sets[0] || slot >= kSamplerDescriptorCount)
    return;
  // Batch 6 H7: as WriteTextureSlot - a null sampler is the linear-clamp
  // stand-in, and an identical rewrite the current copy already holds is free.
  if (!sampler && s.linear_clamp_sampler)
    sampler = s.linear_clamp_sampler.get();
  VideoState::SamplerSlotShadow &shadow = s.sampler_shadow[slot];
  // BS3: same pointer-identity discipline as WriteTextureSlot. Safe today
  // because sampler objects are append-only and never destroyed; a future
  // sampler LRU (BM6) must null/rewrite the slot, never rely on this compare
  // across an eviction.
  if (shadow.generation && shadow.sampler == sampler &&
      s.sampler_applied[DescriptorCopyLocked(s)][slot] == shadow.generation)
    return;
  shadow.sampler = sampler;
  shadow.generation = NextGeneration(shadow.generation);
  s.draw_descriptor_dirty = true;  // rebind-after-write (video.h)
  ++s.descriptor_slot_writes;
  const uint32_t current = DescriptorCopyLocked(s);
  EmitSamplerSlot(s, current, slot);
  s.sampler_applied[current][slot] = shadow.generation;
  for (uint32_t copy = 0; copy < s.descriptor_copies; ++copy)
    if (copy != current)
      MarkSamplerDirty(s, copy, slot);
}

namespace {

// BS4: BuildSamplers' prefill as two batched setDescriptors calls. Leaves
// exactly the state 256 WriteSamplerSlot calls left: shadow + generation per
// slot, applied in the current copy, the other copy journalled dirty.
void PrefillSamplerSlotsLocked(VideoState &s) {
  if (!s.sampler_sets[0])
    return;
  const uint32_t current = DescriptorCopyLocked(s);
  std::vector<plume::RenderDescriptorWrite> utility(kSamplerDescriptorCount);
  std::vector<plume::RenderDescriptorWrite> draw(kSamplerDescriptorCount);
  for (uint32_t slot = 0; slot < kSamplerDescriptorCount; ++slot) {
    const plume::RenderSampler *sampler = slot == kPointClampSamplerSlot
                                              ? s.point_clamp_sampler.get()
                                              : s.linear_clamp_sampler.get();
    VideoState::SamplerSlotShadow &shadow = s.sampler_shadow[slot];
    shadow.sampler = sampler;
    shadow.generation = NextGeneration(shadow.generation);
    s.sampler_applied[current][slot] = shadow.generation;
    for (uint32_t copy = 0; copy < s.descriptor_copies; ++copy)
      if (copy != current)
        MarkSamplerDirty(s, copy, slot);
    utility[slot].descriptorIndex = slot;
    utility[slot].sampler = sampler;
    draw[slot].descriptorIndex = kDrawHeapTextureBindings * kTextureDescriptorCount + slot;
    draw[slot].sampler = sampler;
  }
  if (s.sampler_sets[current])
    s.sampler_sets[current]->setDescriptors(utility.data(), uint32_t(utility.size()));
  if (s.draw_sets[current])
    s.draw_sets[current]->setDescriptors(draw.data(), uint32_t(draw.size()));
}

// BS4: BuildNullTexture's prefill as two batched setDescriptors calls, same
// shadow/generation/journal state as the per-slot writes (including the
// utility set's 2D-null substitution log for the 3D/cube slots, which
// TextureSlotWrites still emits).
void PrefillNullTextureSlotsLocked(VideoState &s) {
  if (!s.texture_sets[0])
    return;
  const uint32_t current = DescriptorCopyLocked(s);
  std::vector<plume::RenderDescriptorWrite> utility(kTextureDescriptorCount);
  std::vector<plume::RenderDescriptorWrite> draw(size_t(kTextureDescriptorCount) *
                                                 kDrawHeapTextureBindings);
  for (uint32_t slot = 0; slot < kTextureDescriptorCount; ++slot) {
    VideoState::TextureSlotShadow &shadow = s.texture_shadow[slot];
    if (slot == kNullTexture3DSlot) {
      shadow.texture = s.null_texture_3d.get();
      shadow.view = s.null_texture_3d_view.get();
      shadow.heap = 1;
    } else if (slot == kNullTextureCubeSlot) {
      shadow.texture = s.null_texture_cube.get();
      shadow.view = s.null_texture_cube_view.get();
      shadow.heap = 2;
    } else {
      shadow.texture = s.null_texture.get();
      shadow.view = s.null_texture_view.get();
      shadow.heap = 0;
    }
    shadow.generation = NextGeneration(shadow.generation);
    if (slot == kNullTexture3DSlot || slot == kNullTextureCubeSlot)
      shadow.generation = NextGeneration(shadow.generation);  // the old overwrite's bump
    s.texture_applied[current][slot] = shadow.generation;
    for (uint32_t copy = 0; copy < s.descriptor_copies; ++copy)
      if (copy != current)
        MarkTextureDirty(s, copy, slot);
    TextureSlotWrites(s, slot, shadow, &utility[slot],
                      &draw[size_t(slot) * kDrawHeapTextureBindings]);
  }
  if (s.texture_sets[current])
    s.texture_sets[current]->setDescriptors(utility.data(), uint32_t(utility.size()));
  if (s.draw_sets[current])
    s.draw_sets[current]->setDescriptors(draw.data(), uint32_t(draw.size()));
}

} // namespace

void ReplayDescriptorJournalLocked(VideoState &s, uint32_t copy) {
  if (copy >= s.descriptor_copies)
    return;
  rtw::Scope journal_scope(rtw::kJournal);  // naming build: journal_ms in [move-root]
  // Generation comparison, not queued values: a slot freed and reallocated while journalled
  // replays its latest shadow state once.
  // Batch 6 H7: scratch vectors reused across replays (render thread, under
  // State().mutex): a streaming frame's thousands of dirty slots no longer
  // allocate three fresh vectors at the frame boundary after the fence wait.
  thread_local std::vector<plume::RenderDescriptorWrite> utility_textures;
  thread_local std::vector<plume::RenderDescriptorWrite> draw_writes;
  thread_local std::vector<plume::RenderDescriptorWrite> utility_samplers;
  utility_textures.clear();
  draw_writes.clear();
  utility_samplers.clear();
  utility_textures.reserve(s.texture_dirty[copy].size());
  draw_writes.reserve(s.texture_dirty[copy].size() * kDrawHeapTextureBindings +
                      s.sampler_dirty[copy].size());
  utility_samplers.reserve(s.sampler_dirty[copy].size());
  uint32_t texture_slots = 0;
  for (uint32_t slot : s.texture_dirty[copy]) {
    if (s.texture_shadow[slot].generation == s.texture_applied[copy][slot])
      continue;
    const size_t at = utility_textures.size();
    utility_textures.resize(at + 1);
    const size_t draw_at = draw_writes.size();
    draw_writes.resize(draw_at + kDrawHeapTextureBindings);
    TextureSlotWrites(s, slot, s.texture_shadow[slot], &utility_textures[at],
                      &draw_writes[draw_at]);
    s.texture_applied[copy][slot] = s.texture_shadow[slot].generation;
    ++texture_slots;
  }
  s.texture_dirty[copy].clear();
  std::memset(s.texture_dirty_queued[copy], 0, sizeof(s.texture_dirty_queued[copy]));

  uint32_t sampler_slots = 0;
  for (uint32_t slot : s.sampler_dirty[copy]) {
    if (s.sampler_shadow[slot].generation == s.sampler_applied[copy][slot])
      continue;
    plume::RenderDescriptorWrite utility;
    utility.descriptorIndex = slot;
    utility.sampler = s.sampler_shadow[slot].sampler;
    utility_samplers.push_back(utility);
    plume::RenderDescriptorWrite draw;
    draw.descriptorIndex = kDrawHeapTextureBindings * kTextureDescriptorCount + slot;
    draw.sampler = s.sampler_shadow[slot].sampler;
    draw_writes.push_back(draw);
    s.sampler_applied[copy][slot] = s.sampler_shadow[slot].generation;
    ++sampler_slots;
  }
  s.sampler_dirty[copy].clear();
  std::memset(s.sampler_dirty_queued[copy], 0, sizeof(s.sampler_dirty_queued[copy]));

  if (!utility_textures.empty() && s.texture_sets[copy])
    s.texture_sets[copy]->setDescriptors(utility_textures.data(),
                                         uint32_t(utility_textures.size()));
  if (!utility_samplers.empty() && s.sampler_sets[copy])
    s.sampler_sets[copy]->setDescriptors(utility_samplers.data(),
                                         uint32_t(utility_samplers.size()));
  if (!draw_writes.empty() && s.draw_sets[copy])
    s.draw_sets[copy]->setDescriptors(draw_writes.data(), uint32_t(draw_writes.size()));

  const uint64_t writes = utility_textures.size() + utility_samplers.size() + draw_writes.size();
  if (!writes)
    return;
  s.descriptor_replay_writes += writes;
  ++s.descriptor_replay_count;
  static uint32_t burst_logged = 0;
  if (s.descriptor_replay_count <= 2 || s.descriptor_replay_count % 600 == 0 ||
      (texture_slots > 4096 && burst_logged++ < 16)) {
    char line[220];
    std::snprintf(line, sizeof(line),
                  "[descriptor] journal replay copy %u: %u texture slots, %u sampler slots, "
                  "%llu writes (%llu total replay writes)",
                  copy, texture_slots, sampler_slots,
                  static_cast<unsigned long long>(writes),
                  static_cast<unsigned long long>(s.descriptor_replay_writes));
    TW2_PortLog(line);
  }
}

void BindDrawStorageLocked(VideoState &s, uint32_t binding, const plume::RenderBuffer *buffer,
                           uint64_t range) {
  if (binding < 5 || binding > 7 || !buffer)
    return;
  // Vulkan guarantees maxStorageBufferRange >= 128 MiB; plume does not expose the device's.
  // Batch 6 H5: the cap was silent - zero-copy binding 6 (the 512 MiB guest
  // mapping) and a raised memexport slot limit both lose stores past it. Log
  // it (capped, with the cumulative count) instead of losing them quietly.
  if (range > (128ull << 20)) {
    const uint64_t capped = ++s.ssbo_range_capped;
    if (capped <= 8 || capped % 600 == 0) {
      char line[220];
      std::snprintf(line, sizeof(line),
                    "[ssbo] binding %u range %llu capped at 128 MiB: stores past the cap are "
                    "lost (%llu capped binds so far)",
                    binding, static_cast<unsigned long long>(range),
                    static_cast<unsigned long long>(capped));
      TW2_PortLog(line);
    }
  }
  range = std::min<uint64_t>(range ? range : 4096, 128ull << 20);
  const uint32_t copy = DescriptorCopyLocked(s);
  const uint32_t index = binding - 5;
  // BS3: pointer+range identity, same discipline as the slot early-outs.
  // Safe today because the bound buffers are slot-owned and retired through
  // DrainSlot, and a grow changes the range; a same-size destroy/realloc at
  // the same address under a live binding would need an explicit rebind.
  if (s.draw_ssbo_buffer[copy][index] == buffer && s.draw_ssbo_range[copy][index] == range)
    return;
  const uint32_t earlier = binding == 5 ? s.frame_fetch_draws : s.frame_export_draws;
  if (earlier && binding != 7) {
    // Batch 6 H8: cumulative counter; the log no longer goes silent for the
    // rest of a long session after 16 lines.
    const uint64_t changes = ++s.ssbo_identity_changes;
    if (changes <= 16 || changes % 600 == 0) {
      char line[240];
      std::snprintf(line, sizeof(line),
                    "[ssbo] identity change binding %u mid-frame after %u fetch/export draws "
                    "(buffer %p range %llu, %llu identity changes so far)",
                    binding, earlier, static_cast<const void *>(buffer),
                    static_cast<unsigned long long>(range),
                    static_cast<unsigned long long>(changes));
      TW2_PortLog(line);
    }
  }
  if (plume::RenderDescriptorSet *set = DrawSetLocked(s))
    set->setBuffer(kDrawHeapTextureBindings * kTextureDescriptorCount +
                       kSamplerDescriptorCount + index,
                   buffer, range);
  s.draw_descriptor_dirty = true;  // rebind-after-write (video.h)
  ++s.descriptor_slot_writes;
  s.draw_ssbo_buffer[copy][index] = buffer;
  s.draw_ssbo_range[copy][index] = range;
}

void SyncAllDescriptorSetsLocked(VideoState &s) {
  for (uint32_t copy = 0; copy < s.descriptor_copies; ++copy)
    ReplayDescriptorJournalLocked(s, copy);
  if (s.descriptor_copies > 1) {
    char line[160];
    std::snprintf(line, sizeof(line),
                  "device: descriptor journal synced to all copies (%llu replay writes)",
                  static_cast<unsigned long long>(s.descriptor_replay_writes));
    TW2_PortLog(line);
  }
}

namespace detail {

std::unique_ptr<plume::RenderDescriptorSet> CreateStreamConvertSet(VideoState &s) {
  return StreamConvertSetBuilder().create(s.device.get());
}

std::unique_ptr<plume::RenderDescriptorSet> CreateTargetReadbackSet(VideoState &s) {
  return TargetReadbackSetBuilder().create(s.device.get());
}

} // namespace detail

namespace detail {

bool BuildSwapChainTargets(VideoState &s) {
  s.swap_framebuffers.clear();
  s.present_semaphores.clear();
  const uint32_t count = s.swap_chain->getTextureCount();
  for (uint32_t i = 0; i < count; ++i) {
    const plume::RenderTexture *texture = s.swap_chain->getTexture(i);
    plume::RenderFramebufferDesc desc(&texture, 1);
    auto framebuffer = s.device->createFramebuffer(desc);
    if (!framebuffer) {
      RGPU_ERROR("Swapchain framebuffer {} creation failed", i);
      s.swap_framebuffers.clear();
      return false;
    }
    s.swap_framebuffers.push_back(std::move(framebuffer));
    // BT2 (audit BT rank 8): checked like the framebuffer above. A null
    // present semaphore reached the submit's signal list and plume's
    // present() deref unchecked.
    auto semaphore = s.device->createCommandSemaphore();
    if (!semaphore) {
      RGPU_ERROR("Swapchain present semaphore {} creation failed", i);
      s.swap_framebuffers.clear();
      s.present_semaphores.clear();
      return false;
    }
    s.present_semaphores.push_back(std::move(semaphore));
  }
  return count != 0;
}

void DrainSlot(VideoState &s, uint32_t slot) {
  // Batch 6 H6: null/poison the freed slots BEFORE destroying anything retired
  // (shadow + current copy correct first), and with per-frame copies hold the
  // retired views/textures one extra slot cycle: the other copy still
  // descriptors them until its replay, so they are destroyed at the other
  // slot's next drain, after that replay overwrote the descriptor. With one
  // copy the old immediate destruction stands.
  for (uint32_t index : s.retired_texture_slots[slot]) {
    if (index >= kFirstDynamicTextureSlot && index < kTextureDescriptorCount) {
      // tw2de: tw2de_renut_diag_poison_slots points it at magenta instead.
      const bool poison = s.poison_texture != nullptr;
      WriteTextureSlot(s, index, poison ? s.poison_texture.get() : s.null_texture.get(),
                       poison ? s.poison_texture_view.get() : s.null_texture_view.get());
      if (s.texture_slot_used[index]) {
        if (s.texture_slots_in_use)
          --s.texture_slots_in_use;
        s.texture_slot_used[index] = false;
        // work736: reusable only now, after the null write above. The
        // was-used guard keeps a double-retired slot off the free list
        // twice, which would hand one slot to two textures.
        s.texture_slot_free.push_back(index);
      }
    }
  }
  s.retired_texture_slots[slot].clear();
  s.retired_framebuffers[slot].clear();
  s.retired_buffers[slot].clear();
  s.retired_sets[slot].clear();
  if (s.descriptor_copies > 1) {
    const uint32_t other = (slot + 1) % kFramesInFlight;
    s.deferred_retired_views[other].clear();
    s.deferred_retired_textures[other].clear();
    for (auto &view : s.retired_views[slot])
      s.deferred_retired_views[slot].push_back(std::move(view));
    for (auto &texture : s.retired_textures[slot])
      s.deferred_retired_textures[slot].push_back(std::move(texture));
    s.retired_views[slot].clear();
    s.retired_textures[slot].clear();
  } else {
    s.retired_views[slot].clear();
    s.retired_textures[slot].clear();
  }
  ReleaseCacheCopiesLocked(slot);
  s.exported_streams_used[slot] = 0;
  s.gpu_fetch_data_used[slot] = 0;
  // tw2de (2026-12-23, real SSBO): the fetch window starts empty for the slot's next frame;
  // last frame's use sizes a slot-start grow before its first fetch draw. A
  // second drain of the same slot (WaitAllSubmitted then SubmitAndAdvance)
  // must not overwrite the sizing with the already-reset 0 (batch 6).
  if (s.fetch_window_used[slot])
    s.fetch_window_last_used[slot] = s.fetch_window_used[slot];
  s.fetch_window_used[slot] = 0;
  ++s.fetch_window_epoch[slot];  // batch 6 H3: deduped regions die with the cycle
  s.memexport_scratch_used[slot] = 0;
  s.uploads[slot].Reset();
}

// ---------------------------------------------------------------------------
// tw2de (2026-10-19): the ring cleaner (render-thread proposal 23) and the kick submits (input latency)
// ---------------------------------------------------------------------------
// The upload ring is CPU-cached memory: what the CPU wrote is cleaned to memory before the GPU reads it
// (UploadRing::Publish at a submit). At each kick, once the kick's fills are written, the ranges written since the last
// hand-off go to a thread on the background core (a clean by address reaches the line in any core's cache); a submit
// waits for the ranges its lists use, and takes over any the thread has not started (so a busy background core never
// holds the render thread up). Nothing writes a range after it is handed off: the ring only grows, and the fills of a
// kick are written before its hand-off.
// The kick submits: the list recorded up to a kick ends there (once it holds PieceDraws draws, at most kKickLists
// times a frame) and goes to the GPU at the next kick (its ranges are cleaned by then, on the cleaner's core), or at the
// present, before the frame's last list; the GPU runs the commands in the order they were recorded either way.
// tw2de (2026-11-05, progressive submit): the piece was 200 draws, at most 3 a frame; a gameplay frame has ~195
// (up to ~400), so a frame almost never split and the GPU started it only at the present (tw2de_diag_vsync_timing:
// submit -> GPU done 17-18 of its 19 ms; a late Swap or a render-thread spike then missed the refresh). Now about a
// quarter of the previous frame's draws (40 at least): ~4 pieces a frame, the GPU working on the frame while the game
// and the render thread still make the rest. The clean of a piece's memory stays on the cleaner's core (the piece goes
// out at the next kick, as before); a submit is a hand-over of a recorded list.
namespace {

constexpr uint32_t kPiecesAFrame = 4;
constexpr uint32_t kPieceMinDraws = 40;
uint32_t PieceDraws(const VideoState &s) {
  return std::max(kPieceMinDraws, s.last_frame_draws / kPiecesAFrame);
}

uint64_t SteadyNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

class RingCleaner {
public:
  // The ranges, cleaned in order; the ticket that Wait takes for them.
  uint64_t Enqueue(std::vector<UploadRing::Range> &&ranges) {
    if (ranges.empty())
      return 0;
    std::lock_guard lock(mutex_);
    Start();
    for (const UploadRing::Range &r : ranges)
      queue_.push_back({r, ++last_ticket_});
    const uint64_t ticket = last_ticket_;
    cv_.notify_one();
    return ticket;
  }

  // Every range up to 'ticket' (all of them for UINT64_MAX) is clean: those not started are cleaned here, and one the
  // thread is cleaning is waited for. (Tickets are in order: a range up to 'ticket' is queued, being cleaned, or done.)
  void Wait(uint64_t ticket) {
    std::unique_lock lock(mutex_);
    if (ticket == UINT64_MAX)
      ticket = last_ticket_;
    for (;;) {
      while (!queue_.empty() && queue_.front().ticket <= ticket) {
        const Job job = queue_.front();
        queue_.pop_front();
        lock.unlock();
        Clean(job.range);
        tw2de::renut_gpu::CountKickSubmit(2);
        lock.lock();
      }
      if (working_ == 0 || working_ > ticket)
        return;
      render_thread::WaitScope wait;
      done_cv_.wait(lock, [&] { return working_ == 0 || working_ > ticket; });
    }
  }

private:
  struct Job {
    UploadRing::Range range;
    uint64_t ticket;
  };

  static void Clean(const UploadRing::Range &r) {
    const plume::RenderRange range(r.begin, r.end);
    r.buffer->unmap(0, &range);  // plume: cleans the range of a persistently mapped buffer
  }

  void Start() {
    if (started_)
      return;
    started_ = true;
    tw2de::renut_gpu::StartLongLivedThread(
        [] { Instance().Run(); }, 64 * 1024);
  }

  void Run() {
    tw2de::renut_gpu::OnBackgroundThreadStart("ring cleaner");
    std::unique_lock lock(mutex_);
    for (;;) {
      cv_.wait(lock, [this] { return !queue_.empty(); });
      const Job job = queue_.front();
      queue_.pop_front();
      working_ = job.ticket;
      lock.unlock();
      Clean(job.range);
      tw2de::renut_gpu::CountKickSubmit(1);
      lock.lock();
      working_ = 0;
      done_cv_.notify_all();
    }
  }

public:
  static RingCleaner &Instance() {
    static RingCleaner cleaner;
    return cleaner;
  }

private:
  std::mutex mutex_;
  std::condition_variable cv_, done_cv_;
  std::deque<Job> queue_;
  uint64_t last_ticket_ = 0, working_ = 0;  // working_: the ticket of the range being cleaned, 0 for none
  bool started_ = false;
};

bool UseRingCleaner() {
  return IsDeko3D() && tw2de::renut_gpu::RingCleanerOn();
}

// Every range written so far is clean (handed to the cleaner and waited for, the rest by Publish).
void PublishAll(VideoState &s, uint32_t slot) {
  if (UseRingCleaner()) {
    std::vector<UploadRing::Range> ranges;
    s.uploads[slot].HandOff(ranges);
    RingCleaner::Instance().Enqueue(std::move(ranges));
    RingCleaner::Instance().Wait(UINT64_MAX);
  }
  s.uploads[slot].Publish();
}

plume::RenderCommandList *SlotList(VideoState &s, uint32_t slot) {
  return s.slot_list[slot] ? s.slot_list[slot] : s.command_lists[slot].get();
}

} // namespace

namespace {

std::atomic<double> g_last_gpu_wall_ms{-1.0};  // naming build ([move-root])

// After the slot's fence has been waited: its frame's GPU time, the sum of its
// lists' spans (so the gaps where the GPU waited on the CPU are left out).
void CollectGpuTime(VideoState &s, uint32_t slot) {
  const uint32_t lists = s.timed_lists[slot];
  s.timed_lists[slot] = 0;
  plume::RenderQueryPool *pool = s.timestamps[slot].get();
  if (!pool || !lists)
    return;
  pool->queryResults();
  const uint64_t *ns = pool->getResults();
  uint64_t total = 0;
  for (uint32_t i = 0; i < lists; ++i) {
    if (ns[2 * i + 1] > ns[2 * i])
      total += ns[2 * i + 1] - ns[2 * i];
  }
  g_last_gpu_wall_ms.store(double(total) / 1e6, std::memory_order_relaxed);  // naming build
  // Mandate 1231c perf (scene-504 engagement proof, rides the kick-gate /
  // counters / drain-spin fixes): only while a scene-size flag is present,
  // one line per 120 collected frames with the GPU wall average and the
  // target-build counts by size class. 960x504 builds > 0 with 1280x672
  // flat = the guest followed the flag; the reverse = it did not, whatever
  // the [scene]/[scene-size] hook lines said. No flag: one latched branch.
  {
    static const char *scene_flag = []() -> const char * {
      if (TW2_FlagFilePresent("tw2-no-scene-scale.txt"))
        return nullptr;
      if (TW2_FlagFilePresent("tw2-scene-504.txt"))
        return "tw2-scene-504.txt";
      if (TW2_FlagFilePresent("tw2-scene-720.txt"))
        return "tw2-scene-720.txt";
      if (TW2_FlagFilePresent("tw2-scene-900.txt"))
        return "tw2-scene-900.txt";
      if (TW2_FlagFilePresent("tw2-scene-1080.txt"))
        return "tw2-scene-1080.txt";
      return nullptr;
    }();
    if (scene_flag) {
      static uint64_t frames = 0;
      static double gpu_ms_sum = 0.0;
      gpu_ms_sum += double(total) / 1e6;
      if (++frames % 120 == 0) {
        uint64_t builds[3];
        SceneTargetBuildCounts(builds);
        char line[256];
        std::snprintf(line, sizeof(line),
                      "[scene-proof] %s frames %llu gpu_wall_avg %.1f ms target builds "
                      "1280x672 %llu 960x504 %llu other>=960w %llu",
                      scene_flag, (unsigned long long)frames, gpu_ms_sum / 120.0,
                      (unsigned long long)builds[0], (unsigned long long)builds[1],
                      (unsigned long long)builds[2]);
        TW2_PortLog(line);
        gpu_ms_sum = 0.0;
      }
    }
  }
  frame_stats::OnGpuFrame(double(total) / 1e6);
  DrsOnGpuFrame(double(total) / 1e6);  // tw2de (2026-11-07, dynamic resolution)
}

} // namespace

void BeginListTiming(VideoState &s) {
  gpu_profile::BeginList(s);
  s.timing_open = false;
  plume::RenderQueryPool *pool = s.timestamps[s.frame].get();
  uint32_t &lists = s.timed_lists[s.frame];
  if (!pool || lists >= VideoState::kTimedLists)
    return;
  // Vulkan queries are reset before they are written again, outside any
  // render pass: at the frame's first list, all of them.
  if (lists == 0)
    s.command_list->resetQueryPool(pool, 0, 2 * VideoState::kTimedLists);
  s.command_list->writeTimestamp(pool, 2 * lists);
  s.timing_open = true;
}

void EndListTiming(VideoState &s, bool last_in_frame) {
  gpu_profile::EndList(s, last_in_frame);
  plume::RenderQueryPool *pool = s.timestamps[s.frame].get();
  if (!pool || !s.timing_open)
    return;
  uint32_t &lists = s.timed_lists[s.frame];
  s.command_list->writeTimestamp(pool, 2 * lists + 1);
  ++lists;
  s.timing_open = false;
  // Vulkan returns no results while any query of the pool is unwritten.
  if (last_in_frame && IsVulkan()) {
    for (uint32_t i = 2 * lists; i < 2 * VideoState::kTimedLists; ++i)
      s.command_list->writeTimestamp(pool, i);
  }
}

// tw2de (2026-10-20, input latency, tw2de_deko3d_latency_trim). Where the GPU is the limit, the render thread used to
// finish recording a frame long before the GPU could start it (the frame waited in the queue behind the one the GPU
// was running: about the GPU's frame time less the recording time, 30 ms and more in the heaviest scenes), and the game
// thread, released by the render thread, read its controller that much earlier than it needed to. With the key on,
// each kick submission signals a fence, and after a frame is submitted and presented the render thread waits until
// the GPU has finished all but the frame's last part (its last kick list): the next frame is recorded, and the game
// thread released, only then, while the GPU still has that last part to run. If the GPU then finishes the frame before
// the next frame sends it any work (it would sit idle), holding back stops for kTrimBackoffFrames frames.
namespace {
#if defined(PLUME_DEKO3D)
struct LatencyTrim {
  std::unique_ptr<plume::RenderCommandFence> kick_fences[kFramesInFlight][VideoState::kKickLists];
  uint32_t kick_submits[kFramesInFlight] = {};  // fenced kick submissions of the slot's frame
  plume::Deko3DFenceCopy last_kick[kFramesInFlight];  // the last of them
  plume::Deko3DFenceCopy frame_end[kFramesInFlight];  // the slot's frame's final submission
  bool sent[kFramesInFlight] = {};  // the slot's frame has sent the GPU work
  bool held_back = false;           // the frame before the open one was held back
  uint32_t backoff = 0;
  // The 10 s report's (read by the game thread without the lock).
  std::atomic<uint64_t> frames{0}, held{0}, held_us{0}, starved{0};
};
LatencyTrim g_trim;
constexpr uint32_t kTrimBackoffFrames = 60;
#endif
uint64_t g_presenting_swap = 0;                    // the guest Swap the frame being presented ends
uint64_t g_slot_swap[kFramesInFlight] = {};        // the guest Swap each slot's frame ends (0: none)
bool g_gpu_done_noted[kFramesInFlight] = {true, true};
}  // namespace

// ---------------------------------------------------------------------------
// Build 625: utility pipeline registry (see video_internal.h). Two workers
// compile the lazy utility pipelines; the render thread only ever looks a
// key up. A compile that never returns costs that utility's fallback path
// (byte-copy resolve / live scan-out / skipped carry, mips or sample), never
// the frame. The registry and its pipelines are leaked, like the rest of the
// device state at shutdown (BeginShutdown), so a worker finishing late
// publishes into live memory and nothing is destroyed under it.
namespace {

struct UtilityEntry {
  enum class State { Pending, Ready, Failed, Taken };
  State state = State::Pending;
  std::unique_ptr<plume::RenderPipeline> pipeline;  // Ready only
};

struct UtilityJob {
  uint64_t key = 0;
  uint64_t generation = 0;
  plume::RenderDevice *device = nullptr;
  bool compute = false;
  bool demand = false;  // first use waiting on it (prewarm is not)
  plume::RenderGraphicsPipelineDesc graphics;
  plume::RenderComputePipelineDesc compute_desc;
  const char *name = "";
};

struct UtilityRegistry {
  std::mutex mutex;
  std::condition_variable work;
  std::unordered_map<uint64_t, UtilityEntry> entries;
  std::deque<UtilityJob> queue;
  plume::RenderDevice *device = nullptr;
  uint64_t generation = 0;
  bool workers_started = false;
  bool workers_failed = false;  // thread creation failed: stay synchronous
  uint64_t queued = 0, ready = 0, failed = 0, pending_returns = 0;
};

UtilityRegistry &UtilityReg() {
  static UtilityRegistry *reg = new UtilityRegistry();
  return *reg;
}

// Read once, as pipeline.cpp reads the same escape for generic pipelines.
// First called from PrewarmUtilityPipelinesLocked inside CreateHostDevice,
// after the backend is chosen.
bool UtilityAsyncOn() {
  static const bool on = IsVulkan() && !TW2_FlagFilePresent("tw2-sync-pipelines.txt");
  return on;
}

void UtilityLog(const char *what, const char *name, uint64_t key, uint64_t a, uint64_t b) {
  char line[224];
  std::snprintf(line, sizeof(line), "[utility-pipeline] %s %s key %016llX (%llu queued, %llu pending returns)",
                what, name, static_cast<unsigned long long>(key), static_cast<unsigned long long>(a),
                static_cast<unsigned long long>(b));
  TW2_PortLog(line);
}

// A new device (abandon + recreate) invalidates every entry: the pipelines
// and the layout/shader pointers in queued descs belong to the old device.
// Old pipelines are leaked, not destroyed -- the old device may have faulted
// (AbandonDevice leaks it for the same reason). Caller holds reg.mutex.
void UtilityBindDeviceLocked(UtilityRegistry &reg, plume::RenderDevice *device) {
  if (reg.device == device)
    return;
  for (auto &kv : reg.entries)
    (void)kv.second.pipeline.release();
  reg.entries.clear();
  reg.queue.clear();
  ++reg.generation;  // in-flight results for the old device are discarded
  reg.device = device;
}

void UtilityWorker() {
  // Mandate 1231 movement lane: these two workers floated at normal
  // priority since 625 and could take big cores from render/guest at
  // entry, while the prebuild workers (the ones entry actually waits
  // on) were pinned little. Swap the claim: utility compiles have a
  // fallback path and a prewarm at device creation, so they go to the
  // little cores demoted; the prebuild workers get the big tier.
  // Escape tw2-utility-workers-float.txt restores floating.
  {
    static const bool float_workers = TW2_FlagFilePresent("tw2-utility-workers-float.txt");
    if (!float_workers)
      tw2de::renut_gpu::PinCurrentThreadAndroid("utility pipeline worker", 0, 5);
  }
  UtilityRegistry &reg = UtilityReg();
  for (;;) {
    UtilityJob job;
    {
      std::unique_lock lock(reg.mutex);
      reg.work.wait(lock, [&reg] { return !reg.queue.empty(); });
      job = std::move(reg.queue.front());
      reg.queue.pop_front();
    }
    // No State().mutex here: holding it across a compile would park the
    // render thread exactly as the synchronous path did. The desc's layout
    // and shaders are VideoState-owned and outlive the job (leaked at
    // shutdown); pipeline creation on worker threads is the build 623
    // prebuild shape, and plume's pipeline-cache lock (622) covers the saver.
    const auto started = std::chrono::steady_clock::now();
    std::unique_ptr<plume::RenderPipeline> pipeline =
        job.compute ? job.device->createComputePipeline(job.compute_desc)
                    : job.device->createGraphicsPipeline(job.graphics);
    const bool ok = job.compute ? ComputePipelineCreated(pipeline.get())
                                : GraphicsPipelineCreated(pipeline.get());
    if (ok && job.name && job.name[0])
      pipeline->setName(job.name);
    const uint64_t ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - started)
                                     .count());
    bool publish = false, failed = false;
    uint64_t queued = 0, pending_returns = 0;
    {
      std::lock_guard lock(reg.mutex);
      queued = reg.queued;
      pending_returns = reg.pending_returns;
      if (job.generation == reg.generation && job.device == reg.device) {
        auto it = reg.entries.find(job.key);
        if (it != reg.entries.end() && it->second.state == UtilityEntry::State::Pending) {
          publish = true;
          failed = !ok;
          it->second.state = ok ? UtilityEntry::State::Ready : UtilityEntry::State::Failed;
          if (ok) {
            it->second.pipeline = std::move(pipeline);
            ++reg.ready;
          } else {
            ++reg.failed;
          }
        }
      }
    }
    // A failed/discarded pipeline object is destroyed here, on the worker:
    // its vk handle is null (that is why it failed) or the device is gone.
    pipeline.reset();
    if (publish) {
      char line[224];
      std::snprintf(line, sizeof(line),
                    "[utility-pipeline] %s %s key %016llX in %llu ms (%llu queued, %llu pending returns)",
                    failed ? "FAILED" : "ready", job.name, static_cast<unsigned long long>(job.key),
                    static_cast<unsigned long long>(ms), static_cast<unsigned long long>(queued),
                    static_cast<unsigned long long>(pending_returns));
      TW2_PortLog(line);
    }
  }
}

// Caller holds reg.mutex. False: no worker could be started; the caller
// creates synchronously, as before this slice.
bool UtilityStartWorkersLocked(UtilityRegistry &reg) {
  if (reg.workers_started)
    return true;
  if (reg.workers_failed)
    return false;
  uint32_t started = 0;
  for (uint32_t i = 0; i < 2; ++i) {
    try {
      std::thread(UtilityWorker).detach();
      ++started;
    } catch (...) {
      // The v51 lesson (CreateHostDevice): a std::thread start can throw;
      // report it and stay synchronous rather than terminate.
      TW2_PortLog("[utility-pipeline] worker thread start FAILED; utility pipelines stay synchronous");
      break;
    }
  }
  reg.workers_started = started > 0;
  reg.workers_failed = started == 0;
  return reg.workers_started;
}

// The one lookup/queue/create path. 'take' moves a ready pipeline into
// '*taken' (compute users that own theirs in VideoState); otherwise the
// registry keeps it and '*borrowed' points at it. Caller holds
// State().mutex (the Locked contract); reg.mutex is taken inside, never the
// other way round, and never held across a compile except on the
// synchronous path, which is the pre-625 behaviour whole.
UtilityPipelineResult UtilityPipelineCoreLocked(VideoState &s, uint64_t key, bool compute,
                                                const plume::RenderGraphicsPipelineDesc *graphics,
                                                const plume::RenderComputePipelineDesc *compute_desc,
                                                const char *name, bool demand, bool take,
                                                plume::RenderPipeline **borrowed,
                                                std::unique_ptr<plume::RenderPipeline> *taken) {
  UtilityRegistry &reg = UtilityReg();
  // A desc pointing at caller-stack arrays cannot outlive the call on a
  // worker; no utility desc sets them, and one that ever does stays sync.
  const bool stack_pointers =
      compute ? (compute_desc->specConstants != nullptr)
              : (graphics->inputSlots != nullptr || graphics->inputElements != nullptr ||
                 graphics->specConstants != nullptr);
  std::unique_lock lock(reg.mutex);
  UtilityBindDeviceLocked(reg, s.device.get());
  auto it = reg.entries.find(key);
  if (it != reg.entries.end()) {
    if (it->second.state == UtilityEntry::State::Ready) {
      if (take) {
        *taken = std::move(it->second.pipeline);
        it->second.state = UtilityEntry::State::Taken;
      } else {
        *borrowed = it->second.pipeline.get();
      }
      return UtilityPipelineResult::Ready;
    }
    if (it->second.state == UtilityEntry::State::Failed ||
        it->second.state == UtilityEntry::State::Taken)
      return UtilityPipelineResult::Failed;  // cached, as the old null entries were
    // Pending: a demand use promotes a queued prewarm job to the front.
    if (demand) {
      for (auto q = reg.queue.begin(); q != reg.queue.end(); ++q) {
        if (q->key == key && !q->demand) {
          q->demand = true;
          UtilityJob job = std::move(*q);
          reg.queue.erase(q);
          reg.queue.push_front(std::move(job));
          break;
        }
      }
    }
    ++reg.pending_returns;
    if (reg.pending_returns <= 8 || reg.pending_returns % 256 == 0)
      UtilityLog("pending, fallback this frame:", name, key, reg.queued, reg.pending_returns);
    return UtilityPipelineResult::Pending;
  }
  if (!s.device)
    return UtilityPipelineResult::Failed;
  if (!UtilityAsyncOn() || stack_pointers || !UtilityStartWorkersLocked(reg)) {
    // Synchronous: the pre-625 path, on this thread under State().mutex.
    lock.unlock();
    std::unique_ptr<plume::RenderPipeline> pipeline =
        compute ? s.device->createComputePipeline(*compute_desc)
                : s.device->createGraphicsPipeline(*graphics);
    const bool ok = compute ? ComputePipelineCreated(pipeline.get())
                            : GraphicsPipelineCreated(pipeline.get());
    if (ok && name && name[0])
      pipeline->setName(name);
    lock.lock();
    UtilityBindDeviceLocked(reg, s.device.get());
    UtilityEntry &entry = reg.entries[key];
    if (!ok) {
      entry.state = UtilityEntry::State::Failed;
      ++reg.failed;
      UtilityLog("FAILED (synchronous)", name, key, reg.queued, reg.pending_returns);
      return UtilityPipelineResult::Failed;
    }
    ++reg.ready;
    if (take) {
      entry.state = UtilityEntry::State::Taken;
      *taken = std::move(pipeline);
    } else {
      entry.state = UtilityEntry::State::Ready;
      entry.pipeline = std::move(pipeline);
      *borrowed = entry.pipeline.get();
    }
    return UtilityPipelineResult::Ready;
  }
  if (s.shutting_down.load(std::memory_order_acquire))
    return UtilityPipelineResult::Failed;  // no new compiles while shutting down
  UtilityJob job;
  job.key = key;
  job.generation = reg.generation;
  job.device = s.device.get();
  job.compute = compute;
  job.demand = demand;
  if (compute)
    job.compute_desc = *compute_desc;
  else
    job.graphics = *graphics;
  job.name = name;
  reg.entries[key].state = UtilityEntry::State::Pending;
  if (demand)
    reg.queue.push_front(std::move(job));
  else
    reg.queue.push_back(std::move(job));
  ++reg.queued;
  if (reg.queued <= 16 || reg.queued % 256 == 0)
    UtilityLog(demand ? "queued on first use:" : "prewarm queued:", name, key, reg.queued,
               reg.pending_returns);
  lock.unlock();
  reg.work.notify_all();
  return UtilityPipelineResult::Pending;
}

}  // namespace

plume::RenderPipeline *UtilityGraphicsPipelineLocked(VideoState &s, uint64_t key,
                                                     const plume::RenderGraphicsPipelineDesc &desc,
                                                     const char *name,
                                                     UtilityPipelineResult *result) {
  plume::RenderPipeline *borrowed = nullptr;
  const UtilityPipelineResult r =
      UtilityPipelineCoreLocked(s, key, false, &desc, nullptr, name, true, false, &borrowed, nullptr);
  if (result)
    *result = r;
  return r == UtilityPipelineResult::Ready ? borrowed : nullptr;
}

plume::RenderPipeline *UtilityPipelinePeekLocked(VideoState &s, uint64_t key) {
  UtilityRegistry &reg = UtilityReg();
  std::lock_guard lock(reg.mutex);
  UtilityBindDeviceLocked(reg, s.device.get());
  auto it = reg.entries.find(key);
  if (it == reg.entries.end() || it->second.state != UtilityEntry::State::Ready)
    return nullptr;
  return it->second.pipeline.get();
}

UtilityPipelineResult UtilityComputePipelineLocked(VideoState &s, uint64_t key,
                                                   const plume::RenderComputePipelineDesc &desc,
                                                   const char *name,
                                                   std::unique_ptr<plume::RenderPipeline> &out) {
  if (out)
    return UtilityPipelineResult::Ready;
  return UtilityPipelineCoreLocked(s, key, true, nullptr, &desc, name, true, true, nullptr, &out);
}

void StopUtilityPipelines() {
  UtilityRegistry &reg = UtilityReg();
  std::lock_guard lock(reg.mutex);
  reg.queue.clear();
  ++reg.generation;  // in-flight compiles publish nowhere; never waited on
  for (auto &kv : reg.entries) {
    if (kv.second.state == UtilityEntry::State::Pending)
      kv.second.state = UtilityEntry::State::Failed;
  }
}

void PrewarmUtilityPipelinesLocked(VideoState &s) {
  if (!UtilityAsyncOn() || !s.device || !s.utility_layout || !s.present_vs)
    return;
  if (TW2_FlagFilePresent("tw2-no-utility-prewarm.txt")) {
    TW2_PortLog("[utility-pipeline] prewarm off (tw2-no-utility-prewarm.txt); demand-async stays on");
    return;
  }
  // The formats the convicted chains use: fmt26's RGBA16F resolve chain,
  // RGBA8/BGRA8 front-buffer copies. Anything else queues on first use and
  // takes its fallback for a frame or two; prewarming every drawable format
  // would spend boot compiles competing with the generic prebuild workers.
  struct Prewarm {
    uint64_t kind;
    plume::RenderFormat format;
    plume::RenderShader *ps;
    const char *name;
  };
  const Prewarm jobs[] = {
      {kUtilityResolveExp, plume::RenderFormat::R16G16B16A16_FLOAT, s.resolve_exp_ps.get(),
       "renut resolve exp-bias"},
      {kUtilityResolveCopy, plume::RenderFormat::R16G16B16A16_FLOAT, s.resolve_copy_ps.get(),
       "renut resolve copy"},
      {kUtilityResolveCopy, plume::RenderFormat::R8G8B8A8_UNORM, s.resolve_copy_ps.get(),
       "renut resolve copy"},
      {kUtilityResolveCopy, plume::RenderFormat::B8G8R8A8_UNORM, s.resolve_copy_ps.get(),
       "renut resolve copy"},
      {kUtilityMip, plume::RenderFormat::R16G16B16A16_FLOAT, s.texture_mip_ps.get(),
       "renut texture mip"},
      {kUtilityMip, plume::RenderFormat::R8G8B8A8_UNORM, s.texture_mip_ps.get(), "renut texture mip"},
      {kUtilityEdramCarry, plume::RenderFormat::R16G16B16A16_FLOAT, s.present_ps.get(),
       "renut edram carry"},
      {kUtilityEdramCarry, plume::RenderFormat::R8G8B8A8_UNORM, s.present_ps.get(),
       "renut edram carry"},
  };
  uint32_t queued = 0;
  for (const Prewarm &job : jobs) {
    if (!job.ps)
      continue;
    plume::RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = s.utility_layout.get();
    desc.vertexShader = s.present_vs.get();
    desc.pixelShader = job.ps;
    desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = plume::RenderCullMode::NONE;
    desc.renderTargetCount = 1;
    desc.renderTargetFormat[0] = job.format;
    desc.renderTargetBlend[0] = plume::RenderBlendDesc::Copy();
    desc.depthTargetFormat = plume::RenderFormat::UNKNOWN;
    // EDRAM carry keys carry the sample count above the format (draw.cpp).
    const uint64_t sub = uint64_t(job.format) |
                         (job.kind == kUtilityEdramCarry
                              ? uint64_t(uint32_t(plume::RenderSampleCount::COUNT_1)) << 32
                              : 0);
    plume::RenderPipeline *borrowed = nullptr;
    if (UtilityPipelineCoreLocked(s, UtilityPipelineKey(job.kind, sub), false, &desc, nullptr,
                                  job.name, false, false, &borrowed, nullptr) ==
        UtilityPipelineResult::Pending)
      ++queued;
  }
  // Build 624 (F9): frame-content measurement is OFF by default
  // (present.cpp); only prewarm its compute pipelines when the run opted
  // in, so a normal gameplay build spends no compiles on measurement.
  // Build 626: the AO/exposure/shadow content sample rides the same
  // pipelines default-on, so prewarm for it too (same escapes), keeping
  // the first sample's compile on the utility workers, not the render
  // thread in gameplay.
  if ((TW2_FlagFilePresent("tw2-frame-content.txt") ||
       !TW2_FlagFilePresent("tw2-no-ao-content.txt")) &&
      !TW2_FlagFilePresent("tw2-no-frame-content.txt"))
    (void)EnsureFrameContentLocked(s);
  char line[192];
  std::snprintf(line, sizeof(line),
                "[utility-pipeline] prewarm queued %u utility pipelines on workers "
                "(escape tw2-sync-pipelines.txt, prewarm-only tw2-no-utility-prewarm.txt)",
                queued);
  TW2_PortLog(line);
}

// tw2de (2026-12-08): the optional target readback pipeline is built here on first use (draw.cpp), not during device
// creation, where its compute pipeline faulted the driver's shader compiler and took the renderer down.
void EnsureTargetReadbackPipeline(VideoState &s) { BuildTargetReadbackPipeline(s); }

// Frame-content measurement init: layout set0 texture heap / set1 sampler
// heap / set2 SSBO, push 48 B compute. All-or-nothing, tried once, Vulkan
// only. Buffers are READBACK heap (host-visible) with storage flag so the
// compute shader writes them and harvest maps them after the fence wait -
// no copy, no extra submit/wait.
bool EnsureFrameContentLocked(VideoState &s) {
  if (s.frame_content_ready)
    return true;
  if (s.frame_content_init_tried && !s.frame_content_stage1)
    return false;  // terminal failure, as the old tried-once latch
#if defined(TW2_FRAME_CONTENT_SPIRV)
  if (!IsVulkan() || !s.device)
    return false;
  // Build 625: stage 1 (layout + shader modules) runs once, on whichever
  // thread asks first -- device init via the utility prewarm, normally --
  // and the two compute pipelines compile on a utility worker. Until they
  // land this returns false and the sample is skipped; measurement only, so
  // nothing guest-visible waits. Synchronous escape: the registry creates
  // on this thread and the whole init completes in one call, as before.
  plume::RenderDescriptorSetBuilder buffers;
  buffers.begin();
  buffers.addReadWriteByteAddressBuffer(0, 1);
  buffers.end();
  if (!s.frame_content_stage1) {
    plume::RenderDescriptorSetBuilder textures, samplers;
    textures.begin();
    textures.addTexture(0, kTextureDescriptorCount);
    textures.end(true, kTextureDescriptorCount);
    samplers.begin();
    samplers.addSampler(0, kSamplerDescriptorCount);
    samplers.end(true, kSamplerDescriptorCount);
    plume::RenderPipelineLayoutBuilder layout;
    layout.begin(false, false);
    layout.addDescriptorSet(textures);
    layout.addDescriptorSet(samplers);
    layout.addDescriptorSet(buffers);
    layout.addPushConstant(0, 0, sizeof(frame_content::Push),
                           plume::RenderShaderStageFlag::COMPUTE);
    layout.end();
    s.frame_content_layout = layout.create(s.device.get());
    const HostShaderBlob blob{g_frame_content_cs_spirv, sizeof(g_frame_content_cs_spirv), nullptr, 0};
    const HostShaderBlob ms_blob{g_frame_content_ms_cs_spirv, sizeof(g_frame_content_ms_cs_spirv),
                                 nullptr, 0};
    s.frame_content_cs = CreateHostShader(s.device.get(), blob, "frame_content_cs");
    s.frame_content_ms_cs = CreateHostShader(s.device.get(), ms_blob, "frame_content_ms_cs");
    if (!s.frame_content_layout || !s.frame_content_cs || !s.frame_content_ms_cs) {
      s.frame_content_init_tried = true;
      TW2_PortLog("[frame-content] init FAILED (measurement off)");
      return false;
    }
    s.frame_content_stage1 = true;
  }
  const UtilityPipelineResult one = UtilityComputePipelineLocked(
      s, UtilityPipelineKey(kUtilityFrameContent, 0),
      plume::RenderComputePipelineDesc(s.frame_content_layout.get(), s.frame_content_cs.get(), 64, 1,
                                       1),
      "frame_content", s.frame_content_pipeline);
  const UtilityPipelineResult ms = UtilityComputePipelineLocked(
      s, UtilityPipelineKey(kUtilityFrameContentMs, 0),
      plume::RenderComputePipelineDesc(s.frame_content_layout.get(), s.frame_content_ms_cs.get(),
                                       64, 1, 1),
      "frame_content_ms", s.frame_content_ms_pipeline);
  if (one == UtilityPipelineResult::Pending || ms == UtilityPipelineResult::Pending)
    return false;  // asked again at the next sample; no compile on this thread
  bool ok = one == UtilityPipelineResult::Ready && ms == UtilityPipelineResult::Ready;
  for (uint32_t slot = 0; ok && slot < kFramesInFlight; ++slot) {
    s.frame_content_buffer[slot] = s.device->createBuffer(plume::RenderBufferDesc::ReadbackBuffer(
        frame_content::kBufferBytes, StorageBufferFlags()));
    s.frame_content_set[slot] = buffers.create(s.device.get());
    ok = s.frame_content_buffer[slot] && s.frame_content_set[slot];
    if (ok)
      s.frame_content_set[slot]->setBuffer(0, s.frame_content_buffer[slot].get());
  }
  s.frame_content_stage1 = false;
  s.frame_content_init_tried = true;
  s.frame_content_ready = ok;
  TW2_PortLog(ok ? "[frame-content] ready" : "[frame-content] init FAILED (measurement off)");
  return ok;
#else
  if (!s.frame_content_init_tried) {
    s.frame_content_init_tried = true;
    TW2_PortLog("[frame-content] no SPIR-V blob (measurement off)");
  }
  return false;
#endif
}

// The slot's frame's GPU work is done, the first time that is seen: the latency probe's "input -> GPU done". Seen at
// the kicks and the presents (a few ms late at most) or at the wait for the slot (exact when the wait blocked).
void NoteGpuDoneSeenLocked(uint32_t slot, bool waited) {
  if (g_gpu_done_noted[slot])
    return;
#if defined(PLUME_DEKO3D)
  if (!waited && !plume::Deko3DFenceCopyDone(g_trim.frame_end[slot]))
    return;
#else
  if (!waited)
    return;
#endif
  g_gpu_done_noted[slot] = true;
  rex::latency::NoteGpuDone(g_slot_swap[slot]);
}

#if defined(PLUME_DEKO3D)
// The slot's frame sends the GPU its first work. If the frame before was held back and the GPU has finished it, the GPU
// sat idle: no holding back for a while.
void FirstGpuWorkLocked(uint32_t slot) {
  LatencyTrim &t = g_trim;
  if (t.sent[slot])
    return;
  t.sent[slot] = true;
  const uint32_t prev = (slot + kFramesInFlight - 1) % kFramesInFlight;
  if (t.held_back && plume::Deko3DFenceCopyDone(t.frame_end[prev])) {
    t.starved.fetch_add(1, std::memory_order_relaxed);
    t.backoff = kTrimBackoffFrames;
  }
  t.held_back = false;
}
#endif

void LatencyTrimLocked(VideoState &s) {
#if defined(PLUME_DEKO3D)
  LatencyTrim &t = g_trim;
  t.frames.fetch_add(1, std::memory_order_relaxed);
  const uint32_t prev = (s.frame + kFramesInFlight - 1) % kFramesInFlight;  // the frame just submitted
  NoteGpuDoneSeenLocked((prev + kFramesInFlight - 1) % kFramesInFlight, false);
  if (!tw2de::renut_gpu::LatencyTrimOn())
    return;
  if (t.backoff) {
    --t.backoff;
    return;
  }
  if (!t.kick_submits[prev])
    return;  // no kick list in the frame: nothing to wait for short of the whole frame
  const auto start = std::chrono::steady_clock::now();
  {
    render_thread::WaitScope wait;
    plume::Deko3DFenceCopyWait(t.last_kick[prev], s.device.get());
  }
  const uint64_t us = uint64_t(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
  if (us >= 500) {
    t.held_back = true;
    t.held.fetch_add(1, std::memory_order_relaxed);
    t.held_us.fetch_add(us, std::memory_order_relaxed);
  }
#else
  (void)s;
#endif
}

std::string LatencyTrimReport() {
#if defined(PLUME_DEKO3D)
  LatencyTrim &t = g_trim;
  if (!tw2de::renut_gpu::LatencyTrimOn())
    return {};
  const uint64_t frames = t.frames.exchange(0, std::memory_order_relaxed);
  const uint64_t held = t.held.exchange(0, std::memory_order_relaxed);
  const uint64_t held_us = t.held_us.exchange(0, std::memory_order_relaxed);
  const uint64_t starved = t.starved.exchange(0, std::memory_order_relaxed);
  return fmt::format("latency trim (tw2de_deko3d_latency_trim): {} of {} frames held back {:.1f} ms on average; the "
                     "GPU ran dry after one {} times (held back no more for {} frames each)",
                     held, frames, held ? double(held_us) / 1000.0 / double(held) : 0.0, starved, kTrimBackoffFrames);
#else
  return {};
#endif
}

// 592 (audit A): a slot whose fence wait timed out is retired, never reused: its fence was not
// reset and its submit may still be in flight, so the fence, command/kick lists and acquire
// semaphore are kept alive in these vectors (BT2 retired-semaphore pattern; destroying them
// while pending is UB) and fresh objects take their place. A swapchain rebuild is requested so
// present semaphores tied to the lost submit are also replaced through the existing path.
// Render thread only, under State().mutex (both callers). Repeated losses leak one slot set per
// loss, bounded by the 2 s timeout; the log line counts them.
void RetireLostSlotLocked(VideoState &s, uint32_t slot) {
  static std::vector<std::unique_ptr<plume::RenderCommandFence>> retired_fences;
  static std::vector<std::unique_ptr<plume::RenderCommandList>> retired_lists;
  static std::vector<std::unique_ptr<plume::RenderCommandSemaphore>> retired_semaphores;
  static unsigned lost = 0;
  // 599 containment: on a lost device (or past the retire cap) retiring is
  // exactly the 598 leak loop: no fresh fence/list/semaphore, no rebuild
  // request. The slot is simply marked done so the ring and the guest
  // completions behind it keep moving; its objects stay put, untouched.
  constexpr unsigned kRetireCap = 8;
  if (Contained() || lost >= kRetireCap) {
    if (!Contained()) {
      RetireCapLatch().store(true, std::memory_order_release);
      TW2_PortLog("[fence] retire cap 8 reached on fence timeouts: containment latch on, "
                  "no more retire/rebuild/submit (guest completions keep flowing)");
    }
    s.kick_lists_used[slot] = 0;
    s.slot_list[slot] = nullptr;
    s.submitted[slot] = false;
    return;
  }
  ++lost;
  if (s.fences[slot])
    retired_fences.push_back(std::move(s.fences[slot]));
  if (s.command_lists[slot])
    retired_lists.push_back(std::move(s.command_lists[slot]));
  for (auto &kick : s.kick_lists[slot])
    if (kick)
      retired_lists.push_back(std::move(kick));
  if (s.acquire_semaphores[slot])
    retired_semaphores.push_back(std::move(s.acquire_semaphores[slot]));
  s.fences[slot] = s.device->createCommandFence();
  s.command_lists[slot] = s.queue->createCommandList();
  s.acquire_semaphores[slot] = s.device->createCommandSemaphore();
  s.kick_lists_used[slot] = 0;
  s.slot_list[slot] = nullptr;
  s.submitted[slot] = false;
  s.resize_requested.store(true, std::memory_order_release);
  char line[220];
  std::snprintf(line, sizeof(line),
                "[fence] slot %u retired after fence timeout (loss %u): fresh fence/list/semaphore, "
                "swapchain rebuild requested, submitted=false",
                slot, lost);
  TW2_PortLog(line);
}

void WaitSlotLocked(VideoState &s, uint32_t slot) {
  if (!s.submitted[slot])
    return;
  if (Contained()) {  // 599: no fence wait/collect on a lost device, no retire
    s.submitted[slot] = false;
    s.kick_lists_used[slot] = 0;
    s.slot_list[slot] = nullptr;
    return;
  }
  NoteGpuDoneSeenLocked(slot, false);  // tw2de (2026-10-20): done already (seen now)
  bool fence_ok = false;
  {
    render_thread::WaitScope wait;
    const auto wait_start = std::chrono::steady_clock::now();
    fence_ok = s.queue->waitForCommandFence(s.fences[slot].get());
    NoteGpuWaitMsLocked(  // tw2de (2026-10-27): the [burst] line
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_start).count());
  }
  if (!fence_ok) {
    // 592: do not collect GPU time/profile from a lost slot (its queries may still be pending).
    RetireLostSlotLocked(s, slot);
    return;
  }
  NoteGpuDoneSeenLocked(slot, true);
  s.submitted[slot] = false;
  CollectGpuTime(s, slot);
  gpu_profile::Collect(s, slot);
  // tw2de (2026-10-19, tw2de_deko3d_kick_submit): every list of the slot's frame has run: its kick lists are free.
  s.kick_lists_used[slot] = 0;
  s.slot_list[slot] = nullptr;
}

void WaitAllSubmitted(VideoState &s) {
  CompleteAdvanceLocked(s, "wait-all");  // work654-move: drain/replay order unchanged
  // tw2de (2026-12-23, descriptor journal): no journal replay here: this drains non-current
  // slots without recording into them, and their dirty lists replay at their next
  // SubmitAndAdvance entry, after that slot's fence wait and before its DrainSlot.
  // Oldest slot first, so its memexport results land before newer ones.
  for (uint32_t k = 1; k <= kFramesInFlight; ++k) {
    const uint32_t i = (s.frame + k) % kFramesInFlight;
    if (s.submitted[i]) {
      WaitSlotLocked(s, i);
      CompleteMemExportsLocked(i);
      if (i != s.frame)
        DrainSlot(s, i);
    }
  }
}

void SubmitAndWaitLocked(VideoState &s) {
  CompleteAdvanceLocked(s, "submit-and-wait");  // work654-move
  if (!s.list_open)
    return;
  if (Contained())
    return;  // 599: leave the list open; the present drops it and advances the ring
  const uint32_t cur = s.frame;
  FinishRecordingLocked(s);
  EndListTiming(s, false);
  tw2de::renut_gpu::record::Drain();  // tw2de (tw2de_renut_record_worker): played on the real list first
  plume::RenderCommandList *current = SlotList(s, cur);
  current->end();
  PublishAll(s, cur);  // tw2de: tw2de_renut_upload_cached (and the cleaner's ranges, 2026-10-19)
  // tw2de (2026-10-19, tw2de_deko3d_kick_submit): the list ended at the last kick first.
  const plume::RenderCommandList *lists[] = {s.pending_list ? s.pending_list : current, current};
  const uint32_t count = s.pending_list ? 2 : 1;
  s.pending_list = nullptr;
  NoteSubmitBreadcrumb(cur, s.frame_draws, s.frame_pieces + count, s.texture_slots_in_use);  // 599
  s.queue->executeCommandLists(lists, count, nullptr, 0, nullptr, 0, s.fences[cur].get());
  s.frame_draws_sent = s.frame_draws;  // tw2de (2026-11-05, progressive submit): all of the frame so far
  s.frame_pieces += count;
  bool fence_ok = false;
  {
    render_thread::WaitScope wait;
    fence_ok = s.queue->waitForCommandFence(s.fences[cur].get());
  }
  if (!fence_ok)
    RetireLostSlotLocked(s, cur);  // 592 (audit A): fresh list below is the replacement
  s.submitted[cur] = false;
  // The slot's upload ring and retired objects stay: the rest of the frame
  // records into the same slot. tw2de: every list of it has run, so its first list is free again.
  s.kick_lists_used[cur] = 0;
  s.slot_list[cur] = nullptr;
  s.command_list = tw2de::renut_gpu::record::Wrap(s.command_lists[cur].get());
  s.command_list->begin();
  s.list_draws = 0;
  ++s.list_generation;
  BeginListTiming(s);
}

void SubmitCurrentLocked(VideoState &s, plume::RenderCommandSemaphore *wait,
                         plume::RenderCommandSemaphore *signal) {
  // work654-move: a no-draw/held/contained Swap reaches here with an advance
  // still pending; complete it (the old inline wait, in this Swap) before
  // the ring moves again. A recorded frame completed it at Ensure.
  CompleteAdvanceLocked(s, "submit");
  const uint32_t cur = s.frame;
  if (s.list_open && Contained()) {
    // 599 containment: drop the recorded frame without ending/submitting it,
    // then fall through to the identical advance/wait/drain tail below, so
    // slots rotate, retired objects drain and guest completions keep flowing.
    s.list_open = false;
    s.command_list = nullptr;
    s.pending_list = nullptr;
    s.last_frame_draws = s.frame_draws;
    s.frame_draws = s.frame_draws_sent = s.frame_kicks = s.frame_pieces = 0;
    s.frame_submit_ns = 0;
  }
  if (s.list_open) {
    const uint64_t submit_start = tw2de::frame_timing::On() ? SteadyNs() : 0;
    FinishRecordingLocked(s);
    EndListTiming(s, true);
    tw2de::renut_gpu::record::Drain();  // tw2de (tw2de_renut_record_worker)
    plume::RenderCommandList *current = SlotList(s, cur);
    current->end();
    s.list_open = false;
    s.command_list = nullptr;
    rtw::Timed(rtw::kSubmitPublish, [&] { PublishAll(s, cur); });  // tw2de: tw2de_renut_upload_cached (and the cleaner's ranges, 2026-10-19)
    // tw2de (2026-10-19, tw2de_deko3d_kick_submit): the list ended at the last kick first.
    const plume::RenderCommandList *lists[] = {s.pending_list ? s.pending_list : current, current};
    const uint32_t count = s.pending_list ? 2 : 1;
    s.pending_list = nullptr;
    plume::RenderCommandSemaphore *waits[] = {wait};
    plume::RenderCommandSemaphore *signals[] = {signal};
    NoteSubmitBreadcrumb(cur, s.frame_draws, s.frame_pieces + count, s.texture_slots_in_use);  // 599
    s.queue->executeCommandLists(lists, count, wait ? waits : nullptr, wait ? 1 : 0,
                                 signal ? signals : nullptr, signal ? 1 : 0,
                                 s.fences[cur].get());
    s.submitted[cur] = true;
    // tw2de (2026-11-05, progressive submit): the frame's pieces, for tw2de_diag_vsync_timing.
    if (submit_start)
      s.frame_submit_ns += SteadyNs() - submit_start;
    tw2de::frame_timing::NotePieces(g_presenting_swap, s.frame_pieces, s.frame_kicks, s.frame_draws,
                                        s.frame_draws - std::min(s.frame_draws, s.frame_draws_sent),
                                        double(s.frame_submit_ns) / 1e6);
    s.last_frame_draws = s.frame_draws;
    s.frame_draws = s.frame_draws_sent = s.frame_kicks = s.frame_pieces = 0;
    s.frame_submit_ns = 0;
    // tw2de (2026-10-20, input latency): the guest Swap this frame ends, for the probe's "input -> GPU done".
    g_slot_swap[cur] = g_presenting_swap;
    g_gpu_done_noted[cur] = g_presenting_swap == 0;
#if defined(PLUME_DEKO3D)
    g_trim.frame_end[cur] = plume::Deko3DCopyFence(s.fences[cur].get());
    FirstGpuWorkLocked(cur);
#endif
  }
  g_presenting_swap = 0;
}

void CompleteAdvanceLocked(VideoState &s, const char *site) {
  if (!s.advance_pending)
    return;
  s.advance_pending = false;
  const uint64_t deferred_ns = SteadyNs() - s.advance_pending_since_ns;
  const auto wait_start = std::chrono::steady_clock::now();
  // Record into the other slot next; the GPU keeps working on this one.
  s.frame = (s.frame + 1) % kFramesInFlight;
  rtw::Timed(rtw::kWaitSlot, [&] { WaitSlotLocked(s, s.frame); });  // tw2de (2026-11-05, [rtwork])
  {
    // work654-move measurement: how long the advance sat deferred (guest
    // production overlapped with the GPU tail) vs how much fence wait was
    // still left at completion. Every 300 completions, plus the first.
    static uint64_t completed = 0, window = 0;
    static double deferred_ms_sum = 0.0, wait_ms_sum = 0.0, wait_ms_max = 0.0;
    const double wait_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_start)
            .count();
    ++completed;
    ++window;
    deferred_ms_sum += double(deferred_ns) / 1e6;
    wait_ms_sum += wait_ms;
    wait_ms_max = std::max(wait_ms_max, wait_ms);
    if (completed == 1 || completed % 300 == 0) {
      char line[256];
      std::snprintf(line, sizeof(line),
                    "[deferred-advance] completed %llu at %s: deferred avg %.1f ms, fence wait "
                    "avg %.1f ms max %.1f ms (escape tw2-no-deferred-advance.txt)",
                    (unsigned long long)completed, site,
                    deferred_ms_sum / double(window),
                    wait_ms_sum / double(window), wait_ms_max);
      TW2_PortLog(line);
      deferred_ms_sum = wait_ms_sum = wait_ms_max = 0.0;
      window = 0;
    }
  }
  // tw2de (2026-12-23, descriptor journal): the new slot's descriptor copy is proven idle
  // now (its last use was two frames ago): replay the journalled slot writes into it before
  // DrainSlot, so DrainSlot's null/poison rewrites have the final word in shadow and copy.
  ReplayDescriptorJournalLocked(s, s.frame);
  s.frame_fetch_draws = 0;   // tw2de (2026-12-23, real SSBO): the new frame's counters
  s.frame_export_draws = 0;
#if defined(PLUME_DEKO3D)
  g_trim.kick_submits[s.frame] = 0;  // tw2de (2026-10-20, tw2de_deko3d_latency_trim): the slot's new frame
  g_trim.last_kick[s.frame] = {};
  g_trim.sent[s.frame] = false;
#endif
  DeferMemExportsLocked(s.frame);  // tw2de (2026-10-28): was CompleteMemExportsLocked
  s.timed_lists[s.frame] = 0;
  DrainSlot(s, s.frame);
  // Frame-content harvest: this slot's fence was waited above, so a sample
  // recorded into it two frames ago is complete. No new wait.
  FrameContentHarvestLocked(s, s.frame);
}

void AdvanceSlotLocked(VideoState &s) {
  // work654-move (deferred advance, Vulkan only): the fence wait above used
  // to run inside the Swap item, and QueueFrame (frames-ahead 0) holds the
  // guest in Swap until that item finishes -- so after a light swap the
  // guest sat idle for the whole GPU tail of the previous heavy frame
  // (650: QueueFrame wait 18-53 ms, heavy gap 47-50 ms, GPU 30-38 ms),
  // then produced the next frame while the GPU sat idle. 653 overlaps
  // recording with the GPU; this overlaps guest production with it: leave
  // the advance pending and end the Swap item right after the present
  // enqueue, releasing the guest. The wait/replay/drain still run before
  // anything records into the next slot (CompleteAdvanceLocked at
  // EnsureCommandListLocked / QueueKickFlush / SubmitCurrentLocked /
  // SubmitAndWaitLocked / WaitAllSubmitted), so no slot is reused early;
  // while pending, s.frame still names the submitted slot, so retire/free
  // appends land in that slot's lists and drain after its fence, one
  // advance later than before. deko3d keeps the inline advance exactly
  // (LatencyTrim/present-fence read s.frame as the moved-to slot there).
  // Escape tw2-no-deferred-advance.txt restores the inline advance.
  static const bool deferred =
      IsVulkan() && !TW2_FlagFilePresent("tw2-no-deferred-advance.txt");
  if (!deferred) {
    s.advance_pending = true;
    s.advance_pending_since_ns = SteadyNs();
    CompleteAdvanceLocked(s, "inline");
    return;
  }
  s.advance_pending = true;
  s.advance_pending_since_ns = SteadyNs();
  // If the queue drains before the guest queues the next frame, the render
  // thread completes the advance in its idle step instead of sleeping with
  // it pending (StepDeferredMemExportsIdle, draw.cpp): the fence wait then
  // overlaps guest production entirely, and DeferMemExportsLocked still
  // starts even if the guest's next act is waiting on a memexport result.
  render_thread::RequestIdleWork();
  static uint64_t deferred_count = 0;
  if (++deferred_count == 1) {
    TW2_PortLog("[deferred-advance] slot advance deferred past the Swap item on Vulkan: guest "
                "released at present enqueue, fence wait at next recording entry "
                "(escape tw2-no-deferred-advance.txt)");
  }
}

void SubmitAndAdvance(VideoState &s, plume::RenderCommandSemaphore *wait,
                      plume::RenderCommandSemaphore *signal) {
  SubmitCurrentLocked(s, wait, signal);
  AdvanceSlotLocked(s);
}

} // namespace detail

namespace {
// Set for as long as a device build is on the stack. A fault's siglongjmp skips
// this destructor, which is the signal Video::AbandonDevice needs: the lock
// guard above it was skipped too, so this thread still owns the recursive mutex.
struct CreatingScope {
  explicit CreatingScope(std::atomic<bool> &flag) : f(flag) { f.store(true, std::memory_order_release); }
  ~CreatingScope() { f.store(false, std::memory_order_release); }
  std::atomic<bool> &f;
};
} // namespace

bool Video::CreateHostDevice() {
  auto &s = State();
  TW2_PortLog("device: enter CreateHostDevice");
  std::lock_guard lock(s.mutex);
  CreatingScope creating_scope(s.host_creating);
  if (s.host_ready)
    return true;

  // Tier 2/3 host repro: no window, no swapchain; Present scans out offscreen.
  {
    const char *headless = std::getenv("TW2_RENUT_HEADLESS");
    s.headless = headless && headless[0] && headless[0] != '0';
    if (s.headless) {
      const char *format = std::getenv("TW2_HEADLESS_FORMAT");
      s.swap_chain_format = (format && std::strcmp(format, "bgra") == 0)
                                ? plume::RenderFormat::B8G8R8A8_UNORM
                                : plume::RenderFormat::R8G8B8A8_UNORM;  // phone-like
      TW2_PortLog("device: TW2_RENUT_HEADLESS on, no window/swapchain");
    }
  }
  plume::RenderWindow render_window{};
  if (!s.headless && !GetNativeRenderWindow(render_window))
    return false;

#if defined(_WIN32)
  // plume reports its failures (vkQueueSubmit, swapchain creation, ...) on
  // stderr, which a Windows GUI process without a console discards.
  // Opened shared (freopen_s denies other readers), so it can be read while
  // the game runs.
  if (_fileno(stderr) < 0) {
    std::error_code ec;
    std::filesystem::create_directories("logs", ec);
    FILE *file = nullptr;
    if (freopen_s(&file, "NUL", "w", stderr) == 0) {
      if (FILE *log = _fsopen("logs/plume_stderr.log", "w", _SH_DENYNO)) {
        _dup2(_fileno(log), _fileno(stderr));
        setvbuf(stderr, nullptr, _IONBF, 0);
        RGPU_INFO("plume's error messages go to logs/plume_stderr.log");
      }
    }
  }
#endif

  TW2_PortLog("device: before BeforeDeviceCreated");
  tw2de::renut_gpu::BeforeDeviceCreated();
  TW2_PortLog("device: after BeforeDeviceCreated");  // tw2de: plume's pipeline cache and barriers (tw2de_renut_tuning.h)
  TW2_PortLog("device: creating render interface");
  s.render_interface = CreateRenderInterface();
  TW2_PortLog(s.render_interface ? "device: render interface ok" : "device: render interface NULL");
  if (!s.render_interface) {
    RGPU_ERROR("{} render interface creation failed", BackendName(ActiveBackend()));
    return false;
  }
  TW2_PortLog("device: calling createDevice");
  s.device = s.render_interface->createDevice();
  TW2_PortLog(s.device ? "device: createDevice ok" : "device: createDevice NULL");
  if (!s.device) {
    RGPU_ERROR("{} device creation failed", BackendName(ActiveBackend()));
    return false;
  }
  TW2_PortLog("device: calling OnDeviceCreated");
  // tw2de (2026-12-08): a relaunch died here with std::terminate thrown out of a std::thread start (the v51 log's
  // SIGABRT right after OnDeviceCreated, symbolised to OnDeviceCreated -> std::thread -> std::terminate). Report it and
  // carry on: the renderer can run without whatever worker failed to start, and aborting loses the log.
  try {
    tw2de::renut_gpu::OnDeviceCreated(s.device.get());
    TW2_PortLog("device: OnDeviceCreated returned");
  } catch (const std::exception &e) {
    RGPU_ERROR("OnDeviceCreated threw: {}", e.what());
    TW2_PortLog("device: OnDeviceCreated threw, continuing without it");
  } catch (...) {
    RGPU_ERROR("OnDeviceCreated threw an unknown exception");
    TW2_PortLog("device: OnDeviceCreated threw an unknown exception, continuing without it");
  }
  s.backend_description =
      std::string(BackendName(ActiveBackend())) + " on " + s.device->getDescription().name;
  RGPU_INFO("Renderer: {}", s.backend_description);

  TW2_PortLog("device: creating command queue");
  s.queue = s.device->createCommandQueue(plume::RenderCommandListType::DIRECT);
  TW2_PortLog(s.queue ? "device: queue ok" : "device: queue NULL");
  if (!s.queue) {
    RGPU_ERROR("Command queue creation failed");
    return false;
  }
  TW2_AuditVulkanEntryPoints();
  // tw2de (2026-12-08): pipeline layouts made and released before the swapchain exists, so a driver fault in
  // vkCreatePipelineLayout names the ingredient it cannot take and cannot be the swapchain's doing.
  if (IsVulkan()) {
    tw2de::renut_gpu::ProbePipelineLayouts(s.device.get(), "pre-swapchain", true);
    // tw2de (2026-12-08): and build the draw layout here, in the state where the identical four-set probe has just
    // succeeded, before the swapchain and the utility layout create two more 33,024-descriptor sets. In v50 the same
    // request made later faulted inside the driver's compiler, libllvm-glnext at 0x924b90 with fault address 0xa4.
    TW2_PortLog("device: build draw layout (early)");
    if (!BuildDrawLayout(s)) {
      return false;
    }
  }
  for (uint32_t i = 0; i < kFramesInFlight; ++i) {
    TW2_PortLog("device: frame objects: createCommandList");
    s.command_lists[i] = s.queue->createCommandList();
    TW2_PortLog("device: frame objects: createCommandFence");
    s.fences[i] = s.device->createCommandFence();
    TW2_PortLog("device: frame objects: createCommandSemaphore");
    s.acquire_semaphores[i] = s.device->createCommandSemaphore();
    if (!s.command_lists[i] || !s.fences[i] || !s.acquire_semaphores[i]) {
      RGPU_ERROR("Frame {} command objects creation failed", i);
      return false;
    }
    // tw2de: on Vulkan each chunk carries the draws' uniform buffer descriptor sets (upload_ring.h).
    TW2_PortLog("device: frame objects: upload ring init");
    if (!s.uploads[i].Init(s.device.get(), i == 0 ? "upload ring 0" : "upload ring 1", UsesVulkanBindings(),
                           tw2de::renut_gpu::UploadCached()))
      return false;
    TW2_PortLog("device: frame objects: query pool");
    if (s.device->getCapabilities().queryPools)
      s.timestamps[i] = s.device->createQueryPool(2 * VideoState::kTimedLists);
    TW2_PortLog("device: frame objects: done");
  }

  TW2_PortLog("device: frame objects and upload rings ok");
  if (!s.headless) {
  // One image beyond the frames in flight, so acquiring never waits on scanout.
  plume::RenderSwapChainDesc swap_desc(render_window, kSwapChainFormat, kFramesInFlight + 1, false,
                                       kFramesInFlight);
  TW2_PortLog("device: creating swapchain");
  s.swap_chain = s.queue->createSwapChain(swap_desc);
  TW2_PortLog(s.swap_chain ? "device: swapchain ok" : "device: swapchain NULL");
  // plume's Vulkan swapchain is created lazily by resize().
  if (s.swap_chain && IsVulkan())
    s.swap_chain->resize();
  if (s.swap_chain) {
    const plume::RenderFormat actual = s.swap_chain->getFormat();
    if (actual != plume::RenderFormat::UNKNOWN && actual != s.swap_chain_format) {
      // tw2de (2026-12-08): the window offered none of B8G8R8A8_UNORM, so the swapchain's images are another format
      // (R8G8B8A8_UNORM here). The present and overlay pipelines draw into those images, so they take this format.
      s.swap_chain_format = actual;
      fprintf(stderr, "TW2Port: device: swapchain images are format=%u (requested %u)\n", unsigned(actual),
              unsigned(kSwapChainFormat));
    }
  }
  if (!s.swap_chain) {
    RGPU_ERROR("Swapchain creation failed");
    return false;
  }
  // tw2de: a window that starts minimized (window_start_minimized, the automated tests) has no
  // surface extent yet: PresentLocked builds the swapchain's targets once it has one (needsResize),
  // presenting nothing until then, as it does while minimized.
  if (s.swap_chain->isEmpty() || !detail::BuildSwapChainTargets(s)) {
    if (s.swap_chain->getWidth() && s.swap_chain->getHeight()) {
      RGPU_ERROR("Swapchain creation failed");
      return false;
    }
    RGPU_INFO("Swapchain: the window has no size yet (minimized); presenting starts when it has one");
  }
  }  // !headless swapchain

  TW2_PortLog("device: building pipelines");
  if (IsVulkan()) {
    tw2de::renut_gpu::ProbePipelineLayouts(s.device.get(), "post-swapchain", false);
  }
  TW2_PortLog("device: build utility layout");
  if (!BuildUtilityLayout(s)) {
    return false;
  }
  TW2_PortLog("device: build samplers");
  if (!BuildSamplers(s)) {
    return false;
  }
  TW2_PortLog("device: build null texture");
  if (!BuildNullTexture(s)) {
    return false;
  }
  // tw2de (2026-12-23, descriptor journal): both copies start identical and fully written
  // (dimension-correct nulls, prefilled samplers, dummy storage), before the first submit.
  SyncAllDescriptorSetsLocked(s);
  TW2_PortLog("device: build present pipeline");
  if (!BuildPresentPipeline(s)) {
    return false;
  }
  TW2_PortLog("device: build depth resolve pipelines");
  if (!BuildDepthResolvePipelines(s)) {
    return false;
  }
  TW2_PortLog("device: build draw layout");
  if (!BuildDrawLayout(s)) {
    return false;
  }
  // tw2de (2026-12-08): one line each, so a fault in the driver's compiler names the call that caused it instead of
  // leaving only the line before it.
  TW2_PortLog("device: build rectangle list shader");
  BuildRectangleListShader(s);
  TW2_PortLog("device: build stream convert pipeline");
  BuildStreamConvertPipeline(s);
  // tw2de (2026-12-08): the target readback compute pipeline is optional (photos stay black without it) and creating
  // it here faulted this driver's shader compiler, taking the whole renderer down before it could draw anything. It is
  // built on first use instead (draw.cpp, ReadRenderTargetLocked).
  TW2_PortLog("device: build texture mip shader");
  // Optional: without it, scaled resolve destinations keep one level.
  s.texture_mip_ps =
      CreateHostShader(s.device.get(), RENUT_HOST_SHADER(texture_mip_ps), "texture_mip_ps");
  compile_notice::InitLocked(s);  // tw2de (2026-10-22): before the pre-build worker compiles anything
  achievement_popup::InitLocked(s);  // tw2de (2026-10-23)
  TW2_PortLog("device: pipelines built, starting prebuild");
  detail::PrewarmUtilityPipelinesLocked(s);  // build 625: lazy utility compiles on workers
  StartPipelinePrebuild();
  StartHostShaderPrefetch();  // batch 8 M3: glslang queue threads up before the first shader

  s.host_ready = true;
  TW2_PortLog("device: host ready");
  return true;
}

bool Video::HostReady() {
  auto &s = State();
  std::lock_guard lock(s.mutex);
  return s.host_ready;
}

void Video::BeginShutdown() {
  auto &s = State();
  s.shutting_down.store(true, std::memory_order_release);
  detail::StopUtilityPipelines();  // build 625: drops queue, never waits
  StopPipelinePrebuild();
  render_thread::Stop();
  std::lock_guard lock(s.mutex);
  if (s.queue)
    detail::WaitAllSubmitted(s);
  compile_notice::ShutdownLocked(s);  // tw2de (2026-10-22)
  achievement_popup::ShutdownLocked(s);  // tw2de (2026-10-23)
  tw2de::renut_gpu::BeforeDeviceDestroyed();  // tw2de: the pipeline cache's last save
}

void Video::AbandonDevice() {
  auto &s = State();
  // The fault unwound past CreateHostDevice's lock_guard, so this thread still
  // holds the recursive mutex once. Give it back, or the next caller to lock it
  // waits forever on the main thread.
  if (s.host_creating.exchange(false, std::memory_order_acq_rel))
    s.mutex.unlock();
  detail::StopUtilityPipelines();  // build 625: no utility compile on a faulted device
  std::lock_guard lock(s.mutex);
  // Leak rather than destroy: the destructors would walk a device that faulted,
  // and this process is going back to the legacy renderer anyway.
  (void)s.swap_chain.release();
  (void)s.queue.release();
  (void)s.device.release();
  (void)s.render_interface.release();
  s.host_ready = false;
  s.guest_ready = false;
  s.shutting_down.store(false, std::memory_order_release);
}

plume::RenderDevice *Video::Device() {
  return State().device.get();
}

void Video::SetGuestDevice(uint32_t device_va) {
  auto &s = State();
  std::lock_guard lock(s.mutex);
  s.guest_device.store(device_va, std::memory_order_release);
  s.guest_ready = device_va != 0;
}

uint32_t Video::GuestDevice() {
  return State().guest_device.load(std::memory_order_acquire);
}

void Video::RequestResize() {
  State().resize_requested.store(true, std::memory_order_release);
}

bool Video::EnsureCommandListLocked() {
  auto &s = State();
  if (s.list_open)
    return true;
  if (!s.host_ready || s.shutting_down.load(std::memory_order_acquire))
    return false;
  // work654-move: first recording entry of the next frame -- the deferred
  // advance (slot move, fence wait, journal replay, drain) runs here,
  // before the list opens in the new slot. The guest was released at the
  // previous present enqueue and has been producing/queueing meanwhile.
  detail::CompleteAdvanceLocked(s, "ensure");

  // tw2de (tw2de_renut_record_worker, package 28b): the proxy over the slot's list, played by the worker.
  s.command_list = tw2de::renut_gpu::record::Wrap(detail::SlotList(s, s.frame));
  s.command_list->begin();
  s.list_open = true;
  s.list_draws = 0;  // tw2de (2026-10-19, tw2de_deko3d_kick_submit)
  ++s.list_generation;
  detail::BeginListTiming(s);

  if (!s.null_texture_initialized)
    s.null_texture_initialized = InitializeNullTextures(s);
  return true;
}

void Video::CompleteAdvanceLocked(const char *site) {
  detail::CompleteAdvanceLocked(State(), site);  // work654-move
}

void Video::NoteDrawLocked() {
  auto &s = State();
  ++s.list_draws;
  ++s.frame_draws;  // tw2de (2026-11-05, progressive submit)
}

void Video::NotePresentingSwap(uint64_t swap) {
  detail::g_presenting_swap = swap;  // the render thread, right before the present that submits the frame
}

std::string Video::LatencyTrimReport() {
  return detail::LatencyTrimReport();  // atomics: no lock (the game thread's report)
}

namespace {
// Mandate 1231c perf: synthetic-kick flushes the gate avoided (render
// thread only); printed on the [progressive-submit] piece line.
uint64_t g_kick_gate_avoided = 0;
}  // namespace

bool Video::KickPieceReadyLocked() {
  auto &s = State();
  static const bool no_gate = TW2_FlagFilePresent("tw2-no-kick-gate.txt");
  if (no_gate)
    return s.list_draws >= 300;  // the old draw-tail condition, verbatim
  static const bool vulkan_progressive =
      IsVulkan() && !TW2_FlagFilePresent("tw2-no-vulkan-progressive-submit.txt");
  const uint32_t piece_draws =
      vulkan_progressive ? std::max(300u, detail::PieceDraws(s)) : detail::PieceDraws(s);
  const bool ready = s.list_open && vulkan_progressive && s.list_draws >= piece_draws &&
                     s.kick_lists_used[s.frame] < VideoState::kKickLists;
  if (!ready)
    ++g_kick_gate_avoided;
  return ready;
}

void Video::KickLocked(bool synthetic) {
  const rtw::Scope rtw_kick(rtw::kKick);  // tw2de (2026-11-05, [rtwork])
  auto &s = State();
  // work653-move (Vulkan progressive submit): KickLocked was deko3d-only, so
  // on Android/Vulkan the whole heavy frame (~1800 draws) was recorded on
  // the CPU (render busy 26-42 ms/swap, 650 log) before the GPU saw any of
  // it, then the GPU ran 30-38 ms while recording of the next frame could
  // not usefully start (frames-ahead 0): period ~47 ms at ~74% GPU util.
  // The piece machinery below (kick lists, pending list, Publish, record
  // Drain, list_generation/SyncBound, timestamps) is backend-neutral and
  // the heap carries UPDATE_AFTER_BIND (626, device-proven), so run it on
  // Vulkan too and submit each piece eagerly. Escape restores the exact
  // deko3d-only gate. Menus/light frames never reach the piece threshold.
  static const bool vulkan_progressive =
      IsVulkan() && !TW2_FlagFilePresent("tw2-no-vulkan-progressive-submit.txt");
  if (!s.list_open || (!IsDeko3D() && !vulkan_progressive))
    return;
  if (vulkan_progressive && !synthetic) {
    // Where the guest's own kicks fall in the frame (650: ~2/swap, position
    // unknown): sampled, so the next log separates guest-kick pieces from
    // synthetic ones.
    static uint32_t guest_kick_logged = 0;
    // Mandate 1231b perf: periodic line diag-only (PortLog flush on the
    // render thread); first 8 stay as engagement proof.
    static const bool submit_diag = TW2_FlagFilePresent("tw2-diag-draw.txt");
    if (guest_kick_logged++ < 8 || (submit_diag && guest_kick_logged % 600 == 0)) {
      char line[160];
      std::snprintf(line, sizeof(line),
                    "[progressive-submit] guest kick at list_draws %u frame_draws %u pieces %u",
                    s.list_draws, s.frame_draws, s.frame_pieces);
      TW2_PortLog(line);
    }
  }
  const uint32_t cur = s.frame;
  ++s.frame_kicks;  // tw2de (2026-11-05, progressive submit)
  // tw2de (2026-11-05, progressive submit): the render thread's time on the kick's submits.
  struct KickTime {
    VideoState &s;
    uint64_t start;
    ~KickTime() {
      if (start)
        s.frame_submit_ns += detail::SteadyNs() - start;
    }
  } kick_time{s, tw2de::frame_timing::On() ? detail::SteadyNs() : 0};
#if defined(PLUME_DEKO3D)
  // tw2de (2026-10-20): the frame before done? Seen at every kick (package 36i noted it only where a list went out
  // at the next kick, so with tw2de_deko3d_eager_kicks "input -> GPU done" was seen later, not done later).
  detail::NoteGpuDoneSeenLocked((cur + kFramesInFlight - 1) % kFramesInFlight, false);
#endif
  // The ring written up to this kick (its fills included) to the cleaner.
  uint64_t ticket = 0;
  if (detail::UseRingCleaner()) {
    std::vector<UploadRing::Range> ranges;
    s.uploads[cur].HandOff(ranges);
    ticket = detail::RingCleaner::Instance().Enqueue(std::move(ranges));
  }
  // The list ended at the last kick: its memory is clean (its ranges were handed off then).
  if (s.pending_list) {
    if (detail::UseRingCleaner())
      detail::RingCleaner::Instance().Wait(s.pending_ticket);
    else
      s.uploads[cur].Publish();
    const plume::RenderCommandList *lists[] = {s.pending_list};
    CleanPendingExportsForGpuLocked();  // tw2de (2026-10-30, tw2de_memexport_zero_copy): the windows' CPU lines
    // tw2de (2026-10-20, tw2de_deko3d_latency_trim): a fence for each kick submission, how far the GPU has got.
    plume::RenderCommandFence *fence = nullptr;
#if defined(PLUME_DEKO3D)
    detail::LatencyTrim &t = detail::g_trim;
    if (tw2de::renut_gpu::LatencyTrimOn() && t.kick_submits[cur] < VideoState::kKickLists) {
      std::unique_ptr<plume::RenderCommandFence> &f = t.kick_fences[cur][t.kick_submits[cur]];
      if (!f)
        f = s.device->createCommandFence();
      fence = f.get();
    }
#endif
    s.queue->executeCommandLists(lists, 1, nullptr, 0, nullptr, 0, fence);
#if defined(PLUME_DEKO3D)
    if (fence) {
      t.last_kick[cur] = plume::Deko3DCopyFence(fence);
      ++t.kick_submits[cur];
    }
    detail::FirstGpuWorkLocked(cur);
    detail::NoteGpuDoneSeenLocked((cur + kFramesInFlight - 1) % kFramesInFlight, false);
#endif
    s.pending_list = nullptr;
    s.frame_draws_sent += s.pending_draws;  // tw2de (2026-11-05, progressive submit)
    ++s.frame_pieces;
    tw2de::renut_gpu::CountKickSubmit(0);
  }
  // The open list ends here when it holds enough draws (detail::PieceDraws); the frame goes on in a kick list of the
  // slot.
  const bool eager = tw2de::renut_gpu::EagerKicksOn();
  // work653-move: on Vulkan the piece is at least 300 draws (PieceDraws is
  // last_frame_draws/4, and heavy/light alternation makes it 40 after a
  // light frame, exhausting the 6 kick lists in the first 240 draws of the
  // heavy frame). 6 pieces x 300 covers a whole ~1800-draw heavy frame.
  // KickSubmitOn is the deko3d cvar latch; Vulkan is gated by the escape
  // flag above alone.
  const uint32_t piece_draws =
      vulkan_progressive ? std::max(300u, detail::PieceDraws(s)) : detail::PieceDraws(s);
  if ((!vulkan_progressive && !tw2de::renut_gpu::KickSubmitOn()) ||
      s.list_draws < piece_draws || s.kick_lists_used[cur] >= VideoState::kKickLists)
    return;
  std::unique_ptr<plume::RenderCommandList> &next = s.kick_lists[cur][s.kick_lists_used[cur]];
  if (!next) {
    next = s.queue->createCommandList();
    if (!next)
      return;
  }
  detail::EndListTiming(s, false);
  tw2de::renut_gpu::record::Drain();
  plume::RenderCommandList *current = detail::SlotList(s, cur);
  current->end();
  s.pending_list = current;
  s.pending_draws = s.list_draws;  // tw2de (2026-11-05, progressive submit)
  s.pending_ticket = detail::UseRingCleaner() ? ticket : 0;
  ++s.kick_lists_used[cur];
  s.slot_list[cur] = next.get();
  s.command_list = tw2de::renut_gpu::record::Wrap(next.get());
  s.command_list->begin();
  s.list_draws = 0;
  ++s.list_generation;
  detail::BeginListTiming(s);
  if (vulkan_progressive && s.pending_list) {
    // work653-move: submit the piece now, not at the next kick/present, so
    // the GPU runs it while the render thread records the rest. Same queue,
    // recorded order; no fence (the slot fence on the final submit covers
    // every earlier piece by queue order), no semaphore (present scan-out
    // is recorded only in the final list). Publish first: upload-ring
    // writes of this piece must be visible to the GPU.
    s.uploads[cur].Publish();
    const plume::RenderCommandList *lists[] = {s.pending_list};
    CleanPendingExportsForGpuLocked();
    s.queue->executeCommandLists(lists, 1, nullptr, 0, nullptr, 0, nullptr);
    s.pending_list = nullptr;
    s.frame_draws_sent += s.pending_draws;
    ++s.frame_pieces;
    tw2de::renut_gpu::CountKickSubmit(0);
    static uint32_t piece_logged = 0;
    static const bool submit_diag = TW2_FlagFilePresent("tw2-diag-draw.txt");
    if (piece_logged++ < 8 || (submit_diag && piece_logged % 600 == 0)) {
      char line[192];
      std::snprintf(line, sizeof(line),
                    "[progressive-submit] piece %u submitted: %u draws (frame_draws %u, sent %u, "
                    "synthetic %u, kick-gate avoided %llu; escapes "
                    "tw2-no-vulkan-progressive-submit.txt tw2-no-kick-gate.txt)",
                    s.frame_pieces, s.pending_draws, s.frame_draws, s.frame_draws_sent,
                    synthetic ? 1u : 0u, (unsigned long long)g_kick_gate_avoided);
      TW2_PortLog(line);
    }
  }
#if defined(PLUME_DEKO3D)
  // tw2de (2026-10-20, tw2de_deko3d_latency_trim): the frame's first list goes to the GPU at its own kick, not at
  // the next one (its memory cleaned first: the cleaner is waited for): after a frame held back, the GPU then has the
  // next frame's first part as soon as it is recorded.
  // tw2de (2026-10-20, tw2de_deko3d_eager_kicks): every list at its own kick, so the GPU works while the render
  // thread is still replaying the frame.
  if (((tw2de::renut_gpu::LatencyTrimOn() && !detail::g_trim.sent[cur]) || eager) && s.pending_list) {
    if (detail::UseRingCleaner())
      detail::RingCleaner::Instance().Wait(s.pending_ticket);
    else
      s.uploads[cur].Publish();
    detail::LatencyTrim &t = detail::g_trim;
    plume::RenderCommandFence *fence = nullptr;
    if (t.kick_submits[cur] < VideoState::kKickLists) {
      std::unique_ptr<plume::RenderCommandFence> &f = t.kick_fences[cur][t.kick_submits[cur]];
      if (!f)
        f = s.device->createCommandFence();
      fence = f.get();
    }
    const plume::RenderCommandList *lists[] = {s.pending_list};
    CleanPendingExportsForGpuLocked();  // tw2de (2026-10-30, tw2de_memexport_zero_copy): the windows' CPU lines
    s.queue->executeCommandLists(lists, 1, nullptr, 0, nullptr, 0, fence);
    if (fence) {
      t.last_kick[cur] = plume::Deko3DCopyFence(fence);
      ++t.kick_submits[cur];
    }
    detail::FirstGpuWorkLocked(cur);
    s.pending_list = nullptr;
    s.frame_draws_sent += s.pending_draws;  // tw2de (2026-11-05, progressive submit)
    ++s.frame_pieces;
    tw2de::renut_gpu::CountKickSubmit(0);
  }
#endif
}

plume::RenderCommandList *Video::CommandListLocked() {
  return State().command_list;
}

UploadRing &Video::UploadsLocked() {
  auto &s = State();
  return s.uploads[s.frame];
}

uint32_t Video::AllocateTextureSlotLocked() {
  auto &s = State();
  // work736: reuse a drained slot first; the scan below is only for slots
  // never handed out (or freed before this list existed). The old code
  // rescanned from slot 3 through the whole used prefix (desc_slot past
  // 1100 in the 698 gameplay log) on every allocation.
  while (!s.texture_slot_free.empty()) {
    const uint32_t i = s.texture_slot_free.back();
    s.texture_slot_free.pop_back();
    if (i >= kFirstDynamicTextureSlot && i < kTextureDescriptorCount &&
        i < s.texture_slot_used.size() && !s.texture_slot_used[i]) {
      s.texture_slot_used[i] = true;
      ++s.texture_slots_in_use;
      return i;
    }
  }
  for (uint32_t i = kFirstDynamicTextureSlot; i < kTextureDescriptorCount; ++i) {
    if (!s.texture_slot_used[i]) {
      s.texture_slot_used[i] = true;
      ++s.texture_slots_in_use;
      return i;
    }
  }
  RGPU_ERROR("Bindless texture table full ({} slots)", kTextureDescriptorCount);
  return kInvalidDescriptor;
}

void Video::SetTextureSlotLocked(uint32_t slot, plume::RenderTexture *texture,
                                 plume::RenderTextureView *view, uint32_t heap) {
  if (slot >= kTextureDescriptorCount)
    return;
  WriteTextureSlot(State(), slot, texture, view, heap);
}

bool Video::TextureSlotIdentityLocked(uint32_t slot, void **texture, void **view,
                                      uint32_t *heap, uint32_t *generation,
                                      uint32_t *applied_generation) {
  auto &s = State();
  if (slot >= kTextureDescriptorCount)
    return false;
  const auto &shadow = s.texture_shadow[slot];
  *texture = static_cast<void *>(shadow.texture);
  *view = static_cast<void *>(shadow.view);
  *heap = shadow.heap;
  *generation = shadow.generation;
  *applied_generation = s.texture_applied[DescriptorCopyLocked(s)][slot];
  return true;
}

uint32_t Video::AoForceOneSlotLocked() {
  auto &s = State();
  if (!s.device)
    return kInvalidDescriptor;
  if (!s.ao_white_texture) {
    constexpr auto kFormat = plume::RenderFormat::R8G8B8A8_UNORM;
    s.ao_white_texture =
        s.device->createTexture(plume::RenderTextureDesc::Texture2D(1, 1, 1, kFormat));
    if (!s.ao_white_texture)
      return kInvalidDescriptor;
    s.ao_white_texture->setName("tw2 ao force-one white");
    s.ao_white_view =
        s.ao_white_texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(kFormat));
    s.ao_white_slot = s.ao_white_view ? AllocateTextureSlotLocked() : kInvalidDescriptor;
    if (!s.ao_white_view || s.ao_white_slot == kInvalidDescriptor) {
      s.ao_white_view.reset();
      s.ao_white_texture.reset();
      s.ao_white_slot = UINT32_MAX;
      return kInvalidDescriptor;
    }
    SetTextureSlotLocked(s.ao_white_slot, s.ao_white_texture.get(), s.ao_white_view.get());
  }
  if (!s.ao_white_uploaded) {
    static const uint8_t white[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    s.ao_white_uploaded = UploadRGBA8Locked(s.ao_white_texture.get(), 1, 1, white);
    if (!s.ao_white_uploaded)
      return kInvalidDescriptor;  // no open list yet; retry on a later draw
  }
  return s.ao_white_slot;
}

double Video::LastGpuWallMs() {
  return detail::g_last_gpu_wall_ms.load(std::memory_order_relaxed);
}

uint32_t Video::TextureSlotsInUseLocked() {
  return State().texture_slots_in_use;
}

void Video::FreeTextureSlotLocked(uint32_t slot) {
  auto &s = State();
  if (slot >= kFirstDynamicTextureSlot && slot < kTextureDescriptorCount)
    s.retired_texture_slots[s.frame].push_back(slot);
}

void Video::RetireLocked(std::unique_ptr<plume::RenderTexture> texture) {
  if (texture) {
    auto &s = State();
    s.retired_textures[s.frame].push_back(std::move(texture));
  }
}

void Video::RetireLocked(std::unique_ptr<plume::RenderTextureView> view) {
  if (view) {
    auto &s = State();
    s.retired_views[s.frame].push_back(std::move(view));
  }
}

void Video::RetireLocked(std::unique_ptr<plume::RenderBuffer> buffer) {
  if (buffer) {
    auto &s = State();
    s.retired_buffers[s.frame].push_back(std::move(buffer));
  }
}

void Video::RetireLocked(std::unique_ptr<plume::RenderFramebuffer> framebuffer) {
  if (framebuffer) {
    auto &s = State();
    s.retired_framebuffers[s.frame].push_back(std::move(framebuffer));
  }
}

void Video::RetireLocked(std::unique_ptr<plume::RenderDescriptorSet> set) {
  if (set) {
    auto &s = State();
    s.retired_sets[s.frame].push_back(std::move(set));
  }
}

bool Video::UploadRGBA8Locked(plume::RenderTexture *texture, uint32_t width, uint32_t height,
                              const uint8_t *rgba) {
  auto &s = State();
  if (!s.list_open || !texture || !rgba || width == 0 || height == 0)
    return false;

  // D3D12 requires 256-byte aligned row pitches for buffer->texture copies.
  const uint32_t row_bytes = width * 4;
  const uint32_t row_pitch = (row_bytes + 255u) & ~255u;
  UploadAllocation staging = s.uploads[s.frame].Allocate(uint64_t(row_pitch) * height, 512);
  if (!staging)
    return false;
  auto *dst = static_cast<uint8_t *>(staging.cpu);
  for (uint32_t y = 0; y < height; ++y)
    std::memcpy(dst + size_t(y) * row_pitch, rgba + size_t(y) * row_bytes, row_bytes);

  s.command_list->barriers(plume::RenderBarrierStage::COPY,
                           plume::RenderTextureBarrier(texture, plume::RenderTextureLayout::COPY_DEST));
  s.command_list->copyTextureRegion(
      plume::RenderTextureCopyLocation::Subresource(texture, 0),
      plume::RenderTextureCopyLocation::PlacedFootprint(staging.ref.ref,
                                                        plume::RenderFormat::R8G8B8A8_UNORM, width,
                                                        height, 1, row_pitch / 4,
                                                        staging.ref.offset));
  s.command_list->barriers(plume::RenderBarrierStage::GRAPHICS,
                           plume::RenderTextureBarrier(texture, plume::RenderTextureLayout::SHADER_READ));
  return true;
}

} // namespace renut::gpu
