// tw2de (2026-10-17): see tw2de_renut_tuning.h.
#include "renut_engine/gpu/backend/render_thread.h"
#include "renut_engine/gpu/backend/video.h"
#include <utility>
#include <rex/frame_latency.h>
#include "renut_engine/display_sync.h"
#include "renut_engine/gpu/tw2de_renut_tuning.h"
// tw2de (2026-12-16): the app files directory (src/tw2_log.cpp), the writable stand-in for /system/bin on Android.
extern "C" const char* TW2_AppFilesDir(void);
#include "renut_engine/gpu/d3d/d3d.h"
#include "renut_engine/gpu/backend/queued.h"
#include "renut_engine/gpu/tw2de_renut_record.h"
#if defined(PLUME_DEKO3D)
#include "renut_engine/gpu/tw2de_renut_deko3d.h"
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>  // tw2de (build 613 shader export): FileExtents

#include <rex/platform.h>

#if defined(__ANDROID__)
#include <cerrno>
#include <cstring>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
extern "C" bool TW2_FlagFilePresent(const char *name);  // src/tw2_graphics_selftest.cpp

#if REX_PLATFORM_SWITCH
#include <pthread.h>
#include <switch.h>  // tw2de: the frame dump's ZL + ZR (PadState)
#endif

#include <plume_render_interface.h>
#if defined(__ANDROID__)
#include <plume_render_interface_builders.h>  // tw2de (2026-12-08): ProbePipelineLayouts
#endif
#if REX_PLATFORM_SWITCH
#include <plume_vulkan.h>  // the VkPipeline of a plume pipeline (BeforePipelineBind)
#endif

#include <rex/cvar.h>
REXCVAR_DECLARE(bool, log_diagnostics);  // tw2de (2026-10-24): sdk/src/system/xobject.cpp
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>  // tw2de (2026-11-11): the guest threads' call chains on request
#include <rex/system/xthread.h>

#include "cpu/tw2de_enhancements.h"
#include <cstdio>

#include "me/masseffect/tw2de_pmull_fingerprint.h"
#include "me/me_platform_compat.h"  // RexSwitchPinCurrentThreadToCore and the priority helper (no-ops off the Switch)
#include "renut_engine/gpu/backend/backend.h"
#include "shader_cache.h"
#include "renut_engine/gpu/nx_shaders/xenos_glsl.h"  // batch 3: TranslatorTag for the pipeline-cache tag
#include "renut_engine/gpu/nx_shaders/shader_store.h"  // F37: periodic SyncIfDue from the saver thread
#include "src/tw2_real_fix.h"  // F37: pipeline-cache tag + save/sync cadence decisions

// tw2de (2026-12-27, tw2-shader-store-export): a dropped file in Download, the same place the port's other flag
// files are read from (src/tw2_graphics_selftest.cpp). Read fresh each time: this runs once a second at most.
static bool Tw2ShaderExportFlag(const char *name) {
  char path[256];
  snprintf(path, sizeof(path), "/storage/emulated/0/Download/%s", name);
  FILE *f = std::fopen(path, "rb");
  if (!f) return false;
  std::fclose(f);
  return true;
}

// Build 621: census -> saver-thread export request (see RequestShaderStoreExport
// in the header). One atomic; the saver takes it on its next wake.
namespace tw2de::renut_gpu {
std::atomic<bool> g_shader_export_requested{false};
void RequestShaderStoreExport() {
  g_shader_export_requested.store(true, std::memory_order_release);
}
}  // namespace tw2de::renut_gpu

#if defined(__ANDROID__)
// tw2de (2026-12-07): the app's own files directory, from the port (src/tw2_log.cpp).
extern "C" const char* TW2_AppFilesDir(void);
#endif

// tw2de's own renderer defines these (me_native_system.cpp, masseffect_native_draws.cpp); they mean the same job
// here: the renderer's main thread and its background pipeline compiles.
REXCVAR_DECLARE(int32_t, tw2de_ring_core);
REXCVAR_DECLARE(int32_t, tw2de_background_compile_core);
REXCVAR_DECLARE(int32_t, tw2de_prewarm_threads);
// tw2de's renderer's NVK keys (masseffect_native_draws.cpp), applied to Renut's renderer too (ControlNvkLocked).
REXCVAR_DECLARE(bool, tw2de_gpu_nvk_draw_contract);
REXCVAR_DECLARE(bool, masseffect_native_nvk_emission);
REXCVAR_DECLARE(bool, masseffect_native_nvk_cbufs);
REXCVAR_DECLARE(bool, masseffect_native_nvk_dynamic);
REXCVAR_DECLARE(bool, masseffect_native_nvk_preload);
REXCVAR_DECLARE(int32_t, masseffect_native_nvk_measure);
REXCVAR_DECLARE(bool, masseffect_native_set4_differences);
// tw2de's renderer's robustness key (masseffect_native_draws.cpp), for Renut's pipelines too (package 27).
REXCVAR_DECLARE(bool, tw2de_gpu_robustness_off);
REXCVAR_DECLARE(bool, tw2de_gpu_bool_spec);  // the same key for Renut's pipelines (package 27)
REXCVAR_DECLARE(bool, tw2de_gpu_blend_skip);  // likewise
REXCVAR_DECLARE(bool, tw2de_gpu_tess_grid);   // likewise

// tw2de (2026-10-17, package 30): tw2de_gpu_blend_skip under Renut's renderer, off. With it on, matched frames of
// the intro cutscene on the PC (Vulkan) blurred what the depth of field keeps sharp (Kazooie, the radio) where the
// emulated renderer does not; off, or the five big material shaders left out of it, or tw2de_gpu_bool_spec off, they
// matched. On deko3d (the console, Ryujinx) the river water was missing with it on and drawn with it off. Why its
// discard is not the blend's no-op there is not found yet; the native renderer keeps tw2de_gpu_blend_skip.
REXCVAR_DEFINE_BOOL(tw2de_renut_blend_skip, false, "Game/Enhancements",
                    "Renut's renderer: tw2de_gpu_blend_skip (off since package 30: it broke the depth of field with "
                    "tw2de_gpu_bool_spec, and the deko3d renderer's river water)");

REXCVAR_DEFINE_BOOL(tw2de_renut_half_pixel_offset, true, "Game/Enhancements",
                    "Renut's renderer: D3D9 pixel centres (PA_SU_VTX_CNTL.pix_center 0) move the viewport half a pixel, "
                    "as the GPU and Xenia do (before 2026-10-18 everything drew half a pixel up-left: the depth of "
                    "field's blur a whole 320x180 texel, the halo above Kazooie's crest)");

REXCVAR_DEFINE_BOOL(tw2de_renut_point_minmax_radius, true, "Game/Enhancements",
                    "Renut's renderer: the point size limits (PA_SU_POINT_MINMAX) are radii, as the hardware and Xenia "
                    "read them (before 2026-10-18 they were taken as diameters: the depth of field's largest bokeh sprites "
                    "drew at half size)");

REXCVAR_DEFINE_BOOL(tw2de_renut_depth_words_stencil, true, "Game/Enhancements",
                    "Renut's renderer: a depth resolve's guest words carry the stencil (they read 0 before 2026-10-18), "
                    "which the depth of field tests to keep the characters sharp");

REXCVAR_DEFINE_BOOL(tw2de_renut_alpha_to_mask_test, true, "Game/Enhancements",
                    "Renut's renderer: alpha to coverage on a single-sample target is an alpha test at 0.5, as the "
                    "native renderer's tw2de_native_alpha_to_mask_test (without it NVIDIA GPUs dither the grass, fur and "
                    "foliage edges in a checker pattern: the 'non-square pixels', 2026-10-18)");

REXCVAR_DEFINE_BOOL(tw2de_gpu_depth_only, true, "Game/Enhancements",
                    "Renut's renderer (package 28; Unleashed / Marathon's depth-only pipelines): a draw that writes no "
                    "colour into a depth target, without the alpha test or alpha to coverage, whose pixel shader "
                    "neither kills pixels, writes depth nor exports to memory, is drawn without the shader (the "
                    "rasterizer writes the same depth and stencil); its constants and textures are not set up. Shadow "
                    "maps and depth passes: about half the draws. Same image");
REXCVAR_DEFINE_BOOL(tw2de_gpu_output_trim, true, "Game/Enhancements",
                    "Renut's renderer (package 28, Vulkan; Unleashed / Marathon's trimmed pixel outputs): the colour "
                    "channels a pipeline never writes (write mask, the target's format, no target) are 0 from the "
                    "pixel shader's exits on, after the alpha test, through a specialization constant from the "
                    "pipeline key, so NAK drops what computed only them (the colour of alpha-tested shadow draws, the "
                    "channels of masked passes). The alpha stays when a written channel blends with it or alpha to "
                    "coverage is on. No new pipelines (the key has the mask already). Same image");
REXCVAR_DEFINE_BOOL(tw2de_gpu_depth_words_view, true, "Game/Enhancements",
                    "Renut's renderer (package 28; fewer resolve copies): a texture over a depth resolve's memory (the "
                    "guest words, an 8_8_8_8 fetch; the game reads nearly every depth resolve so) samples a view of "
                    "the resolve's words texture instead of a copy of the whole texture made at its first bind after "
                    "each resolve (a 4-byte read and write a texel). The same bytes: every draw binds its textures "
                    "again, so the draws after a resolve read its words either way. Off in packages 28b-32 (the depth of field "
                    "was broken by other causes then: the blend skip, the stencil, the half pixel); on again since "
                    "2026-10-18 with the depth of field matching the emulated renderer");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_draw_resolves, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): single-sampled colour resolves are drawn (a texel copy into the "
                    "destination as a render target) instead of copied on the copy engine, which needs the whole GPU "
                    "idle before and after it. Same bits");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_depth_compression, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): depth/stencil targets get the GPU's hardware compression, as the "
                    "colour targets have (the main pass reads and writes far less depth memory). Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_alpha_spec, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): the alpha test's function is part of the pipeline (specialization "
                    "constant 903 of the deko3d shaders): a draw without the alpha test has no compare and no discard "
                    "in its pixel shader, and the GPU tests depth before shading. Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_tess_spec, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): a pipeline that is not a tessellated draw's gives its vertex shader "
                    "the patch kind 0 as specialization constant 904: the tessellation code goes. No new pipelines. "
                    "Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_vs_outputs, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): a pipeline's vertex shader writes only the outputs its pixel shader "
                    "reads (none for depth-only draws: the shadow maps), specialization constant 905: the others and "
                    "what computes them go. Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_uam_prmt, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): uam turns the shaders' byte swaps (the big-endian words the vertex "
                    "fetch reads from memory: bones, skinned vertices) into Maxwell's PRMT, one instruction each. Off: "
                    "the shifts and masks as before, with a DKSH cache of their own (deko3d_shaders_f446.bin, "
                    "compiled by the console as it goes). Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_uam_gvn, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): uam's value numbering over the dominator tree: what a shader computes "
                    "again later (the texture fetch of the early alpha test, repeated by the main body; equivalent "
                    "if / else branches) is reused, where it does not cost the pixel shader a step of 8 registers. "
                    "Off: a DKSH cache of its own (deko3d_shaders_f<flags>.bin, compiled by the console as it goes). "
                    "Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_uam_uniform_branches, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): uam leaves out the reconvergence point (SSY / SYNC) of an if / else "
                    "whose condition comes from constant buffers only (the same for every thread: it cannot diverge). "
                    "Off: a DKSH cache of its own (deko3d_shaders_f<flags>.bin, compiled by the console as it goes). "
                    "Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_renut_stall_present, false, "Game/Enhancements",
                    "The colour flash (2026-10-19): while the game stalls (loading) the overlay pump re-presents the "
                    "last front buffer every 16 ms (true, as before). Off: nothing is presented then unless a menu or "
                    "notification is up (the display keeps the last frame, as the console does), and a front buffer "
                    "no resolve wrote is never shown");
REXCVAR_DEFINE_BOOL(tw2de_renut_device_swizzle, true, "Game/Enhancements",
                    "The colour flash (2026-10-20): a texture whose header in guest memory describes the same data as "
                    "the device's fetch constant but differs in the fields SetTexture copies unchanged (signs, pitch, "
                    "tiling, swizzle, number format, exponent adjust, mip address) is sampled through the device's "
                    "fetch constant (what the GPU reads): the header is a temporary the game has rewritten (RenderDoc "
                    "capture of Ryujinx: a bloom level read through the swizzle 1,1,0,0 turned the whole frame "
                    "yellow). The same pixels whenever the header is current. Off: the header's, as before");
REXCVAR_DEFINE_INT32(tw2de_renut_portrait_fur_shells, 1, "Game/Enhancements",
                     "NOT exact, the user's call (2026-10-20): tw2de_renut_fur_shells for the fur drawn into targets of "
                     "128 x 128 or less (the dialogue portrait, 96 x 96, where 21 shells cost ~2.5 ms of the heaviest "
                     "frames for a few thousand pixels). 1 every shell; 3 draws 7 of 21")
    .range(1, 7);
REXCVAR_DEFINE_INT32(tw2de_renut_fur_shells, 1, "Game/Enhancements",
                     "NOT exact, the user's call (2026-10-20): 1 draws every fur shell (as the game). N > 1: of each fur "
                     "part's draws in a frame (the game draws every part of the body once a shell; a part = the same "
                     "shaders and index range; the fur family of tools/nullps_shaders.txt), every Nth is drawn, the "
                     "first always: 2 draws 11 of the game's 21 shells (thinner fur, the same length). The fur is about "
                     "18 ms of the heaviest frame's GPU at the stock clock")
    .range(1, 4);
REXCVAR_DEFINE_BOOL(tw2de_deko3d_uam_pressure, true, "tw2de",
                    "deko3d renderer (2026-10-21): uam computes each value as late as its first use allows when that "
                    "does not lengthen what else is live (tw2de flags 2048 + 8192, nv50_ir PressureSink): ~9 registers "
                    "fewer on the pixel shaders above 56, more warps on the GPU at once. Same results")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// TW2 (2026-11-12, the green tint): with the pressure flags (2048 + 8192 + 65536) TW2's G-buffer shaders
// (E8EB382B..., D98DDFF4..., 904379EF...) wrote their specular term saturate(cN.x * 0.005) as the albedo's red (a red
// constant per shader, green and blue right): everything lit came out green. All of tw2de_deko3d_uam_pressure off:
// right colours. The sink across blocks (65536) on its own switch to find which part does it.
REXCVAR_DEFINE_BOOL(tw2de_deko3d_uam_pressure_blocks, true, "tw2de",
                    "deko3d renderer (2026-10-22): the pressure sink across blocks too (uam flag 65536). Off from "
                    "2026-11-12 (the G-buffer's red miscompiled), on again since 2026-11-17: the miscompile was the "
                    "sink passing a colour output's register write (uam fixed, nv50_ir_peephole.cpp writesFixedGpr)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(tw2de_deko3d_uam_wide_rows, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-20, GPU): uam reads each bone row of tools/deko3d_glsl_opt.py's aw4 view "
                    "(a uvec4 of storage buffer 15) with one 128-bit load instead of four 32-bit ones (tw2de flag 1024): "
                    "the fur vertex shader 48 -> 12 loads, 596 -> 560 instructions; the console's profile shows those "
                    "vertex shaders memory-bound. Same words, same pixels. Aligned by construction: the fetch data's "
                    "storage binding starts on 256 bytes (render/draw.cpp) and a row is element n of 16 bytes. Off: the "
                    "32-bit loads, with a DKSH cache of its own (deko3d_shaders_f447.bin)");
REXCVAR_DEFINE_BOOL(tw2de_renut_diag_null_ps, false, "Game/Diagnostics",
                    "Diagnostic (2026-10-20): the fur family's pixel shaders (tools/nullps_shaders.txt) discard at once, so the GPU profile shows their draws' vertex and rasterisation cost alone. The fur vanishes: a measurement, not a picture (configs/tw2de_renut_diag_fur_vertex_only.toml)");
// TW2 (2026-11-13): sdk/src/ui/switch_perf.cpp, "tw2de_async_present" (read there by name). On by default: run ap1
// 28.96 fps mean / 27.08 worst window against 28.28-28.40 / 25.69-25.98 without, input -> present 53.8 ms against 60.4.
REXCVAR_DEFINE_BOOL(tw2de_async_present, true, "Game/Enhancements",
                    "The window's two binder calls of a present (queue the image, dequeue the next one: 2.7 ms a frame in the prologue's heaviest stretch) are made by a helper thread, so the renderer's feed thread records the next frame instead of waiting for the compositor's answers. The same calls in the same order");
// TW2 (2026-11-13, the user's choice): on by default, with tw2de_deko3d_kick_submit. Run k1: one list a frame goes
// out at the game's kick (190-300 per 10 s), so the game's render thread waits a third as long for its occlusion
// queries (480-1,700 ms per 10 s against 3,000-4,900); the frame rate is the same (28.36 against 28.46 fps).
REXCVAR_DEFINE_BOOL(tw2de_deko3d_eager_kicks, true, "Game/Enhancements",
                    "Input latency A/B (2026-10-20): the frame goes to the GPU in more, earlier parts: a command list (2026-11-05: a piece of about a quarter of the previous frame's draws, as without it) goes to the GPU at its own kick (its upload memory cleaned first, on the render thread), not at the next one. At the frame cap the GPU then works while the render thread is still replaying the frame instead of mostly after the present: the frame is done sooner after its controller read (the [latency] line's \"input -> GPU done\"). The same commands in the same order (configs/tw2de_deko3d_eager_kicks_ab.toml; in-run A/B target 18)");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_skin_once, false, "Game/Enhancements",
                    "GPU A/B (2026-10-20): the fur's skinned meshes (tools/skinonce_shaders.txt) skinned once a frame: a part's first draw of the frame writes each vertex's three skinned matrix rows to a buffer (constant 913, shared word v[84].z = 1), its other shells read them there (= 2) instead of loading 12 bone rows and blending them (the vertex shader about half as long). Only where every input of the skinning is the same draw for draw (shaders, index and vertex buffers, bone data and its constants); the same rows, bit for bit, so the same pixels (configs/tw2de_deko3d_skin_once_on.toml; in-run A/B target 17)");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_word_fx_spec, true, "Game/Enhancements",
                    "GPU (2026-11-12): the texture words' per-fetch extras as specialization constant 914, given per "
                    "draw: the exponent adjust (bit 0), the dynamic-resolution coordinates (bit 1) and the motion "
                    "vectors (bit 2) only where a bound texture word or the draw's motion word asks for them. Without "
                    "it every fetch of every shader ran them (an exp2, two divides and a ceil a fetch: the heaviest "
                    "pixel shaders about twice as long, by uam's own output). The same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_light_branch, false, "Game/Enhancements",
                    "GPU A/B (2026-10-20): in the heaviest lit pixel shaders (tools/lightbranch_shaders.txt) each point light's work runs in a branch on its attenuation test, so warps whose pixels the light does not reach skip it (a light is about 35 instructions); where every light reaches, the branches cost a few instructions. The same pixels; whether it is faster is the console's to say (configs/tw2de_deko3d_light_branch_on.toml)");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_gpr32, false, "Game/Enhancements",
                    "GPU A/B (2026-10-19): the pixel shaders of 33-40 GPRs (the fur family, the top of the GPU profile) "
                    "compiled with 32 at most, so the GPU keeps every warp slot (64 instead of about 48) to hide texture "
                    "latency, at the price of a few spills (the fur shader: 15 loads, 5 stores). The same pixels; "
                    "whether it is faster is the console's to say (configs/tw2de_deko3d_gpr32_on.toml)");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_early_z, true, "Game/Enhancements",
                    "GPU (2026-10-19): a pixel shader that discards (alpha test) in a draw that writes neither depth "
                    "nor stencil (the blended fur shells, particles) gets its depth test before it "
                    "(layout(early_fragment_tests), constant 909): the pixels the depth test rejects no longer run it. "
                    "The same pixels: with no depth or stencil write the discard has nothing to undo");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_txq_constants, true, "Game/Enhancements",
                    "GPU (2026-10-19): a pixel shader's texture size queries of level 0 read the size from a buffer "
                    "plume deko3d fills from the views it binds, instead of a texture instruction per pixel (A5E2, the "
                    "full-screen pass second in the GPU profile, ran 4 fetches and 4 queries a pixel; the fur shells' "
                    "stacked textures 1). Specialization constant 908 (tools/deko3d_glsl_opt.py, pass txq)");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_txq_verify, false, "Game/Enhancements",
                    "Test of tw2de_deko3d_txq_constants: the shaders run the query as before and paint the pixel "
                    "magenta where the buffer's size differs (constant 908 = 2; the variants compile at run time)");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_early_hoist, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): in a pixel shader with Renut's early alpha test, the main body's first "
                    "texture region (the fur's texture-array or 2D fetch) goes ahead of the test, so uam drops the "
                    "test's copy of it (specialization constant 907; the fur shader 4 texture fetches fewer, 2 more "
                    "registers). Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_renut_depth_words_lazy, true, "Game/Enhancements",
                    "Renut's renderer (2026-10-19): a depth resolve writes its words target (the 8_8_8_8 view of the "
                    "resolved memory, depth and stencil as bytes) only for destinations something reads that way (on "
                    "the emulator route: the depth of field's, 1 of 5 resolves a frame; the shadow maps' never), and "
                    "in the first 300 resolves of each. A read of words not written is served by writing them then "
                    "from the unchanged source; the 10 s depth resolve line counts both. Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_depth_handover, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-19, GPU): a depth resolve of a whole depth target into a texture of its "
                    "size that needs no words is not drawn: the texture is sampled from the target's image until the "
                    "target is bound again (then the resolve is drawn after all), and at the target's next whole clear "
                    "the texture takes that image and the target another. The shadow maps, resolved and cleared once a "
                    "frame, are never copied. The float a resolve writes is the depth it loads: same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_depth24, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-19, GPU): a D24S8 depth target (the shadow maps, small render-to-texture "
                    "targets) as 24-bit unorm depth with stencil, the Xenos's own format, instead of 32-bit float: half "
                    "the bytes written by its draws and read by its resolves and samples. Its depth is then the 24-bit "
                    "value the Xbox 360 keeps (the float target held more bits than the console). The 20e4 float depth "
                    "(D24FS8) stays 32-bit float");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_push_constants, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-19, render-thread proposals 2 and 5): a draw's float constants and "
                    "SharedConstants go into three fixed uniform buffers as pipelined updates (dkCmdBufPushConstants) "
                    "of the 64-byte groups that differ from what the GPU holds, instead of a new ring allocation of "
                    "the whole set per draw (4,352 and 1,344 bytes), cleaned at the submit and bound again. Same values "
                    "for every register a shader reads");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_push_constants_verify, false, "Game/Diagnostics",
                    "tw2de_deko3d_push_constants: after every draw's updates, checks that the model of the uniform "
                    "buffers holds the guest's value of every register the shaders read (and their literals), and "
                    "logs a draw where it does not (a test: slower)");
// TW2 (2026-11-13, the user's choice): on by default. Alone it measured the same as off (TW2 kicks about once a
// frame, so no list went out at a kick: 25.43 / 25.63 fps); with tw2de_deko3d_eager_kicks (also on) the list goes
// out at its own kick and the occlusion query waits fall by two thirds (run k1, see there).
REXCVAR_DEFINE_BOOL(tw2de_deko3d_kick_submit, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-19, input latency): at the game's kicks (several a frame) the command "
                    "list recorded so far is ended and handed to the GPU at the next kick, instead of the whole frame "
                    "at the present: the GPU starts a frame's work while the render thread still records the rest, so "
                    "the frame (and the controller input in it) reaches the screen sooner. At most 3 more lists a "
                    "frame, each of at least 200 draws. Same commands in the same order");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_latency_trim, false, "Game/Enhancements",
                    "Input latency (2026-10-20, deko3d, no vsync): where the GPU is the limit a recorded frame waited in "
                    "the GPU's queue behind the one running (the GPU's frame time less the recording time: 30 ms and "
                    "more in the heaviest scenes) and the game had read its controller that much earlier than needed. "
                    "On: after each present the render thread waits until the GPU has finished all but the frame's last "
                    "part (a fence at each kick submission), so the next frame is recorded, and the game thread "
                    "released, just in time; if the GPU then runs dry it stops for 60 frames. The [latency] line's "
                    "\"input -> GPU done\" and the \"latency trim\" line say what it does. Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_late_input, true, "Game/Enhancements",
                    "Input latency (2026-10-19): when the render thread is the slower one, the game's frame waits at "
                    "its Swap for the frame before; its controller read is delayed by the least such wait of the last "
                    "16 frames, less 2 ms, so the frame starts later with newer input and still reaches the render "
                    "thread in time (backend/render_thread.cpp). No wait (the game thread or the frame cap the limit): "
                    "no delay. The [latency] line every 10 s gives input -> swap -> present");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_ring_cleaner, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-19, render-thread proposal 23): the upload ring's cache clean (what the "
                    "CPU wrote, written out for the GPU before each submit) done at each kick by a thread on the "
                    "background core instead of by the render thread at the submit; a range the thread has not "
                    "started when the submit needs it is cleaned by the render thread. Same memory for the GPU");
REXCVAR_DEFINE_BOOL(tw2de_renut_store_cards, true, "Game/Enhancements",
                    "Renut's renderer (2026-10-19): cached vertex and index copies proven by the store cards (every "
                    "guest store outside the stack marks its 4 KB page, tools/store_cards.py) instead of hashing them "
                    "at their first use after every kick; a page written since is hashed as before. Only with "
                    "tw2de_renut_exact_streams, and only when the generated code marks the cards. The same pixels");
REXCVAR_DEFINE_BOOL(tw2de_renut_store_cards_verify, false, "Game/Diagnostics",
                    "PC test of tw2de_renut_store_cards: every copy the cards prove is hashed as well, and a copy whose "
                    "bytes changed under clean cards is logged (a writer of guest memory that marks none) and hashed");
REXCVAR_DEFINE_BOOL(tw2de_renut_cpu_memos, true, "Game/Enhancements",
                    "Renut's renderer (2026-10-19): the render thread's per-draw lookups memoised (render targets, "
                    "texture bindings, vertex streams, memexport checks), each keyed by everything its lookup reads and "
                    "an epoch bumped by every change of what it reads. The same results");
REXCVAR_DEFINE_BOOL(tw2de_renut_pipeline_memo, true, "Game/Enhancements",
                    "Renut's renderer (2026-10-19): a 64-entry memo of the pipeline each key gave (built, or the generic "
                    "one a specialisation draws with while pending or after failing), before the key's XXH3 and the "
                    "map. The same pipelines");
REXCVAR_DEFINE_BOOL(tw2de_renut_resolve_skip, false, "Game/Enhancements",
                    "Renut's renderer (2026-10-19): a resolve the same as the last one into its texture (same source, "
                    "rectangle and place) whose source nothing has written since (no draw that can write it, no clear) "
                    "is not done again: the texture already holds it. The count is in the 10 s depth resolve line. "
                    "Build 621: DEFAULT OFF -- a skipped duplicate can hold a stale intra-frame copy; the device "
                    "opt-in is tw2-resolve-dedupe.txt in Download (LatchTuning), which is what actually enables it");
REXCVAR_DEFINE_INT32(tw2de_deko3d_compile_priority, 0x2C, "Game/Enhancements",
                     "deko3d renderer: the uam shader compile thread's priority (Horizon: higher is lower; the game's "
                     "threads are 0x3B, the render thread 0x2C), on tw2de_background_compile_core. tw2de "
                     "(2026-10-22): fixed (no more lending by the waiting thread); between compiles the thread sleeps in "
                     "the kernel (svcWaitForAddress), so a high priority costs nothing while idle. 0: as created (any core)");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_barrier_merge, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-19, GPU): barriers recorded one after another with no GPU work between "
                    "them are emitted as one (the strongest wait, every invalidation) right before the next command "
                    "that does work: one pipeline drain instead of several. Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_barrier_lean, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-19, GPU): a transition into a layout that is only written next keeps "
                    "the texture cache (only a read after a write needs it invalidated, and that read's transition "
                    "does it), and a texture going from one read layout to another needs no barrier at all. Same "
                    "pixels");
REXCVAR_DEFINE_BOOL(tw2de_deko3d_zcull, true, "Game/Enhancements",
                    "deko3d renderer (2026-10-18): hierarchical depth culling (Zcull) on the queue: tiles a draw cannot "
                    "pass the depth test in are skipped before shading. Same pixels");
REXCVAR_DEFINE_BOOL(tw2de_renut_cache_save_quiet, true, "Game/Enhancements",
                    "Renut's renderer (package 28; as Unleashed saves its pipeline cache at loading screens): the "
                    "pipeline cache is saved once no pipeline was built for 15 s (and at most once a minute; after "
                    "5 minutes of steady compiling regardless), not every minute with new pipelines: the save holds "
                    "the driver's cache lock, which a compile on the render thread waits for. Same pipelines");

#if REX_PLATFORM_SWITCH
// The two contracts with the linked NVK (mesa-switch-main-nfsmw-source: nvk_cmd_buffer.h, struct nvk_switch_dibujo and
// struct nvk_switch_set4), field for field as tw2de's renderer declares them (masseffect_native_draws.cpp; the same
// definitions, so one type each across the program). Weak: an NVK without them leaves the addresses null.
extern "C" {
struct NvkSwitchSet4Counts {
  uint64_t bindings_difference;
  uint64_t complete_bindings;
  uint64_t writes_root;
  uint64_t dwords_root;
  uint64_t cbufs_dirty;
  uint64_t cbufs_saved;
  uint64_t draws;
  uint64_t checks;
  uint64_t differences;
};
struct NvkSwitchSet4 {
  int32_t version;
  int32_t request;
  int32_t environment;
  int32_t off;
  NvkSwitchSet4Counts total;
};
extern NvkSwitchSet4 nvk_switch_set4 __attribute__((weak));
struct NvkSwPart {
  uint64_t times;
  uint64_t ticks;  // CNTPCT_EL0, a ticks_per_second
};
struct NvkSwImprovement {
  int32_t request;  // written by the app: 1 yes, 0 no
  int32_t off;  // 1: its guard saw a MISMATCH
  uint64_t uses;
  uint64_t validated;
  uint64_t differences;
  uint64_t no_check;
};
struct NvkSwitchDraw {
  int32_t version;
  int32_t measure;
  int32_t measure_failures;
  int32_t environment;
  uint64_t ticks_per_second;
  NvkSwPart parts[16];   // enum nvk_sw_part
  uint64_t counts[13];    // enum nvk_sw_count
  NvkSwImprovement improvements[5];  // emission, cbufs, dynamic, set4_fast (not applied), prefetch
};
extern NvkSwitchDraw nvk_switch_draw __attribute__((weak));
extern NvkSwitchDraw nvk_switch_dibujo __attribute__((weak));
void vk_switch_preload_pipeline(VkPipeline pipeline) __attribute__((weak));
}
static_assert(sizeof(NvkSwitchSet4) == 16 + 9 * 8, "NvkSwitchSet4 must have the same size as in NVK");
static_assert(sizeof(NvkSwitchDraw) == 24 + 16 * 16 + 13 * 8 + 5 * 40, "NvkSwitchDraw: same size as in NVK");
#endif

REXCVAR_DEFINE_BOOL(tw2de_renut_pipeline_cache, true, "Game/Enhancements",
                    "Renut's renderer (Vulkan): the driver's compiled pipelines persist in cache/renut_pipelines.bin "
                    "(plume's pipeline cache), so the next start builds the listed pipelines from the file. Saved "
                    "when new pipelines were compiled, at most once a minute, and at exit. Same pipelines");
REXCVAR_DEFINE_BOOL(tw2de_renut_pmull_hash, true, "Game/Enhancements",
                    "Renut's renderer, ARM only: its per-frame content hashes of guest data (vertex streams, index "
                    "ranges, texture samples) use tw2de's PMULL-folded 64-bit CRC instead of XXH3, half the "
                    "instructions per byte on the A57. Checked against the bit-by-bit reference at start");
REXCVAR_DEFINE_BOOL(tw2de_renut_upload_cached, true, "Game/Enhancements",
                    "Renut's renderer, the Switch only: its upload ring (every draw's constants, converted vertices "
                    "and indices, texture uploads) in CPU-cached memory, flushed before each submission, instead of "
                    "write-combined memory: the A57 wrote 5,251 MB/s there against 2,506 (sa2-nx, tw2de's "
                    "masseffect_native_upload_memory = 1). On the PC's discrete GPU cached memory is slower to read, "
                    "so the PC keeps write-combined. Same bytes");
REXCVAR_DEFINE_INT32(tw2de_renut_ab_target, 0, "Game",
                     "Renut's renderer, in-run A/B: 0 none; 1 tw2de_renut_precise_barriers; 2 the render thread's pin "
                     "to tw2de_ring_core (the Switch); 3 tw2de_renut_shared_dedupe; 4 tw2de_renut_push_point_only; "
                     "5 tw2de_renut_capture_pool; 6 tw2de_renut_exact_streams (what the exact rule costs); 7 "
                     "tw2de_gpu_bool_spec (the generic pipelines in the off half); 8 tw2de_gpu_blend_skip; 9 "
                     "tw2de_gpu_tess_grid; 10 none (was tw2de_renut_check_worker, removed in package 28b); 11 tw2de_gpu_depth_only; 12 tw2de_gpu_output_trim; 13 "
                     "tw2de_gpu_depth_words_view; 14 tw2de_renut_record_worker; 15 tw2de_deko3d_light_branch, 16 "
                     "tw2de_deko3d_gpr32 and 17 tw2de_deko3d_skin_once (2026-10-20: the key on; the off half's "
                     "pipelines are built without its constant); 18 tw2de_deko3d_eager_kicks; 19 "
                     "none (was tw2de_late_input_gpu, removed in package 36s). The part is "
                     "switched off and on every tw2de_renut_ab_s seconds; the \"[renut A/B]\" line every 10 s gives "
                     "both halves' frame rate, render thread and GPU time")
    .range(0, 19);
REXCVAR_DEFINE_INT32(tw2de_renut_ab_s, 4, "Game", "Renut's renderer: the half-period of tw2de_renut_ab_target, in seconds")
    .range(1, 60);
REXCVAR_DEFINE_STRING(tw2de_renut_ab_targets, "", "Game",
                      "Renut's renderer, in-run A/B over several targets (2026-10-20): a list of tw2de_renut_ab_target "
                      "numbers (\"15,16\"); each in turn is switched off and on for one tw2de_renut_ab_s period each, "
                      "the next one after, and the 10 s report has a \"[renut A/B]\" line for each with its halves "
                      "so far. One console run measures them all. Empty: tw2de_renut_ab_target alone");
REXCVAR_DEFINE_BOOL(tw2de_renut_push_point_only, true, "Game/Enhancements",
                    "Renut's renderer (Vulkan): with the constants in uniform buffers, the push constant (the three "
                    "constant addresses) is read only by the point sprites' geometry shader, so only point-list draws "
                    "push it, not every draw (NVK: a root-table upload a draw less). Same output");
REXCVAR_DEFINE_BOOL(tw2de_renut_capture_pool, true, "Game/Enhancements",
                    "Renut's renderer: a queued draw's capture (its 12.7 KB device snapshot and the closure the render "
                    "thread runs) comes from a pool and goes back to it, instead of three heap allocations per draw on "
                    "the game thread freed on the render thread (the Switch's malloc has one lock). Same data");
REXCVAR_DEFINE_BOOL(tw2de_renut_neon_swap, true, "Game/Enhancements",
                    "Renut's renderer, ARM only: the vertex conversion's byte swaps (guest big-endian words to the "
                    "host's) 16 bytes per NEON byte reverse instead of a word at a time. Same bytes");
REXCVAR_DEFINE_BOOL(tw2de_renut_shared_dedupe, true, "Game/Enhancements",
                    "Renut's renderer: a draw whose SharedConstants (texture and sampler slots, booleans, render "
                    "state; 1,344 bytes) equal the previous draw's on the same command list reuses that upload: no "
                    "copy into upload memory and no descriptor set bind (NVK: a root-table update). Exact compare");
REXCVAR_DEFINE_BOOL(tw2de_renut_queue_notify_idle, true, "Game/Enhancements",
                    "Renut's renderer: work queued for the render thread (every draw) wakes it only while it waits, "
                    "instead of a condition-variable notify per item (a kernel call on the Switch, about 1,500 a frame "
                    "from the game threads). The render thread checks the queue under the same lock before it sleeps");
REXCVAR_DEFINE_BOOL(tw2de_renut_linked_stages, true, "Game/Enhancements",
                    "Renut's renderer, the Switch: NVK compiles each pipeline's stages together (its default), not "
                    "with the per-stage keys of masseffect_nvk_cache_per_stage (disable_lto), so the vertex outputs the "
                    "pixel shader does not read are dropped: Renut's vertex shaders write every output, zeros for the "
                    "unused ones. More compiling, kept by tw2de_renut_pipeline_cache. Same image");
REXCVAR_DEFINE_BOOL(tw2de_renut_exact_streams, true, "Game",
                    "Renut's renderer: a cached copy of a vertex stream or index range is hashed whole on its first use "
                    "after each kick (where the game may learn the GPU is done with a buffer and rewrite it) and "
                    "converted again if its guest bytes changed, instead of Renut's check on a background thread once "
                    "every 4 frames, after which a rewritten range could draw from its old copy for about 5 frames. "
                    "The exact rule (tw2de's renderer proves its persistent vertex blocks the same way); not under "
                    "a master switch");
// Batch 6 (audit H 3.1): on by default on Android too. The phone has no
// VK_EXT_memory_budget in plume's VMA setup, so the reserve trigger reads a
// heap-size-derived budget and may never fire before the LMK; what the policy
// still buys there is the stream-cache cap (128 MiB, not 768), the stream
// idle time and the upload-ring trim, plus the byte-based cold/resolve
// eviction in textures.cpp. A released texture/copy is remade from guest
// memory: same picture, bounded slope.
#if REX_PLATFORM_SWITCH || defined(__ANDROID__)
constexpr bool kMemoryPolicyDefault = true;
#else
constexpr bool kMemoryPolicyDefault = false;
#endif
REXCVAR_DEFINE_BOOL(tw2de_renut_memory_policy, kMemoryPolicyDefault, "Game",
                    "Renut's renderer: its memory limits sized for the console (on by default on the Switch and Android, where NVK "
                    "gives about 1,280 MB of GPU memory budget; Renut sized them for a PC): idle host textures released "
                    "below tw2de_renut_textures_reserve_mb of budget left, the stream cache capped at "
                    "tw2de_renut_stream_cache_mb and emptied of copies idle tw2de_renut_stream_cache_idle_s, upload ring "
                    "chunks of a heavy frame released after tw2de_renut_upload_trim_frames. The same picture: a released "
                    "texture or copy is made again from guest memory. Not under a master switch");
REXCVAR_DEFINE_INT32(tw2de_renut_textures_reserve_mb, 192, "Game",
                     "tw2de_renut_memory_policy: with less than this much of the GPU memory budget left, or the "
                     "bindless table three quarters full (checked every 32 frames), the host textures not bound for "
                     "120 frames are released (made again from guest memory when bound). Never a resolve destination "
                     "(tw2de_renut_keep_gpu_written). 0: Renut's rule only (85 % of the budget, 600 frames idle, "
                     "checked every 120)")
    .range(0, 16384);
REXCVAR_DEFINE_BOOL(tw2de_renut_keep_gpu_written, true, "Game",
                    "Renut's renderer: a host texture the GPU wrote (a resolve destination; Renut writes nothing back "
                    "to guest memory) is never released by an eviction rule, as it could not be made again from guest "
                    "memory (Renut's backstop released them after 3,600 idle frames). Replaced as before when the game "
                    "frees or reuses their memory. The exact rule: not under a master switch");
REXCVAR_DEFINE_BOOL(tw2de_renut_diag_gpu_shaders, false, "Game/Diagnostics",
                    "Renut's renderer, a measurement (package 28b): renut_gpu_profile's passes split by pixel shader "
                    "and blending (a timestamp where the shader changes), with draws a frame, 60 lines: the main "
                    "1280x720 pass broken down in ms. The timestamps cost some GPU and render thread time");
REXCVAR_DEFINE_BOOL(tw2de_renut_diag_trim_poison, false, "Game/Diagnostics",
                    "Renut's renderer, a test of tw2de_gpu_output_trim (package 28): the channels it trims are 60000 "
                    "instead of 0, so a channel trimmed wrongly shows; the image must be the same as without the test");
REXCVAR_DEFINE_BOOL(tw2de_renut_diag_resolve_trace, false, "Game/Diagnostics",
                    "Renut's renderer, a measurement (package 28): one frame every 30 s, every resolve (source and "
                    "destination), clear, change of render targets (with its draws) and first sample of a resolved "
                    "texture, as \"[trace]\" lines");
REXCVAR_DEFINE_INT32(tw2de_renut_diag_build_delay_ms, 0, "Game/Diagnostics",
                     "Renut's renderer, a test (package 27c): every pipeline build waits this long first, on whichever "
                     "thread builds it, so the PC compiles as slowly as the console (the one-frame flashes seen there "
                     "around compiles)")
    .range(0, 2000);
REXCVAR_DEFINE_BOOL(tw2de_renut_diag_poison_slots, false, "Game/Diagnostics",
                    "Renut's renderer, a test: descriptor slots given back point at a magenta texture instead of the "
                    "null one, so a draw still sampling a released texture shows magenta (sa2-nx's poison test). With "
                    "a large tw2de_renut_textures_reserve_mb it checks the eviction rules");
REXCVAR_DEFINE_INT32(tw2de_renut_stream_cache_mb, 128, "Game",
                     "tw2de_renut_memory_policy: the converted-stream cache (vertex streams and index ranges kept "
                     "across frames) takes no more copies past this size (Renut: 768 MB)")
    .range(16, 768);
REXCVAR_DEFINE_INT32(tw2de_renut_stream_cache_idle_s, 20, "Game",
                     "tw2de_renut_memory_policy: a cached copy no draw read for this many seconds (at 30 frames a "
                     "second) goes (Renut: 120 s)")
    .range(2, 120);
REXCVAR_DEFINE_INT32(tw2de_renut_upload_trim_frames, 900, "Game",
                     "tw2de_renut_memory_policy: upload ring chunks beyond what the frames since the last trim used "
                     "(a loading frame's texture uploads grow the ring by 32 MB chunks) are released after this many "
                     "frames (Renut: 600). tw2de (2026-10-19, render-thread proposal 18): 900 (was 120): a chunk "
                     "released after 60 frames without a heavy frame was made again by the next one on the render "
                     "thread, mid-draw (a 32 MB heap allocation and its GPU mapping)")
    .range(8, 3600);
REXCVAR_DEFINE_BOOL(tw2de_renut_precise_barriers, true, "Game/Enhancements",
                    "Renut's renderer (Vulkan): plume's barriers take their access masks from the layouts and the "
                    "declared accesses instead of MEMORY_READ | MEMORY_WRITE on both sides, which NVK turns into "
                    "cache flushes and invalidations at every barrier. Same ordering for every access that exists");

REXCVAR_DECLARE(bool, tw2de_frame_dump);  // render/draw.cpp
namespace tw2de::renut_gpu {

// tw2de_renut_shared_dedupe's counts (render thread), read by the [renut] report (game thread).
std::atomic<uint64_t> g_shared_reused{0}, g_shared_uploaded{0};
// tw2de_renut_exact_streams' counts and tw2de_renut_memory_policy's evictions, for the same report.
std::atomic<uint64_t> g_exact_checks{0}, g_exact_bytes{0}, g_exact_stale{0}, g_late_stale{0}, g_reserve_evicted{0};
// Package 27c: how the checks spread over a frame (the design of cheaper ones): checks of a copy already checked in the
// same frame, the kicks that start the intervals, and the game's fence queries.
std::atomic<uint64_t> g_exact_repeat{0}, g_exact_repeat_bytes{0}, g_kicks{0}, g_fence_queries{0};
std::atomic<uint64_t> g_exact_memo{0}, g_exact_memo_bytes{0};
// tw2de (2026-10-19): tw2de_renut_store_cards' checks.
std::atomic<uint64_t> g_cards_clean{0}, g_cards_clean_bytes{0}, g_cards_dirty{0}, g_cards_missed{0};
std::atomic<uint64_t> g_tex_cards[4], g_tex_cards_bytes{0};  // proven, hashed, re-uploads saved, changed (verify)
std::atomic<uint64_t> g_kind_depth_only{0}, g_kind_depth_plain{0}, g_kind_nothing{0}, g_kind_partial{0};
std::atomic<uint64_t> g_depth_only_draws{0};  // tw2de_gpu_depth_only (package 28)
std::atomic<uint64_t> g_resolves_drawn{0};  // tw2de_deko3d_draw_resolves (2026-10-18)
std::atomic<uint64_t> g_resolves_skipped[2];  // tw2de_renut_resolve_skip (2026-10-19): colour, depth
std::atomic<uint64_t> g_words_lazy[3];  // tw2de_renut_depth_words_lazy: not written, written late, read stale
std::atomic<uint64_t> g_handover[6];    // tw2de_deko3d_depth_handover (CountHandOver)
std::atomic<uint64_t> g_fetch_misaligned[2];  // 2026-10-20: draws checked, draws off 16 bytes (CountFetchAlignment)
std::atomic<uint64_t> g_device_swizzle[2];  // 2026-10-20: binds through the device's swizzle, frames with one
std::atomic<uint32_t> g_device_swizzle_frame{0};
std::atomic<uint64_t> g_fur_shells[2];  // 2026-10-20 tw2de_renut_fur_shells: drawn, skipped
std::atomic<uint64_t> g_skin_once[8];  // 2026-10-20 tw2de_deko3d_skin_once: written, read, plain, no room; + 4 not fur
std::atomic<uint64_t> g_exp_adjust[3];  // 2026-10-20: binds with an exponent adjust: all, negative, positive
std::atomic<uint64_t> g_skin_miss[6];  // near misses by field: streams, fetch window, index, first vertex, shared, any
std::atomic<uint64_t> g_header_differ[7];  // 2026-10-20: binds whose header (same data) differs from the device, per dword
std::atomic<uint64_t> g_ring_published{0};  // render-thread proposal 23
std::atomic<uint64_t> g_kick_submit[4];      // lists submitted at a kick, ranges cleaned by the thread / by the render thread
std::atomic<uint64_t> g_pushed[4];      // tw2de_deko3d_push_constants: float bytes, shared bytes, draws, verify misses
std::atomic<uint64_t> g_depth_float_sampled{0};  // 2026-10-18 census
std::atomic<uint64_t> g_words_viewed{0}, g_words_copied{0};  // tw2de_gpu_depth_words_view (package 28)
// tw2de_gpu_bool_spec's: draws with specialised bools, of them drawn with the generic pipeline, specialised built.
std::atomic<uint64_t> g_bool_draws{0}, g_bool_generic{0}, g_bool_built{0};
// tw2de_gpu_tess_grid's: the corners the per-corner form would shade, and the grid's vertices.
std::atomic<uint64_t> g_tess_corners{0}, g_tess_vertices{0};
// tw2de_renut_cache_save_quiet (package 28): pipelines built (any thread) and when the last one was, steady-clock ms.
std::atomic<uint64_t> g_pipelines_built{0};
std::atomic<int64_t> g_last_build_ms{0};

int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void NotePipelineBuilt() {
  g_pipelines_built.fetch_add(1, std::memory_order_relaxed);
  g_last_build_ms.store(SteadyMs(), std::memory_order_relaxed);
}

// Batch 8 (audit K M6): the HUD's pipelines-built count (src/android_bridge.cpp, weak
// there). The render-thread pipeline stall is invisible in the shader counters alone.
extern "C" unsigned long long TW2_PipelineBuiltCount() {
  return g_pipelines_built.load(std::memory_order_relaxed);
}

// The A/B word (tw2de_renut_ab); the header reads it inline.
std::atomic<int> g_ab_off{0};

namespace {

constexpr int kRenderThreadPriority = 0x2C;   // above the game's threads (0x3B), as tw2de's ring decoder
// The lowest an application thread takes is 0x3B (package 27c: 0x3F was refused on the console, "NOT accepted",
// and the workers ran at the default; UnleashedRecomp-NX's pipeline compiler takes 0x3B).
constexpr int kBackgroundPriority = 0x3B;

bool PipelineCacheOn() {
  return ::renut::gpu::IsVulkan() && EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_renut_pipeline_cache));
}

// The saver: plume's save asks the driver for its whole cache under the driver's lock, which pipeline creation on the
// render thread also takes, so it runs on its own low-priority thread, only when something new was compiled.
struct Saver {
  std::mutex mutex;
  std::condition_variable cv;
  bool stop = false;
  std::thread thread;
  plume::RenderDevice *device = nullptr;
};
Saver g_saver;

bool SaveNow(const char *why) {
  // work965: the result was discarded, so the saver marked builds
  // saved (and spent its first-save) even when the write/tag failed
  // and never retried until new pipelines compiled.
  const bool saved = g_saver.device && g_saver.device->savePipelineCache();
  if (saved)
    REXLOG_INFO("[renut] pipeline cache saved ({})", why);
  return saved;
}

// The PMULL fingerprint against its bit-by-bit reference over lengths 0-300 (every tail and fold path) of
// pseudo-random bytes, with and without a seed. Any difference keeps XXH3 for the session.
bool PmullSelfTest() {
#if TW2DE_PMULL_FINGERPRINT
  uint8_t data[300];
  uint64_t x = 0x9E3779B97F4A7C15ull;
  for (uint8_t &b : data) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    b = uint8_t(x >> 24);
  }
  for (size_t n = 0; n <= sizeof(data); ++n) {
    for (const uint64_t seed : {uint64_t(0), uint64_t(0xC0FFEE1234567890ull)}) {
      if (pmull_fingerprint::Fingerprint(data, n, seed) != pmull_fingerprint::Reference(data, n, seed))
        return false;
    }
  }
  return true;
#else
  return false;
#endif
}

// The 10 s report and the A/B halves. Game frames come from the game thread, the rest from the render thread.
struct Stats {
  std::mutex mutex;
  std::chrono::steady_clock::time_point start{}, last_report{}, last_frame{};
  struct Half {
    uint64_t game_frames = 0, render_frames = 0, gpu_frames = 0;
    double render_ms = 0.0, gpu_ms = 0.0, seconds = 0.0;
  };
  Half total, halves[2];   // halves[1]: the part on, [0]: off
  int half = 1;            // the half now running (the render thread applies it)
  int applied = -1;        // the half the render thread applied last (2026-10-20: target * 2 + half)
  // tw2de (2026-10-20, tw2de_renut_ab_targets): the list's halves by target, and the place in it.
  Half by_target[32][2];
  uint32_t cycle = 0;
  std::chrono::steady_clock::time_point half_start{};
};
Stats g_stats;

const char *AbName(int target) {
  switch (target) {
  case 1: return "tw2de_renut_precise_barriers";
  case 2: return "render thread pin (tw2de_ring_core)";
  case 3: return "tw2de_renut_shared_dedupe";
  case 4: return "tw2de_renut_push_point_only";
  case 5: return "tw2de_renut_capture_pool";
  case 6: return "tw2de_renut_exact_streams";
  case 7: return "tw2de_gpu_bool_spec";
  case 8: return "tw2de_gpu_blend_skip";
  case 9: return "tw2de_gpu_tess_grid";
  case 11: return "tw2de_gpu_depth_only";
  case 12: return "tw2de_gpu_output_trim";
  case 13: return "tw2de_gpu_depth_words_view";
  case 14: return "tw2de_renut_record_worker";
  case 15: return "tw2de_deko3d_light_branch";
  case 16: return "tw2de_deko3d_gpr32";
  case 17: return "tw2de_deko3d_skin_once";
  case 18: return "tw2de_deko3d_eager_kicks";
  default: return "none";
  }
}

// The A/B target whose part is in its "off" half now (0: none). The per-draw keys (3-5) read it on every use.

bool g_precise_barriers_on = false;  // tw2de_renut_precise_barriers as configured (BeforeDeviceCreated)

}  // namespace

namespace {

// tw2de (2026-10-20, tw2de_renut_ab_targets): the list, read once (numbers 1-31).
const std::vector<int> &AbTargets() {
  static const std::vector<int> list = [] {
    std::vector<int> v;
    const std::string s = REXCVAR_GET(tw2de_renut_ab_targets);
    int n = 0;
    bool digit = false;
    for (const char c : s + ",") {
      if (c >= '0' && c <= '9') {
        n = n * 10 + (c - '0');
        digit = true;
      } else {
        if (digit && n > 0 && n < 32)
          v.push_back(n);
        n = 0;
        digit = false;
      }
    }
    return v;
  }();
  return list;
}
// The target the A/B switches now (requires g_stats.mutex).
int AbTargetLocked() {
  const std::vector<int> &list = AbTargets();
  if (list.empty())
    return REXCVAR_GET(tw2de_renut_ab_target);
  return list[g_stats.cycle % list.size()];
}

// Render thread: the part as the half says.
void AbApply(int target, bool on) {
  g_ab_off.store(on ? 0 : target, std::memory_order_relaxed);
  if (target == 1) {
#if !TW2DE_SWITCH_NO_VULKAN  // tw2de (2026-10-23): no plume Vulkan back end in a deko3d-only Switch build
    plume::SetVulkanPreciseBarriers(on && g_precise_barriers_on);
#endif
  } else if (target == 2) {
#if REX_PLATFORM_SWITCH
    const int32_t core = REXCVAR_GET(tw2de_ring_core);
    if (core >= 0)
      (void)(on ? RexSwitchPinCurrentThreadToCore(int(core)) : RexSwitchUnpinCurrentThread(-1));
#endif
  }
}
// 2026-10-20: CountDrawSource's counts (the render thread's).
std::atomic<uint64_t> g_draw_source[2];


}  // namespace

void StatsGameFrame() {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(g_stats.mutex);
  if (g_stats.start == std::chrono::steady_clock::time_point{}) {
    g_stats.start = g_stats.last_report = g_stats.half_start = g_stats.last_frame = now;
    return;
  }
  ++g_stats.total.game_frames;
  ++g_stats.halves[g_stats.half].game_frames;
  // Each frame's time goes to the half it ran in, so a half still running at a report counts what it has so far.
  g_stats.halves[g_stats.half].seconds += std::chrono::duration<double>(now - g_stats.last_frame).count();
  g_stats.last_frame = now;
  int target = AbTargetLocked();
  if (target && std::chrono::duration<double>(now - g_stats.half_start).count() >= double(REXCVAR_GET(tw2de_renut_ab_s))) {
    g_stats.half ^= 1;
    g_stats.half_start = now;
    // tw2de (2026-10-20, tw2de_renut_ab_targets): after a target's off half (on, then off), the next target, on.
    if (!AbTargets().empty() && g_stats.half == 1) {
      for (int h = 0; h < 2; ++h) {
        Stats::Half &to = g_stats.by_target[target][h];
        const Stats::Half &from = g_stats.halves[h];
        to.game_frames += from.game_frames;
        to.render_frames += from.render_frames;
        to.gpu_frames += from.gpu_frames;
        to.render_ms += from.render_ms;
        to.gpu_ms += from.gpu_ms;
        to.seconds += from.seconds;
        g_stats.halves[h] = {};
      }
      ++g_stats.cycle;
      target = AbTargetLocked();
    }
  }
  const double since = std::chrono::duration<double>(now - g_stats.last_report).count();
  if (since < 10.0)
    return;
  // tw2de (2026-10-24): the report (about ten lines from the game thread) only with log_diagnostics or an A/B
  // target; the generated code's self-checks report either way.
  if (!target && !REXCVAR_GET(log_diagnostics)) {
    tw2de::CodegenChecksReport(static_cast<int>(since + 0.5));
    g_stats.total = {};
    g_stats.last_report = now;
    return;
  }
  const Stats::Half &t = g_stats.total;
  const uint64_t reused = g_shared_reused.exchange(0, std::memory_order_relaxed);
  const uint64_t uploaded = g_shared_uploaded.exchange(0, std::memory_order_relaxed);
  const uint64_t exact_checks = g_exact_checks.exchange(0, std::memory_order_relaxed);
  const uint64_t exact_bytes = g_exact_bytes.exchange(0, std::memory_order_relaxed);
  const uint64_t exact_stale = g_exact_stale.exchange(0, std::memory_order_relaxed);
  const uint64_t late_stale = g_late_stale.exchange(0, std::memory_order_relaxed);
  const uint64_t exact_repeat = g_exact_repeat.exchange(0, std::memory_order_relaxed);
  const uint64_t exact_repeat_bytes = g_exact_repeat_bytes.exchange(0, std::memory_order_relaxed);
  const uint64_t kicks = g_kicks.exchange(0, std::memory_order_relaxed);
  const uint64_t fence_queries = g_fence_queries.exchange(0, std::memory_order_relaxed);
  const uint64_t exact_memo = g_exact_memo.exchange(0, std::memory_order_relaxed);
  const uint64_t exact_memo_bytes = g_exact_memo_bytes.exchange(0, std::memory_order_relaxed);
  const uint64_t evicted = g_reserve_evicted.exchange(0, std::memory_order_relaxed);
  const uint64_t bool_draws = g_bool_draws.exchange(0, std::memory_order_relaxed);
  const uint64_t bool_generic = g_bool_generic.exchange(0, std::memory_order_relaxed);
  const uint64_t bool_built = g_bool_built.exchange(0, std::memory_order_relaxed);
  const uint64_t tess_corners = g_tess_corners.exchange(0, std::memory_order_relaxed);
  const uint64_t tess_vertices = g_tess_vertices.exchange(0, std::memory_order_relaxed);
  REXLOG_INFO("[renut] {:.1f} s: {} game frames ({:.2f} fps), render thread busy {:.2f} ms a frame ({} frames), "
              "GPU {:.2f} ms a frame ({} frames); {} draws, SharedConstants reused by {} (tw2de_renut_shared_dedupe); "
              "cached streams: {} checks of {:.1f} MB ({} of them, {:.1f} MB, of a copy already checked in the frame; {} "
              "answered by the interval memo, {:.1f} MB not read again; {} kicks, {} fence queries), {} stale caught (tw2de_renut_exact_streams), {} found stale late; {} textures released under the reserve (tw2de_renut_memory_policy); specialised bools: {} "
              "draws, {} of them on the generic pipeline while theirs was built, {} pipelines built "
              "(tw2de_gpu_bool_spec); tessellation: {} grid vertices for {} corners (tw2de_gpu_tess_grid)",
              since, t.game_frames, double(t.game_frames) / since,
              t.render_frames ? t.render_ms / double(t.render_frames) : 0.0, t.render_frames,
              t.gpu_frames ? t.gpu_ms / double(t.gpu_frames) : 0.0, t.gpu_frames, reused + uploaded, reused,
              exact_checks, double(exact_bytes) / double(1u << 20), exact_repeat,
              double(exact_repeat_bytes) / double(1u << 20), exact_memo, double(exact_memo_bytes) / double(1u << 20),
              kicks, fence_queries, exact_stale, late_stale, evicted,
              bool_draws,
              bool_generic, bool_built, tess_vertices, tess_corners);
  {
    const uint64_t immediate = g_draw_source[0].exchange(0, std::memory_order_relaxed);
    const uint64_t replayed = g_draw_source[1].exchange(0, std::memory_order_relaxed);
    REXLOG_INFO("[renut] draw sources: {} immediate (a whole device copy each, {:.1f} MB), {} replayed from recorded "
                "command buffers (device deltas)", immediate,
                double(immediate) * double(renut::gpu::d3d::kDeviceSnapshotSize) / double(1u << 20), replayed);
  }
  // 2026-10-20 (from sa2-nx): what the immediate draws keep of the device (backend/queued.cpp, tw2de_renut_snapshot_deltas).
  if (const std::string deltas = ::renut::gpu::SnapshotDeltaReport(); !deltas.empty())
    REXLOG_INFO("[renut] {}", deltas);
  if (g_latched_ready.load(std::memory_order_acquire) && g_latched.store_cards) {
    const uint64_t clean = g_cards_clean.exchange(0, std::memory_order_relaxed);
    const uint64_t clean_bytes = g_cards_clean_bytes.exchange(0, std::memory_order_relaxed);
    const uint64_t dirty = g_cards_dirty.exchange(0, std::memory_order_relaxed);
    const uint64_t missed = g_cards_missed.exchange(0, std::memory_order_relaxed);
    REXLOG_INFO("[renut] store cards: {} copies proven by their cards ({:.1f} MB not hashed), {} with a page written "
                "(hashed){} (tw2de_renut_store_cards); textures: {} checks proven, {} hashed, {} dynamic re-uploads "
                "not made ({:.1f} MB not read){}",
                clean, double(clean_bytes) / double(1u << 20), dirty,
                g_latched.store_cards_verify ? fmt::format("; verify: {} changed under clean cards", missed)
                                             : std::string(),
                g_tex_cards[0].exchange(0, std::memory_order_relaxed),
                g_tex_cards[1].exchange(0, std::memory_order_relaxed),
                g_tex_cards[2].exchange(0, std::memory_order_relaxed),
                double(g_tex_cards_bytes.exchange(0, std::memory_order_relaxed)) / double(1u << 20),
                g_latched.store_cards_verify
                    ? fmt::format("; verify: {} textures changed under clean cards",
                                  g_tex_cards[3].exchange(0, std::memory_order_relaxed))
                    : std::string());
  }
  if (target && !AbTargets().empty()) {
    // tw2de (2026-10-20, tw2de_renut_ab_targets): each listed target's whole periods so far.
    auto line = [](const Stats::Half &h) {
      return fmt::format("{:.2f} fps, render thread {:.2f} ms a frame, GPU {:.2f} ms a frame ({:.0f} s)",
                         h.seconds > 0.0 ? double(h.game_frames) / h.seconds : 0.0,
                         h.render_frames ? h.render_ms / double(h.render_frames) : 0.0,
                         h.gpu_frames ? h.gpu_ms / double(h.gpu_frames) : 0.0, h.seconds);
    };
    for (const int listed : AbTargets()) {
      const Stats::Half &on = g_stats.by_target[listed][1], &off = g_stats.by_target[listed][0];
      if (on.seconds > 0.0 || off.seconds > 0.0)
        REXLOG_INFO("[renut A/B] {} (target {}, tw2de_renut_ab_targets): on {}; off {}", AbName(listed), listed,
                    line(on), line(off));
      g_stats.by_target[listed][0] = g_stats.by_target[listed][1] = {};
    }
  } else if (target) {
    const Stats::Half &on = g_stats.halves[1], &off = g_stats.halves[0];
    auto line = [](const Stats::Half &h) {
      return fmt::format("{:.2f} fps, render thread {:.2f} ms a frame, GPU {:.2f} ms a frame ({:.0f} s)",
                         h.seconds > 0.0 ? double(h.game_frames) / h.seconds : 0.0,
                         h.render_frames ? h.render_ms / double(h.render_frames) : 0.0,
                         h.gpu_frames ? h.gpu_ms / double(h.gpu_frames) : 0.0, h.seconds);
    };
    REXLOG_INFO("[renut A/B] {} (target {}): on {}; off {}", AbName(target), target, line(on), line(off));
    g_stats.halves[0] = g_stats.halves[1] = {};
  }
  ReportNvk();
  record::Report(static_cast<int>(since + 0.5));  // tw2de_renut_record_worker (package 28b)
#if defined(PLUME_DEKO3D)
  if (::renut::gpu::IsDeko3D())  // tw2de (2026-10-17): the deko3d back end
    REXLOG_INFO("[renut] {}", deko3d::Report());
#endif
  REXLOG_INFO("[renut] draw kinds: {} depth-only ({} of them without alpha test or alpha to coverage, with a pixel "
              "shader; {} drawn without it, tw2de_gpu_depth_only), {} writing nothing, {} writing part of a target's "
              "channels",
              g_kind_depth_only.exchange(0, std::memory_order_relaxed),
              g_kind_depth_plain.exchange(0, std::memory_order_relaxed),
              g_depth_only_draws.exchange(0, std::memory_order_relaxed),
              g_kind_nothing.exchange(0, std::memory_order_relaxed), g_kind_partial.exchange(0, std::memory_order_relaxed));
  REXLOG_INFO("[renut] depth resolve words: {} binds through the resolve's own texture (tw2de_gpu_depth_words_view), "
              "{} with the copy (made only when resolved since); {} binds of a depth resolve's float target; {} colour "
              "resolves drawn (tw2de_deko3d_draw_resolves); resolves of an unchanged source not done again "
              "(tw2de_renut_resolve_skip): {} colour, {} depth; depth resolves without their words "
              "(tw2de_renut_depth_words_lazy): {}, words written late {}, read stale {}",
              g_words_viewed.exchange(0, std::memory_order_relaxed), g_words_copied.exchange(0, std::memory_order_relaxed),
              g_depth_float_sampled.exchange(0, std::memory_order_relaxed),
              g_resolves_drawn.exchange(0, std::memory_order_relaxed),
              g_resolves_skipped[0].exchange(0, std::memory_order_relaxed),
              g_resolves_skipped[1].exchange(0, std::memory_order_relaxed),
              g_words_lazy[0].exchange(0, std::memory_order_relaxed),
              g_words_lazy[1].exchange(0, std::memory_order_relaxed),
              g_words_lazy[2].exchange(0, std::memory_order_relaxed));
  if (PushConstantsOn()) {
    REXLOG_INFO("[renut] pushed constants (tw2de_deko3d_push_constants): {} draws, {:.1f} KB of float constants and "
                "{:.1f} KB of shared constants pushed{}",
                g_pushed[2].exchange(0, std::memory_order_relaxed),
                double(g_pushed[0].exchange(0, std::memory_order_relaxed)) / 1024.0,
                double(g_pushed[1].exchange(0, std::memory_order_relaxed)) / 1024.0,
                PushConstantsVerifyOn() ? fmt::format("; verify: {} draws with a register the model got wrong",
                                                      g_pushed[3].exchange(0, std::memory_order_relaxed))
                                        : std::string());
  }
  {
    // tw2de (2026-10-19, input latency): the probe and the late input delay.
    const std::string probe = rex::latency::Report();
    REXLOG_INFO("[latency] {}; {}", probe.empty() ? std::string("no frame presented") : probe,
                ::renut::gpu::render_thread::LateInputReport());
    if (const std::string trim = ::renut::gpu::Video::LatencyTrimReport(); !trim.empty())
      REXLOG_INFO("[latency] {}", trim);  // tw2de (2026-10-20, tw2de_deko3d_latency_trim)
    // tw2de (2026-10-19, latency batch 3): the display's refresh, the phase and input -> display.
    if (const std::string display = tw2de::display_sync::Report(); !display.empty())
      REXLOG_INFO("[display] {}", display);
  }
  REXLOG_INFO("[renut] upload ring: {:.1f} MB cleaned (render-thread proposal 23); ranges cleaned by the cleaner "
              "thread {}, by the render thread {}; command lists submitted at a kick {} (tw2de_deko3d_kick_submit)",
              double(g_ring_published.exchange(0, std::memory_order_relaxed)) / double(1u << 20),
              g_kick_submit[1].exchange(0, std::memory_order_relaxed),
              g_kick_submit[2].exchange(0, std::memory_order_relaxed),
              g_kick_submit[0].exchange(0, std::memory_order_relaxed));
  // tw2de (2026-10-20): tools/deko3d_glsl_opt.py's aw4 pass reads bone rows as 16-byte loads; the fetch data's
  // offset, slots and size must stay multiples of 16 (render/draw.cpp UploadVertexFetchData). Expected: 0 off.
  if (const uint64_t checked = g_fetch_misaligned[0].exchange(0, std::memory_order_relaxed)) {
    const uint64_t off = g_fetch_misaligned[1].exchange(0, std::memory_order_relaxed);
    if (off)
      REXLOG_WARN("[renut] fetch data: {} of {} draws with an offset, slot or size off 16 bytes (the aw4 loads read "
                  "the wrong words there)", off, checked);
  }
  if (const uint64_t n = g_exp_adjust[0].exchange(0, std::memory_order_relaxed)) {
    const uint64_t neg = g_exp_adjust[1].exchange(0, std::memory_order_relaxed);
    const uint64_t pos = g_exp_adjust[2].exchange(0, std::memory_order_relaxed);
    REXLOG_WARN("[renut] exponent adjust: {} texture binds with a fetch exponent adjust ({} negative, {} positive), "
                "which Renut does not apply (the sampled values are 2^adjust too large or small)", n, neg, pos);
  }
  if (REXCVAR_GET(tw2de_deko3d_skin_once)) {
    uint64_t k[8];
    for (int i = 0; i < 8; ++i)
      k[i] = g_skin_once[i].exchange(0, std::memory_order_relaxed);
    uint64_t m[6];
    for (int i = 0; i < 6; ++i)
      m[i] = g_skin_miss[i].exchange(0, std::memory_order_relaxed);
    REXLOG_INFO("[renut] skin once (tw2de_deko3d_skin_once): {} fur draws skinned and wrote their rows, {} read them, "
                "{} skinned as before (not the part's first draw with the same inputs: none to read), {} without room; "
                "writes that missed a same-size entry {}: vertex data {}, bone data {}, indices {}, first vertex {}, "
                "shared constants {}; other skinned draws (shadow maps, depth only): {} wrote, {} read, {} as before, {} "
                "without room",
                k[0], k[1], k[2], k[3], m[5], m[0], m[1], m[2], m[3], m[4], k[4], k[5], k[6], k[7]);
  }
  if (REXCVAR_GET(tw2de_renut_fur_shells) > 1 || REXCVAR_GET(tw2de_renut_portrait_fur_shells) > 1) {
    const uint64_t drawn = g_fur_shells[0].exchange(0, std::memory_order_relaxed);
    const uint64_t skipped = g_fur_shells[1].exchange(0, std::memory_order_relaxed);
    REXLOG_INFO("[renut] fur shells (tw2de_renut_fur_shells {}, portrait {}, not exact): {} drawn, {} not drawn",
                REXCVAR_GET(tw2de_renut_fur_shells), REXCVAR_GET(tw2de_renut_portrait_fur_shells), drawn, skipped);
  }
  if (const uint64_t binds = g_header_differ[6].exchange(0, std::memory_order_relaxed)) {
    uint64_t d[6];
    for (int i = 0; i < 6; ++i)
      d[i] = g_header_differ[i].exchange(0, std::memory_order_relaxed);
    REXLOG_INFO("[flash] header vs device (same data): {} binds with other fields; by dword: 0 (signs, pitch, tiling) "
                "{}, 3 (swizzle, number format, exponent) {}, 4 (mip levels) {}, 5 (mips) {}, 1/2 {}", binds, d[0], d[3],
                d[4], d[5], d[1] + d[2]);
  }
  if (const uint64_t binds = g_device_swizzle[0].exchange(0, std::memory_order_relaxed)) {
    const uint64_t frames = g_device_swizzle[1].exchange(0, std::memory_order_relaxed);
    REXLOG_INFO("[flash] device swizzle: {} binds in {} frames whose texture header's swizzle differed from the "
                "device's; sampled through the {}'s (tw2de_renut_device_swizzle)", binds, frames,
                DeviceSwizzleOn() ? "device" : "header");
  }
  if (DepthHandOverOn()) {
    REXLOG_INFO("[renut] depth hand-over (tw2de_deko3d_depth_handover): {} resolves not drawn, {} binds of a target's "
                "image, {} images taken at a whole clear; {} drawn after all ({} from a taken image); {} lost",
                g_handover[0].exchange(0, std::memory_order_relaxed), g_handover[1].exchange(0, std::memory_order_relaxed),
                g_handover[2].exchange(0, std::memory_order_relaxed), g_handover[3].exchange(0, std::memory_order_relaxed),
                g_handover[4].exchange(0, std::memory_order_relaxed), g_handover[5].exchange(0, std::memory_order_relaxed));
  }
  // The generated code's self-checks (their "[verify]" line and any DIFFERENCE): tw2de's renderer reports them
  // in its own 10 s report; with Renut's renderer nobody did (package 27).
  tw2de::CodegenChecksReport(static_cast<int>(since + 0.5));
  g_stats.total = {};
  g_stats.last_report = now;
}

void StatsRenderThreadFrame(double busy_ms) {
  ControlNvkLocked();  // tw2de_gpu_nvk_draw_contract (the Switch): requests and guards, once a frame
  int half, target;
  bool apply;
  {
    std::lock_guard lock(g_stats.mutex);
    ++g_stats.total.render_frames;
    g_stats.total.render_ms += busy_ms;
    ++g_stats.halves[g_stats.half].render_frames;
    g_stats.halves[g_stats.half].render_ms += busy_ms;
    target = AbTargetLocked();
    half = g_stats.half;
    // tw2de (2026-10-20, tw2de_renut_ab_targets): a new target applies too (its half may be the last one's).
    apply = target && g_stats.applied != target * 2 + half;
    g_stats.applied = target * 2 + half;
  }
  if (apply)
    AbApply(target, half == 1);
}

void StatsGpuFrame(double ms) {
  std::lock_guard lock(g_stats.mutex);
  ++g_stats.total.gpu_frames;
  g_stats.total.gpu_ms += ms;
  ++g_stats.halves[g_stats.half].gpu_frames;
  g_stats.halves[g_stats.half].gpu_ms += ms;
}

bool g_pmull_hash = false;



// tw2de (2026-10-19, CPU proposal 5): a counter only the render thread adds to: a load and a store, not an exclusive
// read-modify-write loop (the A57 has no LSE atomics). The 10 s report's exchange may rarely lose one count.
inline void Bump(std::atomic<uint64_t> &c, uint64_t v) {
  c.store(c.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}

// work1033b movement: the per-draw/bind/stream Count* counters below
// paid Bump's load+store pair (or a fetch_add RMW) on every call for
// totals only the 10 s [renut] report reads (exchange to 0, game
// thread). Same single-writer assumption Bump already documents
// (render thread; a concurrent inline/guest caller could already lose
// counts under load+store, and still can, log-only). Accumulate plain
// and flush the delta with one fetch_add every 256 events: totals are
// exact once flushed, the report may lag <256 events per counter
// (<0.1% of a 10 s window at gameplay draw counts), and the exchange
// reset still works because only deltas are ever added. Byte counters
// flush on event count, not value, so a large range cannot defeat it.
struct PendingCount {
  uint64_t pending = 0;
  uint32_t events = 0;
};
inline void BumpPending(std::atomic<uint64_t> &c, PendingCount &p, uint64_t v) {
  p.pending += v;
  if (++p.events >= 256) {
    c.fetch_add(p.pending, std::memory_order_relaxed);
    p.pending = 0;
    p.events = 0;
  }
}
PendingCount p_bool_draws, p_bool_generic, p_bool_built;
PendingCount p_exact_checks, p_exact_bytes, p_exact_stale, p_exact_repeat, p_exact_repeat_bytes;
PendingCount p_exact_memo, p_exact_memo_bytes;
PendingCount p_cards_clean, p_cards_clean_bytes, p_cards_dirty, p_cards_missed;
PendingCount p_tex_cards[4], p_tex_cards_bytes;
PendingCount p_kind_depth_only, p_kind_depth_plain, p_kind_nothing, p_kind_partial;
PendingCount p_depth_only_draws, p_fetch_misaligned[2], p_header_differ[7], p_exp_adjust[3];
PendingCount p_shared_reused, p_shared_uploaded, p_pushed[4];
PendingCount p_words_viewed, p_words_copied;

void CountTessGrid(uint64_t corners, uint64_t vertices) {
  Bump(g_tess_corners, corners);
  Bump(g_tess_vertices, vertices);
}



bool RecordWorkerAbOn() {
  return g_ab_off.load(std::memory_order_relaxed) != 14;
}


bool Deko3DDepthCompressionOn() { return REXCVAR_GET(tw2de_deko3d_depth_compression); }
bool Deko3DZcullOn() { return REXCVAR_GET(tw2de_deko3d_zcull); }
bool Deko3DBarrierMergeOn() { return REXCVAR_GET(tw2de_deko3d_barrier_merge); }
bool Deko3DBarrierLeanOn() { return REXCVAR_GET(tw2de_deko3d_barrier_lean); }
bool Deko3DVsOutputsOn() { return REXCVAR_GET(tw2de_deko3d_vs_outputs); }
bool Deko3DUamPrmtOn() { return REXCVAR_GET(tw2de_deko3d_uam_prmt); }
bool EarlyHoistOn() { return REXCVAR_GET(tw2de_deko3d_early_hoist); }
bool StallPresentOn() { return REXCVAR_GET(tw2de_renut_stall_present); }
bool EarlyZOn() { return REXCVAR_GET(tw2de_deko3d_early_z); }
bool Gpr32On() { return REXCVAR_GET(tw2de_deko3d_gpr32); }
bool LightBranchOn() { return REXCVAR_GET(tw2de_deko3d_light_branch); }
bool WordFxSpecOn() {
  // Mandate 1231d movement: called per draw from DrawStateLocked; latch
  // the init-only cvar instead of a registry read per draw.
  static const bool on = REXCVAR_GET(tw2de_deko3d_word_fx_spec);
  return on;
}
bool SkinOnceOn() { return REXCVAR_GET(tw2de_deko3d_skin_once); }
bool EagerKicksOn() {
  return REXCVAR_GET(tw2de_deko3d_eager_kicks) && g_ab_off.load(std::memory_order_relaxed) != 18;
}
void CountExpAdjust(int adjust) {
  BumpPending(g_exp_adjust[0], p_exp_adjust[0], 1);
  const int slot = adjust < 0 ? 1 : 2;
  BumpPending(g_exp_adjust[slot], p_exp_adjust[slot], 1);
}
void CountSkinOnce(uint32_t kind) { g_skin_once[kind & 7].fetch_add(1, std::memory_order_relaxed); }
// tw2de (2026-12-20): the movie's frame texture, named by the bind that found it empty.
std::atomic<uint32_t> g_empty_movie_va{0};
void NoteEmptyMovieTexture(uint32_t va) { g_empty_movie_va.store(va, std::memory_order_relaxed); }
// tw2de (2026-12-20): the frame's last ten operations, oldest first when printed.
struct FrameOp { char kind = ' '; uint32_t a = 0, b = 0; };
FrameOp g_frame_ops[10];
FrameOp g_frame_ops_at_swap[10];  // tw2de (2026-12-20): the ring as it stood at the last Swap, so the line says what ran before the present
std::atomic<bool> g_frame_ops_swap_valid{false};
std::atomic<uint32_t> g_frame_op_seq{0};
void NoteFrameOp(char kind, uint32_t a, uint32_t b) {
  const uint32_t i = g_frame_op_seq.fetch_add(1, std::memory_order_relaxed) % 10u;
  g_frame_ops[i] = FrameOp{kind, a, b};
  if (kind == 'S') {
    // Oldest first from the write cursor, which is the oldest of the last ten.
    const uint32_t next = g_frame_op_seq.load(std::memory_order_relaxed) % 10u;
    for (uint32_t k = 0; k < 10u; ++k)
      g_frame_ops_at_swap[k] = g_frame_ops[(next + k) % 10u];
    g_frame_ops_swap_valid.store(true, std::memory_order_relaxed);
  }
}
void FrameOpsText(char* out, size_t n) {
  if (n == 0) return;
  out[0] = 0;
  const bool at_swap = g_frame_ops_swap_valid.load(std::memory_order_relaxed);
  const uint32_t seq = g_frame_op_seq.load(std::memory_order_relaxed);
  size_t used = 0;
  for (uint32_t k = 0; k < 10u; ++k) {
    const FrameOp op = at_swap ? g_frame_ops_at_swap[k] : g_frame_ops[(seq + k) % 10u];
    const int wrote = std::snprintf(out + used, n - used, "%s%c:%08X/%08X", k ? " " : "", op.kind, op.a, op.b);
    if (wrote <= 0 || size_t(wrote) >= n - used) break;
    used += size_t(wrote);
  }
}
uint32_t EmptyMovieTexture() { return g_empty_movie_va.load(std::memory_order_relaxed); }
// tw2de (2026-12-22): the texture objects the bind path resolved over the movie's data (see the header).
std::atomic<uint32_t> g_movie_texture_vas[8];
std::atomic<uint32_t> g_movie_texture_va_count{0};
void NoteMovieTextureVa(uint32_t va) {
  if (va == 0) return;
  const uint32_t n = g_movie_texture_va_count.load(std::memory_order_relaxed);
  for (uint32_t i = 0; i < n && i < 8u; ++i)
    if (g_movie_texture_vas[i].load(std::memory_order_relaxed) == va) return;
  if (n >= 8u) return;  // the first eight objects are the movie's; a ninth is not worth a slot
  g_movie_texture_vas[n].store(va, std::memory_order_relaxed);
  g_movie_texture_va_count.store(n + 1, std::memory_order_release);
}
// tw2de (2026-12-22): the facts the bind path records per texture, read by the draw probe. Plain atomics, no lock:
// the bind path holds the renderer's lock and the draw hooks do not, so this table is the only thing they share.
namespace {
struct BoundFactSlot {
  std::atomic<uint32_t> va{0}, data{0}, nonzero{0}, samples{0};
  std::atomic<uint64_t> resolves{0}, written_frame{0};
  std::atomic<uint32_t> flags{0};  // bit 0 uploaded, bit 1 gpu_written
};
BoundFactSlot g_bound_facts[128];
std::atomic<uint32_t> g_bound_fact_count{0};
}  // namespace

namespace {
std::atomic<uint32_t> g_draw_blend{0}, g_draw_color_mask{0}, g_draw_depth{0}, g_draw_colors{0};
}  // namespace

namespace {
std::atomic<uint32_t> g_stream_filled{0}, g_stream_unfilled{0};
std::atomic<uint32_t> g_stream_has_data{0}, g_stream_count{0}, g_stream_stride{0}, g_stream_guest{0},
    g_stream_host{0};
}  // namespace

void NoteStreamFill(bool has_data, uint32_t count, uint32_t stride, uint32_t guest_vertices, uint32_t host_stride,
                    bool fills) {
  (fills ? g_stream_filled : g_stream_unfilled).fetch_add(1, std::memory_order_relaxed);
  g_stream_has_data.store(has_data ? 1u : 0u, std::memory_order_relaxed);
  g_stream_count.store(count, std::memory_order_relaxed);
  g_stream_stride.store(stride, std::memory_order_relaxed);
  g_stream_guest.store(guest_vertices, std::memory_order_relaxed);
  g_stream_host.store(host_stride, std::memory_order_relaxed);
}

bool StreamFillSnapshot(uint32_t* filled, uint32_t* unfilled, bool* last_has_data, uint32_t* last_count,
                        uint32_t* last_stride, uint32_t* last_guest_vertices, uint32_t* last_host_stride) {
  if (filled) *filled = g_stream_filled.exchange(0, std::memory_order_relaxed);
  if (unfilled) *unfilled = g_stream_unfilled.exchange(0, std::memory_order_relaxed);
  if (last_has_data) *last_has_data = g_stream_has_data.load(std::memory_order_relaxed) != 0;
  if (last_count) *last_count = g_stream_count.load(std::memory_order_relaxed);
  if (last_stride) *last_stride = g_stream_stride.load(std::memory_order_relaxed);
  if (last_guest_vertices) *last_guest_vertices = g_stream_guest.load(std::memory_order_relaxed);
  if (last_host_stride) *last_host_stride = g_stream_host.load(std::memory_order_relaxed);
  return true;
}

void NoteDrawState(uint32_t blend_control, uint32_t color_mask, uint32_t depth_control, uint32_t color_count) {
  // work1030b (movement): called from MakeKey on every chain-miss
  // draw for the once-a-second snapshot; store only on change
  // (the NoteDrawViewport mandate-1231b pattern below). The
  // snapshot reader sees the same last values either way.
  if (g_draw_blend.load(std::memory_order_relaxed) != blend_control)
    g_draw_blend.store(blend_control, std::memory_order_relaxed);
  if (g_draw_color_mask.load(std::memory_order_relaxed) != color_mask)
    g_draw_color_mask.store(color_mask, std::memory_order_relaxed);
  if (g_draw_depth.load(std::memory_order_relaxed) != depth_control)
    g_draw_depth.store(depth_control, std::memory_order_relaxed);
  if (g_draw_colors.load(std::memory_order_relaxed) != color_count)
    g_draw_colors.store(color_count, std::memory_order_relaxed);
}

bool DrawStateSnapshot(uint32_t* blend_control, uint32_t* color_mask, uint32_t* depth_control, uint32_t* color_count) {
  if (blend_control) *blend_control = g_draw_blend.load(std::memory_order_relaxed);
  if (color_mask) *color_mask = g_draw_color_mask.load(std::memory_order_relaxed);
  if (depth_control) *depth_control = g_draw_depth.load(std::memory_order_relaxed);
  if (color_count) *color_count = g_draw_colors.load(std::memory_order_relaxed);
  return true;
}

void NoteTextureBound(uint32_t va, uint32_t data, uint32_t nonzero, uint32_t samples, uint64_t resolves,
                      uint64_t written_frame, bool uploaded, bool gpu_written) {
  if (va == 0)
    return;
  const uint32_t flags = (uploaded ? 1u : 0u) | (gpu_written ? 2u : 0u);
  const uint32_t n = g_bound_fact_count.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < n && i < 128u; ++i) {
    if (g_bound_facts[i].va.load(std::memory_order_relaxed) != va)
      continue;
    g_bound_facts[i].data.store(data, std::memory_order_relaxed);
    g_bound_facts[i].nonzero.store(nonzero, std::memory_order_relaxed);
    g_bound_facts[i].samples.store(samples, std::memory_order_relaxed);
    g_bound_facts[i].resolves.store(resolves, std::memory_order_relaxed);
    g_bound_facts[i].written_frame.store(written_frame, std::memory_order_relaxed);
    g_bound_facts[i].flags.store(flags, std::memory_order_relaxed);
    return;
  }
  if (n >= 128u)
    return;
  uint32_t expected = 0;
  if (!g_bound_facts[n].va.compare_exchange_strong(expected, va, std::memory_order_acq_rel))
    return;  // another thread took this slot; its own facts are as good as ours
  g_bound_facts[n].data.store(data, std::memory_order_relaxed);
  g_bound_facts[n].nonzero.store(nonzero, std::memory_order_relaxed);
  g_bound_facts[n].samples.store(samples, std::memory_order_relaxed);
  g_bound_facts[n].resolves.store(resolves, std::memory_order_relaxed);
  g_bound_facts[n].written_frame.store(written_frame, std::memory_order_relaxed);
  g_bound_facts[n].flags.store(flags, std::memory_order_relaxed);
  g_bound_fact_count.store(n + 1, std::memory_order_release);
}

bool TextureBoundFactsFor(uint32_t va, TextureBoundFacts* out) {
  if (out == nullptr || va == 0)
    return false;
  const uint32_t n = g_bound_fact_count.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < n && i < 128u; ++i) {
    if (g_bound_facts[i].va.load(std::memory_order_relaxed) != va)
      continue;
    out->va = va;
    out->data = g_bound_facts[i].data.load(std::memory_order_relaxed);
    out->nonzero = g_bound_facts[i].nonzero.load(std::memory_order_relaxed);
    out->samples = g_bound_facts[i].samples.load(std::memory_order_relaxed);
    out->resolves = g_bound_facts[i].resolves.load(std::memory_order_relaxed);
    out->written_frame = g_bound_facts[i].written_frame.load(std::memory_order_relaxed);
    const uint32_t flags = g_bound_facts[i].flags.load(std::memory_order_relaxed);
    out->uploaded = (flags & 1u) != 0;
    out->gpu_written = (flags & 2u) != 0;
    return true;
  }
  return false;
}

int MovieTextureVas(uint32_t* out, int max) {
  if (out == nullptr || max <= 0) return 0;
  const uint32_t n = g_movie_texture_va_count.load(std::memory_order_acquire);
  int wrote = 0;
  for (uint32_t i = 0; i < n && i < 8u && wrote < max; ++i) {
    const uint32_t va = g_movie_texture_vas[i].load(std::memory_order_relaxed);
    if (va != 0) out[wrote++] = va;
  }
  return wrote;
}
// tw2de (2026-12-20): the order of the movie surface's events inside a frame.
std::atomic<uint64_t> g_movie_order{0};
uint64_t NoteMovieOrder() { return g_movie_order.fetch_add(1, std::memory_order_relaxed) + 1; }
// tw2de (2026-12-21): the guest's own frame drew the decoded movie (render/textures.cpp, the bind that uploaded the
// picture into the texture a draw samples). A stamp rather than a flag, so the present path can tell "the guest is
// drawing the movie now" from "the guest drew it once, long ago".
std::atomic<uint64_t> g_guest_movie_draws{0};
void NoteGuestMovieDraw() { g_guest_movie_draws.fetch_add(1, std::memory_order_relaxed); }
uint64_t GuestMovieDrawStamp() { return g_guest_movie_draws.load(std::memory_order_relaxed); }
// tw2de (2026-12-20): the last draw's viewport and scissor.
struct DrawViewport { float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f; int32_t sl = 0, st = 0, sr = 0, sb = 0; };
std::atomic<bool> g_viewport_valid{false};
DrawViewport g_viewport;
void NoteDrawViewport(float x, float y, float w, float h, int32_t sl, int32_t st, int32_t sr, int32_t sb) {
  // Mandate 1231b perf: per-draw call; only store on change (the once-a-
  // second reader sees the same last viewport either way).
  if (g_viewport_valid.load(std::memory_order_relaxed) && g_viewport.x == x &&
      g_viewport.y == y && g_viewport.w == w && g_viewport.h == h &&
      g_viewport.sl == sl && g_viewport.st == st && g_viewport.sr == sr &&
      g_viewport.sb == sb)
    return;
  g_viewport = DrawViewport{x, y, w, h, sl, st, sr, sb};
  g_viewport_valid.store(true, std::memory_order_relaxed);
}
// tw2de (2026-12-20): the float-constant register the shader actually reads, and whether it carries data.
//
// The first version printed register 0 for every draw, which answers nothing when the shader does not read c0: a UI
// or movie quad's pixel shader usually reads no float constant at all, and c0 then reads zero because nothing ever
// wrote it. The draw path knows which registers a shader reads (ShaderCacheEntry::floatConstants, the same mask the
// constant upload uses), so the line now names the first register the shader reads and counts how many of the
// registers it reads are non-zero. "reads no float constants" closes the question instead of chasing a zero.
struct DrawVsConstants {
  float w[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  uint32_t hash = 0;
  int32_t first_reg = -1;
  uint32_t used = 0;
  uint32_t nonzero = 0;
  bool valid = false;
};
DrawVsConstants g_vs_constants;
std::atomic<uint64_t> g_vs_zero_c0{0};
std::atomic<bool> g_vs_nonzero_seen{false};
void NoteDrawVsConstants(uint32_t shader_hash, int32_t first_reg, uint32_t used_count, uint32_t nonzero_count,
                         const float* four) {
  g_vs_constants.hash = shader_hash;
  g_vs_constants.first_reg = first_reg;
  g_vs_constants.used = used_count;
  g_vs_constants.nonzero = nonzero_count;
  for (int i = 0; i < 4; ++i)
    g_vs_constants.w[i] = four != nullptr ? four[i] : 0.0f;
  g_vs_constants.valid = true;
  if (nonzero_count != 0) {
    g_vs_nonzero_seen.store(true, std::memory_order_relaxed);
  } else if (used_count != 0) {
    g_vs_zero_c0.fetch_add(1, std::memory_order_relaxed);
  }
}
void VsConstantsText(char* out, size_t n) {
  if (n == 0) return;
  if (!g_vs_constants.valid) {
    std::snprintf(out, n, "no draw has set any yet");
    return;
  }
  const DrawVsConstants c = g_vs_constants;
  const char* seen = g_vs_nonzero_seen.load(std::memory_order_relaxed) ? "yes" : "no";
  if (c.used == 0) {
    std::snprintf(out, n, "shader %08X reads no float constants | non-zero seen %s", c.hash, seen);
    return;
  }
  std::snprintf(out, n,
                "shader %08X reads %u, first c%d = %.4f %.4f %.4f %.4f | non-zero of them %u | non-zero seen %s | "
                "all-zero draws %llu",
                c.hash, c.used, c.first_reg, c.w[0], c.w[1], c.w[2], c.w[3], c.nonzero, seen,
                static_cast<unsigned long long>(g_vs_zero_c0.load(std::memory_order_relaxed)));
}
// tw2de (2026-12-20): the same for the pixel shader.
DrawVsConstants g_ps_constants;
std::atomic<uint64_t> g_ps_zero_c0{0};
std::atomic<bool> g_ps_nonzero_seen{false};
// tw2de (2026-12-20): how many of the 256 pixel-constant registers hold anything at all. A shader that reads
// registers which are zero is only a finding when the image is not empty: an image of zeros everywhere means the
// guest never wrote a pixel constant this frame, and the path is not losing data.
std::atomic<uint32_t> g_ps_image_nonzero{0};
void NotePsImageNonzero(uint32_t nonzero) { g_ps_image_nonzero.store(nonzero, std::memory_order_relaxed); }
// tw2de diagnostic (2026-12-26): pixel shaders actually run, each with its constant state, plus colour
// clears. Existing line prints last draw (composite); a scene shader with zero constants hides behind it.
struct DrawShaderRow {
  uint32_t hash = 0;
  uint64_t draws = 0;
  uint32_t used = 0;
  uint32_t nonzero = 0;
  int32_t first_reg = -1;
  float w[4] = {};
};
constexpr unsigned kDrawShaderRows = 12;
DrawShaderRow g_shader_rows[kDrawShaderRows];
std::atomic<uint32_t> g_clear_total{0};
std::atomic<uint32_t> g_clear_black{0};
float g_clear_last[4] = {};
uint32_t g_clear_w = 0, g_clear_h = 0;
void NoteDrawShaderRow(uint32_t hash, int32_t first_reg, uint32_t used, uint32_t nonzero, const float* four) {
  for (unsigned i = 0; i < kDrawShaderRows; ++i) {
    DrawShaderRow& row = g_shader_rows[i];
    if (row.draws != 0 && row.hash == hash) {
      ++row.draws; row.used = used; row.nonzero = nonzero; row.first_reg = first_reg;
      for (int k = 0; k < 4; ++k) row.w[k] = four != nullptr ? four[k] : 0.0f;
      return;
    }
  }
  unsigned victim = 0;
  for (unsigned i = 0; i < kDrawShaderRows; ++i) {
    if (g_shader_rows[i].draws == 0) { victim = i; break; }
    if (g_shader_rows[i].draws < g_shader_rows[victim].draws) victim = i;
  }
  DrawShaderRow& row = g_shader_rows[victim];
  row.hash = hash; row.draws = 1; row.used = used; row.nonzero = nonzero; row.first_reg = first_reg;
  for (int k = 0; k < 4; ++k) row.w[k] = four != nullptr ? four[k] : 0.0f;
}
void NoteColourClear(const float rgba[4], uint32_t width, uint32_t height) {
  g_clear_total.fetch_add(1, std::memory_order_relaxed);
  if (rgba != nullptr && rgba[0] == 0.0f && rgba[1] == 0.0f && rgba[2] == 0.0f)
    g_clear_black.fetch_add(1, std::memory_order_relaxed);
  for (int i = 0; i < 4; ++i) g_clear_last[i] = rgba != nullptr ? rgba[i] : 0.0f;
  g_clear_w = width; g_clear_h = height;
}
void DrawShadersText(char* out, size_t n) {
  if (out == nullptr || n == 0) return;
  size_t at = 0;
  int order[3] = {-1, -1, -1};
  for (int slot = 0; slot < 3; ++slot) {
    int best = -1;
    for (unsigned i = 0; i < kDrawShaderRows; ++i) {
      if (g_shader_rows[i].draws == 0) continue;
      bool taken = false;
      for (int k = 0; k < slot; ++k) taken = taken || order[k] == int(i);
      if (taken) continue;
      if (best < 0 || g_shader_rows[i].draws > g_shader_rows[best].draws) best = int(i);
    }
    order[slot] = best;
  }
  for (int slot = 0; slot < 3; ++slot) {
    const int i = order[slot];
    if (i < 0) break;
    const DrawShaderRow& row = g_shader_rows[i];
    const int wrote = std::snprintf(out + at, n - at,
        "%sps %08X %llu draws reads %u nz %u first c%d = %.3f %.3f %.3f %.3f",
        at != 0 ? " | " : "", row.hash, static_cast<unsigned long long>(row.draws),
        row.used, row.nonzero, row.first_reg, row.w[0], row.w[1], row.w[2], row.w[3]);
    if (wrote <= 0 || size_t(wrote) >= n - at) break;
    at += size_t(wrote);
  }
  if (at == 0) {
    const int wrote = std::snprintf(out, n, "no draw this window");
    if (wrote <= 0 || size_t(wrote) >= n) return;
    at = size_t(wrote);
  }
  std::snprintf(out + at, n - at,
      " | colour clears %u this window, %u of them black, last %.3f %.3f %.3f %.3f %ux%u",
      g_clear_total.exchange(0, std::memory_order_relaxed),
      g_clear_black.exchange(0, std::memory_order_relaxed),
      g_clear_last[0], g_clear_last[1], g_clear_last[2], g_clear_last[3], g_clear_w, g_clear_h);
  for (unsigned i = 0; i < kDrawShaderRows; ++i) g_shader_rows[i] = DrawShaderRow();
}
void NoteDrawPsConstants(uint32_t shader_hash, int32_t first_reg, uint32_t used_count, uint32_t nonzero_count,
                         const float* four) {
  g_ps_constants.hash = shader_hash;
  g_ps_constants.first_reg = first_reg;
  g_ps_constants.used = used_count;
  g_ps_constants.nonzero = nonzero_count;
  for (int i = 0; i < 4; ++i)
    g_ps_constants.w[i] = four != nullptr ? four[i] : 0.0f;
  g_ps_constants.valid = true;
  if (nonzero_count != 0) {
    g_ps_nonzero_seen.store(true, std::memory_order_relaxed);
  } else if (used_count != 0) {
    g_ps_zero_c0.fetch_add(1, std::memory_order_relaxed);
  }
  NoteDrawShaderRow(shader_hash, first_reg, used_count, nonzero_count, four);
}
void PsConstantsText(char* out, size_t n) {
  if (n == 0) return;
  if (!g_ps_constants.valid) {
    std::snprintf(out, n, "no draw has set any yet");
    return;
  }
  const DrawVsConstants c = g_ps_constants;
  const char* seen = g_ps_nonzero_seen.load(std::memory_order_relaxed) ? "yes" : "no";
  if (c.used == 0) {
    std::snprintf(out, n, "shader %08X reads no float constants | non-zero seen %s", c.hash, seen);
    return;
  }
  std::snprintf(out, n,
                "shader %08X reads %u, first c%d = %.4f %.4f %.4f %.4f | non-zero of them %u | non-zero seen %s | "
                "all-zero draws %llu | image non-zero registers %u of 256",
                c.hash, c.used, c.first_reg, c.w[0], c.w[1], c.w[2], c.w[3], c.nonzero, seen,
                static_cast<unsigned long long>(g_ps_zero_c0.load(std::memory_order_relaxed)),
                g_ps_image_nonzero.load(std::memory_order_relaxed));
}
void ViewportText(char* out, size_t n) {
  if (n == 0) return;
  if (!g_viewport_valid.load(std::memory_order_relaxed)) {
    std::snprintf(out, n, "no draw has set one yet");
    return;
  }
  const DrawViewport v = g_viewport;
  std::snprintf(out, n, "viewport %.1f,%.1f %.1fx%.1f scissor %d,%d-%d,%d", v.x, v.y, v.w, v.h, v.sl, v.st,
                v.sr, v.sb);
}
void CountSkinMiss(uint32_t fields) {
  for (int i = 0; i < 5; ++i)
    if (fields & (1u << i))
      g_skin_miss[i].fetch_add(1, std::memory_order_relaxed);
  g_skin_miss[5].fetch_add(1, std::memory_order_relaxed);
}
bool NullPsOn() { return REXCVAR_GET(tw2de_renut_diag_null_ps); }
bool DeviceSwizzleOn() { return REXCVAR_GET(tw2de_renut_device_swizzle); }
bool LatencyTrimOn() { return REXCVAR_GET(tw2de_deko3d_latency_trim); }
uint32_t FurShellEvery() { return uint32_t(REXCVAR_GET(tw2de_renut_fur_shells)); }
uint32_t PortraitFurShellEvery() { return uint32_t(REXCVAR_GET(tw2de_renut_portrait_fur_shells)); }
void CountFurShell(bool drawn) { g_fur_shells[drawn ? 0 : 1].fetch_add(1, std::memory_order_relaxed); }
uint32_t TxqMode() {
  return REXCVAR_GET(tw2de_deko3d_txq_verify) ? 2u : REXCVAR_GET(tw2de_deko3d_txq_constants) ? 1u : 0u;
}
unsigned Deko3DUamFlags() {
  // PRMT (1), offsets in the load (2), the shift distribution (4), the input interpolation cache (8), the choice
  // per pixel shader (16), value numbering (32) keeping the interpolations (128), no reconvergence around uniform
  // branches (256), bone rows as 128-bit loads (1024, 2026-10-20): docs/deko3d-shader-optimisations.md
  unsigned flags = 1471u;
  if (!REXCVAR_GET(tw2de_deko3d_uam_wide_rows))
    flags &= ~1024u;
  if (!REXCVAR_GET(tw2de_deko3d_uam_prmt))
    flags &= ~1u;
  if (!REXCVAR_GET(tw2de_deko3d_uam_gvn))
    flags &= ~32u;
  if (!REXCVAR_GET(tw2de_deko3d_uam_uniform_branches))
    flags &= ~256u;
  // tw2de (2026-10-21): PressureSink (2048, 8192); 2026-10-22: across blocks too (65536: 1,602 sampled pixel
  // shaders 37.0 -> 36.5 registers, 87 a step of 8 fewer, 4 one more), and with it uam's second try for a shader above
  // 56 registers (uam PATCHES.md 13)
  if (REXCVAR_GET(tw2de_deko3d_uam_pressure))
    flags |= 2048u | 8192u | (REXCVAR_GET(tw2de_deko3d_uam_pressure_blocks) ? 65536u : 0u);
  return flags;
}
int Deko3DCompileCore() { return REXCVAR_GET(tw2de_background_compile_core); }
int Deko3DCompilePriority() { return REXCVAR_GET(tw2de_deko3d_compile_priority); }


void CountDepthFloatSampled() {
  Bump(g_depth_float_sampled, 1);
}

void CountDrawSource(int source) {
  g_draw_source[source].store(g_draw_source[source].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

void CountDrawnResolve() {
  g_resolves_drawn.fetch_add(1, std::memory_order_relaxed);
}



void CountKickSubmit(int what) {
  g_kick_submit[what].store(g_kick_submit[what].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

void CountRingPublished(uint64_t bytes) {
  g_ring_published.store(g_ring_published.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);
}

void CountPushedConstants(uint64_t bytes, int what) {
  BumpPending(g_pushed[what], p_pushed[what], bytes);
}

void CountFetchAlignment(bool aligned) {
  BumpPending(g_fetch_misaligned[0], p_fetch_misaligned[0], 1);
  if (!aligned)
    BumpPending(g_fetch_misaligned[1], p_fetch_misaligned[1], 1);
}

void CountHeaderDescDiffer(uint32_t dwords) {
  BumpPending(g_header_differ[6], p_header_differ[6], 1);
  for (int i = 0; i < 6; ++i)
    if (dwords & (1u << i))
      BumpPending(g_header_differ[i], p_header_differ[i], 1);
}

void CountDeviceSwizzle(uint32_t frame) {
  g_device_swizzle[0].fetch_add(1, std::memory_order_relaxed);
  if (g_device_swizzle_frame.exchange(frame, std::memory_order_relaxed) != frame)
    g_device_swizzle[1].fetch_add(1, std::memory_order_relaxed);
}

void CountHandOver(int what) {
  g_handover[what].store(g_handover[what].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

void CountLazyWords(int what) {
  g_words_lazy[what].fetch_add(1, std::memory_order_relaxed);
}

void CountSkippedResolve(bool depth) {
  g_resolves_skipped[depth ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
}

void CountDepthWords(bool viewed) {
  // Mandate 1231b perf: render-thread counter, load+store like Bump
  // (was an atomic RMW on memo-hit draws); report may rarely lose one.
  BumpPending(viewed ? g_words_viewed : g_words_copied, viewed ? p_words_viewed : p_words_copied, 1);
}



void CountDepthOnly() {
  BumpPending(g_depth_only_draws, p_depth_only_draws, 1);
}






void CountBoolSpec(BoolSpecEvent event) {
  if (event == BoolSpecEvent::kDraw)
    BumpPending(g_bool_draws, p_bool_draws, 1);
  else if (event == BoolSpecEvent::kGeneric)
    BumpPending(g_bool_generic, p_bool_generic, 1);
  else
    BumpPending(g_bool_built, p_bool_built, 1);
}


void CountExactCheck(uint64_t bytes, bool stale, bool repeat_in_frame) {
  BumpPending(g_exact_checks, p_exact_checks, 1);
  BumpPending(g_exact_bytes, p_exact_bytes, bytes);
  if (stale)
    BumpPending(g_exact_stale, p_exact_stale, 1);
  if (repeat_in_frame) {
    BumpPending(g_exact_repeat, p_exact_repeat, 1);
    BumpPending(g_exact_repeat_bytes, p_exact_repeat_bytes, bytes);
  }
}

void CountCards(uint64_t bytes, bool clean) {
  if (clean) {
    BumpPending(g_cards_clean, p_cards_clean, 1);
    BumpPending(g_cards_clean_bytes, p_cards_clean_bytes, bytes);
  } else {
    BumpPending(g_cards_dirty, p_cards_dirty, 1);
  }
}

void CountCardsMissed(uint64_t) { BumpPending(g_cards_missed, p_cards_missed, 1); }

void CountTextureCards(uint64_t bytes, int what) {
  BumpPending(g_tex_cards[what], p_tex_cards[what], 1);
  if (what == 0 || what == 2)
    BumpPending(g_tex_cards_bytes, p_tex_cards_bytes, bytes);
}

void CountExactMemoHit(uint64_t bytes) {
  BumpPending(g_exact_memo, p_exact_memo, 1);
  BumpPending(g_exact_memo_bytes, p_exact_memo_bytes, bytes);
}

void CountDrawKind(bool depth_only, bool depth_only_plain, bool writes_nothing, bool partial_mask) {
  if (depth_only)
    BumpPending(g_kind_depth_only, p_kind_depth_only, 1);
  if (depth_only_plain)
    BumpPending(g_kind_depth_plain, p_kind_depth_plain, 1);
  if (writes_nothing)
    BumpPending(g_kind_nothing, p_kind_nothing, 1);
  if (partial_mask)
    BumpPending(g_kind_partial, p_kind_partial, 1);
}

void CountKick() {
  g_kicks.fetch_add(1, std::memory_order_relaxed);
}

void CountFenceQuery() {
  g_fence_queries.fetch_add(1, std::memory_order_relaxed);
}

void CountLateStale(uint64_t copies) {
  g_late_stale.fetch_add(copies, std::memory_order_relaxed);
}

uint64_t TextureReserveBytes() {
  return REXCVAR_GET(tw2de_renut_memory_policy) ? uint64_t(REXCVAR_GET(tw2de_renut_textures_reserve_mb)) << 20 : 0;
}

uint64_t StreamCacheMaxBytes(uint64_t renut_max) {
  return REXCVAR_GET(tw2de_renut_memory_policy) ? uint64_t(REXCVAR_GET(tw2de_renut_stream_cache_mb)) << 20 : renut_max;
}

uint64_t StreamCacheIdleFrames(uint64_t renut_frames) {
  return REXCVAR_GET(tw2de_renut_memory_policy) ? uint64_t(REXCVAR_GET(tw2de_renut_stream_cache_idle_s)) * 30
                                                : renut_frames;
}

uint32_t UploadTrimResets(uint32_t renut_resets, uint32_t frames_in_flight) {
  if (!REXCVAR_GET(tw2de_renut_memory_policy))
    return renut_resets;
  return std::max<uint32_t>(1, uint32_t(REXCVAR_GET(tw2de_renut_upload_trim_frames)) / std::max<uint32_t>(frames_in_flight, 1));
}

void CountReserveEviction(uint64_t textures) {
  g_reserve_evicted.fetch_add(textures, std::memory_order_relaxed);
}

#if REX_PLATFORM_SWITCH
namespace {

// The per-draw contract under either name (tw2de_gpu_nvk_draw_contract: the linked Mesa exports nfsmw-nx's).
NvkSwitchDraw *NvkDrawContract() {
  if (&nvk_switch_draw != nullptr)
    return &nvk_switch_draw;
  static const bool also_dibujo =
      EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_gpu_nvk_draw_contract));
  return also_dibujo ? &nvk_switch_dibujo : nullptr;
}

struct NvkState {
  bool logged = false, preload = false;
  bool off_warned[5] = {}, set4_off_warned = false;
  uint64_t parts[16][2] = {}, counts[13] = {}, improvements[5][4] = {}, set4[4] = {};
  bool reported = false;
};
NvkState g_nvk;

}  // namespace
#endif

void ControlNvkLocked() {
#if REX_PLATFORM_SWITCH
  NvkSwitchDraw *const nvk = NvkDrawContract();
  NvkSwitchSet4 *const set4 = &nvk_switch_set4;
  const bool draw_ok = nvk != nullptr && nvk->version == 1;
  const bool set4_ok = set4 != nullptr && set4->version == 1;
  const bool set4_request = REXCVAR_GET(masseffect_native_set4_differences);
  const int32_t requests[5] = {REXCVAR_GET(masseffect_native_nvk_emission) ? 1 : 0,
                               REXCVAR_GET(masseffect_native_nvk_cbufs) ? 1 : 0,
                               REXCVAR_GET(masseffect_native_nvk_dynamic) ? 1 : 0,
                               0,  // the fast set 4 path is not applied (as tw2de's renderer)
                               REXCVAR_GET(masseffect_native_nvk_preload) ? 1 : 0};
  if (draw_ok) {
    int32_t measure = std::max<int32_t>(0, REXCVAR_GET(masseffect_native_nvk_measure));
    if (measure > 0)
      measure = int32_t(std::bit_floor(uint32_t(measure)));  // NVK wants a power of 2
    __atomic_store_n(&nvk->measure, measure, __ATOMIC_RELAXED);
    for (size_t m = 0; m < 5; ++m)
      __atomic_store_n(&nvk->improvements[m].request, requests[m], __ATOMIC_RELAXED);
    static constexpr const char *kNames[5] = {"emission", "cbufs", "dynamic", "fast set 4", "prefetch"};
    for (size_t m = 0; m < 5; ++m) {
      if (!g_nvk.off_warned[m] && __atomic_load_n(&nvk->improvements[m].off, __ATOMIC_RELAXED) != 0) {
        g_nvk.off_warned[m] = true;
        REXLOG_ERROR("[renut] NVK per draw: MISMATCH seen by the guard of '{}' ({} differing checks; details in "
                     "rex_stderr.log). Switched off by NVK for the rest of the session: done as usual",
                     kNames[m], __atomic_load_n(&nvk->improvements[m].differences, __ATOMIC_RELAXED));
      }
    }
  }
  g_nvk.preload = draw_ok && requests[4] != 0;
  if (set4_ok) {
    __atomic_store_n(&set4->request, set4_request ? 1 : 0, __ATOMIC_RELAXED);
    if (!g_nvk.set4_off_warned && __atomic_load_n(&set4->off, __ATOMIC_RELAXED) != 0) {
      g_nvk.set4_off_warned = true;
      REXLOG_ERROR("[renut] NVK dynamic descriptors by differences: MISMATCH seen by its guard ({} cbufs wrongly "
                   "bound, each fixed in its own draw). Switched off for the rest of the session",
                   __atomic_load_n(&set4->total.differences, __ATOMIC_RELAXED));
    }
  }
  if (!g_nvk.logged) {
    g_nvk.logged = true;
    if (draw_ok) {
      if (REXCVAR_GET(log_diagnostics)) REXLOG_INFO("[renut] NVK per draw (tw2de_gpu_nvk_draw_contract): improvements requested (emission {}, cbufs {}, "
                  "dynamic {}, prefetch {}), measuring 1 in {} calls; dynamic descriptors by differences {}",
                  requests[0], requests[1], requests[2], requests[4], REXCVAR_GET(masseffect_native_nvk_measure),
                  set4_ok ? (set4_request ? "requested" : "not requested") : "not in this NVK");
    } else {
      if (REXCVAR_GET(log_diagnostics)) REXLOG_INFO("[renut] NVK per draw: this NVK lacks the contract (or tw2de_gpu_nvk_draw_contract is off): no "
                  "measurement and no improvements; dynamic descriptors by differences {}",
                  set4_ok ? (set4_request ? "requested" : "not requested") : "not in this NVK");
    }
  }
#endif
}

void BeforePipelineBind(plume::RenderPipeline *pipeline) {
#if REX_PLATFORM_SWITCH
  // PRFM only: it reads and writes nothing and cannot fail (tw2de's renderer does the same before its binds).
  if (g_nvk.preload && pipeline && vk_switch_preload_pipeline && ::renut::gpu::IsVulkan())
    vk_switch_preload_pipeline(static_cast<plume::VulkanGraphicsPipeline *>(pipeline)->vk);
#else
  (void)pipeline;
#endif
}

void ReportNvk() {
#if REX_PLATFORM_SWITCH
  NvkSwitchDraw *const nvk = NvkDrawContract();
  if (nvk == nullptr || nvk->version != 1)
    return;
  uint64_t times[16], ticks[16], counts[13], improvements[5][4];
  for (size_t i = 0; i < 16; ++i) {
    const uint64_t v = __atomic_load_n(&nvk->parts[i].times, __ATOMIC_RELAXED);
    const uint64_t t = __atomic_load_n(&nvk->parts[i].ticks, __ATOMIC_RELAXED);
    times[i] = v - g_nvk.parts[i][0];
    ticks[i] = t - g_nvk.parts[i][1];
    g_nvk.parts[i][0] = v;
    g_nvk.parts[i][1] = t;
  }
  for (size_t i = 0; i < 13; ++i) {
    const uint64_t c = __atomic_load_n(&nvk->counts[i], __ATOMIC_RELAXED);
    counts[i] = c - g_nvk.counts[i];
    g_nvk.counts[i] = c;
  }
  for (size_t m = 0; m < 5; ++m) {
    const uint64_t c[4] = {__atomic_load_n(&nvk->improvements[m].uses, __ATOMIC_RELAXED),
                           __atomic_load_n(&nvk->improvements[m].validated, __ATOMIC_RELAXED),
                           __atomic_load_n(&nvk->improvements[m].differences, __ATOMIC_RELAXED),
                           __atomic_load_n(&nvk->improvements[m].no_check, __ATOMIC_RELAXED)};
    for (size_t k = 0; k < 4; ++k) {
      improvements[m][k] = c[k] - g_nvk.improvements[m][k];
      g_nvk.improvements[m][k] = c[k];
    }
  }
  if (!g_nvk.reported) {  // the first call takes the starting point
    g_nvk.reported = true;
    return;
  }
  const uint64_t tps = __atomic_load_n(&nvk->ticks_per_second, __ATOMIC_RELAXED);
  const double us_tick = tps ? 1e6 / double(tps) : 0.0;
  const uint64_t draws = counts[0];
  auto part = [&](size_t i) {
    return fmt::format("{:.2f} [{:.2f}]", times[i] ? double(ticks[i]) * us_tick / double(times[i]) : 0.0,
                       draws ? double(ticks[i]) * us_tick / double(draws) : 0.0);
  };
  if (draws) {
    REXLOG_INFO("[renut] NVK parts (us per measured call [us per measured draw]; {} measured draws): whole draw {} | "
                "push desc {} | dynamic {} | shaders {} | cbufs {} | emit {} | BindPipeline: shaders {} state copy {} "
                "| sets {} (root {} dirty {}) | root table {} | new chunk {} | BindVertexBuffers {}",
                draws, part(0), part(1), part(2), part(4), part(5), part(6), part(7), part(9), part(10), part(11),
                part(12), part(13), part(14), part(15));
  }
  static constexpr size_t kShown[4] = {0, 1, 2, 4};
  static constexpr const char *kNames[5] = {"emission", "cbufs", "dynamic", "fast set 4", "prefetch"};
  std::string text;
  for (const size_t m : kShown) {
    const char *state = __atomic_load_n(&nvk->improvements[m].off, __ATOMIC_RELAXED) != 0 ? "SWITCHED OFF by the guard"
                        : __atomic_load_n(&nvk->improvements[m].request, __ATOMIC_RELAXED) == 0 ? "not requested"
                                                                                           : "on";
    text += fmt::format(" | {} ({}): {} uses, {} checked equal, {} differing, {} unchecked", kNames[m], state,
                        improvements[m][0], improvements[m][1], improvements[m][2], improvements[m][3]);
  }
  if (NvkSwitchSet4 *const set4 = &nvk_switch_set4; set4 != nullptr && set4->version == 1) {
    const uint64_t c[4] = {__atomic_load_n(&set4->total.bindings_difference, __ATOMIC_RELAXED),
                           __atomic_load_n(&set4->total.cbufs_saved, __ATOMIC_RELAXED),
                           __atomic_load_n(&set4->total.checks, __ATOMIC_RELAXED),
                           __atomic_load_n(&set4->total.differences, __ATOMIC_RELAXED)};
    text += fmt::format(" | dynamic descriptors by differences ({}): {} binds, {} cbuf rebinds saved, {} checked, {} "
                        "differing",
                        __atomic_load_n(&set4->off, __ATOMIC_RELAXED) ? "SWITCHED OFF by the guard"
                        : __atomic_load_n(&set4->request, __ATOMIC_RELAXED) > 0 ? "on" : "not requested",
                        c[0] - g_nvk.set4[0], c[1] - g_nvk.set4[1], c[2] - g_nvk.set4[2], c[3] - g_nvk.set4[3]);
    for (size_t k = 0; k < 4; ++k)
      g_nvk.set4[k] = c[k];
  }
  REXLOG_INFO("[renut] NVK improvements (last 10 s){}", text);
#endif
}


std::atomic<bool> g_trace_frame{false};  // tw2de (2026-10-19): read inline by ResolveTraceOn
namespace {
std::chrono::steady_clock::time_point g_trace_last{};
// tw2de (2026-10-28): ZL + ZR traces (dumps) this many frames in a row, each its own frame_N.
constexpr uint32_t kDumpFrames = 2;
uint32_t g_trace_frames_left = 0;
std::atomic<uint32_t> g_trace_seq{0};
}  // namespace

uint32_t ResolveTraceSeq() {
  return g_trace_seq.load(std::memory_order_relaxed);
}

// tw2de (2026-10-22, tw2de_frame_dump): ZL and ZR both held, one of them just pressed (any controller or
// handheld, read with a pad state of its own; the game's input is not touched). 2026-11-06: any controller, not only
// the first (sys-botbase's virtual controller is not player 1), and a file trigger: frame_dump_now next to the
// executable (written over sys-botbase) starts a dump and is removed; looked for once a second.
static bool FrameDumpComboPressed() {
  static auto last_look = std::chrono::steady_clock::time_point{};
  const auto now = std::chrono::steady_clock::now();
  if (now - last_look >= std::chrono::seconds(1)) {
    last_look = now;
    std::error_code ec;
    const std::filesystem::path trigger = NextToExecutable("frame_dump_now");
    if (std::filesystem::exists(trigger, ec)) {
      std::filesystem::remove(trigger, ec);
      REXLOG_INFO("[trace] frame_dump_now found");
      return true;
    }
  }
#if REX_PLATFORM_SWITCH
  static PadState pad;
  static bool ready = false;
  if (!ready) {
    padInitializeAny(&pad);
    ready = true;
    REXLOG_INFO("[trace] frame dump armed (ZL + ZR on any controller, or the file frame_dump_now)");
  }
  padUpdate(&pad);
  const u64 held = padGetButtons(&pad), down = padGetButtonsDown(&pad);
  return (held & HidNpadButton_ZL) && (held & HidNpadButton_ZR) && (down & (HidNpadButton_ZL | HidNpadButton_ZR));
#else
  return false;
#endif
}

// tw2de (2026-11-11): every thread's stack on request, into log/rex_stall.log (RexStallDumpNote: the stall
// watchdog's dump, which fires only when frames stop): for a game stuck while it still draws (a battle's results that
// never come). The file stall_dump_now next to the executable (written over sys-botbase; removed), or L + R + ZL + ZR
// pressed together on any controller. Looked for once a second, always (one stat a second).
extern "C" void RexStallDumpNote(const char *note);
static void StallDumpOnRequest() {
  static auto last_look = std::chrono::steady_clock::time_point{};
  const auto now = std::chrono::steady_clock::now();
  bool go = false;
  if (now - last_look >= std::chrono::seconds(1)) {
    last_look = now;
    std::error_code ec;
    const std::filesystem::path trigger = NextToExecutable("stall_dump_now");
    if (std::filesystem::exists(trigger, ec)) {
      std::filesystem::remove(trigger, ec);
      go = true;
    }
  }
#if REX_PLATFORM_SWITCH
  static PadState pad;
  static bool ready = false;
  if (!ready) {
    padInitializeAny(&pad);
    ready = true;
  }
  padUpdate(&pad);
  constexpr u64 kAll = HidNpadButton_L | HidNpadButton_R | HidNpadButton_ZL | HidNpadButton_ZR;
  if ((padGetButtons(&pad) & kAll) == kAll && (padGetButtonsDown(&pad) & kAll))
    go = true;
#endif
  if (go) {
    REXLOG_INFO("[stall] thread dump on request (stall_dump_now / L + R + ZL + ZR): log/rex_stall.log");
    RexStallDumpNote("on request");
    // Each guest thread's guest call chain: its r1 (current while it waits in a kernel call: the import reads its
    // arguments from the context), then the back chain ([sp]) and each frame's saved lr ([back - 8]).
    auto *mem = REX_KERNEL_MEMORY();
    for (const auto &t : REX_KERNEL_OBJECTS()->GetObjectsByType<rex::system::XThread>()) {
      if (!t->is_guest_thread() || !t->thread_state() || !t->thread_state()->context())
        continue;
      const uint32_t r1 = uint32_t(t->thread_state()->context()->r1.u64);
      // Only inside the thread's own guest stack (its KTHREAD's base and limit): 2026-11-11 a back chain read past
      // a stack into an unmapped page crashed the game.
      const auto *kt = t->guest_object() ? t->guest_object<rex::system::X_KTHREAD>() : nullptr;
      const uint32_t base = kt ? uint32_t(kt->stack_base) : 0, limit = kt ? uint32_t(kt->stack_limit) : 0;
      std::string chain;
      uint32_t sp = r1;
      for (int i = 0; i < 32 && limit && sp >= limit && sp + 4 <= base; ++i) {
        const uint32_t back = __builtin_bswap32(*mem->TranslateVirtual<const uint32_t *>(sp));
        if (back <= sp || back > base || back - 8 < limit)
          break;
        const uint32_t lr = __builtin_bswap32(*mem->TranslateVirtual<const uint32_t *>(back - 8));
        chain += fmt::format(" {:08X}", lr);
        sp = back;
      }
      REXLOG_INFO("[stall] guest {:08X} \"{}\" r1 {:08X} (stack {:08X}-{:08X}):{}", t->handle(), t->name(), r1, limit,
                  base, chain);
    }
  }
}

void StartFrameDumpNow() {
  if (!REXCVAR_GET(tw2de_frame_dump) || g_trace_frame.load(std::memory_order_relaxed))
    return;
  g_trace_frames_left = 1;
  g_trace_seq.fetch_add(1, std::memory_order_relaxed);
  g_trace_frame.store(true, std::memory_order_relaxed);
  REXLOG_INFO("[trace] frame start (requested by the game's refresh frame)");
}

static bool g_trace_asked = false;  // RequestFrameDump (render thread)
void RequestFrameDump() { g_trace_asked = true; }

void ResolveTraceFrameStart() {
  StallDumpOnRequest();
  const bool dump = REXCVAR_GET(tw2de_frame_dump);
  const bool asked = std::exchange(g_trace_asked, false);  // one asked for while a dump runs is dropped
  if (!REXCVAR_GET(tw2de_renut_diag_resolve_trace) && !dump) {
    g_trace_frame.store(false, std::memory_order_relaxed);
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (g_trace_frame.load(std::memory_order_relaxed)) {
    if (dump && g_trace_frames_left > 1) {
      // The next frame straight after, as a dump of its own.
      --g_trace_frames_left;
      g_trace_seq.fetch_add(1, std::memory_order_relaxed);
      REXLOG_INFO("[trace] frame end; next frame start (ZL + ZR, frame {} of {})", kDumpFrames - g_trace_frames_left + 1,
                  kDumpFrames);
    } else {
      g_trace_frames_left = 0;
      g_trace_frame.store(false, std::memory_order_relaxed);
      REXLOG_INFO("[trace] frame end");
    }
  } else if (dump) {
    // The frame dump: on ZL + ZR only, not every 30 s.
    if (FrameDumpComboPressed() || asked) {
      g_trace_frames_left = kDumpFrames;
      g_trace_seq.fetch_add(1, std::memory_order_relaxed);
      g_trace_frame.store(true, std::memory_order_relaxed);
      REXLOG_INFO("[trace] frame start (ZL + ZR, frame 1 of {})", kDumpFrames);
    }
  } else if (g_trace_last == std::chrono::steady_clock::time_point{} ||
             now - g_trace_last >= std::chrono::seconds(30)) {
    g_trace_last = now;
    g_trace_frame.store(true, std::memory_order_relaxed);
    REXLOG_INFO("[trace] frame start");
  }
}


int DiagBuildDelayMs() {
  return REXCVAR_GET(tw2de_renut_diag_build_delay_ms);
}


uint64_t PmullHash(const void *data, size_t size, uint64_t seed) {
#if TW2DE_PMULL_FINGERPRINT
  return pmull_fingerprint::Fingerprint(static_cast<const uint8_t *>(data), size, seed);
#else
  return XXH3_64bits_withSeed(data, size, seed);
#endif
}

#if defined(__ANDROID__)
namespace {
// tw2de (build 659): the core topology, read once. SD860 is 1 prime + 3 gold + 4 silver, but the
// numbering is a convention, not a contract: classify by cpuinfo_max_freq within the allowed set.
struct AndroidTopology {
  bool ok = false;
  cpu_set_t allowed{};
  cpu_set_t tier[3]{};  // 0 little, 1 big, 2 prime+big
  int big_count = 0;
  long max_freq = 0;
};
const AndroidTopology &Topology() {
  static const AndroidTopology topo = [] {
    AndroidTopology t;
    CPU_ZERO(&t.allowed);
    if (sched_getaffinity(0, sizeof(t.allowed), &t.allowed) != 0)
      return t;
    long freq[CPU_SETSIZE] = {};
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
      if (!CPU_ISSET(cpu, &t.allowed))
        continue;
      char path[96];
      std::snprintf(path, sizeof(path),
                    "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
      if (FILE *f = std::fopen(path, "r")) {
        long v = 0;
        if (std::fscanf(f, "%ld", &v) == 1)
          freq[cpu] = v;
        std::fclose(f);
      }
      t.max_freq = std::max(t.max_freq, freq[cpu]);
    }
    if (t.max_freq <= 0)
      return t;  // sysfs unreadable: pin nothing rather than guess
    for (int i = 0; i < 3; ++i)
      CPU_ZERO(&t.tier[i]);
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
      if (!CPU_ISSET(cpu, &t.allowed) || freq[cpu] <= 0)
        continue;
      if (freq[cpu] * 4 >= t.max_freq * 3) {  // big or prime
        // work969: tier 1 is documented (header, OnPrebuildWorkerStart)
        // as big-but-not-prime, so demoted compile/copy/callback work
        // keeps off the prime core render/guest-main claim first. It
        // was set identical to tier 2, prime included.
        if (freq[cpu] < t.max_freq)
          CPU_SET(cpu, &t.tier[1]);
        CPU_SET(cpu, &t.tier[2]);
        ++t.big_count;
      } else {
        CPU_SET(cpu, &t.tier[0]);
      }
    }
    // No distinct prime (every big core at max freq): tier 1 falls
    // back to the whole big set rather than pinning to an empty set.
    if (CPU_COUNT(&t.tier[1]) == 0)
      t.tier[1] = t.tier[2];
    // Need both sides real, else placement is meaningless (all-big or all-little cpuset).
    t.ok = t.big_count >= 2 && CPU_COUNT(&t.tier[0]) >= 1;
    if (t.ok) {
      auto mask = [](const cpu_set_t &s) {
        unsigned m = 0;
        for (int cpu = 0; cpu < 32; ++cpu)
          if (CPU_ISSET(cpu, &s))
            m |= 1u << cpu;
        return m;
      };
      REXLOG_INFO("[thread-pin] topology allowed={:#x} big+prime={:#x} big={:#x} little={:#x} maxfreq={}",
                  mask(t.allowed), mask(t.tier[2]), mask(t.tier[1]), mask(t.tier[0]), t.max_freq);
    } else {
      REXLOG_INFO("[thread-pin] topology not usable (maxfreq={} big={} little={}); no pinning",
                  t.max_freq, t.big_count, CPU_COUNT(&t.tier[0]));
    }
    return t;
  }();
  return topo;
}
bool ThreadPinOff() {
  static const bool off = TW2_FlagFilePresent("tw2-no-thread-pin.txt");
  return off;
}
// work1015 fold of work1013a (resolved against stack1012b/work1010c):
// ONE boost flag name -- the stack's tw2-sched-boost.txt, already
// registered; work1013a's separate translate flag name is dropped.
// Taken from 1013a only: this census (log-only, default on, escape
// tw2-no-prio-census.txt), batch-bg opt-in (tw2-prio-batch-bg.txt),
// the [-4,19] clamp + never-demote guard and nice_target/errno
// readback in PinCurrentThreadAndroid below. Roles unchanged from
// the stack: render -4, guest-main -2, vblank/refresh tier1/-4, all
// opt-in; record/callbacks/copy stay 0; audio pump -8 stays strictly
// above (work1012a proved the ROM grants it). SCHED_FIFO/RR never
// requested (CAP_SYS_NICE / RLIMIT_RTPRIO, apps get 0); SCHED_IDLE
// never (compile throughput = entry stutter); guest job/streaming
// threads are SDK-created and never touched.
bool PrioCensusOff() {
  static const bool off = TW2_FlagFilePresent("tw2-no-prio-census.txt");
  return off;
}
bool PrioBatchBgFlag() {
  static const bool on = TW2_FlagFilePresent("tw2-prio-batch-bg.txt");
  return on;
}
void LogPrioCensus(const char *role) {
  if (PrioCensusOff())
    return;
  // Once per process: the limits that decide what translation is even
  // possible. RLIMIT_NICE rlim_cur N means nice may go down to 20 - N
  // unprivileged; RLIMIT_RTPRIO 0 (the Android app norm) means
  // SCHED_FIFO/RR will be refused, which is why this never asks.
  static const bool limits_logged = [] {
    struct rlimit rn {};
    struct rlimit rr {};
    const int rn_rc = getrlimit(RLIMIT_NICE, &rn);
    const int rr_rc = getrlimit(RLIMIT_RTPRIO, &rr);
    REXLOG_INFO("[prio-census] limits rlimit_nice={} (rc {}) lowest_nice={} "
                "rlimit_rtprio={} (rc {}) sched_boost={} batch_bg={} pin_off={} "
                "(escape tw2-no-prio-census.txt)",
                rn_rc == 0 ? long(rn.rlim_cur) : -1L, rn_rc,
                rn_rc == 0 ? 20L - long(rn.rlim_cur) : -100L,
                rr_rc == 0 ? long(rr.rlim_cur) : -1L, rr_rc,
                SchedBoostOn() ? 1 : 0, PrioBatchBgFlag() ? 1 : 0,
                ThreadPinOff() ? 1 : 0);
    return true;
  }();
  (void)limits_logged;
  const pid_t tid = pid_t(syscall(SYS_gettid));
  errno = 0;
  const int nice_now = getpriority(PRIO_PROCESS, id_t(tid));
  const int nice_errno = errno;  // -1 is a legal nice; errno separates it from failure
  cpu_set_t set;
  CPU_ZERO(&set);
  unsigned mask = 0;
  if (sched_getaffinity(0, sizeof(set), &set) == 0)
    for (int cpu = 0; cpu < 32; ++cpu)
      if (CPU_ISSET(cpu, &set))
        mask |= 1u << cpu;
  REXLOG_INFO("[prio-census] role={} tid={} nice={} nice_errno={} policy={} mask={:#x} cpu={}",
              role, int(tid), nice_now, nice_errno, sched_getscheduler(0), mask,
              sched_getcpu());
}
bool IsBatchBgRole(const char *role) {
  return std::strstr(role, "prebuild") != nullptr ||
         std::strstr(role, "background") != nullptr ||
         std::strstr(role, "verifier") != nullptr;
}
// work1018c-begin: uclamp census + opt-in boost (work1017e design).
// uclamp_min via sched_setattr is the one CPU placement/frequency
// mechanism the priority audit (work1011b) never priced: it tells
// schedutil/EAS the minimum performance point while the task is
// runnable, priming frequency + big-core placement for bursty
// frame-granularity threads instead of waiting out PELT ramp-up.
// Whether this ROM honours it, caps it via the top-app cgroup
// (cpu.uclamp.max), or ignores it (WALT/SchedTune vintage kernel)
// is unproven -- the readback below decides, in one log, for free.
// Census: log-only, default ON, one [uclamp-census] line per pin /
// census role at thread start, escape tw2-no-prio-census.txt (the
// existing sched-census escape; no new escape flag). Boost: opt-in
// tw2-uclamp-boost.txt (kFlags + Reset registered), render/record
// roles only (no distinct record pin site exists in this tree --
// render is the record/submit thread; a future "record" role is
// covered), util_min=512 (never 1024: POCO thermal, work1017e),
// applied even if pinning is escaped (own A/B, Reset baseline).
// Policy/nice/priority are copied from the getattr readback into
// the setattr, so only util_min can change; SCHED_FLAG_KEEP_ALL is
// deliberately not used (newer kernels only, EINVAL on this ROM's
// vintage would read as a false kill). Every failure is inert:
// getattr failure skips the set, setattr failure changes nothing,
// and the after-readback is always logged when a set was attempted
// (even under the census escape, so an A/B is attributable).
// Kill gates (pre-committed, work1017e): baseline readback already
// >=512, or setattr EINVAL/EPERM, or after-readback unchanged
// (cgroup-capped/ignored) => lead dead permanently, no retry at
// 1024. Price: material >=1.5ms 8-15%, smoother unconditional
// 2-4%, not additive with priority-translate pricing.
bool UclampBoostFlag() {
  static const bool on = TW2_FlagFilePresent("tw2-uclamp-boost.txt");
  return on;
}
// Kernel sched_attr ABI (linux/sched/types.h), defined locally:
// bionic has no sched_setattr wrapper or struct. 56 bytes, util
// fields at offset 48; a pre-uclamp kernel rejects the size/flags
// and that rejection is itself the census verdict.
struct Tw2SchedAttr {
  uint32_t size;
  uint32_t sched_policy;
  uint64_t sched_flags;
  int32_t sched_nice;
  uint32_t sched_priority;
  uint64_t sched_runtime;
  uint64_t sched_deadline;
  uint64_t sched_period;
  uint32_t sched_util_min;
  uint32_t sched_util_max;
};
static_assert(sizeof(Tw2SchedAttr) == 56, "sched_attr ABI size");
constexpr long kTw2NrSchedGetattr =
#if defined(__NR_sched_getattr)
    __NR_sched_getattr;
#elif defined(SYS_sched_getattr)
    SYS_sched_getattr;
#else
    -1;
#endif
constexpr long kTw2NrSchedSetattr =
#if defined(__NR_sched_setattr)
    __NR_sched_setattr;
#elif defined(SYS_sched_setattr)
    SYS_sched_setattr;
#else
    -1;
#endif
constexpr uint64_t kTw2SchedFlagUtilClampMin = 0x20;  // SCHED_FLAG_UTIL_CLAMP_MIN
constexpr uint32_t kTw2UclampBoostMin = 512;
bool UclampBoostRole(const char *role) {
  return std::strcmp(role, "render") == 0 || std::strcmp(role, "record") == 0;
}
void UclampCensusAndMaybeBoost(const char *role) {
  const bool boost = UclampBoostFlag() && UclampBoostRole(role);
  if (!boost && PrioCensusOff())
    return;  // census escaped and nothing to apply: zero cost
  if (kTw2NrSchedGetattr < 0 || kTw2NrSchedSetattr < 0) {
    REXLOG_INFO("[uclamp-census] role={} unavailable=1 boost_flag={} "
                "(no sched_getattr/setattr syscall number; lead dead)",
                role, UclampBoostFlag() ? 1 : 0);
    return;
  }
  Tw2SchedAttr attr{};
  attr.size = uint32_t(sizeof(attr));
  errno = 0;
  const long get_rc = syscall(kTw2NrSchedGetattr, 0, &attr, sizeof(attr), 0u);
  const int get_errno = get_rc == 0 ? 0 : errno;
  const int util_min_before = get_rc == 0 ? int(attr.sched_util_min) : -1;
  const int util_max_before = get_rc == 0 ? int(attr.sched_util_max) : -1;
  long set_rc = -2;  // -2 = not attempted
  int set_errno = 0;
  int util_min_after = util_min_before;
  int util_max_after = util_max_before;
  long reget_rc = -2;
  int reget_errno = 0;
  if (boost && get_rc == 0 && attr.sched_util_min < kTw2UclampBoostMin) {
    // Preserve policy/nice/priority exactly as read back; flag only
    // util_min so util_max and everything else stay untouched.
    Tw2SchedAttr want = attr;
    want.size = uint32_t(sizeof(want));
    want.sched_flags = kTw2SchedFlagUtilClampMin;
    want.sched_util_min = kTw2UclampBoostMin;
    want.sched_runtime = 0;
    want.sched_deadline = 0;
    want.sched_period = 0;
    errno = 0;
    set_rc = syscall(kTw2NrSchedSetattr, 0, &want, 0u);
    set_errno = set_rc == 0 ? 0 : errno;
    Tw2SchedAttr after{};
    after.size = uint32_t(sizeof(after));
    errno = 0;
    reget_rc = syscall(kTw2NrSchedGetattr, 0, &after, sizeof(after), 0u);
    reget_errno = reget_rc == 0 ? 0 : errno;
    if (reget_rc == 0) {
      util_min_after = int(after.sched_util_min);
      util_max_after = int(after.sched_util_max);
    } else {
      util_min_after = -1;
      util_max_after = -1;
    }
  }
  REXLOG_INFO("[uclamp-census] role={} util_min={} util_max={} get_rc={} "
              "get_errno={} boost_flag={} boost_role={} set_rc={} "
              "set_errno={} util_min_after={} util_max_after={} "
              "reget_rc={} reget_errno={} (opt-in tw2-uclamp-boost.txt, "
              "escape tw2-no-prio-census.txt)",
              role, util_min_before, util_max_before, int(get_rc), get_errno,
              UclampBoostFlag() ? 1 : 0, UclampBoostRole(role) ? 1 : 0,
              int(set_rc), set_errno, util_min_after, util_max_after,
              int(reget_rc), reget_errno);
}
// work1018c-end
}  // namespace
#endif  // __ANDROID__

void PinCurrentThreadAndroid(const char *role, int tier, int nice_delta) {
#if defined(__ANDROID__)
  // work1013a: the census runs even when pinning is escaped or the
  // topology is unusable -- that run's actual nice/policy/mask is
  // exactly what a baseline log must prove. It changes nothing.
  if (ThreadPinOff()) {
    LogPrioCensus(role);
    UclampCensusAndMaybeBoost(role);  // work1018c
    return;
  }
  const AndroidTopology &topo = Topology();
  if (!topo.ok || tier < 0 || tier > 2) {
    LogPrioCensus(role);
    UclampCensusAndMaybeBoost(role);  // work1018c
    return;
  }
  const int cpu_before = sched_getcpu();
  cpu_set_t set = topo.tier[tier];
  const int aff = sched_setaffinity(0, sizeof(set), &set);
  const int aff_errno = aff == 0 ? 0 : errno;
  int nice_after = -100;
  int nice_target = -100;
  int nice_errno = 0;
  // work1010c: a negative delta used to fall through here silently, so the
  // Switch's priority separation (render/vsync above the game) had no Android
  // translation at all and every pinned thread ran at nice 0. Ask, then read
  // back what stuck; a refusal is logged in the same line, never fatal.
  // work1013a guard on top: target clamped to [-4, 19] so nothing here
  // can outrank the audio pump's -8, a boost never demotes a thread
  // already below its target, and a demotion never promotes one
  // already above it. nice_target + errno logged either way.
  if (nice_delta != 0) {
    const pid_t tid = pid_t(syscall(SYS_gettid));
    errno = 0;
    const int cur = getpriority(PRIO_PROCESS, id_t(tid));
    if (cur != -1 || errno == 0) {
      int target = std::clamp(cur + nice_delta, -4, 19);
      target = nice_delta < 0 ? std::min(target, cur) : std::max(target, cur);
      nice_target = target;
      if (target == cur) {
        nice_after = cur;
      } else {
        errno = 0;
        if (setpriority(PRIO_PROCESS, id_t(tid), target) != 0)
          nice_errno = errno;
        errno = 0;
        const int now = getpriority(PRIO_PROCESS, id_t(tid));
        nice_after = (now != -1 || errno == 0) ? now : cur;
      }
    } else {
      nice_errno = errno;
    }
  }
  // work1013a opt-in (separate A/B, never bundled with sched-boost):
  // SCHED_BATCH for background/prebuild/verifier only -- the closest
  // CFS-class analogue of the Switch background priority. Never
  // SCHED_IDLE: pipeline-compile throughput is entry-stutter
  // duration. Readback logged; refusal is inert. Runs before the
  // census below so its policy line shows what stuck.
  if (PrioBatchBgFlag() && IsBatchBgRole(role)) {
    struct sched_param param {};
    param.sched_priority = 0;
    errno = 0;
    const int rc = sched_setscheduler(0, SCHED_BATCH, &param);
    const int err = errno;
    REXLOG_INFO("[prio-census] role={} sched_batch rc={} errno={} policy_now={}",
                role, rc, err, sched_getscheduler(0));
  }
  unsigned mask = 0;
  for (int cpu = 0; cpu < 32; ++cpu)
    if (CPU_ISSET(cpu, &set))
      mask |= 1u << cpu;
  REXLOG_INFO("[thread-pin] role={} tier={} mask={:#x} cpu_before={} cpu_after={} nice={} "
              "nice_target={} ok={}{}{}",
              role, tier, mask, cpu_before, sched_getcpu(), nice_after, nice_target,
              aff == 0 ? 1 : 0,
              aff == 0 ? "" : fmt::format(" errno={} ({})", aff_errno, std::strerror(aff_errno)),
              nice_errno == 0 ? "" : fmt::format(" nice_errno={} ({})", nice_errno,
                                                 std::strerror(nice_errno)));
  LogPrioCensus(role);
  UclampCensusAndMaybeBoost(role);  // work1018c
#else
  (void)role;
  (void)tier;
  (void)nice_delta;
#endif
}

bool SchedBoostOn() {
  static const bool on = TW2_FlagFilePresent("tw2-sched-boost.txt");
  return on;
}

void PrioCensusCurrentThread(const char *role) {
#if defined(__ANDROID__)
  LogPrioCensus(role);
  UclampCensusAndMaybeBoost(role);  // work1018c
#else
  (void)role;
#endif
}

void OnRenderThreadStart() {
#if defined(__ANDROID__)
  // work1010c: opt-in nice-4 (Android THREAD_PRIORITY_DISPLAY, the Switch
  // render thread's 0x2C-above-0x3B separation); default exactly as shipped.
  PinCurrentThreadAndroid("render", 2, SchedBoostOn() ? -4 : 0);
#endif
#if REX_PLATFORM_SWITCH
  const bool priority_ok = RexSwitchSetCurrentThreadPriorityOk(kRenderThreadPriority);
  const int32_t core = REXCVAR_GET(tw2de_ring_core);
  const bool core_ok = core < 0 || RexSwitchPinCurrentThreadToCore(int(core));
  if (REXCVAR_GET(log_diagnostics)) REXLOG_INFO("[renut] render thread at priority 0x{:X}{}, {} (tw2de_ring_core), now on core {}",
              kRenderThreadPriority, priority_ok ? "" : " (NOT accepted)",
              core < 0 ? std::string("not pinned")
                       : fmt::format("pinned to core {}{}", core, core_ok ? "" : " (NOT accepted)"),
              RexSwitchCurrentCore());
#endif
}

void OnBackgroundThreadStart(const char *what) {
#if defined(__ANDROID__)
  // Compile/background work to the little cores, demoted: it must not take a big core from the
  // render/guest threads at area entry (nx: 1 pinned background worker; we had 4 floating).
  PinCurrentThreadAndroid(what, 0, 10);
#endif
#if REX_PLATFORM_SWITCH
  const bool priority_ok = RexSwitchSetCurrentThreadPriorityOk(kBackgroundPriority);
  const int32_t core = REXCVAR_GET(tw2de_background_compile_core);
  const bool core_ok = core < 0 || RexSwitchPinCurrentThreadToCore(int(core));
  if (REXCVAR_GET(log_diagnostics)) REXLOG_INFO("[renut] {} at priority 0x{:X}{}, {} (tw2de_background_compile_core)", what, kBackgroundPriority,
              priority_ok ? "" : " (NOT accepted)",
              core < 0 ? std::string("not pinned")
                       : fmt::format("pinned to core {}{}", core, core_ok ? "" : " (NOT accepted)"));
#else
  (void)what;
#endif
}

void OnCopyHelperStart(uint32_t index) {
#if defined(__ANDROID__)
  (void)index;
  // The render thread joins/waits on these: keep them on big cores, not little.
  PinCurrentThreadAndroid("copy-helper", 1, 0);
#endif
#if REX_PLATFORM_SWITCH
  // tw2de (2026-11-05, seen17): both at the render thread's priority again. seen16 put the core 0 helper at 0x3B (the
  // main thread's; nothing lower is allowed): run 029ae411 showed no gain for main (burst CPU frames 66.5/87.2/69.0 vs
  // 65.7/85.1/68.2 in seen15) and the render thread waiting for it: a helper that joined a run and then lost core 0 to
  // main (equal priority: Horizon's 10 ms turn) held the run's end; the copy kernel's frame 51.5 ms busy, 32.4 ms of
  // it running (seen15: 27 ms busy). The join-on-demand runs stay (UntileHelpers::Run, CopyHelpers::RunAll).
  const int core = index == 0 ? 0 : 2;
  const int priority = int(kRenderThreadPriority);
  const bool priority_ok = RexSwitchSetCurrentThreadPriorityOk(priority);
  const bool core_ok = RexSwitchPinCurrentThreadToCore(core);
  REXLOG_INFO("[renut] memexport copy helper {} at priority 0x{:X}{}, core {}{}", index, priority,
              priority_ok ? "" : " (NOT accepted)", core, core_ok ? "" : " (NOT accepted)");
#else
  (void)index;
#endif
}

void OnPrebuildWorkerStart() {
#if defined(__ANDROID__)
  // Mandate 1231 movement lane: the prebuild workers are no longer pure
  // background. Since build 622 a generic pipeline compiles ONLY here --
  // the render thread skips the draw (world/Geralt pop) and, for
  // critical/priority draws, busy-waits in 2 ms slices (640/644) -- so
  // worker throughput is entry-stutter duration, and 2 workers pinned to
  // the little cores at nice+10 (659, mask 0xf on the POCO) made the
  // 3.5-3.8 s pipeline spikes of the 673 log as slow as they could be.
  // Big tier (1 = gold, not prime+big: the render/guest keep first claim
  // on the prime core) at nice+5: still demoted below render/guest, no
  // longer starved. Escape tw2-prebuild-workers-little.txt restores the
  // exact 659 placement (little, nice+10) for a same-APK A/B.
  static const bool little = TW2_FlagFilePresent("tw2-prebuild-workers-little.txt");
  if (little)
    PinCurrentThreadAndroid("pipeline prebuild worker", 0, 10);
  else
    PinCurrentThreadAndroid("pipeline prebuild worker", 1, 5);
#else
  OnBackgroundThreadStart("pipeline prebuild worker");
#endif
}

uint32_t PrebuildWorkers(uint32_t renut_count) {
#if REX_PLATFORM_SWITCH
  (void)renut_count;
  return uint32_t(std::clamp<int32_t>(REXCVAR_GET(tw2de_prewarm_threads), 1, 3));
#elif defined(__ANDROID__)
  // tw2de (build 659): 4 normal-priority floating compile workers could occupy every big core at
  // area entry; 659 cut that to 2 on the little cores. Mandate 1231: 3 workers, but demoted
  // (nice+5) on the big tier (OnPrebuildWorkerStart) -- SD860 has 4 big cores, so render/guest
  // plus 3 demoted compilers still leave a big core of headroom, and the entry queue drains
  // ~2-3x faster than 2 little/nice+10 workers. Escapes: tw2-prebuild-workers-2.txt restores
  // the 659 count (pair with tw2-prebuild-workers-little.txt for the exact 659 shape);
  // tw2-prebuild-workers-4.txt restores renut's count.
  static const bool keep = TW2_FlagFilePresent("tw2-prebuild-workers-4.txt");
  static const bool two = TW2_FlagFilePresent("tw2-prebuild-workers-2.txt");
  const uint32_t workers = keep ? renut_count : std::min(renut_count, two ? 2u : 3u);
  REXLOG_INFO("[thread-pin] prebuild workers {} (renut asked {}, escape4 {}, escape2 {})", workers,
              renut_count, keep ? "on" : "off", two ? "on" : "off");
  return workers;
#else
  return renut_count;
#endif
}

bool StartLongLivedThread(void (*fn)(), size_t stack_bytes) {
  // work969: creation failure is reported, not thrown. Callers latch
  // "started" / preset worker counts before this call (pipeline,
  // record, helpers), so a throw left counts no thread would ever
  // decrement (Stop/Drain/Shutdown waits forever) or terminated the
  // render/guest thread it escaped into. Callers that cannot run
  // without the thread (render, display) check the result and throw
  // themselves, preserving their call_once retry shape.
  try {
#if REX_PLATFORM_SWITCH
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_bytes);
    pthread_t thread;
    const int error = pthread_create(
        &thread, &attr, [](void *arg) -> void * {
          reinterpret_cast<void (*)()>(arg)();
          return nullptr;
        },
        reinterpret_cast<void *>(fn));
    pthread_attr_destroy(&attr);
    if (error) {
      REXLOG_ERROR("[renut] thread creation failed ({}), {} KB stack: running it as a std::thread", error,
                   stack_bytes >> 10);
      new std::thread(fn);
    }
#else
    (void)stack_bytes;
    new std::thread(fn);  // never joined or destroyed (a joinable std::thread destroyed at exit would terminate)
#endif
    return true;
  } catch (...) {
    REXLOG_ERROR("[renut] could not create a long-lived thread ({} KB stack)", stack_bytes >> 10);
    return false;
  }
}

// tw2de (2026-12-16): GetExecutableFolder() is /system/bin on Android (the process is app_process64), and /system is
// read-only, so every file the engine keeps "next to the executable" - the shader store, the capture folder, the
// variant lists, the pre-pass log - could not be opened there. The run's log said it plainly: "Shader store
// /system/bin/shaders/tw2de_shaders.bin cannot be opened: every shader is missing", then 99 "could not be captured to
// /system/bin/shader_capture/ps_....bin". The app's own files directory is the writable equivalent, and it is where the
// driver, the log and the saves already live. Captured once: a run must not split its files between two folders.
static const std::filesystem::path &ExecutableFolder() {
#if defined(__ANDROID__)
  static const std::filesystem::path folder = [] {
    const char *app_dir = TW2_AppFilesDir();
    if (app_dir != nullptr && app_dir[0] != '\0')
      return std::filesystem::path(app_dir);
    return std::filesystem::path("/data/local/tmp/tw2de");  // the pipeline cache's own fallback
  }();
  return folder;
#else
  static const std::filesystem::path folder = rex::filesystem::GetExecutableFolder();
  return folder;
#endif
}

std::filesystem::path NextToExecutable(const std::string &path) {
  const std::filesystem::path p(path);
  return p.is_relative() ? ExecutableFolder() / p : p;
}

// tw2de (2026-11-10): the shader files' folder next to the executable. Another name starts a pre-pass from an empty
// store without touching the usual one (a test from scratch: tw2de_shader_folder = "shaders_test" in the toml).
REXCVAR_DEFINE_STRING(tw2de_shader_folder, "shaders", "Game/Renut",
                      "The folder next to the executable that holds the shader store and the compiled shaders");

std::filesystem::path ShaderDataPath(const std::string &path) {
  const std::filesystem::path p(path);
  if (!p.is_relative())
    return p;
  const std::filesystem::path exe = ExecutableFolder();
  const std::string folder = REXCVAR_GET(tw2de_shader_folder);
  const std::filesystem::path dir = exe / (folder.empty() ? std::string("shaders") : folder);
  static std::once_flag once;
  std::call_once(once, [&] {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    // The files earlier versions wrote next to the executable (each name and what it derives: .idx, .dat, .end, .gen,
    // .fast). Moved only where the folder has none of that name, so a newer file is never replaced.
    static constexpr const char *kPrefixes[] = {"tw2de_shaders",  "tw2de_shader_containers", "deko3d_shaders",
                                                "tw2de_variants", "pipeline_list",            "renut_shaders"};
    for (std::filesystem::directory_iterator it(exe, ec), end; !ec && it != end; it.increment(ec)) {
      if (!it->is_regular_file(ec))
        continue;
      const std::string name = it->path().filename().string();
      bool ours = false;
      for (const char *prefix : kPrefixes)
        ours = ours || name.rfind(prefix, 0) == 0;
      if (!ours || std::filesystem::exists(dir / name, ec))
        continue;
      std::error_code mv;
      std::filesystem::rename(it->path(), dir / name, mv);
    }
  });
  return dir / p;
}


void CountSharedConstants(bool reused) {
  BumpPending(reused ? g_shared_reused : g_shared_uploaded, reused ? p_shared_reused : p_shared_uploaded, 1);
}





bool UploadCached() {
#if REX_PLATFORM_SWITCH
  static const bool on = EnhancementActive(EnhancementGroup::kCpu, REXCVAR_GET(tw2de_renut_upload_cached));
  return on;
#else
  return false;
#endif
}

void BeforeDeviceCreated() {
  // The two rules outside the enhancement table (no master switch), stated once.
  if (REXCVAR_GET(log_diagnostics)) REXLOG_INFO("[renut] tw2de_renut_exact_streams {}; tw2de_renut_keep_gpu_written {}{}; tw2de_renut_memory_policy {}{}",
              REXCVAR_GET(tw2de_renut_exact_streams), REXCVAR_GET(tw2de_renut_keep_gpu_written),
              REXCVAR_GET(tw2de_renut_diag_poison_slots) ? " (TEST: tw2de_renut_diag_poison_slots)" : "",
              REXCVAR_GET(tw2de_renut_memory_policy),
              REXCVAR_GET(tw2de_renut_memory_policy)
                  ? fmt::format(" (textures reserve {} MB, stream cache {} MB and {} s idle, upload trim {} frames)",
                                REXCVAR_GET(tw2de_renut_textures_reserve_mb), REXCVAR_GET(tw2de_renut_stream_cache_mb),
                                REXCVAR_GET(tw2de_renut_stream_cache_idle_s), REXCVAR_GET(tw2de_renut_upload_trim_frames))
                  : std::string());
  if (pmull_fingerprint::kAvailable && EnhancementActive(EnhancementGroup::kCpu, REXCVAR_GET(tw2de_renut_pmull_hash))) {
    g_pmull_hash = PmullSelfTest();
    if (REXCVAR_GET(log_diagnostics)) REXLOG_INFO("[renut] content hashes: {}", g_pmull_hash ? "PMULL CRC-64 (tw2de_renut_pmull_hash)"
                                                           : "XXH3 (the PMULL self-test FAILED)");
  }
  if (!::renut::gpu::IsVulkan())
    return;
#if !TW2DE_SWITCH_NO_VULKAN  // tw2de (2026-10-23): never Vulkan there (the return above); its calls are not linked
  g_precise_barriers_on = EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_renut_precise_barriers));
  plume::SetVulkanPreciseBarriers(g_precise_barriers_on);
  // tw2de_gpu_robustness_off (package 27, from tw2de's renderer): Renut's pipelines without buffer and image
  // robustness, so NVK drops its two descriptor index clamps from every texture handle. Renut's indices are in range by
  // construction: bindless slots below the 8,192 of the table (unused ones point at the null texture), constant
  // registers inside the 4,096 bytes of their uniform buffer (Maxwell's constant banks return 0 past a bank's size in
  // any case), the rest raw buffer-address loads, which robustness does not cover.
  plume::SetVulkanPipelineRobustnessOff(EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_gpu_robustness_off)));
  if (!PipelineCacheOn())
    return;
  std::error_code ec;
  // tw2de (2026-12-07): GetExecutableFolder() is /system/bin on Android (the process
  // is app_process64), so this used to point the cache at /system/bin/cache, which no
  // app can write. Use the app's own files directory, handed in from Java.
#if defined(__ANDROID__)
  const char* app_dir = TW2_AppFilesDir();
  const std::filesystem::path folder =
      (app_dir != nullptr && app_dir[0] != '\0') ? std::filesystem::path(app_dir) / "cache"
                                                 : std::filesystem::path("/data/local/tmp/tw2de-cache");
#else
  const std::filesystem::path folder = rex::filesystem::GetExecutableFolder() / "cache";
#endif
  std::filesystem::create_directories(folder, ec);
  const std::filesystem::path path = folder / "renut_pipelines.bin";
  REXLOG_INFO("[renut] pipeline cache folder {} (create: {})", folder.string(), ec ? ec.message() : "ok");
  // The shader package in the tag: a new one starts the file over, so entries of shaders no build has any more do not
  // pile up (tw2de's own cache once reached 258 MB that way). The driver checks its own version and cache UUID.
#if defined(RENUT_SHADER_CACHE_FILE)
  LoadShaderCacheFile();  // tw2de: the tag reads it
#endif
  // Batch 3 (pipeline-cache hygiene): the tag also carries the translator tag, so a GLSL
  // translation change (kTranslatorVersion/header) starts the driver cache file over instead
  // of piling stale entries into it. Enforcement is in plume_vulkan_tw2de_ext.cpp (sidecar).
  // F37: the tag no longer folds the translator stamp / shader-package
  // sizes. VkPipelineCache entries are keyed by pipeline state + SPIR-V
  // and the driver validates its own header/UUID, so entries from an
  // older translator simply miss; discarding the whole driver cache on
  // every build that touched a translator input (572: "tag mismatch" +
  // cold recompile) bought nothing. The shader store still invalidates
  // on TranslatorTag, where stale GLSL would be wrong. A legacy sidecar
  // is adopted once in plume_vulkan_tw2de_ext.cpp.
  const std::string tag = tw2_real_fix::PipelineCacheTag();
  plume::ConfigureVulkanPipelineCache(path.string(), tag);
#if defined(__SWITCH__)
  // A save writes nothing, without asking the driver for its data, when every creation since the last one hit.
  plume::SetSwitchPipelineCacheSaveOnMiss(true);
#endif
  REXLOG_INFO("[renut] pipeline cache {} (tw2de_renut_pipeline_cache), key \"{}\"", path.string(), tag);
#endif  // !TW2DE_SWITCH_NO_VULKAN
}

void OnDeviceCreated(plume::RenderDevice *device) {
#if !TW2DE_SWITCH_NO_VULKAN
  if (device && ::renut::gpu::IsVulkan()) {
    const bool wanted = EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_gpu_robustness_off));
    REXLOG_INFO("[renut] pipeline robustness (tw2de_gpu_robustness_off): {}",
                !wanted ? "as the device has it (key off)"
                : plume::VulkanPipelineRobustnessAvailable(device) ? "off for the game's pipelines (VK_EXT_pipeline_robustness)"
                                                                   : "as the device has it (no VK_EXT_pipeline_robustness)");
  }
#endif
  // work965: assigning over a joinable saver thread is std::terminate;
  // a device recreated without BeforeDeviceDestroyed must stop the
  // old saver first. work969: that stop also has to run on the
  // no-device/cache-off path, which returned with the old saver
  // still saving through the previous (possibly destroyed) device.
  if (g_saver.thread.joinable()) {
    {
      std::lock_guard lock(g_saver.mutex);
      g_saver.stop = true;
    }
    g_saver.cv.notify_all();
    g_saver.thread.join();
    g_saver.device = nullptr;
  }
  if (!device || !PipelineCacheOn())
    return;
  g_saver.device = device;
  g_saver.stop = false;
  try {
  g_saver.thread = std::thread([] {
#if REX_PLATFORM_SWITCH
    (void)RexSwitchSetCurrentThreadPriorityOk(kBackgroundPriority);
    const int32_t core = REXCVAR_GET(tw2de_background_compile_core);
    if (core >= 0)
      (void)RexSwitchPinCurrentThreadToCore(int(core));
#endif
    std::unique_lock lock(g_saver.mutex);
    // tw2de_renut_cache_save_quiet (package 28): a save once the compiling has stopped for 15 s (a level loaded, a
    // scene shown), at most once a minute, or after 5 minutes of compiling without such a pause.
    const bool quiet = EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_renut_cache_save_quiet));
    uint64_t saved_builds = g_pipelines_built.load(std::memory_order_relaxed);
    int64_t last_save = SteadyMs();
    bool first_save = true;  // batch 8 M5
    int64_t exported_store_bytes = 0;  // tw2de (build 613 shader export): store size at the last export
    int64_t last_export_ms = 0;
    for (;;) {
      if (g_saver.cv.wait_for(lock, std::chrono::seconds(quiet ? 5 : 60), [] { return g_saver.stop; }))
        return;
      lock.unlock();
      try {  // work969: a save/export throw escaping this thread terminated the process
      if (!quiet) {
        // work965: this leg saved unconditionally every wake, rewriting
        // and fsyncing the whole cache file once a minute even when no
        // pipeline had compiled since the last save.
        const uint64_t builds = g_pipelines_built.load(std::memory_order_relaxed);
        if (builds != saved_builds && SaveNow("new pipelines in the last minute"))
          saved_builds = builds;
      } else {
        const uint64_t builds = g_pipelines_built.load(std::memory_order_relaxed);
        const int64_t now = SteadyMs();
        const int64_t since_build = now - g_last_build_ms.load(std::memory_order_relaxed);
        // Batch 8 (audit K M5): the first save may go at 10 s quiet, ignoring the 60 s
        // floor once, so a kill after seeing the menu still leaves a warm driver cache.
        // F37: first save after 10 s quiet, then once a minute while
        // builds keep coming (tw2_real_fix::PipelineSaveDue). The old
        // 15 s-quiet-or-5-minutes rule saved nothing during a loading
        // run that kept building pipelines, and a kill lost it all.
        tw2_real_fix::PipelineSaveInput due;
        due.builds = builds;
        due.saved_builds = saved_builds;
        due.now_ms = now;
        due.last_save_ms = last_save;
        due.last_build_ms = g_last_build_ms.load(std::memory_order_relaxed);
        due.first_save = first_save;
        if (tw2_real_fix::PipelineSaveDue(due)) {
          // work965: only a landed save spends first_save / marks the
          // builds saved; last_save still advances so a failing disk
          // is retried on the minute cadence, not every 5 s wake.
          if (SaveNow(first_save && since_build >= 10000 ? "first save, no pipeline built for 10 s"
                                                         : "new pipelines in the last minute")) {
            first_save = false;
            saved_builds = builds;
          }
          last_save = now;
        }
        // F37: the shader store's batch flushes on the same cadence
        // check (idle 5 s / 30 s / 8 MB), not only on the next Add:
        // a menu run that stopped translating never wrote its batch.
        renut::nxs::ShaderStore::Get().SyncIfDue();
      }
      // tw2de (2026-12-27, tw2-shader-store-export; build 613; build 621 collapsed):
      // either flag in Download keeps a copy of the store there, on THIS thread
      // only; the game keeps running while it copies. One block (621 removed
      // the duplicate census block that exported the same names a second time
      // each minute, and the census phase summary's render-thread export).
      // Cadence: a census phase summary's request is honoured on this wake;
      // otherwise at most once a minute -- census runs re-export every minute
      // regardless of growth (the run keeps translating after the phases, and
      // the copy must be complete when the app is swiped away), export-only
      // runs re-export when the store has grown >= 64 KiB after the first
      // copy. ExportTo is single-flight; a busy return re-queues the request.
      // BeforeDeviceDestroyed still exports last.
      {
        const bool census_flag = Tw2ShaderExportFlag("tw2-census2.txt");
        const bool export_flag = Tw2ShaderExportFlag("tw2-export-shaders.txt");
        const bool requested =
            tw2de::renut_gpu::g_shader_export_requested.exchange(false, std::memory_order_acq_rel);
        if (requested || census_flag || export_flag) {
          const int64_t now = SteadyMs();
          const bool due_minute = !last_export_ms || now - last_export_ms >= 60000;
          if (requested || due_minute) {
            if (due_minute)
              last_export_ms = now;
            auto &store = renut::nxs::ShaderStore::Get();
            store.Sync();  // pending batch on the card first, or the copy misses the newest shaders
            std::vector<renut::nxs::ShaderStore::FileExtent> extents;
            store.FileExtents(extents);
            int64_t total = 0;
            for (const auto &e : extents)
              total += e.bytes;
            const bool grown = !exported_store_bytes || total - exported_store_bytes >= 64 * 1024;
            if (total > 0 && (requested || census_flag || grown)) {
              if (store.ExportTo("/storage/emulated/0/Download", "tw2-shader-store-") > 0) {
                exported_store_bytes = total;
                last_export_ms = now;
              } else if (requested) {
                // Single-flight was busy (shutdown export): ask again next wake.
                tw2de::renut_gpu::RequestShaderStoreExport();
              }
            }
          }
        }
      }
      } catch (...) {
        REXLOG_ERROR("[renut] pipeline-cache saver: save/export threw; retrying next wake");
      }
      lock.lock();
    }
  });
  } catch (...) {
    // work969: creation failure threw into device creation and left
    // device set with no saver (BeforeDeviceDestroyed then skipped
    // the exit save as "no saver"). No saver, no dangling device.
    g_saver.device = nullptr;
    REXLOG_ERROR("[renut] could not create the pipeline-cache saver thread");
  }
}

void BeforeDeviceDestroyed() {
  record::Shutdown();
  // work965: stop the saver before the shutdown sync/export/save. It
  // could be mid-save/export on its own wake while this ran, and the
  // export below ran BEFORE Sync(), so the final copy missed the
  // pending batch the saver leg explicitly syncs first.
  const bool had_saver = g_saver.thread.joinable();
  if (had_saver) {
    {
      std::lock_guard lock(g_saver.mutex);
      g_saver.stop = true;
    }
    g_saver.cv.notify_all();
    g_saver.thread.join();
  }
  // tw2de (2026-10-24): the DKSH cache's last batch, its index, the variant list and the metadata (the HOME close
  // now reaches the shutdown: the exit is locked).
#if defined(PLUME_DEKO3D)
  // tw2de (2026-12-06, Android port): the deko3d namespace only exists in the
  // Switch back end's headers; on the Vulkan path there is no shader cache to save.
  if (::renut::gpu::IsDeko3D())
    deko3d::SaveShaderCache();
#endif
  // F37: flush the shader store's pending batch on the Vulkan path too
  // (only the deko3d cache was saved here before).
  renut::nxs::ShaderStore::Get().Sync();
  // tw2de (2026-12-27, tw2-shader-store-export): a run that carried either flag leaves the store's content behind
  // even when nothing dropped the export flag while it ran, because the app is usually killed rather than closed.
  if (Tw2ShaderExportFlag("tw2-export-shaders.txt") || Tw2ShaderExportFlag("tw2-census2.txt"))
    renut::nxs::ShaderStore::Get().ExportTo("/storage/emulated/0/Download", "tw2-shader-store-");  // tw2de (package 28b): the record worker has played everything and stopped
  if (!had_saver)
    return;
  SaveNow("exit");
  g_saver.device = nullptr;  // work965: no dangling device for a later call
}

// tw2de (2026-10-19, CPU proposal 5): the per-draw switches, latched once (the cvars are final by the first draw,
// as the function-local statics they replace assumed); the A/B word stays a live relaxed load (a plain load on
// ARM).
Latched g_latched;
std::atomic<bool> g_latched_ready{false};

void LatchTuning() {
  g_latched.bool_spec = ::renut::gpu::UsesVulkanBindings() && EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_gpu_bool_spec));
  g_latched.tess_grid = EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_gpu_tess_grid));
  g_latched.depth_only = EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_gpu_depth_only));
  g_latched.output_trim = ::renut::gpu::UsesVulkanBindings() && EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_gpu_output_trim));
  g_latched.depth_words_view = EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_gpu_depth_words_view));
  g_latched.tess_spec = REXCVAR_GET(tw2de_deko3d_tess_spec);
  g_latched.alpha_spec = REXCVAR_GET(tw2de_deko3d_alpha_spec);
  g_latched.draw_resolves = REXCVAR_GET(tw2de_deko3d_draw_resolves);
  // Build 621: resolve dedupe default OFF; tw2-resolve-dedupe.txt is the
  // opt-in (the cvar default flipped to false too, but a saved config could
  // still carry true, so the flag file alone decides). Restart to toggle.
  g_latched.resolve_skip = Tw2ShaderExportFlag("tw2-resolve-dedupe.txt");
  g_latched.depth_words_lazy = REXCVAR_GET(tw2de_renut_depth_words_lazy);
  g_latched.depth_handover = REXCVAR_GET(tw2de_deko3d_depth_handover);
  g_latched.depth24 = REXCVAR_GET(tw2de_deko3d_depth24);
  g_latched.push_constants = REXCVAR_GET(tw2de_deko3d_push_constants);
  g_latched.kick_submit = REXCVAR_GET(tw2de_deko3d_kick_submit);
  g_latched.late_input = REXCVAR_GET(tw2de_late_input);
  g_latched.ring_cleaner = REXCVAR_GET(tw2de_deko3d_ring_cleaner);
  g_latched.push_constants_verify = REXCVAR_GET(tw2de_deko3d_push_constants_verify);
  g_latched.diag_gpu_shaders = REXCVAR_GET(tw2de_renut_diag_gpu_shaders);
  g_latched.diag_trim_poison = REXCVAR_GET(tw2de_renut_diag_trim_poison);
  g_latched.half_pixel_offset = REXCVAR_GET(tw2de_renut_half_pixel_offset);
  g_latched.point_minmax_radius = REXCVAR_GET(tw2de_renut_point_minmax_radius);
  g_latched.depth_words_stencil = REXCVAR_GET(tw2de_renut_depth_words_stencil);
  g_latched.alpha_to_mask_test = REXCVAR_GET(tw2de_renut_alpha_to_mask_test);
  g_latched.blend_skip = ::renut::gpu::UsesVulkanBindings() && REXCVAR_GET(tw2de_renut_blend_skip) && EnhancementActive(EnhancementGroup::kNonCpu, REXCVAR_GET(tw2de_gpu_blend_skip));
  g_latched.exact_streams = REXCVAR_GET(tw2de_renut_exact_streams);
  g_latched.keep_gpu_written = REXCVAR_GET(tw2de_renut_keep_gpu_written);
  g_latched.poison_slots = REXCVAR_GET(tw2de_renut_diag_poison_slots);
  g_latched.shared_dedupe = EnhancementActive(EnhancementGroup::kCpu, REXCVAR_GET(tw2de_renut_shared_dedupe));
  g_latched.queue_notify_idle = EnhancementActive(EnhancementGroup::kCpu, REXCVAR_GET(tw2de_renut_queue_notify_idle));
  g_latched.neon_swap = EnhancementActive(EnhancementGroup::kCpu, REXCVAR_GET(tw2de_renut_neon_swap));
  g_latched.capture_pool = EnhancementActive(EnhancementGroup::kCpu, REXCVAR_GET(tw2de_renut_capture_pool));
  g_latched.push_point_only = EnhancementActive(EnhancementGroup::kCpu, REXCVAR_GET(tw2de_renut_push_point_only));
  g_latched.pipeline_memo = REXCVAR_GET(tw2de_renut_pipeline_memo);
  g_latched.cpu_memos = REXCVAR_GET(tw2de_renut_cpu_memos);
  g_latched.store_cards = REXCVAR_GET(tw2de_renut_store_cards) && g_tw2de_store_cards;
  g_latched.store_cards_verify = g_latched.store_cards && REXCVAR_GET(tw2de_renut_store_cards_verify);
  g_latched_ready.store(true, std::memory_order_release);
}

// tw2de (2026-12-08): the draw pipeline layout holds eight descriptor sets and this Adreno 640 reports
// maxBoundDescriptorSets = 4 (printed in TW2Device), which its driver answers with a fault inside
// vkCreatePipelineLayout instead of an error. So this asks the driver for the counts, ascending, with the shape the
// merge would use first (every heap in one set, the constant buffers in another), and stops before a count the device
// does not allow. The last TW2Probe line printed names the count it could not take.
#if defined(__ANDROID__)
namespace {
enum ProbeRange { kProbeNone = 0, kProbeTexture, kProbeSampler, kProbeConstantBuffer, kProbeHeaps };

// tw2de (2026-12-08): stderr alone is not enough. On this phone the public log file under Download does not open, so
// src/tw2_log.cpp logs to the app-private file and only redirects stderr when the public one opened. Every probe line
// therefore goes through TW2_PortLog as well, which reaches both files.
extern "C" void TW2_PortLog(const char *msg);

void ProbeLog(const char *line) {
  fputs(line, stderr);
  TW2_PortLog(line);
}

void ProbeOne(const char *stage, const char *what, plume::RenderDevice *device, const int *ranges, int setCount,
              bool push) {
  char line[192];
  std::snprintf(line, sizeof(line), "TW2Probe %s: %s start, %d sets\n", stage, what, setCount);
  ProbeLog(line);
  plume::RenderDescriptorSetBuilder builders[8];
  std::unique_ptr<plume::RenderDescriptorSet> held[8];
  for (int i = 0; i < setCount; i++) {
    builders[i].begin();
  }
  for (int i = 0; i < setCount; i++) {
    switch (ranges[i]) {
      case kProbeTexture:
        builders[i].addTexture(0, 8192);
        break;
      case kProbeSampler:
        builders[i].addSampler(0, 256);
        break;
      case kProbeConstantBuffer:
        builders[i].addConstantBufferDynamic(0);
        break;
      case kProbeHeaps:  // the four texture heaps and the sampler heap in one set, as the merge needs
        builders[i].addTexture(0, 8192);
        builders[i].addTexture(1, 8192);
        builders[i].addTexture(2, 8192);
        builders[i].addTexture(3, 8192);
        builders[i].addSampler(4, 256);
        break;
      default:
        break;
    }
  }
  plume::RenderPipelineLayoutBuilder layout;
  layout.begin(false, true);
  for (int i = 0; i < setCount; i++) {
    builders[i].end();
    held[i] = builders[i].create(device);
    if (!held[i]) {
      std::snprintf(line, sizeof(line), "TW2Probe %s: %s set %d is NULL\n", stage, what, i);
      ProbeLog(line);
      return;
    }
    layout.addDescriptorSet(builders[i]);
  }
  if (push) {
    layout.addPushConstant(0, 4, 24, plume::RenderShaderStageFlag::VERTEX | plume::RenderShaderStageFlag::GEOMETRY |
                                      plume::RenderShaderStageFlag::PIXEL);
  }
  layout.end();
  std::unique_ptr<plume::RenderPipelineLayout> made = layout.create(device);
  std::snprintf(line, sizeof(line), "TW2Probe %s: %s %s\n", stage, what, made ? "ok" : "NULL");
  ProbeLog(line);
}
}  // namespace
#endif

void ProbePipelineLayouts(plume::RenderDevice *device, const char *stage, bool full) {
#if defined(__ANDROID__)
  if (device == nullptr) {
    return;
  }
  const uint32_t max_bound_sets = device->getCapabilities().maxBoundDescriptorSets;
  static const int kNone[1] = {kProbeNone};
  static const int kMerged[2] = {kProbeHeaps, kProbeConstantBuffer};
  static const int kMerged4[4] = {kProbeHeaps, kProbeConstantBuffer, kProbeConstantBuffer, kProbeConstantBuffer};
  static const int kFive[5] = {kProbeTexture, kProbeTexture, kProbeConstantBuffer, kProbeConstantBuffer,
                               kProbeConstantBuffer};
  static const int kSix[6] = {kProbeTexture, kProbeTexture, kProbeTexture, kProbeConstantBuffer,
                              kProbeConstantBuffer, kProbeConstantBuffer};
  static const int kSeven[7] = {kProbeTexture, kProbeTexture, kProbeTexture, kProbeSampler, kProbeConstantBuffer,
                                kProbeConstantBuffer, kProbeConstantBuffer};
  static const int kEight[8] = {kProbeTexture, kProbeTexture, kProbeTexture, kProbeSampler, kProbeTexture,
                                kProbeConstantBuffer, kProbeConstantBuffer, kProbeConstantBuffer};

  // tw2de (2026-12-08): no probe may ask for more sets than the device allows. v48 and v49 both died right after the
  // entry-point lines because the 5-set probe ran on a device that binds 4; the driver faults inside
  // vkCreatePipelineLayout instead of returning an error, so the crash came before the draw layout was ever built.
  auto probe = [&](const char *what, const int *sets, int count, bool push) {
    if (max_bound_sets != 0 && static_cast<uint32_t>(count) > max_bound_sets) {
      char line[192];
      std::snprintf(line, sizeof(line), "TW2Probe %s: %s not probed, the device binds %u sets at most\n", stage, what,
                    max_bound_sets);
      ProbeLog(line);
      return;
    }
    ProbeOne(stage, what, device, sets, count, push);
  };

  probe("empty", kNone, 0, false);
  probe("push only", kNone, 0, true);
  probe("2 sets: the heaps in one set, a constant buffer in the other", kMerged, 2, true);
  if (!full) {
    return;
  }
  probe("4 sets: the heaps in one set, three constant buffers", kMerged4, 4, true);
  probe("5 sets", kFive, 5, true);
  probe("6 sets", kSix, 6, true);
  probe("7 sets", kSeven, 7, true);
  probe("8 sets: the draw layout", kEight, 8, true);
#else
  (void)device;
  (void)stage;
  (void)full;
#endif
}

}  // namespace tw2de::renut_gpu
