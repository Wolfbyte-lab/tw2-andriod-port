//
// plume
//
// Copyright (c) 2024 renderbag and contributors. All rights reserved.
// Licensed under the MIT license. See LICENSE file for details.
//

#define VMA_IMPLEMENTATION
#define VOLK_IMPLEMENTATION 

#include "plume_vulkan.h"

#include "../src/tw2_perf_round2.h"  // tw2de perf round 2: swapchain cap (Android getWindowSize)
#include "../src/tw2_clear_load.h"  // tw2de perf beyond 576: clear-load render-pass variant
#include "../src/tw2_lean_barrier.h"  // tw2de perf beyond 578: lean barrier masks (F43)

// tw2de perf round 2: cap latch from RenutWindow::Set (src/renut_window.cpp).
// File scope: a linkage specification is ill-formed inside a function body
// (build 574 device compile error; host harness never compiles __ANDROID__).
extern "C" bool TW2_SwapchainCapOn();
extern "C" void TW2_SwapchainCapExtent(unsigned win_w, unsigned win_h,
                                       unsigned* out_w, unsigned* out_h);

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>
#include <vector>

// tw2de (2026-12-23, batch 5a G3): view-creation failures in the exported log, not
// only stderr (which Android discards).
extern "C" void TW2_PortLog(const char *msg);
// tw2de (build 626, F3): weak like pipeline.cpp's, so plume still links
// where the app provides no flag files; a null pointer means no escape.
extern "C" bool TW2_FlagFilePresent(const char *name) __attribute__((weak));
// Naming build: which UPDATE_AFTER_BIND ranges actually engaged (set when the binding
// flags are applied to a layout, below). The descriptor-rebind gate in draw.cpp may only
// skip the rebind when BOTH texture/sampler and SSBO UAB engaged.
namespace { std::atomic<int> g_tw2_uab_texture{0}, g_tw2_uab_ssbo{0}; }
extern "C" void Tw2UpdateAfterBindEngaged(int *texture_uab, int *ssbo_uab) {
    if (texture_uab) *texture_uab = g_tw2_uab_texture.load(std::memory_order_relaxed);
    if (ssbo_uab) *ssbo_uab = g_tw2_uab_ssbo.load(std::memory_order_relaxed);
}
// Build 621 render-wedge breadcrumb: which unbounded driver call is in
// flight, and since when. One atomic store pair around each call; read by
// render_thread.cpp's escape tick (weak symbols there). Stages:
// 0 idle, 1 submit, 2 present, 3 acquire, 4 fence-wait, 5 swapchain-create,
// 6 create-graphics-pipelines, 7 create-compute-pipelines. A second thread
// entering a call overwrites the first's stage -- for wedge naming that is
// still the right neighbourhood (a background pipeline compile hang is a
// prime 620 suspect), and the age resets only on a real entry.
namespace {
std::atomic<int> g_tw2_plume_stage{0};
std::atomic<long long> g_tw2_plume_stage_start_ms{0};
inline long long Tw2PlumeNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
inline void Tw2PlumeStageEnter(int stage) {
    g_tw2_plume_stage_start_ms.store(Tw2PlumeNowMs(), std::memory_order_relaxed);
    g_tw2_plume_stage.store(stage, std::memory_order_relaxed);
}
inline void Tw2PlumeStageExit() { g_tw2_plume_stage.store(0, std::memory_order_relaxed); }
}  // namespace
extern "C" const char *TW2_PlumeStageName() {
    switch (g_tw2_plume_stage.load(std::memory_order_relaxed)) {
    case 1: return "vkQueueSubmit";
    case 2: return "vkQueuePresentKHR";
    case 3: return "vkAcquireNextImageKHR";
    case 4: return "vkWaitForFences";
    case 5: return "vkCreateSwapchainKHR";
    case 6: return "vkCreateGraphicsPipelines";
    case 7: return "vkCreateComputePipelines";
    default: return "idle";
    }
}
extern "C" long long TW2_PlumeStageAgeMs() {
    if (g_tw2_plume_stage.load(std::memory_order_relaxed) == 0)
        return 0;
    const long long age = Tw2PlumeNowMs() - g_tw2_plume_stage_start_ms.load(std::memory_order_relaxed);
    return age > 0 ? age : 0;
}
namespace {
void Tw2LogViewFailure(const char *what, int result) {
    static std::atomic<unsigned> said{0};
    if (said.fetch_add(1, std::memory_order_relaxed) < 16) {
        char line[160];
        std::snprintf(line, sizeof(line), "plume vulkan: %s failed (VkResult %d); view not created",
                      what, result);
        TW2_PortLog(line);
    }
}
}  // namespace

// tw2de (2026-12-21): what actually reached the command buffer. The port's own draw counters come from the D3D hooks,
// which say what the guest asked for, not what was recorded. These count the draws plume recorded and the vertices and
// indices they covered, so a frame of zero-vertex or zero-index draws is visible from the log, and a draw that never
// reached the command buffer cannot hide behind the guest's counters.
namespace {
std::atomic<uint64_t> g_tw2_vk_draws{0};
std::atomic<uint64_t> g_tw2_vk_draw_vertices{0};
std::atomic<uint64_t> g_tw2_vk_draws_empty{0};
std::atomic<uint64_t> g_tw2_vk_draw_indexed{0};
std::atomic<uint64_t> g_tw2_vk_draw_indexed_indices{0};
std::atomic<uint64_t> g_tw2_vk_draw_indexed_empty{0};
}  // namespace

// Mandate 1231f movement (record cost): three opt-outs below were read
// with getenv on every call -- Tw2LeanBarrierOptOut on every barriers()
// (hundreds per heavy frame, on the record worker), the clear-load and
// pass-accounting ones per clear/pass-begin -- while their siblings
// (pass-merge, by-region) already latch. The env values are set from
// flag files before Vulkan init (backend.cpp ApplyTurnipModeFlags) and
// nothing in the app rewrites them mid-run, so latch each at first use,
// exactly the pass-merge pattern. Escape tw2-no-env-latch.txt restores
// per-call getenv (also the harness same-APK A/B path, if a fixture
// toggles the env between cases in one process). Announced once.
namespace {
bool Tw2EnvLatchOff() {
    static const bool off = [] {
        const bool o = TW2_FlagFilePresent != nullptr &&
                       TW2_FlagFilePresent("tw2-no-env-latch.txt");
        TW2_PortLog(o ? "[env-latch] OFF (tw2-no-env-latch.txt)"
                      : "[env-latch] ON (escape tw2-no-env-latch.txt)");
        return o;
    }();
    return off;
}
bool Tw2EnvOptOut(const char *name) {
    const char *v = std::getenv(name);
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}
}  // namespace

// tw2de perf beyond 576 (clear-load): engagement counters. A deferred
// full-framebuffer clear begins its pass with loadOp CLEAR instead of
// LOAD + vkCmdClearAttachments, so the attachment load the clear would
// have discarded never happens. Counters say whether that shape
// actually occurs on device and how much load traffic it avoided
// (upper bound, pre-UBWC); the log line is throttled to powers of two
// early, then every 10000th converted pass.
namespace {
std::atomic<uint64_t> g_tw2_clear_load_passes{0};
std::atomic<uint64_t> g_tw2_clear_load_clears{0};
std::atomic<uint64_t> g_tw2_clear_load_bytes{0};
bool Tw2ClearLoadOptOut() {
    // Mandate 1231f: latched at first clear (see Tw2EnvLatchOff above);
    // the escape restores the per-call getenv this used to do.
    static const bool latched = Tw2EnvOptOut("TW2_NO_CLEAR_LOAD");
    return Tw2EnvLatchOff() ? Tw2EnvOptOut("TW2_NO_CLEAR_LOAD") : latched;
}
void Tw2ClearLoadNote(uint32_t clears, uint64_t bytes) {
    const uint64_t passes = g_tw2_clear_load_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    g_tw2_clear_load_clears.fetch_add(clears, std::memory_order_relaxed);
    const uint64_t total = g_tw2_clear_load_bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    if (passes <= 4 || (passes % 10000) == 0) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "[clear-load] %llu passes began with loadOp CLEAR (%llu clears, ~%llu MB load avoided)",
                      static_cast<unsigned long long>(passes),
                      static_cast<unsigned long long>(g_tw2_clear_load_clears.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(total >> 20));
        TW2_PortLog(line);
    }
}
}  // namespace
// mandate1231d (GPU root): pass-break accounting. Every framebuffer
// switch ends the pass (STORE every attachment) and the next begin LOADs
// them again (clear-load excepted); on a tile GPU that is a GMEM flush +
// DRAM round-trip per switch. Nothing counted passes/frame or the bytes
// they move, so the ~41 ms GPU wall could not be priced. Log-only:
// begins, pre-UBWC load/store bytes, barrier calls; one line per 8192
// begins. Opt-out TW2_NO_PASS_ACCOUNTING (env, like clear-load above).
namespace {
std::atomic<uint64_t> g_tw2_pass_begins{0};
std::atomic<uint64_t> g_tw2_pass_load_bytes{0};
std::atomic<uint64_t> g_tw2_pass_store_bytes{0};
std::atomic<uint64_t> g_tw2_barrier_calls{0};
// Build 688 naming (rides the movement fix): barrier batches that
// ended an active pass while touching none of its attachments and
// carrying no buffer barrier -- the re-begin of the same target at
// the next draw pays a full STORE+LOAD for a transition of some
// other texture. Counts only; behaviour unchanged. This prices the
// in-pass-barrier / deferred-transition slice before anyone builds it.
std::atomic<uint64_t> g_tw2_barrier_pass_breaks{0};
std::atomic<uint64_t> g_tw2_barrier_pass_break_bytes{0};
bool Tw2PassAccountingOptOut() {
    static const bool latched = Tw2EnvOptOut("TW2_NO_PASS_ACCOUNTING");
    return Tw2EnvLatchOff() ? Tw2EnvOptOut("TW2_NO_PASS_ACCOUNTING") : latched;
}
void Tw2PassNote(uint64_t loadBytes, uint64_t storeBytes) {
    const uint64_t begins = g_tw2_pass_begins.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t load = g_tw2_pass_load_bytes.fetch_add(loadBytes, std::memory_order_relaxed) + loadBytes;
    const uint64_t store = g_tw2_pass_store_bytes.fetch_add(storeBytes, std::memory_order_relaxed) + storeBytes;
    if (begins <= 2 || (begins % 8192) == 0) {
        char line[256];
        std::snprintf(line, sizeof(line),
                      "[gpu-passes] %llu begins, load ~%llu MB store ~%llu MB (pre-UBWC, "
                      "avg %llu KB load + %llu KB store per begin), %llu barrier calls",
                      static_cast<unsigned long long>(begins),
                      static_cast<unsigned long long>(load >> 20),
                      static_cast<unsigned long long>(store >> 20),
                      static_cast<unsigned long long>(begins ? (load / begins) >> 10 : 0),
                      static_cast<unsigned long long>(begins ? (store / begins) >> 10 : 0),
                      static_cast<unsigned long long>(g_tw2_barrier_calls.load(std::memory_order_relaxed)));
        TW2_PortLog(line);
    }
}
}  // namespace
// mandate1231e (GPU pass breaks, default ON, escape
// tw2-no-pass-merge.txt -> TW2_NO_PASS_MERGE=1 in backend.cpp): three
// breaks that move attachment bytes for no guest-visible reason.
// (a) setFramebuffer(same target) ended the pass: STORE every
// attachment, next draw LOADs them again. The target did not change,
// so nothing needs the break; a later barrier/copy/resolve that
// touches an attachment still ends/flushes exactly as before.
// (b) A read->read texture barrier whose Vulkan layout does not change
// (COPY_SOURCE <-> RESOLVE_SOURCE, both TRANSFER_SRC_OPTIMAL, or a
// repeated read layout) ordered nothing and transitioned nothing, yet
// barriers() ended the pass for it. Dropped; bookkeeping still
// updated. Read->read with a real layout change (SHADER_READ ->
// COPY_SOURCE) is kept: the layout must match the use.
// (c) A deferred full clear (pendingClearMask, no pass begun) was
// flushed as a clear-only pass (begin CLEAR, end STORE, next begin
// LOAD) by ANY barrier/copy, even one touching only other images or
// buffers. The clear writes only this framebuffer's attachments, so
// disjoint work may be recorded first and the clear still rides the
// next begin as loadOp CLEAR; work touching an attachment flushes
// first, as before. Present hit this shape: clear, then the scan-out
// image's SHADER_READ barrier, then the draw.
// Plus: a zero-count draw no longer begins a pass to draw nothing,
// and resolveTextureRegion ends/flushes like every other copy (it
// alone did not, so a pending clear could land after the resolve
// that was meant to read it; callers' preceding barrier masked it).
namespace {
std::atomic<uint64_t> g_tw2_merge_same_fb{0};
std::atomic<uint64_t> g_tw2_merge_read_read{0};
std::atomic<uint64_t> g_tw2_merge_clear_survived{0};
std::atomic<uint64_t> g_tw2_merge_empty_draw{0};
std::atomic<uint64_t> g_tw2_merge_avoided_bytes{0};
bool Tw2PassMergeOptOut() {
    static const bool out = [] {
        const char *v = std::getenv("TW2_NO_PASS_MERGE");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    return out;
}
// work689 (movement/GPU): preserveAttachment accounting. A bound
// attachment whose pipeline write mask is 0 (depth-resolve words on
// the float path, half-depth colour targets) still LOAD+STOREd its
// whole image every pass: 687 log priced the words residue alone at
// ~30.5 GB over 3876 swaps (~7.9 MB/swap pre-UBWC). NONE_EXT
// load/store preserves the contents without moving them.
std::atomic<uint64_t> g_tw2_none_passes{0};
std::atomic<uint64_t> g_tw2_none_bytes{0};
void Tw2NoneAttachmentNote(uint64_t avoidedBytes) {
    const uint64_t passes = g_tw2_none_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t total = g_tw2_none_bytes.fetch_add(avoidedBytes, std::memory_order_relaxed) + avoidedBytes;
    if (passes <= 2 || (passes % 8192) == 0) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[none-attachment] %llu passes began load/store NONE on a write-masked "
                      "attachment (~%llu MB load+store avoided, pre-UBWC)",
                      static_cast<unsigned long long>(passes),
                      static_cast<unsigned long long>(total >> 20));
        TW2_PortLog(line);
    }
}
void Tw2PassMergeNote(uint64_t avoidedBytes) {
    if (avoidedBytes)
        g_tw2_merge_avoided_bytes.fetch_add(avoidedBytes, std::memory_order_relaxed);
    const uint64_t events = g_tw2_merge_same_fb.load(std::memory_order_relaxed) +
                            g_tw2_merge_read_read.load(std::memory_order_relaxed) +
                            g_tw2_merge_clear_survived.load(std::memory_order_relaxed) +
                            g_tw2_merge_empty_draw.load(std::memory_order_relaxed);
    if (events <= 2 || (events % 8192) == 0) {
        char line[256];
        std::snprintf(line, sizeof(line),
                      "[pass-merge] same-fb %llu read-read-dropped %llu clear-survived %llu "
                      "empty-draw %llu (~%llu MB load/store avoided, pre-UBWC)",
                      static_cast<unsigned long long>(g_tw2_merge_same_fb.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_tw2_merge_read_read.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_tw2_merge_clear_survived.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_tw2_merge_empty_draw.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(
                          g_tw2_merge_avoided_bytes.load(std::memory_order_relaxed) >> 20));
        TW2_PortLog(line);
    }
}
}  // namespace
// mandate1231d (GPU root, opt-in TW2_GPU_BY_REGION=1, set from
// tw2-gpu-by-region.txt in backend.cpp): every render pass at head is
// created with dependencyCount 0, so the driver owes the strongest
// implicit external dependency -- a full flush/serialisation at every
// pass break on a tile GPU. The explicit form below says only what is
// true: attachment writes in this pass must be visible to attachment
// accesses after it (and vice versa), tile-locally (BY_REGION). Texture
// reads of a finished target still go through barriers() with maximal
// access masks, which carry their own availability. Opt-in because a
// wrong dependency is a picture bug, not a slowdown; default off keeps
// the implicit dependency exactly. Render-pass compatibility ignores
// dependencies, so pipeline/framebuffer/variant passes may differ.
namespace {
bool Tw2ByRegionOn() {
    static const bool on = [] {
        const char *v = std::getenv("TW2_GPU_BY_REGION");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    return on;
}
const VkSubpassDependency *Tw2ByRegionDeps(uint32_t &count) {
    static const VkSubpassDependency deps[2] = {
        {VK_SUBPASS_EXTERNAL, 0,
         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
         0,
         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
         VK_DEPENDENCY_BY_REGION_BIT},
        {0, VK_SUBPASS_EXTERNAL,
         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
         VK_DEPENDENCY_BY_REGION_BIT},
    };
    count = Tw2ByRegionOn() ? 2 : 0;
    return deps;
}
}  // namespace
// tw2de perf beyond 578 (lean barriers, F43): engagement counters.
// Read-only sides of an image barrier no longer claim writes
// (MEMORY_READ instead of MEMORY_READ|WRITE) and the dst stage mask
// drops BOTTOM_OF_PIPE when the caller declared the next use, so
// read->read transitions in the resolve/present chains stop forcing
// flush/invalidate + full serialisation. Write sides, buffer
// barriers and PRESENT transitions keep the old maximal masks.
// Decisions live in src/tw2_lean_barrier.h (harness F43); opt-out
// TW2_NO_LEAN_BARRIER for same-APK A/B.
namespace {
std::atomic<uint64_t> g_tw2_lean_barrier_calls{0};
std::atomic<uint64_t> g_tw2_lean_barrier_narrowed{0};
std::atomic<uint64_t> g_tw2_lean_barrier_bottom_dropped{0};
bool Tw2LeanBarrierOptOut() {
    // Mandate 1231f: this ran getenv on every barriers() call.
    static const bool latched = Tw2EnvOptOut("TW2_NO_LEAN_BARRIER");
    return Tw2EnvLatchOff() ? Tw2EnvOptOut("TW2_NO_LEAN_BARRIER") : latched;
}
bool Tw2LayoutReadOnly(plume::RenderTextureLayout layout) {
    // Mirrors ReadOnlyLayout in textures.cpp/surfaces.cpp (deko3d
    // barrier-lean): layouts only ever read in.
    return layout == plume::RenderTextureLayout::SHADER_READ ||
           layout == plume::RenderTextureLayout::DEPTH_READ ||
           layout == plume::RenderTextureLayout::COPY_SOURCE ||
           layout == plume::RenderTextureLayout::RESOLVE_SOURCE;
}
VkAccessFlags Tw2BarrierAccess(tw2_lean_barrier::Access access) {
    switch (access) {
    case tw2_lean_barrier::Access::ReadOnly:
        return VK_ACCESS_MEMORY_READ_BIT;
    case tw2_lean_barrier::Access::None:
        return 0;
    case tw2_lean_barrier::Access::Maximal:
        return VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    }
    return VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
}
void Tw2LeanBarrierNote(bool narrowed, bool bottom_dropped) {
    const uint64_t calls = g_tw2_lean_barrier_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (narrowed)
        g_tw2_lean_barrier_narrowed.fetch_add(1, std::memory_order_relaxed);
    if (bottom_dropped)
        g_tw2_lean_barrier_bottom_dropped.fetch_add(1, std::memory_order_relaxed);
    if (calls <= 4 || (calls % 10000) == 0) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "[lean-barrier] %llu barrier calls (%llu narrowed access, %llu dst BOTTOM dropped)",
                      static_cast<unsigned long long>(calls),
                      static_cast<unsigned long long>(g_tw2_lean_barrier_narrowed.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_tw2_lean_barrier_bottom_dropped.load(std::memory_order_relaxed)));
        TW2_PortLog(line);
    }
}
}  // namespace
extern "C" void Tw2LeanBarrierCounters(uint64_t *out) {
    if (out == nullptr)
        return;
    out[0] = g_tw2_lean_barrier_calls.load(std::memory_order_relaxed);
    out[1] = g_tw2_lean_barrier_narrowed.load(std::memory_order_relaxed);
    out[2] = g_tw2_lean_barrier_bottom_dropped.load(std::memory_order_relaxed);
}

extern "C" void Tw2ClearLoadCounters(uint64_t *out) {
    if (out == nullptr)
        return;
    out[0] = g_tw2_clear_load_passes.load(std::memory_order_relaxed);
    out[1] = g_tw2_clear_load_clears.load(std::memory_order_relaxed);
    out[2] = g_tw2_clear_load_bytes.load(std::memory_order_relaxed);
}


// 599 (device-lost containment + instrument): build 598 froze because
// vkWaitForFences returned VK_ERROR_DEVICE_LOST (-4, a GPU hang), and the
// fence-timeout retire/rebuild loop then ran every frame on the dead device,
// leaking ~0.5 MB/frame until the render thread wedged. This latch is set
// once, by the first -4 from submit/fence/acquire/present/swapchain-create
// (VK_TIMEOUT never sets it), and from then on plume refuses to submit,
// acquire, present, resize or wait a fence: the guest and its completions
// keep flowing on the render queue, nothing touches the dead device again.
// Pre-loss the only cost is one relaxed atomic load per such call, so the
// fast flicker-free menus are untouched. A 16-entry submit breadcrumb ring
// (serial, lists, cumulative vk draws/indices, frame draws/slot/textures
// noted by video.cpp) is dumped on the latch to name the hanging submit,
// plus a VK_EXT_device_fault query when the driver offered it.
namespace {
std::atomic<bool> g_tw2_device_lost{false};
std::atomic<uint32_t> g_tw2_crumb_slot{0};
std::atomic<uint32_t> g_tw2_crumb_frame_draws{0};
std::atomic<uint32_t> g_tw2_crumb_pieces{0};
std::atomic<uint32_t> g_tw2_crumb_textures{0};
struct Tw2Breadcrumb {
    uint64_t serial = 0;
    uint64_t vk_draws = 0;
    uint64_t vk_indices = 0;
    uint32_t lists = 0, waits = 0, signals = 0;
    uint32_t slot = 0, frame_draws = 0, pieces = 0, textures = 0;
    int result = 999;  // 999: submitted, no result yet (the hanging submit)
};
constexpr uint32_t kTw2Breadcrumbs = 16;
std::mutex g_tw2_crumb_mutex;
Tw2Breadcrumb g_tw2_crumbs[kTw2Breadcrumbs];
uint64_t g_tw2_crumb_serial = 0;  // under g_tw2_crumb_mutex

void Tw2BreadcrumbPush(uint32_t lists, uint32_t waits, uint32_t signals) {
    std::lock_guard<std::mutex> lock(g_tw2_crumb_mutex);
    Tw2Breadcrumb &c = g_tw2_crumbs[g_tw2_crumb_serial % kTw2Breadcrumbs];
    c.serial = ++g_tw2_crumb_serial;
    c.vk_draws = g_tw2_vk_draws.load(std::memory_order_relaxed);
    c.vk_indices = g_tw2_vk_draw_indexed_indices.load(std::memory_order_relaxed);
    c.lists = lists; c.waits = waits; c.signals = signals;
    c.slot = g_tw2_crumb_slot.load(std::memory_order_relaxed);
    c.frame_draws = g_tw2_crumb_frame_draws.load(std::memory_order_relaxed);
    c.pieces = g_tw2_crumb_pieces.load(std::memory_order_relaxed);
    c.textures = g_tw2_crumb_textures.load(std::memory_order_relaxed);
    c.result = 999;
}
void Tw2BreadcrumbSetResult(VkResult res) {
    std::lock_guard<std::mutex> lock(g_tw2_crumb_mutex);
    if (g_tw2_crumb_serial)
        g_tw2_crumbs[(g_tw2_crumb_serial - 1) % kTw2Breadcrumbs].result = int(res);
}
void Tw2DumpBreadcrumbs() {
    std::lock_guard<std::mutex> lock(g_tw2_crumb_mutex);
    const uint64_t total = g_tw2_crumb_serial;
    const uint64_t shown = total < kTw2Breadcrumbs ? total : kTw2Breadcrumbs;
    char line[320];
    std::snprintf(line, sizeof(line),
                  "[device-lost] breadcrumb ring: last %llu of %llu submits (oldest first); "
                  "result 999 = no result returned",
                  static_cast<unsigned long long>(shown), static_cast<unsigned long long>(total));
    TW2_PortLog(line);
    for (uint64_t i = total - shown; i < total; ++i) {
        const Tw2Breadcrumb &c = g_tw2_crumbs[i % kTw2Breadcrumbs];
        std::snprintf(line, sizeof(line),
                      "[device-lost] crumb serial %llu slot %u lists %u waits %u signals %u "
                      "frame_draws %u pieces %u textures %u cum_vk_draws %llu cum_vk_indices %llu result %d",
                      static_cast<unsigned long long>(c.serial), c.slot, c.lists, c.waits, c.signals,
                      c.frame_draws, c.pieces, c.textures,
                      static_cast<unsigned long long>(c.vk_draws),
                      static_cast<unsigned long long>(c.vk_indices), c.result);
        TW2_PortLog(line);
    }
}
// VK_EXT_device_fault by hand (own structs + vkGetDeviceProcAddr, extension
// named by string): no dependency on the bundled volk headers carrying the
// extension, so this compiles the same on every platform plume builds for.
// sType values: extension 342 -> base 1000341000 (features/counts/info).
struct Tw2FaultFeatures {
    VkStructureType sType; void *pNext; VkBool32 deviceFault; VkBool32 deviceFaultVendorBinary;
};
struct Tw2FaultCounts {
    VkStructureType sType; void *pNext; uint32_t addressInfoCount; uint32_t vendorInfoCount;
    VkDeviceSize vendorBinarySize;
};
struct Tw2FaultAddressInfo {
    int32_t addressType; VkDeviceAddress reportedAddress; VkDeviceAddress addressPrecision;
};
struct Tw2FaultVendorInfo {
    char description[256]; uint64_t vendorFaultCode; uint64_t vendorFaultData;
};
struct Tw2FaultInfo {
    VkStructureType sType; void *pNext; char description[256];
    Tw2FaultAddressInfo *pAddressInfos; Tw2FaultVendorInfo *pVendorInfos; void *pVendorBinaryData;
};
using Tw2GetDeviceFaultInfo = VkResult(VKAPI_PTR *)(VkDevice, Tw2FaultCounts *, Tw2FaultInfo *);
void Tw2QueryDeviceFault(VkDevice device, bool enabled) {
    char line[512];
    if (!enabled || device == VK_NULL_HANDLE) {
        TW2_PortLog("[device-lost] VK_EXT_device_fault not enabled on this device; no fault report");
        return;
    }
    auto get_fault = reinterpret_cast<Tw2GetDeviceFaultInfo>(
        vkGetDeviceProcAddr(device, "vkGetDeviceFaultInfoEXT"));
    if (!get_fault) {
        TW2_PortLog("[device-lost] vkGetDeviceFaultInfoEXT not resolved; no fault report");
        return;
    }
    Tw2FaultCounts counts = {};
    counts.sType = VkStructureType(1000341001);
    VkResult res = get_fault(device, &counts, nullptr);
    std::snprintf(line, sizeof(line),
                  "[device-lost] device_fault counts: VkResult %d addressInfos %u vendorInfos %u "
                  "vendorBinarySize %llu",
                  int(res), counts.addressInfoCount, counts.vendorInfoCount,
                  static_cast<unsigned long long>(counts.vendorBinarySize));
    TW2_PortLog(line);
    if (res != VK_SUCCESS)
        return;
    // Cap the arrays: a fault report is diagnostics, never an allocation risk.
    if (counts.addressInfoCount > 64) counts.addressInfoCount = 64;
    if (counts.vendorInfoCount > 64) counts.vendorInfoCount = 64;
    counts.vendorBinarySize = 0;  // vendor binary feature stays off
    std::vector<Tw2FaultAddressInfo> addresses(counts.addressInfoCount);
    std::vector<Tw2FaultVendorInfo> vendors(counts.vendorInfoCount);
    Tw2FaultInfo info = {};
    info.sType = VkStructureType(1000341002);
    info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
    info.pVendorInfos = vendors.empty() ? nullptr : vendors.data();
    res = get_fault(device, &counts, &info);
    info.description[sizeof(info.description) - 1] = '\0';
    std::snprintf(line, sizeof(line), "[device-lost] device_fault info: VkResult %d description \"%s\"",
                  int(res), info.description);
    TW2_PortLog(line);
    if (res != VK_SUCCESS)
        return;
    for (uint32_t i = 0; i < counts.addressInfoCount; ++i) {
        std::snprintf(line, sizeof(line),
                      "[device-lost] fault address %u type %d reported 0x%llx precision 0x%llx", i,
                      addresses[i].addressType,
                      static_cast<unsigned long long>(addresses[i].reportedAddress),
                      static_cast<unsigned long long>(addresses[i].addressPrecision));
        TW2_PortLog(line);
    }
    for (uint32_t i = 0; i < counts.vendorInfoCount; ++i) {
        vendors[i].description[sizeof(vendors[i].description) - 1] = '\0';
        std::snprintf(line, sizeof(line),
                      "[device-lost] fault vendor %u code %llu data %llu description \"%s\"", i,
                      static_cast<unsigned long long>(vendors[i].vendorFaultCode),
                      static_cast<unsigned long long>(vendors[i].vendorFaultData),
                      vendors[i].description);
        TW2_PortLog(line);
    }
}
// First-N VkResult logging per call site (index), and the latch itself.
// VK_TIMEOUT is logged as what it is and never latches: only -4 does.
void Tw2NoteVkResult(const char *call, VkResult res, VkDevice device, bool fault_enabled, unsigned index) {
    if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)
        return;
    if (res == VK_ERROR_DEVICE_LOST) {
        if (!g_tw2_device_lost.exchange(true, std::memory_order_acq_rel)) {
            char line[320];
            std::snprintf(line, sizeof(line),
                          "[device-lost] latch: %s returned VK_ERROR_DEVICE_LOST (-4); containment on: "
                          "no more submit/acquire/present/rebuild/retire, guest completions keep flowing",
                          call);
            TW2_PortLog(line);
            Tw2DumpBreadcrumbs();
            Tw2QueryDeviceFault(device, fault_enabled);
        }
        return;
    }
    static std::atomic<unsigned> said[8];
    if (index < 8 && said[index].fetch_add(1, std::memory_order_relaxed) < 8) {
        char line[256];
        std::snprintf(line, sizeof(line), "[vk-result] %s VkResult %d%s (first-N log)", call, int(res),
                      res == VK_TIMEOUT ? " VK_TIMEOUT (not device-lost; latch stays off)" : "");
        TW2_PortLog(line);
    }
}
bool Tw2ContainedDrop(const char *call, unsigned index) {
    if (!g_tw2_device_lost.load(std::memory_order_acquire))
        return false;
    static std::atomic<unsigned> said[8];
    if (index < 8 && said[index].fetch_add(1, std::memory_order_relaxed) < 4) {
        char line[200];
        std::snprintf(line, sizeof(line), "[device-lost] containment: %s dropped without touching the device",
                      call);
        TW2_PortLog(line);
    }
    return true;
}
}  // namespace
extern "C" bool Tw2VulkanDeviceLost() {
    return g_tw2_device_lost.load(std::memory_order_acquire);
}
extern "C" void Tw2VulkanNoteBreadcrumb(uint32_t slot, uint32_t frame_draws, uint32_t pieces,
                                        uint32_t textures_in_use) {
    g_tw2_crumb_slot.store(slot, std::memory_order_relaxed);
    g_tw2_crumb_frame_draws.store(frame_draws, std::memory_order_relaxed);
    g_tw2_crumb_pieces.store(pieces, std::memory_order_relaxed);
    g_tw2_crumb_textures.store(textures_in_use, std::memory_order_relaxed);
}

extern "C" void Tw2VulkanDrawCounters(uint64_t *out) {
    if (out == nullptr)
        return;
    out[0] = g_tw2_vk_draws.load(std::memory_order_relaxed);
    out[1] = g_tw2_vk_draw_vertices.load(std::memory_order_relaxed);
    out[2] = g_tw2_vk_draws_empty.load(std::memory_order_relaxed);
    out[3] = g_tw2_vk_draw_indexed.load(std::memory_order_relaxed);
    out[4] = g_tw2_vk_draw_indexed_indices.load(std::memory_order_relaxed);
    out[5] = g_tw2_vk_draw_indexed_empty.load(std::memory_order_relaxed);
}

#include <algorithm>
#include <cmath>
#include <climits>
#include <unordered_map>

#if defined(__SWITCH__)
extern "C" {
#   include <switch/display/native_window.h>
}
#endif

#if DLSS_ENABLED
#   include "render/plume_dlss.h"
#endif

#ifndef NDEBUG
#   define VULKAN_VALIDATION_LAYER_ENABLED
#   define VULKAN_OBJECT_NAMES_ENABLED
#endif

// TODO:
// - Fix resource pools.

namespace plume {

    // Android port (2026-12-06): implemented in plume_vulkan_tw2de_ext.cpp.
    VkPipelineCache EnsureVulkanPipelineCache(VulkanDevice *device);
    bool VulkanPipelineRobustnessOffRequested();
    // Backend constants.

    // Required buffer alignment for acceleration structures.
    static const uint64_t AccelerationStructureBufferAlignment = 256;

    // Required buffer alignment for shader binding table.
    static const uint64_t ShaderBindingTableAlignment = 256;

    // Controls the maximum amount of native queues the backend will create per queue family.
    // Command queues are created as virtual queues on top of the native queues provided by Vulkan,
    // so they're not under the limit set by the the device or the backend.
    static const uint32_t MaxQueuesPerFamilyCount = 4;

    // Required extensions.

    static const std::unordered_set<std::string> RequiredInstanceExtensions = {
        VK_KHR_SURFACE_EXTENSION_NAME,
#   ifdef VULKAN_OBJECT_NAMES_ENABLED
        VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
#   endif
#   if defined(_WIN32)
        VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
#   elif defined(__ANDROID__)
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME,
#   elif defined(__SWITCH__)
        VK_NN_VI_SURFACE_EXTENSION_NAME,
#   elif defined(__linux__)
#   if !defined(PLUME_SDL_VULKAN_ENABLED)
        VK_KHR_XLIB_SURFACE_EXTENSION_NAME,
#   endif
#   elif defined(__APPLE__)
        VK_EXT_METAL_SURFACE_EXTENSION_NAME,
#   endif
    };

    static const std::unordered_set<std::string> OptionalInstanceExtensions = {
#   if defined(__APPLE__)
        // Tells the system Vulkan loader to enumerate portability drivers, if supported.
        VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,
#   endif
    };
    
    static const std::unordered_set<std::string> RequiredDeviceExtensions = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
    };
    
    static const std::unordered_set<std::string> OptionalDeviceExtensions = {
        VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
        VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME,
        VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
        VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
        VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME,
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
        VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
        VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME,
        VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME,
        VK_KHR_PRESENT_ID_EXTENSION_NAME,
        VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
        VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME,
        "VK_EXT_device_fault",  // 599: fault report after device loss (string: no header dependency)
        // Vulkan spec requires this to be enabled if supported by the driver.
        VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME,
    };

    // Common functions.

    static uint32_t roundUp(uint32_t value, uint32_t powerOf2Alignment) {
        return (value + powerOf2Alignment - 1) & ~(powerOf2Alignment - 1);
    }

    static uint64_t roundUp(uint64_t value, uint64_t powerOf2Alignment) {
        return (value + powerOf2Alignment - 1) & ~(powerOf2Alignment - 1);
    }

    VkFormat toVk(RenderFormat format) {
        switch (format) {
        case RenderFormat::UNKNOWN:
            return VK_FORMAT_UNDEFINED;
        case RenderFormat::R32G32B32A32_TYPELESS:
            return VK_FORMAT_R32G32B32A32_SFLOAT;
        case RenderFormat::R32G32B32A32_FLOAT:
            return VK_FORMAT_R32G32B32A32_SFLOAT;
        case RenderFormat::R32G32B32A32_UINT:
            return VK_FORMAT_R32G32B32A32_UINT;
        case RenderFormat::R32G32B32A32_SINT:
            return VK_FORMAT_R32G32B32A32_SINT;
        case RenderFormat::R32G32B32_TYPELESS:
            return VK_FORMAT_R32G32B32_SFLOAT;
        case RenderFormat::R32G32B32_FLOAT:
            return VK_FORMAT_R32G32B32_SFLOAT;
        case RenderFormat::R32G32B32_UINT:
            return VK_FORMAT_R32G32B32_UINT;
        case RenderFormat::R32G32B32_SINT:
            return VK_FORMAT_R32G32B32_SINT;
        case RenderFormat::R16G16B16A16_TYPELESS:
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        case RenderFormat::R16G16B16A16_FLOAT:
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        case RenderFormat::R16G16B16A16_UNORM:
            return VK_FORMAT_R16G16B16A16_UNORM;
        case RenderFormat::R16G16B16A16_UINT:
            return VK_FORMAT_R16G16B16A16_UINT;
        case RenderFormat::R16G16B16A16_SNORM:
            return VK_FORMAT_R16G16B16A16_SNORM;
        case RenderFormat::R16G16B16A16_SINT:
            return VK_FORMAT_R16G16B16A16_SINT;
        case RenderFormat::R32G32_TYPELESS:
            return VK_FORMAT_R32G32_SFLOAT;
        case RenderFormat::R32G32_FLOAT:
            return VK_FORMAT_R32G32_SFLOAT;
        case RenderFormat::R8G8B8A8_TYPELESS:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case RenderFormat::R8G8B8A8_UNORM:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case RenderFormat::R8G8B8A8_UINT:
            return VK_FORMAT_R8G8B8A8_UINT;
        case RenderFormat::R8G8B8A8_SNORM:
            return VK_FORMAT_R8G8B8A8_SNORM;
        case RenderFormat::R8G8B8A8_SINT:
            return VK_FORMAT_R8G8B8A8_SINT;
        case RenderFormat::B8G8R8A8_UNORM:
            return VK_FORMAT_B8G8R8A8_UNORM;
        case RenderFormat::R16G16_TYPELESS:
            return VK_FORMAT_R16G16_SFLOAT;
        case RenderFormat::R16G16_FLOAT:
            return VK_FORMAT_R16G16_SFLOAT;
        case RenderFormat::R16G16_UNORM:
            return VK_FORMAT_R16G16_UNORM;
        case RenderFormat::R16G16_UINT:
            return VK_FORMAT_R16G16_UINT;
        case RenderFormat::R16G16_SNORM:
            return VK_FORMAT_R16G16_SNORM;
        case RenderFormat::R16G16_SINT:
            return VK_FORMAT_R16G16_SINT;
        case RenderFormat::R32_TYPELESS:
            return VK_FORMAT_R32_SFLOAT;
        case RenderFormat::D32_FLOAT:
            return VK_FORMAT_D32_SFLOAT;
        case RenderFormat::D32_FLOAT_S8_UINT:
            return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case RenderFormat::R32_FLOAT:
            return VK_FORMAT_R32_SFLOAT;
        case RenderFormat::R32_UINT:
            return VK_FORMAT_R32_UINT;
        case RenderFormat::R32_SINT:
            return VK_FORMAT_R32_SINT;
        case RenderFormat::R8G8_TYPELESS:
            return VK_FORMAT_R8G8_UNORM;
        case RenderFormat::R8G8_UNORM:
            return VK_FORMAT_R8G8_UNORM;
        case RenderFormat::R8G8_UINT:
            return VK_FORMAT_R8G8_UINT;
        case RenderFormat::R8G8_SNORM:
            return VK_FORMAT_R8G8_SNORM;
        case RenderFormat::R8G8_SINT:
            return VK_FORMAT_R8G8_SINT;
        case RenderFormat::R16_TYPELESS:
            return VK_FORMAT_R16_SFLOAT;
        case RenderFormat::R16_FLOAT:
            return VK_FORMAT_R16_SFLOAT;
        case RenderFormat::D16_UNORM:
            return VK_FORMAT_D16_UNORM;
        case RenderFormat::R16_UNORM:
            return VK_FORMAT_R16_UNORM;
        case RenderFormat::R16_UINT:
            return VK_FORMAT_R16_UINT;
        case RenderFormat::R16_SNORM:
            return VK_FORMAT_R16_SNORM;
        case RenderFormat::R16_SINT:
            return VK_FORMAT_R16_SINT;
        case RenderFormat::R8_TYPELESS:
            return VK_FORMAT_R8_UNORM;
        case RenderFormat::R8_UNORM:
            return VK_FORMAT_R8_UNORM;
        case RenderFormat::R8_UINT:
            return VK_FORMAT_R8_UINT;
        case RenderFormat::R8_SNORM:
            return VK_FORMAT_R8_SNORM;
        case RenderFormat::R8_SINT:
            return VK_FORMAT_R8_SINT;
        case RenderFormat::BC1_TYPELESS:
            return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case RenderFormat::BC1_UNORM:
            return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case RenderFormat::BC1_UNORM_SRGB:
            return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case RenderFormat::BC2_TYPELESS:
            return VK_FORMAT_BC2_UNORM_BLOCK;
        case RenderFormat::BC2_UNORM:
            return VK_FORMAT_BC2_UNORM_BLOCK;
        case RenderFormat::BC2_UNORM_SRGB:
            return VK_FORMAT_BC2_SRGB_BLOCK;
        case RenderFormat::BC3_TYPELESS:
            return VK_FORMAT_BC3_UNORM_BLOCK;
        case RenderFormat::BC3_UNORM:
            return VK_FORMAT_BC3_UNORM_BLOCK;
        case RenderFormat::BC3_UNORM_SRGB:
            return VK_FORMAT_BC3_SRGB_BLOCK;
        case RenderFormat::BC4_TYPELESS:
            return VK_FORMAT_BC4_UNORM_BLOCK;
        case RenderFormat::BC4_UNORM:
            return VK_FORMAT_BC4_UNORM_BLOCK;
        case RenderFormat::BC4_SNORM:
            return VK_FORMAT_BC4_SNORM_BLOCK;
        case RenderFormat::BC5_TYPELESS:
            return VK_FORMAT_BC5_UNORM_BLOCK;
        case RenderFormat::BC5_UNORM:
            return VK_FORMAT_BC5_UNORM_BLOCK;
        case RenderFormat::BC5_SNORM:
            return VK_FORMAT_BC5_SNORM_BLOCK;
        case RenderFormat::BC6H_TYPELESS:
            return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case RenderFormat::BC6H_UF16:
            return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case RenderFormat::BC6H_SF16:
            return VK_FORMAT_BC6H_SFLOAT_BLOCK;
        case RenderFormat::BC7_TYPELESS:
            return VK_FORMAT_BC7_UNORM_BLOCK;
        case RenderFormat::BC7_UNORM:
            return VK_FORMAT_BC7_UNORM_BLOCK;
        case RenderFormat::BC7_UNORM_SRGB:
            return VK_FORMAT_BC7_SRGB_BLOCK;
        default:
            assert(false && "Unknown format.");
            return VK_FORMAT_UNDEFINED;
        }
    }

    static VkImageType toImageType(RenderTextureDimension dimension) {
        switch (dimension) {
        case RenderTextureDimension::TEXTURE_1D:
            return VK_IMAGE_TYPE_1D;
        case RenderTextureDimension::TEXTURE_2D:
            return VK_IMAGE_TYPE_2D;
        case RenderTextureDimension::TEXTURE_3D:
            return VK_IMAGE_TYPE_3D;
        default:
            assert(false && "Unknown resource dimension.");
            return VK_IMAGE_TYPE_MAX_ENUM;
        }
    }

    static VkImageViewType toImageViewType(RenderTextureViewDimension dimension, uint16_t arraySize) {
        switch (dimension) {
        case RenderTextureViewDimension::TEXTURE_1D:
            return arraySize > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
        case RenderTextureViewDimension::TEXTURE_2D:
            return arraySize > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        case RenderTextureViewDimension::TEXTURE_3D:
            return VK_IMAGE_VIEW_TYPE_3D;
        case RenderTextureViewDimension::TEXTURE_CUBE:
            return arraySize > 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
        default:
            assert(false && "Unknown resource dimension.");
            return VK_IMAGE_VIEW_TYPE_MAX_ENUM;
        }
    }

    static VkImageTiling toVk(RenderTextureArrangement arrangement) {
        switch (arrangement) {
        case RenderTextureArrangement::UNKNOWN:
            return VkImageTiling::VK_IMAGE_TILING_OPTIMAL;
        case RenderTextureArrangement::ROW_MAJOR:
            return VkImageTiling::VK_IMAGE_TILING_LINEAR;
        default:
            assert(false && "Unknown texture arrangement.");
            return VkImageTiling::VK_IMAGE_TILING_MAX_ENUM;
        }
    }

    static VkVertexInputRate toVk(RenderInputSlotClassification classification) {
        switch (classification) {
        case RenderInputSlotClassification::PER_VERTEX_DATA:
            return VK_VERTEX_INPUT_RATE_VERTEX;
        case RenderInputSlotClassification::PER_INSTANCE_DATA:
            return VK_VERTEX_INPUT_RATE_INSTANCE;
        default:
            assert(false && "Unknown input slot classification.");
            return VK_VERTEX_INPUT_RATE_MAX_ENUM;
        }
    }

    static VkCullModeFlags toVk(RenderCullMode cullMode) {
        switch (cullMode) {
        case RenderCullMode::NONE:
            return VK_CULL_MODE_NONE;
        case RenderCullMode::FRONT:
            return VK_CULL_MODE_FRONT_BIT;
        case RenderCullMode::BACK:
            return VK_CULL_MODE_BACK_BIT;
        default:
            assert(false && "Unknown cull mode.");
            return VK_CULL_MODE_FLAG_BITS_MAX_ENUM;
        }
    }

    static VkFrontFace toVk(RenderFrontFace frontFace) {
        switch (frontFace) {
        case RenderFrontFace::CLOCKWISE:
            return VK_FRONT_FACE_CLOCKWISE;
        case RenderFrontFace::COUNTER_CLOCKWISE:
            return VK_FRONT_FACE_COUNTER_CLOCKWISE;
        default:
            assert(false && "Unknown front face.");
            return VK_FRONT_FACE_CLOCKWISE;
        }
    }

    static VkPrimitiveTopology toVk(RenderPrimitiveTopology topology) {
        switch (topology) {
        case RenderPrimitiveTopology::POINT_LIST:
            return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case RenderPrimitiveTopology::LINE_LIST:
            return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case RenderPrimitiveTopology::LINE_STRIP:
            return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case RenderPrimitiveTopology::TRIANGLE_LIST:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; 
        case RenderPrimitiveTopology::TRIANGLE_STRIP:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;  
        case RenderPrimitiveTopology::TRIANGLE_FAN:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        default:
            assert(false && "Unknown primitive topology type.");
            return VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
        }
    }

    static VkBlendFactor toVk(RenderBlend blend) {
        switch (blend) {
        case RenderBlend::ZERO:
            return VK_BLEND_FACTOR_ZERO;
        case RenderBlend::ONE:
            return VK_BLEND_FACTOR_ONE;
        case RenderBlend::SRC_COLOR:
            return VK_BLEND_FACTOR_SRC_COLOR;
        case RenderBlend::INV_SRC_COLOR:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case RenderBlend::SRC_ALPHA:
            return VK_BLEND_FACTOR_SRC_ALPHA;
        case RenderBlend::INV_SRC_ALPHA:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case RenderBlend::DEST_ALPHA:
            return VK_BLEND_FACTOR_DST_ALPHA;
        case RenderBlend::INV_DEST_ALPHA:
            return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case RenderBlend::DEST_COLOR:
            return VK_BLEND_FACTOR_DST_COLOR;
        case RenderBlend::INV_DEST_COLOR:
            return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case RenderBlend::SRC_ALPHA_SAT:
            return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case RenderBlend::BLEND_FACTOR:
            return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case RenderBlend::INV_BLEND_FACTOR:
            return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case RenderBlend::SRC1_COLOR:
            return VK_BLEND_FACTOR_SRC1_COLOR;
        case RenderBlend::INV_SRC1_COLOR:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
        case RenderBlend::SRC1_ALPHA:
            return VK_BLEND_FACTOR_SRC1_ALPHA;
        case RenderBlend::INV_SRC1_ALPHA:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        default:
            assert(false && "Unknown blend factor.");
            return VK_BLEND_FACTOR_MAX_ENUM;
        }
    }

    static VkBlendOp toVk(RenderBlendOperation operation) {
        switch (operation) {
        case RenderBlendOperation::ADD:
            return VK_BLEND_OP_ADD;
        case RenderBlendOperation::SUBTRACT:
            return VK_BLEND_OP_SUBTRACT;
        case RenderBlendOperation::REV_SUBTRACT:
            return VK_BLEND_OP_REVERSE_SUBTRACT;
        case RenderBlendOperation::MIN:
            return VK_BLEND_OP_MIN;
        case RenderBlendOperation::MAX:
            return VK_BLEND_OP_MAX;
        default:
            assert(false && "Unknown blend operation.");
            return VK_BLEND_OP_MAX_ENUM;
        }
    }

    static VkLogicOp toVk(RenderLogicOperation operation) {
        switch (operation) {
        case RenderLogicOperation::CLEAR:
            return VK_LOGIC_OP_CLEAR;
        case RenderLogicOperation::SET:
            return VK_LOGIC_OP_SET;
        case RenderLogicOperation::COPY:
            return VK_LOGIC_OP_COPY;
        case RenderLogicOperation::COPY_INVERTED:
            return VK_LOGIC_OP_COPY_INVERTED;
        case RenderLogicOperation::NOOP:
            return VK_LOGIC_OP_NO_OP;
        case RenderLogicOperation::INVERT:
            return VK_LOGIC_OP_INVERT;
        case RenderLogicOperation::AND:
            return VK_LOGIC_OP_AND;
        case RenderLogicOperation::NAND:
            return VK_LOGIC_OP_NAND;
        case RenderLogicOperation::OR:
            return VK_LOGIC_OP_OR;
        case RenderLogicOperation::NOR:
            return VK_LOGIC_OP_NOR;
        case RenderLogicOperation::XOR:
            return VK_LOGIC_OP_XOR;
        case RenderLogicOperation::EQUIV:
            return VK_LOGIC_OP_EQUIVALENT;
        case RenderLogicOperation::AND_REVERSE:
            return VK_LOGIC_OP_AND_REVERSE;
        case RenderLogicOperation::AND_INVERTED:
            return VK_LOGIC_OP_AND_INVERTED;
        case RenderLogicOperation::OR_REVERSE:
            return VK_LOGIC_OP_OR_REVERSE;
        case RenderLogicOperation::OR_INVERTED:
            return VK_LOGIC_OP_OR_INVERTED;
        default:
            assert(false && "Unknown logic operation.");
            return VK_LOGIC_OP_MAX_ENUM;
        }
    }

    static VkCompareOp toVk(RenderComparisonFunction function) {
        switch (function) {
        case RenderComparisonFunction::NEVER:
            return VK_COMPARE_OP_NEVER;
        case RenderComparisonFunction::LESS:
            return VK_COMPARE_OP_LESS;
        case RenderComparisonFunction::EQUAL:
            return VK_COMPARE_OP_EQUAL;
        case RenderComparisonFunction::LESS_EQUAL:
            return VK_COMPARE_OP_LESS_OR_EQUAL;
        case RenderComparisonFunction::GREATER:
            return VK_COMPARE_OP_GREATER;
        case RenderComparisonFunction::NOT_EQUAL:
            return VK_COMPARE_OP_NOT_EQUAL;
        case RenderComparisonFunction::GREATER_EQUAL:
            return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case RenderComparisonFunction::ALWAYS:
            return VK_COMPARE_OP_ALWAYS;
        default:
            assert(false && "Unknown comparison function.");
            return VK_COMPARE_OP_MAX_ENUM;
        }
    }

    static VkStencilOp toVk(RenderStencilOp operation) {
        switch (operation) {
        case RenderStencilOp::KEEP:
            return VK_STENCIL_OP_KEEP;
        case RenderStencilOp::ZERO:
            return VK_STENCIL_OP_ZERO;
        case RenderStencilOp::REPLACE:
            return VK_STENCIL_OP_REPLACE;
        case RenderStencilOp::INCREMENT_AND_CLAMP:
            return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case RenderStencilOp::DECREMENT_AND_CLAMP:
            return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case RenderStencilOp::INVERT:
            return VK_STENCIL_OP_INVERT;
        case RenderStencilOp::INCREMENT_AND_WRAP:
            return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case RenderStencilOp::DECREMENT_AND_WRAP:
            return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default:
            assert(false && "Unknown stencil operation.");
            return VK_STENCIL_OP_MAX_ENUM;
        }
    }

    static VkDescriptorType toVk(RenderDescriptorRangeType type) {
        switch (type) {
        case RenderDescriptorRangeType::CONSTANT_BUFFER:
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case RenderDescriptorRangeType::FORMATTED_BUFFER:
            return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        case RenderDescriptorRangeType::READ_WRITE_FORMATTED_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        case RenderDescriptorRangeType::TEXTURE:
            return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case RenderDescriptorRangeType::READ_WRITE_TEXTURE:
            return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case RenderDescriptorRangeType::SAMPLER:
            return VK_DESCRIPTOR_TYPE_SAMPLER;
        case RenderDescriptorRangeType::STRUCTURED_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case RenderDescriptorRangeType::READ_WRITE_STRUCTURED_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case RenderDescriptorRangeType::BYTE_ADDRESS_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case RenderDescriptorRangeType::READ_WRITE_BYTE_ADDRESS_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case RenderDescriptorRangeType::ACCELERATION_STRUCTURE:
            return VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        // tw2de (2026-12-16): the upload ring's constant sets (render/upload_ring.cpp:108) and the draw layout's
        // sets 5-7 (render/pipeline.cpp:1375) are CONSTANT_BUFFER_DYNAMIC. Without this case the switch fell to
        // the default and returned VK_DESCRIPTOR_TYPE_MAX_ENUM (0x7FFFFFFF), which went into the layout binding and
        // then, because setDescriptor copies the binding's type, into the write: Turnip accepts any descriptorType
        // at layout creation and indexes it in tu_update_descriptor_sets<chip 6> (tu_descriptor_set.cc), which is
        // exactly where this build faulted (vaddr 0xA732F4, fault address 0x18).
        case RenderDescriptorRangeType::CONSTANT_BUFFER_DYNAMIC:
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        default:
            assert(false && "Unknown descriptor range type.");
            return VK_DESCRIPTOR_TYPE_MAX_ENUM;
        }
    }

    static VkFilter toVk(RenderFilter filter) {
        switch (filter) {
        case RenderFilter::NEAREST:
            return VK_FILTER_NEAREST;
        case RenderFilter::LINEAR:
            return VK_FILTER_LINEAR;
        default:
            assert(false && "Unknown filter.");
            return VK_FILTER_MAX_ENUM;
        }
    }

    static VkSamplerMipmapMode toVk(RenderMipmapMode mode) {
        switch (mode) {
        case RenderMipmapMode::NEAREST:
            return VK_SAMPLER_MIPMAP_MODE_NEAREST;
        case RenderMipmapMode::LINEAR:
            return VK_SAMPLER_MIPMAP_MODE_LINEAR;
        default:
            assert(false && "Unknown mipmap mode.");
            return VK_SAMPLER_MIPMAP_MODE_MAX_ENUM;
        }
    }

    static VkSamplerAddressMode toVk(RenderTextureAddressMode mode, bool samplerMirrorClampToEdgeSupported) {
        switch (mode) {
        case RenderTextureAddressMode::WRAP:
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case RenderTextureAddressMode::MIRROR:
            return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case RenderTextureAddressMode::CLAMP:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case RenderTextureAddressMode::BORDER:
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case RenderTextureAddressMode::MIRROR_ONCE:
            assert(samplerMirrorClampToEdgeSupported && "MIRROR_ONCE is not supported when samplerMirrorClampToEdge is not supported.");
            return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
        default:
            assert(false && "Unknown texture address mode.");
            return VK_SAMPLER_ADDRESS_MODE_MAX_ENUM;
        }
    }

    static VkBorderColor toVk(RenderBorderColor color) {
        switch (color) {
        case RenderBorderColor::TRANSPARENT_BLACK:
            return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        case RenderBorderColor::OPAQUE_BLACK:
            return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        case RenderBorderColor::OPAQUE_WHITE:
            return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        default:
            assert(false && "Unknown border color.");
            return VK_BORDER_COLOR_MAX_ENUM;
        }
    }

    static VkAccelerationStructureTypeKHR toVk(RenderAccelerationStructureType type) {
        switch (type) {
        case RenderAccelerationStructureType::TOP_LEVEL:
            return VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        case RenderAccelerationStructureType::BOTTOM_LEVEL:
            return VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        default:
            assert(false && "Unknown acceleration structure type.");
            return VK_ACCELERATION_STRUCTURE_TYPE_MAX_ENUM_KHR;
        }
    }
    
    static VkPipelineStageFlags toStageFlags(RenderBarrierStages stages, bool geometrySupported, bool rtSupported) {
        VkPipelineStageFlags flags = 0;

        if (stages & RenderBarrierStage::GRAPHICS) {
            flags |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
            flags |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
            flags |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
            flags |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            flags |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
            flags |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            flags |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

            if (geometrySupported) {
                flags |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
            }
        }

        if (stages & RenderBarrierStage::COMPUTE) {
            flags |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;

            if (rtSupported) {
                flags |= VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
                flags |= VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
            }
        }

        if (stages & RenderBarrierStage::COPY) {
            flags |= VK_PIPELINE_STAGE_TRANSFER_BIT;
            flags |= VK_PIPELINE_STAGE_HOST_BIT;
        }

        return flags;
    }

    static VkShaderStageFlagBits toStage(RenderRaytracingPipelineLibrarySymbolType type) {
        switch (type) {
        case RenderRaytracingPipelineLibrarySymbolType::RAYGEN:
            return VK_SHADER_STAGE_RAYGEN_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::MISS:
            return VK_SHADER_STAGE_MISS_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::CLOSEST_HIT:
            return VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::ANY_HIT:
            return VK_SHADER_STAGE_ANY_HIT_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::INTERSECTION:
            return VK_SHADER_STAGE_INTERSECTION_BIT_KHR;
        case RenderRaytracingPipelineLibrarySymbolType::CALLABLE:
            return VK_SHADER_STAGE_CALLABLE_BIT_KHR;
        default:
            assert(false && "Unknown raytracing pipeline library symbol type.");
            return VkShaderStageFlagBits(0);
        }
    }

    static uint32_t toFamilyIndex(RenderCommandListType type) {
        switch (type) {
        case RenderCommandListType::DIRECT:
            return 0;
        case RenderCommandListType::COMPUTE:
            return 1;
        case RenderCommandListType::COPY:
            return 2;
        default:
            assert(false && "Unknown command list type.");
            return 0;
        }
    }

    static VkIndexType toIndexType(RenderFormat format) {
        switch (format) {
        case RenderFormat::R8_UINT:
            return VK_INDEX_TYPE_UINT8_EXT;
        case RenderFormat::R16_UINT:
            return VK_INDEX_TYPE_UINT16;
        case RenderFormat::R32_UINT:
            return VK_INDEX_TYPE_UINT32;
        default:
            assert(false && "Format is not supported as an index type.");
            return VK_INDEX_TYPE_MAX_ENUM;
        }
    }

    static VkBuildAccelerationStructureFlagsKHR toRTASBuildFlags(bool preferFastBuild, bool preferFastTrace) {
        VkBuildAccelerationStructureFlagsKHR flags = 0;
        flags |= preferFastBuild ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR : 0;
        flags |= preferFastTrace ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR : 0;
        return flags;
    }
    
    static VkImageLayout toImageLayout(RenderTextureLayout layout) {
        switch (layout) {
        case RenderTextureLayout::UNKNOWN:
            return VK_IMAGE_LAYOUT_UNDEFINED;
        case RenderTextureLayout::GENERAL:
            return VK_IMAGE_LAYOUT_GENERAL;
        case RenderTextureLayout::SHADER_READ:
            return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        case RenderTextureLayout::COLOR_WRITE:
            return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        case RenderTextureLayout::DEPTH_WRITE:
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        case RenderTextureLayout::DEPTH_READ:
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        case RenderTextureLayout::COPY_SOURCE:
            return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        case RenderTextureLayout::COPY_DEST:
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        case RenderTextureLayout::RESOLVE_SOURCE:
            return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        case RenderTextureLayout::RESOLVE_DEST:
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        case RenderTextureLayout::PRESENT:
            return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        default:
            assert(false && "Unknown texture layout.");
            return VK_IMAGE_LAYOUT_UNDEFINED;
        }
    }

    static VkImageAspectFlags toViewAspectFlags(const RenderTextureFlags flags) {
        return (flags & RenderTextureFlag::DEPTH_TARGET) != 0 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    }

    static VkImageAspectFlags toAspectFlags(const RenderFormat format, const RenderTextureFlags flags) {
        VkImageAspectFlags aspect = toViewAspectFlags(flags);
        if ((flags & RenderTextureFlag::DEPTH_TARGET) != 0 && RenderFormatIsStencil(format)) {
            aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }
        return aspect;
    }

    static VkComponentSwizzle toVk(RenderSwizzle swizzle) {
        switch (swizzle) {
        case RenderSwizzle::IDENTITY:
            return VK_COMPONENT_SWIZZLE_IDENTITY;
        case RenderSwizzle::ZERO:
            return VK_COMPONENT_SWIZZLE_ZERO;
        case RenderSwizzle::ONE:
            return VK_COMPONENT_SWIZZLE_ONE;
        case RenderSwizzle::R:
            return VK_COMPONENT_SWIZZLE_R;
        case RenderSwizzle::G:
            return VK_COMPONENT_SWIZZLE_G;
        case RenderSwizzle::B:
            return VK_COMPONENT_SWIZZLE_B;
        case RenderSwizzle::A:
            return VK_COMPONENT_SWIZZLE_A;
        default:
            assert(false && "Unknown swizzle type.");
            return VK_COMPONENT_SWIZZLE_IDENTITY;
        }
    }

    static RenderDeviceType toDeviceType(VkPhysicalDeviceType type) {
        switch (type) {
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
            return RenderDeviceType::INTEGRATED;
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
            return RenderDeviceType::DISCRETE;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
            return RenderDeviceType::VIRTUAL;
        case VK_PHYSICAL_DEVICE_TYPE_CPU:
            return RenderDeviceType::CPU;
        default:
            return RenderDeviceType::UNKNOWN;
        }
    }

    static void setObjectName(VkDevice device, VkObjectType objectType, uint64_t object, const std::string &name) {
#   ifdef VULKAN_OBJECT_NAMES_ENABLED
        VkDebugUtilsObjectNameInfoEXT nameInfo = {};
        nameInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
        nameInfo.objectType = objectType;
        nameInfo.objectHandle = object;
        nameInfo.pObjectName = name.c_str();
        VkResult res = vkSetDebugUtilsObjectNameEXT(device, &nameInfo);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkSetDebugUtilsObjectNameEXT failed with error code 0x%X.\n", res);
            return;
        }
#   endif
    }

    static void fillSpecInfo(const RenderSpecConstant *specConstants, uint32_t specConstantsCount,
        VkSpecializationInfo &specInfo, VkSpecializationMapEntry *specEntries, uint32_t *specData)
    {
        for (uint32_t i = 0; i < specConstantsCount; i++) {
            VkSpecializationMapEntry &entry = specEntries[i];
            entry.constantID = specConstants[i].index;
            entry.offset = i * sizeof(uint32_t);
            entry.size = sizeof(uint32_t);
            specData[i] = specConstants[i].value;
        }

        specInfo.mapEntryCount = specConstantsCount;
        specInfo.pMapEntries = specEntries;
        specInfo.dataSize = specConstantsCount * sizeof(uint32_t);
        specInfo.pData = specData;
    }

    // Underlying implementation for popcount
    // https://stackoverflow.com/questions/109023/how-to-count-the-number-of-set-bits-in-a-32-bit-integer
    static int numberOfSetBits(uint32_t i) {
        i = i - ((i >> 1) & 0x55555555);
        i = (i & 0x33333333) + ((i >> 2) & 0x33333333);
        return (((i + (i >> 4)) & 0x0F0F0F0F) * 0x01010101) >> 24;
    }

    // VulkanBuffer

    VulkanBuffer::VulkanBuffer(VulkanDevice *device, VulkanPool *pool, const RenderBufferDesc &desc) {
        assert(device != nullptr);

        this->device = device;
        this->pool = pool;
        this->desc = desc;

        const RenderBufferFlags storageFormattedMask = (RenderBufferFlag::STORAGE | RenderBufferFlag::FORMATTED);
        VkBufferCreateInfo bufferInfo = {};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = desc.size;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::VERTEX) ? VK_BUFFER_USAGE_VERTEX_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::INDEX) ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::STORAGE) ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::CONSTANT) ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::FORMATTED) ? VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT : 0;
        bufferInfo.usage |= ((desc.flags & storageFormattedMask) == storageFormattedMask) ? VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE) ? VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_SCRATCH) ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT) ? VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR : 0;
        bufferInfo.usage |= (desc.flags & RenderBufferFlag::SHADER_BINDING_TABLE) ? VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR : 0;
        
        // tw2de (2026-12-24, renut-repro run 29): DEVICE_ADDRESSABLE itself belongs in
        // this mask. getDeviceAddress() asserts the flag, but creation ignored it, so a
        // buffer flagged only DEVICE_ADDRESSABLE (no CONSTANT/AS/SBT) was created without
        // VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT and querying its address was invalid
        // (VUID-VkBufferDeviceAddressInfo-buffer-02601).
        const uint32_t deviceAddressMask = RenderBufferFlag::DEVICE_ADDRESSABLE | RenderBufferFlag::CONSTANT | RenderBufferFlag::ACCELERATION_STRUCTURE | RenderBufferFlag::ACCELERATION_STRUCTURE_SCRATCH | RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT | RenderBufferFlag::SHADER_BINDING_TABLE;
        const bool useDeviceAddress = device->capabilities.bufferDeviceAddress && (desc.flags & deviceAddressMask);
        bufferInfo.usage |= useDeviceAddress ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0;
        
        VmaAllocationCreateInfo createInfo = {};
        /* TODO: Debug pools.
        createInfo.pool = (pool != nullptr) ? pool->vk : VK_NULL_HANDLE;
        */
        createInfo.usage = VMA_MEMORY_USAGE_AUTO;

        switch (desc.heapType) {
        case RenderHeapType::DEFAULT:
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            createInfo.preferredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            break;
        case RenderHeapType::UPLOAD:
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            createInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            break;
        case RenderHeapType::READBACK:
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            createInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
            break;
        case RenderHeapType::GPU_UPLOAD:
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            createInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            createInfo.requiredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
            break;
        default:
            assert(false && "Unknown heap type.");
            break;
        }

        if (desc.committed) {
            createInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        }

        VkDeviceSize minAlignment = 0;

        // The specification imposes an alignment requirement for SBTs.
        if (desc.flags & RenderBufferFlag::SHADER_BINDING_TABLE) {
            minAlignment = device->rtPipelineProperties.shaderGroupBaseAlignment;
        }

        VkResult res;
        if (minAlignment > 0) {
            res = vmaCreateBufferWithAlignment(device->allocator, &bufferInfo, &createInfo, minAlignment, &vk, &allocation, &allocationInfo);
        }
        else {
            res = vmaCreateBuffer(device->allocator, &bufferInfo, &createInfo, &vk, &allocation, &allocationInfo);
        }

        if (res != VK_SUCCESS) {
            fprintf(stderr, "vmaCreateBuffer failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanBuffer::~VulkanBuffer() {
        if (vk != VK_NULL_HANDLE) {
            vmaDestroyBuffer(device->allocator, vk, allocation);
        }
    }

    void *VulkanBuffer::map(uint32_t subresource, const RenderRange *readRange) {
        void *data = nullptr;
        VkResult res = vmaMapMemory(device->allocator, allocation, &data);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vmaMapMemory failed with error code 0x%X.\n", res);
            return nullptr;
        }

        return data;
    }

    void VulkanBuffer::unmap(uint32_t subresource, const RenderRange *writtenRange) {
        vmaUnmapMemory(device->allocator, allocation);
    }

    std::unique_ptr<RenderBufferFormattedView> VulkanBuffer::createBufferFormattedView(RenderFormat format) {
        return std::make_unique<VulkanBufferFormattedView>(this, format);
    }

    void VulkanBuffer::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_BUFFER, uint64_t(vk), name);
    }

    // tw2de (2026-12-07): a Vulkan 1.1 device that supports VK_KHR_buffer_device_address
    // has no core vkGetBufferDeviceAddress. The loader answers null for the 1.2 name,
    // volk leaves the pointer null, and calling it jumps to address zero - which is the
    // crash at "frame objects: upload ring init". Use whichever of the three the loader
    // actually gave us, and answer 0 instead of faulting when it gave us none.
    static uint64_t ResolveBufferDeviceAddress(VulkanDevice *device, VkBuffer buffer) {
        VkBufferDeviceAddressInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        info.pNext = nullptr;
        info.buffer = buffer;
        if (vkGetBufferDeviceAddress != nullptr) {
            return vkGetBufferDeviceAddress(device->vk, &info);
        }
        if (vkGetBufferDeviceAddressKHR != nullptr) {
            return vkGetBufferDeviceAddressKHR(device->vk, &info);
        }
        if (vkGetBufferDeviceAddressEXT != nullptr) {
            return vkGetBufferDeviceAddressEXT(device->vk, &info);
        }
        return 0;
    }

    uint64_t VulkanBuffer::getDeviceAddress() const {
        assert((desc.flags & RenderBufferFlag::DEVICE_ADDRESSABLE) != 0 && "Buffer must have been created with GPU_ADDRESSABLE flag.");
        return ResolveBufferDeviceAddress(device, vk);
    }

    // VulkanBufferFormattedView

    VulkanBufferFormattedView::VulkanBufferFormattedView(VulkanBuffer *buffer, RenderFormat format) {
        assert(buffer != nullptr);
        assert((buffer->desc.flags & RenderBufferFlag::FORMATTED) && "Buffer must allow formatted views.");

        this->buffer = buffer;

        VkBufferViewCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
        createInfo.buffer = buffer->vk;
        createInfo.format = toVk(format);
        createInfo.offset = 0;
        createInfo.range = buffer->desc.size;

        VkResult res = vkCreateBufferView(buffer->device->vk, &createInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateBufferView failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanBufferFormattedView::~VulkanBufferFormattedView() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyBufferView(buffer->device->vk, vk, nullptr);
        }
    }

    // VulkanTexture

    VulkanTexture::VulkanTexture(VulkanDevice *device, VulkanPool *pool, const RenderTextureDesc &desc) {
        assert(device != nullptr);

        this->device = device;
        this->pool = pool;
        this->desc = desc;
        this->ownership = true;

        VkImageCreateInfo imageInfo = {};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = toImageType(desc.dimension);
        imageInfo.format = toVk(desc.format);
        imageInfo.extent.width = uint32_t(desc.width);
        imageInfo.extent.height = desc.height;
        imageInfo.extent.depth = desc.depth;
        imageInfo.mipLevels = desc.mipLevels;
        imageInfo.arrayLayers = desc.arraySize;
        imageInfo.samples = VkSampleCountFlagBits(desc.multisampling.sampleCount);
        imageInfo.tiling = toVk(desc.textureArrangement);
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imageInfo.usage |= (desc.flags & RenderTextureFlag::RENDER_TARGET) ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0;
        imageInfo.usage |= (desc.flags & RenderTextureFlag::DEPTH_TARGET) ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : 0;
        imageInfo.usage |= (desc.flags & RenderTextureFlag::STORAGE) ? VK_IMAGE_USAGE_STORAGE_BIT : 0;

        if (desc.multisampling.sampleLocationsEnabled && (desc.flags & RenderTextureFlag::DEPTH_TARGET)) {
            imageInfo.flags |= VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
        }

        if (desc.flags & RenderTextureFlag::CUBE) {
            imageInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        }

        imageFormat = imageInfo.format;
        fillSubresourceRange();

        VmaAllocationCreateInfo createInfo = {};
        createInfo.pool = (pool != nullptr) ? pool->vk : VK_NULL_HANDLE;
        createInfo.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

        if (desc.committed) {
            createInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        }

        VkResult res = vmaCreateImage(device->allocator, &imageInfo, &createInfo, &vk, &allocation, &allocationInfo);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vmaCreateImage failed with error code 0x%X.\n", res);
            return;
        }

        createImageView(imageInfo.format);
    }

    VulkanTexture::VulkanTexture(VulkanDevice *device, VkImage image) {
        assert(device != nullptr);
        assert(image != VK_NULL_HANDLE);

        this->device = device;
        vk = image;
    }

    VulkanTexture::~VulkanTexture() {
        if (imageView != VK_NULL_HANDLE) {
            vkDestroyImageView(device->vk, imageView, nullptr);
        }

        if (ownership && (vk != VK_NULL_HANDLE)) {
            vmaDestroyImage(device->allocator, vk, allocation);
        }
    }
    
    void VulkanTexture::createImageView(VkFormat format) {
        VkImageView view = VK_NULL_HANDLE;
        VkImageViewCreateInfo viewInfo = {};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = vk;
        viewInfo.viewType = toImageViewType(RenderTextureDimensionToView(desc.dimension), desc.arraySize);
        viewInfo.format = format;
        viewInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
        viewInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
        viewInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
        viewInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
        viewInfo.subresourceRange = imageSubresourceRange;
        
        VkResult res = vkCreateImageView(device->vk, &viewInfo, nullptr, &imageView);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateImageView failed with error code 0x%X.\n", res);
            imageView = VK_NULL_HANDLE;
            imageViewFailed = true;  // tw2de (batch 5a G3): TextureCreated says no
            Tw2LogViewFailure("vkCreateImageView (texture)", int(res));
            return;
        }
    }

    std::unique_ptr<RenderTextureView> VulkanTexture::createTextureView(const RenderTextureViewDesc &desc) const {
        // tw2de (2026-12-23, batch 5a G3): a failed vkCreateImageView used to leave a
        // non-null view object holding VK_NULL_HANDLE, which every !view check in the
        // engine passed and a null image view was written into descriptors (up to
        // 8192 of them for a failed null view). Return nullptr so the existing checks
        // fail the texture / slot loudly instead.
        if (vk == VK_NULL_HANDLE) {
            Tw2LogViewFailure("createTextureView on a texture with no image", 0);
            return nullptr;
        }
        auto view = std::make_unique<VulkanTextureView>(this, desc);
        if (view->vk == VK_NULL_HANDLE)
            return nullptr;
        return view;
    }

    void VulkanTexture::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_IMAGE, uint64_t(vk), name);
    }

    void VulkanTexture::fillSubresourceRange() {
        imageSubresourceRange.aspectMask = toViewAspectFlags(desc.flags);
        imageSubresourceRange.baseMipLevel = 0;
        imageSubresourceRange.levelCount = desc.mipLevels;
        imageSubresourceRange.baseArrayLayer = 0;
        imageSubresourceRange.layerCount = desc.arraySize;
    }

    // VulkanTextureView

    VulkanTextureView::VulkanTextureView(const VulkanTexture *texture, const RenderTextureViewDesc &desc) {
        assert(texture != nullptr);
        assert(desc.mipSlice < texture->desc.mipLevels);
        assert(desc.arrayIndex < texture->desc.arraySize);

        this->texture = texture;
        this->desc = desc;

        const uint32_t mipLevels = std::min(desc.mipLevels, texture->desc.mipLevels - desc.mipSlice);
        const uint32_t arraySize = std::min(desc.arraySize, texture->desc.arraySize - desc.arrayIndex);

        VkImageViewCreateInfo viewInfo = {};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = texture->vk;
        viewInfo.viewType = toImageViewType(desc.dimension, arraySize);
        viewInfo.format = toVk(desc.format);
        viewInfo.components.r = toVk(desc.componentMapping.r);
        viewInfo.components.g = toVk(desc.componentMapping.g);
        viewInfo.components.b = toVk(desc.componentMapping.b);
        viewInfo.components.a = toVk(desc.componentMapping.a);
        viewInfo.subresourceRange.aspectMask = toViewAspectFlags(texture->desc.flags);
        viewInfo.subresourceRange.baseMipLevel = desc.mipSlice;
        viewInfo.subresourceRange.levelCount = mipLevels;
        viewInfo.subresourceRange.baseArrayLayer = desc.arrayIndex;
        viewInfo.subresourceRange.layerCount = arraySize;

        VkResult res = vkCreateImageView(texture->device->vk, &viewInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateImageView failed with error code 0x%X.\n", res);
            vk = VK_NULL_HANDLE;
            Tw2LogViewFailure("vkCreateImageView (view)", int(res));
            return;
        }
    }

    VulkanTextureView::~VulkanTextureView() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyImageView(texture->device->vk, vk, nullptr);
        }
    }

    // VulkanAccelerationStructure

    VulkanAccelerationStructure::VulkanAccelerationStructure(VulkanDevice *device, const RenderAccelerationStructureDesc &desc) {
        assert(device != nullptr);
        assert(desc.buffer.ref != nullptr);

        this->device = device;
        this->type = desc.type;

        const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(desc.buffer.ref);
        VkAccelerationStructureCreateInfoKHR createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        createInfo.buffer = interfaceBuffer->vk;
        createInfo.offset = desc.buffer.offset;
        createInfo.size = desc.size;
        createInfo.type = toVk(desc.type);

        VkResult res = vkCreateAccelerationStructureKHR(device->vk, &createInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateAccelerationStructureKHR failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanAccelerationStructure::~VulkanAccelerationStructure() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyAccelerationStructureKHR(device->vk, vk, nullptr);
        }
    }

    // VulkanDescriptorSetLayout

    // tw2de (2026-12-08): a device without VK_EXT_descriptor_indexing (this Adreno 640 has no such extension at all)
    // cannot take a variable-count, partially bound or update-after-bind binding, and this driver faults inside
    // vkCreatePipelineLayout later instead of reporting the invalid usage. Bind the real counts it reports instead:
    // its limits allow them (524288 sampled images per stage and per set).
    static RenderDescriptorSetDesc Tw2PlainDescriptorSetDesc(VulkanDevice *device, const RenderDescriptorSetDesc &desc) {
        RenderDescriptorSetDesc plain = desc;
        if (!device->getCapabilities().descriptorIndexing) {
            plain.lastRangeIsBoundless = false;
            plain.boundlessRangeSize = 0;
        }
        return plain;
    }

    VulkanDescriptorSetLayout::VulkanDescriptorSetLayout(VulkanDevice *device, const RenderDescriptorSetDesc &descriptorSetDescRaw) {
        assert(device != nullptr);

        this->device = device;

        const RenderDescriptorSetDesc descriptorSetDesc = Tw2PlainDescriptorSetDesc(device, descriptorSetDescRaw);

        // Gather immutable sampler handles.
        thread_local std::vector<VkSampler> samplerHandles;
        samplerHandles.clear();

        for (uint32_t i = 0; i < descriptorSetDesc.descriptorRangesCount; i++) {
            const RenderDescriptorRange &srcRange = descriptorSetDesc.descriptorRanges[i];
            if (srcRange.immutableSampler != nullptr) {
                for (uint32_t j = 0; j < srcRange.count; j++) {
                    const VulkanSampler *interfaceSampler = static_cast<const VulkanSampler *>(srcRange.immutableSampler[j]);
                    assert(interfaceSampler != nullptr);
                    samplerHandles.emplace_back(interfaceSampler->vk);
                }
            }
        }
        
        // Create bindings.
        uint32_t immutableSamplerIndex = 0;
        for (uint32_t i = 0; i < descriptorSetDesc.descriptorRangesCount; i++) {
            const RenderDescriptorRange &srcRange = descriptorSetDesc.descriptorRanges[i];
            VkDescriptorSetLayoutBinding dstBinding = {};
            dstBinding.binding = srcRange.binding;
            dstBinding.descriptorCount = srcRange.count;
            dstBinding.stageFlags = VK_SHADER_STAGE_ALL;
            dstBinding.descriptorType = toVk(srcRange.type);
            if (dstBinding.descriptorType == VK_DESCRIPTOR_TYPE_MAX_ENUM) {
                // tw2de (2026-12-16): never hand an unmapped range type to the driver again. Turnip does not
                // validate descriptorType: it keeps it and dereferences it on the first write to the set.
                static bool warnedUnmapped = false;
                if (!warnedUnmapped) {
                    warnedUnmapped = true;
                    fprintf(stderr, "TW2Layout: range type %u has no Vulkan mapping; binding it as a uniform buffer\n",
                            unsigned(srcRange.type));
                }
                dstBinding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            }
            if (srcRange.immutableSampler != nullptr) {
                dstBinding.pImmutableSamplers = &samplerHandles[immutableSamplerIndex];
                immutableSamplerIndex += srcRange.count;
            }

            uint32_t indexBase = uint32_t(descriptorIndexBases.size());
            uint32_t bindingIndex = uint32_t(setBindings.size());
            for (uint32_t j = 0; j < srcRange.count; j++) {
                descriptorIndexBases.emplace_back(indexBase);
                descriptorBindingIndices.emplace_back(bindingIndex);
            }

            setBindings.emplace_back(dstBinding);
        }

        VkDescriptorSetLayoutCreateInfo setLayoutInfo = {};
        setLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        setLayoutInfo.pBindings = !setBindings.empty() ? setBindings.data() : nullptr;
        setLayoutInfo.bindingCount = uint32_t(setBindings.size());
        
        thread_local std::vector<VkDescriptorBindingFlags> bindingFlags;
        VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo = {};
        // tw2de (build 626, F3): UPDATE_AFTER_BIND on the texture/sampler
        // heap ranges, not only a boundless last range. The draw set's
        // texture/sampler heaps (bindings 0-4) are written mid-frame while
        // the set is bound and recording; without the flag that is formal
        // UB and Turnip may keep a prefetched (stale/null/retired)
        // descriptor -- the intermittent noise/black/stale-bind shape at
        // camera turn / area entry. The device log proves the features
        // are enabled on the target phone (indexing found=1 enabled=1
        // sampledUAB=1 storageUAB=1 uniformUAB=1 partiallyBound=1,
        // updateAfterBindSampledImages=16777216); descriptorIndexing is
        // the gate, and a device without it keeps today's plain layout
        // (Tw2PlainDescriptorSetDesc already cleared boundless there).
        // Only TEXTURE/SAMPLER ranges get the flags: their UAB feature
        // (descriptorBindingSampledImageUpdateAfterBind) is the one the
        // log proves, while storage-image/texel/acceleration-structure
        // UAB features are neither logged nor needed here, and constant
        // sets gain nothing. A boundless last range keeps exactly its
        // pre-626 flags whatever its type. Escape (restart to toggle,
        // read at the first layout): tw2-no-update-after-bind.txt on
        // device -- the phone never sets env vars, so an env-only escape
        // would be dead there -- or TW2_NO_UPDATE_AFTER_BIND=1 in the
        // harness. Log: [update-after-bind] once on engagement.
        static const bool noUpdateAfterBind = [] {
            const char *v = std::getenv("TW2_NO_UPDATE_AFTER_BIND");
            if (v && v[0] && v[0] != '0')
                return true;
            return TW2_FlagFilePresent && TW2_FlagFilePresent("tw2-no-update-after-bind.txt");
        }();
        const bool updateAfterBind = !noUpdateAfterBind &&
            device->getCapabilities().descriptorIndexing &&
            descriptorSetDesc.descriptorRangesCount > 0;
        // tw2de (build 636, SSBO update-after-bind): the draw set's
        // structured-buffer ranges (bindings 5/6/7: the vertex-fetch
        // address window, memexport, its page flags) are rewritten
        // mid-frame by BindDrawStorageLocked while the set is bound and
        // recording -- the same formal UB build 626 closed for the
        // texture/sampler heaps, left open for storage buffers because
        // their feature was not surfaced. A stale/prefetched binding 5
        // is wrong vertices (huge head, floating swords, vanished
        // body), binding 6 stale export results. The phone log proves
        // storageUAB=1; the capability gate keeps a device without the
        // feature on today's plain layout. Escape (restart):
        // tw2-no-ssbo-update-after-bind.txt; the 626 escape above still
        // disables every UAB range.
        static const bool noSsboUpdateAfterBind =
            TW2_FlagFilePresent && TW2_FlagFilePresent("tw2-no-ssbo-update-after-bind.txt");
        const bool ssboUpdateAfterBind = updateAfterBind && !noSsboUpdateAfterBind &&
            device->getCapabilities().storageBufferUpdateAfterBind;
        auto ssboRange = [](RenderDescriptorRangeType type) {
            return type == RenderDescriptorRangeType::STRUCTURED_BUFFER ||
                   type == RenderDescriptorRangeType::READ_WRITE_STRUCTURED_BUFFER ||
                   type == RenderDescriptorRangeType::BYTE_ADDRESS_BUFFER ||
                   type == RenderDescriptorRangeType::READ_WRITE_BYTE_ADDRESS_BUFFER;
        };
        bool heapRange = false;
        if (updateAfterBind) {
            for (uint32_t i = 0; i < descriptorSetDesc.descriptorRangesCount; i++) {
                const RenderDescriptorRangeType type = descriptorSetDesc.descriptorRanges[i].type;
                heapRange = heapRange || type == RenderDescriptorRangeType::TEXTURE ||
                            type == RenderDescriptorRangeType::SAMPLER ||
                            (ssboUpdateAfterBind && ssboRange(type));
            }
        }
        if ((updateAfterBind && heapRange) ||
            (descriptorSetDesc.lastRangeIsBoundless && (descriptorSetDesc.descriptorRangesCount > 0))) {
            bindingFlags.clear();
            bindingFlags.resize(descriptorSetDesc.descriptorRangesCount, 0);
            if (updateAfterBind && heapRange) {
                static std::atomic<unsigned> said{0};
                if (said.fetch_add(1, std::memory_order_relaxed) == 0)
                    TW2_PortLog("[update-after-bind] texture/sampler heap ranges carry "
                                "UPDATE_AFTER_BIND|PARTIALLY_BOUND (escape tw2-no-update-after-bind.txt)");
                for (uint32_t i = 0; i < descriptorSetDesc.descriptorRangesCount; i++) {
                    const RenderDescriptorRangeType type = descriptorSetDesc.descriptorRanges[i].type;
                    if (type == RenderDescriptorRangeType::TEXTURE ||
                        type == RenderDescriptorRangeType::SAMPLER ||
                        (ssboUpdateAfterBind && ssboRange(type))) {
                        bindingFlags[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                          VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
                        if (type == RenderDescriptorRangeType::TEXTURE ||
                            type == RenderDescriptorRangeType::SAMPLER)
                            g_tw2_uab_texture.store(1, std::memory_order_relaxed);
                        else
                            g_tw2_uab_ssbo.store(1, std::memory_order_relaxed);
                    }
                }
                if (ssboUpdateAfterBind) {
                    static std::atomic<unsigned> ssboSaid{0};
                    bool anySsbo = false;
                    for (uint32_t i = 0; i < descriptorSetDesc.descriptorRangesCount; i++)
                        anySsbo = anySsbo || ssboRange(descriptorSetDesc.descriptorRanges[i].type);
                    if (anySsbo && ssboSaid.fetch_add(1, std::memory_order_relaxed) == 0)
                        TW2_PortLog("[ssbo-update-after-bind] structured-buffer ranges carry "
                                    "UPDATE_AFTER_BIND|PARTIALLY_BOUND "
                                    "(escape tw2-no-ssbo-update-after-bind.txt)");
                }
            }
            if (descriptorSetDesc.lastRangeIsBoundless)
                bindingFlags[descriptorSetDesc.descriptorRangesCount - 1] |=
                    VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                    VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                    VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;

            flagsInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
            flagsInfo.pBindingFlags = bindingFlags.data();
            flagsInfo.bindingCount = uint32_t(bindingFlags.size());

            setLayoutInfo.pNext = &flagsInfo;
            setLayoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        }
        
#if defined(__ANDROID__)
        // tw2de (2026-12-08): what each set layout asks the driver for, before the pipeline layout that references it.
        fprintf(stderr, "TW2Layout: set layout ranges=%u boundless=%d boundlessSize=%u flags=%#x bindings=%u\n",
                descriptorSetDesc.descriptorRangesCount, int(descriptorSetDesc.lastRangeIsBoundless),
                descriptorSetDesc.boundlessRangeSize, unsigned(setLayoutInfo.flags), setLayoutInfo.bindingCount);
        for (uint32_t i = 0; i < descriptorSetDesc.descriptorRangesCount; i++) {
            const RenderDescriptorRange &range = descriptorSetDesc.descriptorRanges[i];
            fprintf(stderr, "TW2Layout:   range %u binding=%u type=%u count=%u\n", i, range.binding,
                    unsigned(range.type), range.count);
        }
#endif
        VkResult res = vkCreateDescriptorSetLayout(device->vk, &setLayoutInfo, nullptr, &vk);
#if defined(__ANDROID__)
        fprintf(stderr, "TW2Layout: set layout result=%#x handle=%llx\n", unsigned(res),
                (unsigned long long)vk);
#endif
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateDescriptorSetLayout failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanDescriptorSetLayout::~VulkanDescriptorSetLayout() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device->vk, vk, nullptr);
        }
    }

    // VulkanPipelineLayout

    VulkanPipelineLayout::VulkanPipelineLayout(VulkanDevice *device, const RenderPipelineLayoutDesc &desc) {
        assert(device != nullptr);

        this->device = device;

        VkPipelineLayoutCreateInfo layoutInfo = {};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;

        for (uint32_t i = 0; i < desc.pushConstantRangesCount; i++) {
            const RenderPushConstantRange &srcRange = desc.pushConstantRanges[i];
            VkPushConstantRange dstRange = {};
            dstRange.size = srcRange.size;
            dstRange.offset = srcRange.offset;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::VERTEX) ? VK_SHADER_STAGE_VERTEX_BIT : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::GEOMETRY) ? VK_SHADER_STAGE_GEOMETRY_BIT : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::PIXEL) ? VK_SHADER_STAGE_FRAGMENT_BIT : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::COMPUTE) ? VK_SHADER_STAGE_COMPUTE_BIT : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::RAYGEN) ? VK_SHADER_STAGE_RAYGEN_BIT_KHR : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::ANY_HIT) ? VK_SHADER_STAGE_ANY_HIT_BIT_KHR : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::CLOSEST_HIT) ? VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::MISS) ? VK_SHADER_STAGE_MISS_BIT_KHR : 0;
            dstRange.stageFlags |= (srcRange.stageFlags & RenderShaderStageFlag::CALLABLE) ? VK_SHADER_STAGE_CALLABLE_BIT_KHR : 0;
            pushConstantRanges.emplace_back(dstRange);
        }

        layoutInfo.pPushConstantRanges = !pushConstantRanges.empty() ? pushConstantRanges.data() : nullptr;
        layoutInfo.pushConstantRangeCount = uint32_t(pushConstantRanges.size());

        thread_local std::vector<VkDescriptorSetLayout> setLayoutHandles;
        setLayoutHandles.clear();

        for (uint32_t i = 0; i < desc.descriptorSetDescsCount; i++) {
            VulkanDescriptorSetLayout *setLayout = new VulkanDescriptorSetLayout(device, desc.descriptorSetDescs[i]);
            descriptorSetLayouts.emplace_back(setLayout);
            setLayoutHandles.emplace_back(setLayout->vk);
        }

        layoutInfo.pSetLayouts = !setLayoutHandles.empty() ? setLayoutHandles.data() : nullptr;
        layoutInfo.setLayoutCount = uint32_t(setLayoutHandles.size());

#if defined(__ANDROID__)
        // tw2de (2026-12-08): the exact inputs of the call that faults inside the driver.
        fprintf(stderr, "TW2Layout: pipeline layout device=%llx sets=%u push=%u\n",
                (unsigned long long)device->vk, layoutInfo.setLayoutCount, layoutInfo.pushConstantRangeCount);
        for (uint32_t i = 0; i < layoutInfo.setLayoutCount; i++) {
            fprintf(stderr, "TW2Layout:   set %u = %llx\n", i, (unsigned long long)layoutInfo.pSetLayouts[i]);
        }
        for (uint32_t i = 0; i < layoutInfo.pushConstantRangeCount; i++) {
            fprintf(stderr, "TW2Layout:   push %u offset=%u size=%u stages=%#x\n", i,
                    layoutInfo.pPushConstantRanges[i].offset, layoutInfo.pPushConstantRanges[i].size,
                    unsigned(layoutInfo.pPushConstantRanges[i].stageFlags));
        }
#endif
        VkResult res = vkCreatePipelineLayout(device->vk, &layoutInfo, nullptr, &vk);
#if defined(__ANDROID__)
        fprintf(stderr, "TW2Layout: pipeline layout result=%#x handle=%llx\n", unsigned(res),
                (unsigned long long)vk);
#endif
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreatePipelineLayout failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanPipelineLayout::~VulkanPipelineLayout() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyPipelineLayout(device->vk, vk, nullptr);
        }

        for (VulkanDescriptorSetLayout *setLayout : descriptorSetLayouts) {
            delete setLayout;
        }
    }

    // VulkanShader

    VulkanShader::VulkanShader(VulkanDevice *device, const void *data, uint64_t size, const char *entryPointName, RenderShaderFormat format) {
        assert(device != nullptr);
        assert(data != nullptr);
        assert(size > 0);
        assert(format != RenderShaderFormat::UNKNOWN);
        assert(format == RenderShaderFormat::SPIRV);

        this->device = device;
        this->format = format;
        this->entryPointName = (entryPointName != nullptr) ? std::string(entryPointName) : std::string();
        // tw2de (build 622 stability): containment covered submit/acquire/
        // present/fence/swapchain, but creation still touched the dead
        // device -- every new shader/pipeline after a loss asked Turnip to
        // compile on it. Refuse here instead; callers already handle a
        // null handle (a failed creation has always had this shape).
        if (Tw2ContainedDrop("vkCreateShaderModule", 7)) {
            return;
        }

        VkShaderModuleCreateInfo shaderInfo = {};
        shaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        shaderInfo.pCode = reinterpret_cast<const uint32_t *>(data);
        shaderInfo.codeSize = size;
        VkResult res = vkCreateShaderModule(device->vk, &shaderInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateShaderModule failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanShader::~VulkanShader() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyShaderModule(device->vk, vk, nullptr);
        }
    }

    void VulkanShader::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_SHADER_MODULE, uint64_t(vk), name);
    }

    // VulkanSampler

    VulkanSampler::VulkanSampler(VulkanDevice *device, const RenderSamplerDesc &desc) {
        assert(device != nullptr);

        this->device = device;

        VkSamplerCreateInfo samplerInfo = {};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.minFilter = toVk(desc.minFilter);
        samplerInfo.magFilter = toVk(desc.magFilter);
        samplerInfo.mipmapMode = toVk(desc.mipmapMode);
        samplerInfo.addressModeU = toVk(desc.addressU, device->capabilities.samplerMirrorClampToEdge);
        samplerInfo.addressModeV = toVk(desc.addressV, device->capabilities.samplerMirrorClampToEdge);
        samplerInfo.addressModeW = toVk(desc.addressW, device->capabilities.samplerMirrorClampToEdge);
        samplerInfo.mipLodBias = desc.mipLODBias;
        samplerInfo.anisotropyEnable = desc.anisotropyEnabled;
        samplerInfo.maxAnisotropy = float(desc.maxAnisotropy);
        samplerInfo.compareEnable = desc.comparisonEnabled;
        samplerInfo.compareOp = toVk(desc.comparisonFunc);
        samplerInfo.minLod = desc.minLOD;
        samplerInfo.maxLod = desc.maxLOD;
        samplerInfo.borderColor = toVk(desc.borderColor);
        samplerInfo.unnormalizedCoordinates = VK_FALSE;

        VkResult res = vkCreateSampler(device->vk, &samplerInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateSampler failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanSampler::~VulkanSampler() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroySampler(device->vk, vk, nullptr);
        }
    }

    // VulkanPipeline

    VulkanPipeline::VulkanPipeline(VulkanDevice *device, Type type) {
        assert(device != nullptr);
        assert(type != Type::Unknown);

        this->device = device;
        this->type = type;
    }

    VulkanPipeline::~VulkanPipeline() { }

    // VulkanComputePipeline

    VulkanComputePipeline::VulkanComputePipeline(VulkanDevice *device, const RenderComputePipelineDesc &desc) : VulkanPipeline(device, Type::Compute) {
        if (Tw2ContainedDrop("vkCreateComputePipelines", 6)) {
            return;  // build 622: no compile on a lost device; vk stays null
        }
        assert(desc.computeShader != nullptr);
        assert(desc.pipelineLayout != nullptr);
        assert((desc.threadGroupSizeX > 0) && (desc.threadGroupSizeY > 0) && (desc.threadGroupSizeZ > 0));

        std::vector<VkSpecializationMapEntry> specEntries(desc.specConstantsCount);
        std::vector<uint32_t> specData(desc.specConstantsCount);
        VkSpecializationInfo specInfo = {};
        fillSpecInfo(desc.specConstants, desc.specConstantsCount, specInfo, specEntries.data(), specData.data());

        const VulkanShader *computeShader = static_cast<const VulkanShader *>(desc.computeShader);
        VkPipelineShaderStageCreateInfo stageInfo = {};
        stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stageInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stageInfo.module = computeShader->vk;
        stageInfo.pName = computeShader->entryPointName.c_str();
        stageInfo.pSpecializationInfo = (specInfo.mapEntryCount > 0) ? &specInfo : nullptr;

        const VulkanPipelineLayout *pipelineLayout = static_cast<const VulkanPipelineLayout *>(desc.pipelineLayout);
        VkComputePipelineCreateInfo pipelineInfo = {};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        pipelineInfo.layout = pipelineLayout->vk;
        pipelineInfo.stage = stageInfo;

        VkPipelineCache cache = EnsureVulkanPipelineCache(device);
        std::shared_lock<std::shared_mutex> cacheLock(device->pipelineCacheUseMutex, std::defer_lock);
        if (cache != VK_NULL_HANDLE)
            cacheLock.lock();  // build 622: saver extracts cache data unique; creators shared
        Tw2PlumeStageEnter(7);
        VkResult res = vkCreateComputePipelines(device->vk, cache, 1, &pipelineInfo, nullptr, &vk);
        Tw2PlumeStageExit();
        if (res != VK_SUCCESS) {
            { char line[128]; std::snprintf(line, sizeof(line), "[submit] vkCreateComputePipelines failed VkResult %d", int(res)); TW2_PortLog(line); }
            fprintf(stderr, "vkCreateComputePipelines failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanComputePipeline::~VulkanComputePipeline() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyPipeline(device->vk, vk, nullptr);
        }
    }

    void VulkanComputePipeline::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_PIPELINE, uint64_t(vk), name);
    }

    RenderPipelineProgram VulkanComputePipeline::getProgram(const std::string &name) const {
        assert(false && "Compute pipelines can't retrieve shader programs.");
        return RenderPipelineProgram();
    }

    // VulkanGraphicsPipeline

    VulkanGraphicsPipeline::VulkanGraphicsPipeline(VulkanDevice *device, const RenderGraphicsPipelineDesc &desc) : VulkanPipeline(device, Type::Graphics) {
        if (Tw2ContainedDrop("vkCreateGraphicsPipelines", 5)) {
            return;  // build 622: no compile on a lost device; vk/renderPass stay null
        }
        assert(desc.pipelineLayout != nullptr);

        thread_local std::vector<VkPipelineShaderStageCreateInfo> stages;
        stages.clear();

        std::vector<VkSpecializationMapEntry> specEntries(desc.specConstantsCount);
        std::vector<uint32_t> specData(desc.specConstantsCount);
        VkSpecializationInfo specInfo = {};
        fillSpecInfo(desc.specConstants, desc.specConstantsCount, specInfo, specEntries.data(), specData.data());

        const VkSpecializationInfo *pSpecInfo = (specInfo.mapEntryCount > 0) ? &specInfo : nullptr;
        if (desc.vertexShader != nullptr) {
            const VulkanShader *vertexShader = static_cast<const VulkanShader *>(desc.vertexShader);
            VkPipelineShaderStageCreateInfo stageInfo = {};
            stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stageInfo.stage = VK_SHADER_STAGE_VERTEX_BIT;
            stageInfo.module = vertexShader->vk;
            stageInfo.pName = vertexShader->entryPointName.c_str();
            stageInfo.pSpecializationInfo = pSpecInfo;
            stages.emplace_back(stageInfo);
        }

        if (desc.geometryShader != nullptr) {
            const VulkanShader *geometryShader = static_cast<const VulkanShader *>(desc.geometryShader);
            VkPipelineShaderStageCreateInfo stageInfo = {};
            stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stageInfo.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
            stageInfo.module = geometryShader->vk;
            stageInfo.pName = geometryShader->entryPointName.c_str();
            stageInfo.pSpecializationInfo = pSpecInfo;
            stages.emplace_back(stageInfo);
        }

        if (desc.pixelShader != nullptr) {
            const VulkanShader *pixelShader = static_cast<const VulkanShader *>(desc.pixelShader);
            VkPipelineShaderStageCreateInfo stageInfo = {};
            stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stageInfo.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stageInfo.module = pixelShader->vk;
            stageInfo.pName = pixelShader->entryPointName.c_str();
            stageInfo.pSpecializationInfo = pSpecInfo;
            stages.emplace_back(stageInfo);
        }

        thread_local std::vector<VkVertexInputBindingDescription> vertexBindings;
        thread_local std::vector<VkVertexInputAttributeDescription> vertexAttributes;
        vertexBindings.clear();
        vertexAttributes.clear();

        for (uint32_t i = 0; i < desc.inputSlotsCount; i++) {
            const RenderInputSlot &inputSlot = desc.inputSlots[i];
            VkVertexInputBindingDescription binding = {};
            binding.binding = inputSlot.index;
            binding.stride = inputSlot.stride;
            binding.inputRate = toVk(inputSlot.classification);
            vertexBindings.emplace_back(binding);
        }

        for (uint32_t i = 0; i < desc.inputElementsCount; i++) {
            const RenderInputElement &inputElement = desc.inputElements[i];
            VkVertexInputAttributeDescription attribute = {};
            attribute.location = inputElement.location;
            attribute.binding = inputElement.slotIndex;
            attribute.format = toVk(inputElement.format);
            attribute.offset = inputElement.alignedByteOffset;
            vertexAttributes.emplace_back(attribute);
        }

        VkPipelineVertexInputStateCreateInfo vertexInput = {};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.pVertexBindingDescriptions = !vertexBindings.empty() ? vertexBindings.data() : nullptr;
        vertexInput.vertexBindingDescriptionCount = uint32_t(vertexBindings.size());
        vertexInput.pVertexAttributeDescriptions = !vertexAttributes.empty() ? vertexAttributes.data() : nullptr;
        vertexInput.vertexAttributeDescriptionCount = uint32_t(vertexAttributes.size());

        VkPipelineInputAssemblyStateCreateInfo inputAssembly = {};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = toVk(desc.primitiveTopology);
        if (desc.primitiveTopology == RenderPrimitiveTopology::LINE_STRIP || desc.primitiveTopology == RenderPrimitiveTopology::TRIANGLE_STRIP) {
            inputAssembly.primitiveRestartEnable = VK_TRUE;
        }

        uint32_t renderTargetCount = desc.renderTargetCount;
        if (renderTargetCount == 0 && desc.depthTargetFormat != RenderFormat::UNKNOWN) {
            renderTargetCount = 1;
        }

        VkPipelineViewportStateCreateInfo viewportState = {};
        viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportState.viewportCount = renderTargetCount;
        viewportState.scissorCount = renderTargetCount;

        VkPipelineRasterizationStateCreateInfo rasterization = {};
        rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rasterization.depthClampEnable = !desc.depthClipEnabled;
        rasterization.rasterizerDiscardEnable = VK_FALSE;
        rasterization.polygonMode = VK_POLYGON_MODE_FILL;
        rasterization.lineWidth = 1.0f;
        rasterization.cullMode = toVk(desc.cullMode);
        rasterization.frontFace = toVk(desc.frontFace);

        if (desc.dynamicDepthBiasEnabled) {
            rasterization.depthBiasEnable = true;
        }
        else if ((desc.depthBias != 0) || (desc.depthBiasClamp != 0.0f) || (desc.slopeScaledDepthBias != 0.0f)) {
            rasterization.depthBiasEnable = true;
            rasterization.depthBiasConstantFactor = float(desc.depthBias);
            rasterization.depthBiasClamp = desc.depthBiasClamp;
            rasterization.depthBiasSlopeFactor = desc.slopeScaledDepthBias;
        }

        thread_local std::vector<VkSampleLocationEXT> sampleLocationVector;
        VkSampleLocationsInfoEXT sampleLocationsInfo = {};
        VkPipelineSampleLocationsStateCreateInfoEXT sampleLocations = {};
        const void *multisamplingNext = nullptr;
        if (desc.multisampling.sampleLocationsEnabled) {
            const float *coordinateRange = device->sampleLocationProperties.sampleLocationCoordinateRange;
            const float coordinateBase = coordinateRange[0];
            const float coordinateSpace = (coordinateRange[1] - coordinateRange[0]) / 15.0f;
            sampleLocationVector.resize(desc.multisampling.sampleCount);
            for (uint32_t i = 0; i < desc.multisampling.sampleCount; i++) {
                const RenderMultisamplingLocation &location = desc.multisampling.sampleLocations[i];
                sampleLocationVector[i].x = coordinateBase + (location.x + 8) * coordinateSpace;
                sampleLocationVector[i].y = coordinateBase + (location.y + 8) * coordinateSpace;
            }

            sampleLocationsInfo.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT;
            sampleLocationsInfo.sampleLocationsPerPixel = VkSampleCountFlagBits(desc.multisampling.sampleCount);
            sampleLocationsInfo.sampleLocationGridSize.width = 1;
            sampleLocationsInfo.sampleLocationGridSize.height = 1;
            sampleLocationsInfo.sampleLocationsCount = uint32_t(sampleLocationVector.size());
            sampleLocationsInfo.pSampleLocations = sampleLocationVector.data();

            sampleLocations.sType = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT;
            sampleLocations.sampleLocationsEnable = true;
            sampleLocations.sampleLocationsInfo = sampleLocationsInfo;
            multisamplingNext = &sampleLocations;
        }

        // tw2de (2026-12-23, batch 2a D9): desc.sampleMask was filled from the guest AA mask but never
        // given to Vulkan, so per-sample writes hit every sample. 0xFFFFFFFF = all (nullptr, as
        // before); 0x80000000 is the renderer's "none" sentinel (a bit past the sample count), which
        // Vulkan reads as mask 0. The local outlives vkCreateGraphicsPipelines below.
        VkSampleMask sampleMask = VkSampleMask(desc.sampleMask == 0x80000000u ? 0u : desc.sampleMask);
        VkPipelineMultisampleStateCreateInfo multisampling = {};
        multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisampling.pNext = multisamplingNext;
        multisampling.rasterizationSamples = VkSampleCountFlagBits(desc.multisampling.sampleCount);
        multisampling.sampleShadingEnable = VK_FALSE;
        multisampling.pSampleMask = desc.sampleMask == 0xFFFFFFFFu ? nullptr : &sampleMask;
        multisampling.alphaToCoverageEnable = desc.alphaToCoverageEnabled;

        thread_local std::vector<VkPipelineColorBlendAttachmentState> colorBlendAttachments;
        colorBlendAttachments.clear();

        for (uint32_t i = 0; i < desc.renderTargetCount; i++) {
            VkPipelineColorBlendAttachmentState attachment = {};
            const RenderBlendDesc &blendDesc = desc.renderTargetBlend[i];
            attachment.blendEnable = blendDesc.blendEnabled;
            attachment.srcColorBlendFactor = toVk(blendDesc.srcBlend);
            attachment.dstColorBlendFactor = toVk(blendDesc.dstBlend);
            attachment.colorBlendOp = toVk(blendDesc.blendOp);
            attachment.srcAlphaBlendFactor = toVk(blendDesc.srcBlendAlpha);
            attachment.dstAlphaBlendFactor = toVk(blendDesc.dstBlendAlpha);
            attachment.alphaBlendOp = toVk(blendDesc.blendOpAlpha);
            attachment.colorWriteMask = blendDesc.renderTargetWriteMask;
            colorBlendAttachments.emplace_back(attachment);
        }

        VkPipelineColorBlendStateCreateInfo colorBlend = {};
        colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        colorBlend.logicOpEnable = desc.logicOpEnabled;
        colorBlend.logicOp = toVk(desc.logicOp);
        colorBlend.pAttachments = !colorBlendAttachments.empty() ? colorBlendAttachments.data() : nullptr;
        colorBlend.attachmentCount = uint32_t(colorBlendAttachments.size());
        
        VkPipelineDepthStencilStateCreateInfo depthStencil = {};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depthStencil.depthTestEnable = desc.depthEnabled;
        depthStencil.depthWriteEnable = desc.depthWriteEnabled;
        depthStencil.depthCompareOp = toVk(desc.depthFunction);
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.minDepthBounds = 0.0f;
        depthStencil.maxDepthBounds = 1.0f;
        depthStencil.stencilTestEnable = desc.stencilEnabled;
        depthStencil.front.passOp = toVk(desc.stencilFrontFace.passOp);
        depthStencil.front.failOp = toVk(desc.stencilFrontFace.failOp);
        depthStencil.front.depthFailOp = toVk(desc.stencilFrontFace.depthFailOp);
        depthStencil.front.compareOp = toVk(desc.stencilFrontFace.compareFunction);
        depthStencil.front.compareMask = desc.stencilReadMask;
        depthStencil.front.writeMask = desc.stencilWriteMask;
        depthStencil.front.reference = desc.stencilReference;
        depthStencil.back.passOp = toVk(desc.stencilBackFace.passOp);
        depthStencil.back.failOp = toVk(desc.stencilBackFace.failOp);
        depthStencil.back.depthFailOp = toVk(desc.stencilBackFace.depthFailOp);
        depthStencil.back.compareOp = toVk(desc.stencilBackFace.compareFunction);
        // tw2de (batch 2a D13): the back face's own ref/masks when set (0xFFFFFFFF = the front's).
        depthStencil.back.compareMask =
            desc.stencilReadMaskBack == 0xFFFFFFFFu ? desc.stencilReadMask : desc.stencilReadMaskBack;
        depthStencil.back.writeMask =
            desc.stencilWriteMaskBack == 0xFFFFFFFFu ? desc.stencilWriteMask : desc.stencilWriteMaskBack;
        depthStencil.back.reference =
            desc.stencilReferenceBack == 0xFFFFFFFFu ? desc.stencilReference : desc.stencilReferenceBack;

        thread_local std::vector<VkDynamicState> dynamicStates;
        dynamicStates.clear();
        dynamicStates.emplace_back(VK_DYNAMIC_STATE_VIEWPORT);
        dynamicStates.emplace_back(VK_DYNAMIC_STATE_SCISSOR);

        if (desc.dynamicDepthBiasEnabled) {
            dynamicStates.emplace_back(VK_DYNAMIC_STATE_DEPTH_BIAS);
        }

        VkPipelineDynamicStateCreateInfo dynamicState = {};
        dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dynamicState.pDynamicStates = dynamicStates.data();
        dynamicState.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());

        thread_local std::vector<VkFormat> renderTargetFormats;
        renderTargetFormats.resize(desc.renderTargetCount);
        for (uint32_t i = 0; i < desc.renderTargetCount; i++) {
            renderTargetFormats[i] = toVk(desc.renderTargetFormat[i]);
        }

        renderPass = createRenderPass(device, renderTargetFormats.data(), desc.renderTargetCount, toVk(desc.depthTargetFormat), VkSampleCountFlagBits(desc.multisampling.sampleCount));
        if (renderPass == VK_NULL_HANDLE) {
            return;
        }

        const VulkanPipelineLayout *pipelineLayout = static_cast<const VulkanPipelineLayout *>(desc.pipelineLayout);
        VkGraphicsPipelineCreateInfo pipelineInfo = {};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        pipelineInfo.pStages = stages.data();
        pipelineInfo.stageCount = uint32_t(stages.size());
        pipelineInfo.pVertexInputState = &vertexInput;
        pipelineInfo.pInputAssemblyState = &inputAssembly;
        pipelineInfo.pViewportState = &viewportState;
        pipelineInfo.pRasterizationState = &rasterization;
        pipelineInfo.pMultisampleState = &multisampling;
        pipelineInfo.pColorBlendState = &colorBlend;
        pipelineInfo.pDepthStencilState = &depthStencil;
        pipelineInfo.pDynamicState = &dynamicState;
        pipelineInfo.layout = pipelineLayout->vk;
        pipelineInfo.renderPass = renderPass;

        VkPipelineCache cache = EnsureVulkanPipelineCache(device);
        std::shared_lock<std::shared_mutex> cacheLock(device->pipelineCacheUseMutex, std::defer_lock);
        if (cache != VK_NULL_HANDLE)
            cacheLock.lock();  // build 622: saver extracts cache data unique; creators shared
        Tw2PlumeStageEnter(6);
        VkResult res = vkCreateGraphicsPipelines(device->vk, cache, 1, &pipelineInfo, nullptr, &vk);
        Tw2PlumeStageExit();
        if (res != VK_SUCCESS) {
            { char line[128]; std::snprintf(line, sizeof(line), "[submit] vkCreateGraphicsPipelines failed VkResult %d", int(res)); TW2_PortLog(line); }
            fprintf(stderr, "vkCreateGraphicsPipelines failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanGraphicsPipeline::~VulkanGraphicsPipeline() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyPipeline(device->vk, vk, nullptr);
        }

        if (renderPass != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device->vk, renderPass, nullptr);
        }
    }

    void VulkanGraphicsPipeline::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_PIPELINE, uint64_t(vk), name);
    }

    RenderPipelineProgram VulkanGraphicsPipeline::getProgram(const std::string &name) const {
        assert(false && "Graphics pipelines can't retrieve shader programs.");
        return RenderPipelineProgram();
    }

    VkRenderPass VulkanGraphicsPipeline::createRenderPass(VulkanDevice *device, const VkFormat *renderTargetFormat, uint32_t renderTargetCount, VkFormat depthTargetFormat, VkSampleCountFlagBits sampleCount) {
        VkRenderPass renderPass = VK_NULL_HANDLE;
        VkSubpassDescription subpass = {};
        VkAttachmentReference depthReference = {};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;

        thread_local std::vector<VkAttachmentDescription> attachments;
        thread_local std::vector<VkAttachmentReference> colorReferences;
        attachments.clear();
        colorReferences.clear();
        for (uint32_t i = 0; i < renderTargetCount; i++) {
            VkAttachmentReference reference = {};
            reference.attachment = uint32_t(attachments.size());
            reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            colorReferences.emplace_back(reference);

            VkAttachmentDescription attachment = {};
            attachment.format = renderTargetFormat[i];
            attachment.samples = sampleCount;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachments.emplace_back(attachment);
        }

        subpass.pColorAttachments = !colorReferences.empty() ? colorReferences.data() : nullptr;
        subpass.colorAttachmentCount = uint32_t(colorReferences.size());

        if (depthTargetFormat != VK_FORMAT_UNDEFINED) {
            depthReference.attachment = uint32_t(attachments.size());
            depthReference.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            subpass.pDepthStencilAttachment = &depthReference;

            VkAttachmentDescription attachment = {};
            attachment.format = depthTargetFormat;
            attachment.samples = sampleCount;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp = attachment.loadOp;
            attachment.stencilStoreOp = attachment.storeOp;
            attachment.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            attachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            attachments.emplace_back(attachment);
        }

        VkRenderPassCreateInfo passInfo = {};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        passInfo.pAttachments = !attachments.empty() ? attachments.data() : nullptr;
        passInfo.attachmentCount = uint32_t(attachments.size());
        passInfo.pSubpasses = &subpass;
        passInfo.subpassCount = 1;
        passInfo.pDependencies = Tw2ByRegionDeps(passInfo.dependencyCount);  // mandate1231d opt-in

        VkResult res = vkCreateRenderPass(device->vk, &passInfo, nullptr, &renderPass);
        if (res == VK_SUCCESS) {
            return renderPass;
        }
        else {
            fprintf(stderr, "vkCreateRenderPass failed with error code 0x%X.\n", res);
            return VK_NULL_HANDLE;
        }
    }

    // VulkanRaytracingPipeline

    VulkanRaytracingPipeline::VulkanRaytracingPipeline(VulkanDevice *device, const RenderRaytracingPipelineDesc &desc, const RenderPipeline *previousPipeline) : VulkanPipeline(device, VulkanPipeline::Type::Raytracing) {
        assert(desc.pipelineLayout != nullptr);
        assert(!desc.stateUpdateEnabled && "State updates are not supported.");

        std::vector<VkPipelineShaderStageCreateInfo> shaderStages;
        std::vector<VkRayTracingShaderGroupCreateInfoKHR> shaderGroups;
        std::unordered_map<std::string, uint32_t> shaderIndices;

        // Prepare all the vectors for the spec constants beforehand so they're not re-allocated.
        std::vector<VkSpecializationMapEntry> specEntries;
        std::vector<uint32_t> specData;
        std::vector<VkSpecializationInfo> specInfo;
        for (uint32_t i = 0; i < desc.librariesCount; i++) {
            const RenderRaytracingPipelineLibrary &library = desc.libraries[i];
            for (uint32_t j = 0; j < library.symbolsCount; j++) {
                const RenderRaytracingPipelineLibrarySymbol &symbol = library.symbols[j];
                if (symbol.specConstantsCount == 0) {
                    continue;
                }

                for (uint32_t i = 0; i < symbol.specConstantsCount; i++) {
                    specEntries.emplace_back();
                    specData.emplace_back();
                }

                specInfo.emplace_back();
            }
        }

        uint32_t specConstantIndex = 0;
        uint32_t specConstantCursor = 0;
        for (uint32_t i = 0; i < desc.librariesCount; i++) {
            const RenderRaytracingPipelineLibrary &library = desc.libraries[i];
            assert(library.shader != nullptr);

            const VulkanShader *interfaceShader = static_cast<const VulkanShader *>(library.shader);
            for (uint32_t j = 0; j < library.symbolsCount; j++) {
                const RenderRaytracingPipelineLibrarySymbol &symbol = library.symbols[j];
                const bool isRaygen = (symbol.type == RenderRaytracingPipelineLibrarySymbolType::RAYGEN);
                const bool isMiss = (symbol.type == RenderRaytracingPipelineLibrarySymbolType::MISS);
                const uint32_t shaderStageIndex = uint32_t(shaderStages.size());
                const char *exportName = (symbol.exportName != nullptr) ? symbol.exportName : symbol.importName;
                if (isRaygen || isMiss) {
                    VkRayTracingShaderGroupCreateInfoKHR groupInfo = {};
                    groupInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
                    groupInfo.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
                    groupInfo.closestHitShader = VK_SHADER_UNUSED_KHR;
                    groupInfo.anyHitShader = VK_SHADER_UNUSED_KHR;
                    groupInfo.intersectionShader = VK_SHADER_UNUSED_KHR;
                    groupInfo.generalShader = shaderStageIndex;
                    nameProgramMap[std::string(exportName)] = uint32_t(shaderGroups.size());
                    shaderGroups.emplace_back(groupInfo);
                }

                VkPipelineShaderStageCreateInfo stageInfo = {};
                stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stageInfo.pName = symbol.importName;
                stageInfo.module = interfaceShader->vk;
                stageInfo.stage = toStage(symbol.type);

                if (symbol.specConstantsCount > 0) {
                    stageInfo.pSpecializationInfo = &specInfo[specConstantIndex];
                    fillSpecInfo(symbol.specConstants, symbol.specConstantsCount, specInfo[specConstantIndex], &specEntries[specConstantCursor], &specData[specConstantCursor]);
                    specConstantCursor += symbol.specConstantsCount;
                    specConstantIndex++;
                }

                shaderIndices[std::string(exportName)] = uint32_t(shaderStages.size());
                shaderStages.emplace_back(stageInfo);
            }
        }

        for (uint32_t i = 0; i < desc.hitGroupsCount; i++) {
            auto getShaderIndex = [&](const char *name) {
                if (name != nullptr) {
                    auto it = shaderIndices.find(std::string(name));
                    assert(it != shaderIndices.end());
                    return it->second;
                }
                else {
                    return uint32_t(VK_SHADER_UNUSED_KHR);
                }
            };

            const RenderRaytracingPipelineHitGroup &hitGroup = desc.hitGroups[i];
            VkRayTracingShaderGroupCreateInfoKHR groupInfo = {};
            groupInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
            groupInfo.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
            groupInfo.generalShader = VK_SHADER_UNUSED_KHR;
            groupInfo.closestHitShader = getShaderIndex(hitGroup.closestHitName);
            groupInfo.anyHitShader = getShaderIndex(hitGroup.anyHitName);
            groupInfo.intersectionShader = getShaderIndex(hitGroup.intersectionName);
            nameProgramMap[std::string(hitGroup.hitGroupName)] = uint32_t(shaderGroups.size());
            shaderGroups.emplace_back(groupInfo);
        }

        VkRayTracingPipelineInterfaceCreateInfoKHR interfaceInfo = {};
        interfaceInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_INTERFACE_CREATE_INFO_KHR;
        interfaceInfo.maxPipelineRayPayloadSize = desc.maxPayloadSize;
        interfaceInfo.maxPipelineRayHitAttributeSize = desc.maxAttributeSize;

        const VulkanPipelineLayout *pipelineLayout = static_cast<const VulkanPipelineLayout *>(desc.pipelineLayout);
        VkRayTracingPipelineCreateInfoKHR pipelineInfo = {};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
        pipelineInfo.pStages = shaderStages.data();
        pipelineInfo.stageCount = static_cast<uint32_t>(shaderStages.size());
        pipelineInfo.pGroups = shaderGroups.data();
        pipelineInfo.groupCount = static_cast<uint32_t>(shaderGroups.size());
        pipelineInfo.maxPipelineRayRecursionDepth = desc.maxRecursionDepth;
        pipelineInfo.layout = pipelineLayout->vk;

        this->descriptorSetCount = uint32_t(pipelineLayout->descriptorSetLayouts.size());

        VkResult res = vkCreateRayTracingPipelinesKHR(device->vk, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateRayTracingPipelinesKHR failed with error code 0x%X.\n", res);
            return;
        }

        groupCount = pipelineInfo.groupCount;
    }
    
    VulkanRaytracingPipeline::~VulkanRaytracingPipeline() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyPipeline(device->vk, vk, nullptr);
        }
    }

    void VulkanRaytracingPipeline::setName(const std::string &name) {
        setObjectName(device->vk, VK_OBJECT_TYPE_PIPELINE, uint64_t(vk), name);
    }

    RenderPipelineProgram VulkanRaytracingPipeline::getProgram(const std::string &name) const {
        auto it = nameProgramMap.find(name);
        assert((it != nameProgramMap.end()) && "Program must exist in the PSO.");
        return it->second;
    }

    // VulkanDescriptorSet

    VulkanDescriptorSet::VulkanDescriptorSet(VulkanDevice *device, const RenderDescriptorSetDesc &rawDesc) {
        assert(device != nullptr);

        this->device = device;

        const RenderDescriptorSetDesc desc = Tw2PlainDescriptorSetDesc(device, rawDesc);

        thread_local std::unordered_map<VkDescriptorType, uint32_t> typeCounts;
        typeCounts.clear();
        
        uint32_t boundlessRangeSize = 0;
        uint32_t rangeCount = desc.descriptorRangesCount;
        if (desc.lastRangeIsBoundless) {
            assert((desc.descriptorRangesCount > 0) && "There must be at least one descriptor set to define the last range as boundless.");

            // Ensure at least one entry is created for boundless ranges.
            boundlessRangeSize = std::max(desc.boundlessRangeSize, 1U);

            const RenderDescriptorRange &lastDescriptorRange = desc.descriptorRanges[desc.descriptorRangesCount - 1];
            typeCounts[toVk(lastDescriptorRange.type)] += boundlessRangeSize;
            rangeCount--;
        }

        for (uint32_t i = 0; i < rangeCount; i++) {
            const RenderDescriptorRange &descriptorRange = desc.descriptorRanges[i];
            typeCounts[toVk(descriptorRange.type)] += descriptorRange.count;
        }

        setLayout = new VulkanDescriptorSetLayout(device, desc);

        descriptorPool = createDescriptorPool(device, typeCounts, desc.lastRangeIsBoundless);
        if (descriptorPool == VK_NULL_HANDLE) {
            return;
        }

        VkDescriptorSetAllocateInfo allocateInfo = {};
        allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.descriptorPool = descriptorPool;
        allocateInfo.pSetLayouts = &setLayout->vk;
        allocateInfo.descriptorSetCount = 1;

        VkDescriptorSetVariableDescriptorCountAllocateInfo countInfo = {};
        if (desc.lastRangeIsBoundless) {
            countInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO;
            countInfo.pDescriptorCounts = &boundlessRangeSize;
            countInfo.descriptorSetCount = 1;
            allocateInfo.pNext = &countInfo;
        }

        VkResult res = vkAllocateDescriptorSets(device->vk, &allocateInfo, &vk);
        if (res != VK_SUCCESS) {
            { char line[128]; std::snprintf(line, sizeof(line), "[submit] vkAllocateDescriptorSets failed VkResult %d", int(res)); TW2_PortLog(line); }
            fprintf(stderr, "vkAllocateDescriptorSets failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanDescriptorSet::~VulkanDescriptorSet() {
        if (descriptorPool != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(device->vk, descriptorPool, nullptr);
        }

        delete setLayout;
    }
    
    void VulkanDescriptorSet::setBuffer(uint32_t descriptorIndex, const RenderBuffer *buffer, uint64_t bufferSize, const RenderBufferStructuredView *bufferStructuredView, const RenderBufferFormattedView *bufferFormattedView) {
        if (buffer == nullptr) {
            return;
        }

        const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(buffer);
        const VkBufferView *bufferView = nullptr;
        VkDescriptorBufferInfo bufferInfo = {};
        bufferInfo.buffer = interfaceBuffer->vk;
        bufferInfo.range = (bufferSize > 0) ? bufferSize : interfaceBuffer->desc.size;

        if (bufferFormattedView != nullptr) {
            assert((bufferStructuredView == nullptr) && "Can't use structured views and formatted views at the same time.");

            const VulkanBufferFormattedView *interfaceBufferFormattedView = static_cast<const VulkanBufferFormattedView *>(bufferFormattedView);
            bufferView = &interfaceBufferFormattedView->vk;
        }
        else if (bufferStructuredView != nullptr) {
            assert((bufferFormattedView == nullptr) && "Can't use structured views and formatted views at the same time.");
            assert(bufferStructuredView->structureByteStride > 0);

            bufferInfo.offset = bufferStructuredView->firstElement * bufferStructuredView->structureByteStride;
        }
        else {
            bufferInfo.offset = 0;
        }

        setDescriptor(descriptorIndex, &bufferInfo, nullptr, bufferView, nullptr);
    }

    void VulkanDescriptorSet::setTexture(uint32_t descriptorIndex, const RenderTexture *texture, const RenderTextureLayout textureLayout, const RenderTextureView *textureView) {
        if (texture == nullptr) {
            return;
        }

        const VulkanTexture *interfaceTexture = static_cast<const VulkanTexture *>(texture);
        VkDescriptorImageInfo imageInfo = {};
        imageInfo.imageLayout = toImageLayout(textureLayout);

        if (textureView != nullptr) {
            const VulkanTextureView *interfaceTextureView = static_cast<const VulkanTextureView *>(textureView);
            imageInfo.imageView = interfaceTextureView->vk;
        }
        else {
            imageInfo.imageView = (interfaceTexture != nullptr) ? interfaceTexture->imageView : VK_NULL_HANDLE;
        }

        setDescriptor(descriptorIndex, nullptr, &imageInfo, nullptr, nullptr);
    }

    void VulkanDescriptorSet::setSampler(uint32_t descriptorIndex, const RenderSampler *sampler) {
        if (sampler == nullptr) {
            return;
        }

        const VulkanSampler *interfaceSampler = static_cast<const VulkanSampler *>(sampler);
        VkDescriptorImageInfo imageInfo = {};
        imageInfo.sampler = interfaceSampler->vk;
        setDescriptor(descriptorIndex, nullptr, &imageInfo, nullptr, nullptr);
    }

    void VulkanDescriptorSet::setAccelerationStructure(uint32_t descriptorIndex, const RenderAccelerationStructure *accelerationStructure) {
        if (accelerationStructure == nullptr) {
            return;
        }

        const VulkanAccelerationStructure *interfaceAccelerationStructure = static_cast<const VulkanAccelerationStructure *>(accelerationStructure);
        VkWriteDescriptorSetAccelerationStructureKHR setAccelerationStructure = {};
        setAccelerationStructure.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        setAccelerationStructure.pAccelerationStructures = &interfaceAccelerationStructure->vk;
        setAccelerationStructure.accelerationStructureCount = 1;
        setDescriptor(descriptorIndex, nullptr, nullptr, nullptr, &setAccelerationStructure);
    }

    void VulkanDescriptorSet::setDescriptor(uint32_t descriptorIndex, const VkDescriptorBufferInfo *bufferInfo, const VkDescriptorImageInfo *imageInfo, const VkBufferView *texelBufferView, void *pNext) {
        assert(descriptorIndex < setLayout->descriptorBindingIndices.size());

        const uint32_t indexBase = setLayout->descriptorIndexBases[descriptorIndex];
        const uint32_t bindingIndex = setLayout->descriptorBindingIndices[descriptorIndex];
        const VkDescriptorSetLayoutBinding &setLayoutBinding = setLayout->setBindings[bindingIndex];
        VkWriteDescriptorSet writeDescriptor = {};
        writeDescriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptor.pNext = pNext;
        writeDescriptor.dstSet = vk;
        writeDescriptor.dstBinding = setLayoutBinding.binding;
        writeDescriptor.dstArrayElement = descriptorIndex - indexBase;
        writeDescriptor.descriptorCount = 1;
        writeDescriptor.descriptorType = setLayoutBinding.descriptorType;
        writeDescriptor.pBufferInfo = bufferInfo;
        writeDescriptor.pImageInfo = imageInfo;
        writeDescriptor.pTexelBufferView = texelBufferView;

        vkUpdateDescriptorSets(device->vk, 1, &writeDescriptor, 0, nullptr);
    }

    // tw2de (2026-12-23, descriptor journal): the batch form of setDescriptor above: the same
    // flat-index -> binding/array-element mapping, one vkUpdateDescriptorSets for every write.
    // The descriptor journal's replay (renut video.cpp) issues a whole frame's slot writes this
    // way instead of one driver call per descriptor.
    void VulkanDescriptorSet::setDescriptors(const RenderDescriptorWrite *writes, uint32_t count) {
        if (writes == nullptr || count == 0 || vk == VK_NULL_HANDLE) {
            return;
        }
        thread_local std::vector<VkWriteDescriptorSet> vkWrites;
        thread_local std::vector<VkDescriptorImageInfo> imageInfos;
        thread_local std::vector<VkDescriptorBufferInfo> bufferInfos;
        vkWrites.clear();
        imageInfos.clear();
        bufferInfos.clear();
        // Reserved up front: the writes point into the info vectors, which must not move.
        vkWrites.reserve(count);
        imageInfos.reserve(count);
        bufferInfos.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            const RenderDescriptorWrite &write = writes[i];
            if (write.texture == nullptr && write.sampler == nullptr && write.buffer == nullptr) {
                continue;
            }
            assert(write.descriptorIndex < setLayout->descriptorBindingIndices.size());
            if (write.descriptorIndex >= setLayout->descriptorBindingIndices.size()) {
                continue;
            }
            const uint32_t indexBase = setLayout->descriptorIndexBases[write.descriptorIndex];
            const uint32_t bindingIndex = setLayout->descriptorBindingIndices[write.descriptorIndex];
            const VkDescriptorSetLayoutBinding &setLayoutBinding = setLayout->setBindings[bindingIndex];
            VkWriteDescriptorSet vkWrite = {};
            vkWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            vkWrite.dstSet = vk;
            vkWrite.dstBinding = setLayoutBinding.binding;
            vkWrite.dstArrayElement = write.descriptorIndex - indexBase;
            vkWrite.descriptorCount = 1;
            vkWrite.descriptorType = setLayoutBinding.descriptorType;
            if (write.texture != nullptr) {
                const VulkanTexture *interfaceTexture = static_cast<const VulkanTexture *>(write.texture);
                VkDescriptorImageInfo imageInfo = {};
                imageInfo.imageLayout = toImageLayout(write.textureLayout);
                if (write.textureView != nullptr) {
                    imageInfo.imageView = static_cast<const VulkanTextureView *>(write.textureView)->vk;
                }
                else {
                    imageInfo.imageView = interfaceTexture->imageView;
                }
                imageInfos.push_back(imageInfo);
                vkWrite.pImageInfo = &imageInfos.back();
            }
            else if (write.sampler != nullptr) {
                VkDescriptorImageInfo imageInfo = {};
                imageInfo.sampler = static_cast<const VulkanSampler *>(write.sampler)->vk;
                imageInfos.push_back(imageInfo);
                vkWrite.pImageInfo = &imageInfos.back();
            }
            else {
                const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(write.buffer);
                VkDescriptorBufferInfo bufferInfo = {};
                bufferInfo.buffer = interfaceBuffer->vk;
                bufferInfo.offset = 0;
                bufferInfo.range = (write.bufferSize > 0) ? write.bufferSize : interfaceBuffer->desc.size;
                bufferInfos.push_back(bufferInfo);
                vkWrite.pBufferInfo = &bufferInfos.back();
            }
            vkWrites.push_back(vkWrite);
        }
        if (!vkWrites.empty()) {
            vkUpdateDescriptorSets(device->vk, uint32_t(vkWrites.size()), vkWrites.data(), 0, nullptr);
        }
    }

    VkDescriptorPool VulkanDescriptorSet::createDescriptorPool(VulkanDevice *device, const std::unordered_map<VkDescriptorType, uint32_t> &typeCounts, bool lastRangeIsBoundless) {
        thread_local std::vector<VkDescriptorPoolSize> poolSizes;
        poolSizes.clear();

        VkDescriptorPool descriptorPool;
        for (auto it : typeCounts) {
            VkDescriptorPoolSize poolSize = {};
            poolSize.type = it.first;
            poolSize.descriptorCount = it.second;
            poolSizes.emplace_back(poolSize);
        }

        VkDescriptorPoolCreateInfo poolInfo = {};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = 1;
        poolInfo.pPoolSizes = !poolSizes.empty() ? poolSizes.data() : nullptr;
        poolInfo.poolSizeCount = uint32_t(poolSizes.size());

        // tw2de (build 626, F3): heap layouts above carry UPDATE_AFTER_BIND
        // when descriptor indexing is on, so their pools must be UAB pools
        // whether or not the last range is boundless. This site does not
        // know the layout's range types or the escape; a UAB pool also
        // serving a plain layout is valid Vulkan, the converse is not.
        if (lastRangeIsBoundless || device->getCapabilities().descriptorIndexing) {
            poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        }

        VkResult res = vkCreateDescriptorPool(device->vk, &poolInfo, nullptr, &descriptorPool);
        if (res == VK_SUCCESS) {
            return descriptorPool;
        }
        else {
            fprintf(stderr, "vkCreateDescriptorPool failed with error code 0x%X.\n", res);
            return VK_NULL_HANDLE;
        }
    }

    // VulkanSwapChain

    VulkanSwapChain::VulkanSwapChain(VulkanCommandQueue *commandQueue, const RenderSwapChainDesc &desc) {
        assert(commandQueue != nullptr);
        assert(desc.textureCount > 0);

        this->commandQueue = commandQueue;
        this->desc = desc;
        imageCounts.requested = desc.textureCount;  // re-pinned clamped below

        VkResult res;

#   if defined(_WIN32)
        assert(desc.renderWindow != 0);
        VkWin32SurfaceCreateInfoKHR surfaceCreateInfo = {};
        surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
        surfaceCreateInfo.hwnd = HWND(desc.renderWindow);
        surfaceCreateInfo.hinstance = GetModuleHandle(nullptr);

        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        res = vkCreateWin32SurfaceKHR(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateWin32SurfaceKHR failed with error code 0x%X.\n", res);
            return;
        }
#   elif defined(PLUME_SDL_VULKAN_ENABLED)
        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        SDL_bool sdlRes = SDL_Vulkan_CreateSurface(desc.renderWindow, renderInterface->instance, &surface);
        if (sdlRes == SDL_FALSE) {
            fprintf(stderr, "SDL_Vulkan_CreateSurface failed with error %s.\n", SDL_GetError());
            return;
        }
#   elif defined(__SWITCH__)
        assert(desc.renderWindow != nullptr);
        VkViSurfaceCreateInfoNN surfaceCreateInfo = {};
        surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN;
        surfaceCreateInfo.window = desc.renderWindow;

        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        res = vkCreateViSurfaceNN(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateViSurfaceNN failed with error code 0x%X.\n", res);
            return;
        }
#   elif defined(__ANDROID__)
        assert(desc.renderWindow != nullptr);
        VkAndroidSurfaceCreateInfoKHR surfaceCreateInfo = {};
        surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        surfaceCreateInfo.window = desc.renderWindow;

        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        res = vkCreateAndroidSurfaceKHR(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateAndroidSurfaceKHR failed with error code 0x%X.\n", res);
            return;
        }
#   elif defined(__linux__)
        assert(desc.renderWindow.display != 0);
        assert(desc.renderWindow.window != 0);
        VkXlibSurfaceCreateInfoKHR surfaceCreateInfo = {};
        surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
        surfaceCreateInfo.dpy = desc.renderWindow.display;
        surfaceCreateInfo.window = desc.renderWindow.window;

        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        res = vkCreateXlibSurfaceKHR(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateXlibSurfaceKHR failed with error code 0x%X.\n", res);
            return;
        }
#   elif defined(__APPLE__)
        assert(desc.renderWindow.window != 0);
        assert(desc.renderWindow.view != 0);
        // Creates a wrapper around the window for storing and fetching sizes.
        this->windowWrapper = std::make_unique<CocoaWindow>(desc.renderWindow.window);
        
        VkMetalSurfaceCreateInfoEXT surfaceCreateInfo = {};
        surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT;
        surfaceCreateInfo.pLayer = desc.renderWindow.view;

        VulkanInterface *renderInterface = commandQueue->device->renderInterface;
        res = vkCreateMetalSurfaceEXT(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateMetalSurfaceEXT failed with error code 0x%X.\n", res);
            return;
        }
#   endif

        VkBool32 presentSupported = false;
        VkPhysicalDevice physicalDevice = commandQueue->device->physicalDevice;
        res = vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice, commandQueue->familyIndex, surface, &presentSupported);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkGetPhysicalDeviceSurfaceSupportKHR failed with error code 0x%X.\n", res);
            return;
        }

        if (!presentSupported) {
            fprintf(stderr, "Command queue does not support present.\n");
            return;
        }

        VkSurfaceCapabilitiesKHR surfaceCapabilities = {};
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, surface, &surfaceCapabilities);

        // Pick an alpha compositing mode
        if (surfaceCapabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
            pickedAlphaFlag = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        }
        else if (surfaceCapabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
            pickedAlphaFlag = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        }
        else {
            fprintf(stderr, "No known supported alpha compositing mode\n");
            return;
        }

        // Make sure maxImageCount is never below minImageCount, as it's allowed to be zero.
        surfaceCapabilities.maxImageCount = std::max(surfaceCapabilities.minImageCount, surfaceCapabilities.maxImageCount);

        // Clamp the requested buffer count between the bounds of the surface capabilities.
        this->desc.textureCount = std::clamp(desc.textureCount, surfaceCapabilities.minImageCount, surfaceCapabilities.maxImageCount);
        // tw2de (2026-12-25): pin that clamped request for every later
        // resize. resize() stores the retrieved count in
        // desc.textureCount (actual); without a separate requested
        // count each rebuild asked for at least the previous actual
        // and the driver could hand back more again (4 -> 6 -> 11).
        imageCounts.requested = this->desc.textureCount;

        uint32_t surfaceFormatCount = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &surfaceFormatCount, nullptr);

        std::vector<VkSurfaceFormatKHR> surfaceFormats(surfaceFormatCount);
        vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &surfaceFormatCount, surfaceFormats.data());

        uint32_t presentModeCount = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &presentModeCount, nullptr);

        std::vector<VkPresentModeKHR> presentModes(presentModeCount);
        vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, surface, &presentModeCount, presentModes.data());
        immediatePresentModeSupported = std::find(presentModes.begin(), presentModes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR) != presentModes.end();
        mailboxPresentModeSupported = std::find(presentModes.begin(), presentModes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != presentModes.end();

#if defined(__ANDROID__)
        // tw2de (2026-12-08): the surface offers what it offers; the requested format was not on the list.
        fprintf(stderr, "TW2SwapChain: requested format=%u, %u offered\n", unsigned(toVk(desc.format)),
                surfaceFormatCount);
        for (uint32_t i = 0; i < surfaceFormatCount; i++) {
            fprintf(stderr, "TW2SwapChain:   format=%u colorSpace=%u\n", unsigned(surfaceFormats[i].format),
                    unsigned(surfaceFormats[i].colorSpace));
        }
#endif
        // Check if the format we requested is part of the supported surface formats.
        std::vector<VkSurfaceFormatKHR> compatibleSurfaceFormats;
        VkFormat requestedFormat = toVk(desc.format);
        for (uint32_t i = 0; i < surfaceFormatCount; i++) {
            if (surfaceFormats[i].format == requestedFormat) {
                compatibleSurfaceFormats.emplace_back(surfaceFormats[i]);
                break;
            }
        }

        if (compatibleSurfaceFormats.empty()) {
#if defined(__ANDROID__)
            // tw2de (2026-12-08): this window offers no B8G8R8A8_UNORM at all (an Adreno 640's Android surface lists
            // R8G8B8A8_UNORM and its SRGB, R5G6B5, R16G16B16A16_SFLOAT and A2B10G10R10), and leaving the window without
            // a swapchain leaves it without a picture. Take the first offered format in this preference order instead:
            // the present pass writes component by component, so the colours stay right, and the engine reads the format
            // back from the swapchain images' desc.
            const RenderFormat candidates[] = {RenderFormat::R8G8B8A8_UNORM, RenderFormat::R16G16B16A16_FLOAT};
            for (RenderFormat candidate : candidates) {
                const VkFormat candidateFormat = toVk(candidate);
                for (uint32_t i = 0; i < surfaceFormatCount; i++) {
                    if (surfaceFormats[i].format == candidateFormat) {
                        pickedSurfaceFormat = surfaceFormats[i];
                        this->desc.format = candidate;
                        break;
                    }
                }
                if (pickedSurfaceFormat.format != VK_FORMAT_UNDEFINED) {
                    break;
                }
            }

            if (pickedSurfaceFormat.format == VK_FORMAT_UNDEFINED) {
                fprintf(stderr, "TW2SwapChain: none of the %u offered surface formats is usable.\n", surfaceFormatCount);
                return;
            }

            fprintf(stderr, "TW2SwapChain: no compatible format; using format=%u\n", unsigned(pickedSurfaceFormat.format));
#else
            fprintf(stderr, "No compatible surface formats were found.\n");
            return;
#endif
        }

        // Pick the preferred color space, if not available, pick whatever first shows up on the list.
        for (const VkSurfaceFormatKHR &surfaceFormat : compatibleSurfaceFormats) {
            if (surfaceFormat.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                pickedSurfaceFormat = surfaceFormat;
                break;
            }
        }

        if (pickedSurfaceFormat.format == VK_FORMAT_UNDEFINED) {
            pickedSurfaceFormat = compatibleSurfaceFormats[0];
        }

        // Sets the required presentation mode.
        setVsyncEnabled(true);

        // Pick an alpha compositing mode, prefer opaque over inherit.
        if (surfaceCapabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
            pickedAlphaFlag = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        }
        else if (surfaceCapabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
            pickedAlphaFlag = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        }
        else {
            fprintf(stderr, "No supported alpha compositing mode was found.\n");
            return;
        }

        // Parent command queue should track this swap chain.
        commandQueue->swapChains.insert(this);
    }

    VulkanSwapChain::~VulkanSwapChain() {
        releaseImageViews();
        releaseSwapChain();

        if (surface != VK_NULL_HANDLE) {
            VulkanInterface *renderInterface = commandQueue->device->renderInterface;
            vkDestroySurfaceKHR(renderInterface->instance, surface, nullptr);
        }

        // Remove tracking from the parent command queue.
        commandQueue->swapChains.erase(this);
    }

    bool VulkanSwapChain::present(uint32_t textureIndex, RenderCommandSemaphore **waitSemaphores, uint32_t waitSemaphoreCount) {
        if (Tw2ContainedDrop("vkQueuePresentKHR", 2))
            return false;  // 599 containment
        thread_local std::vector<VkSemaphore> waitSemaphoresVector;
        waitSemaphoresVector.clear();
        for (uint32_t i = 0; i < waitSemaphoreCount; i++) {
            VulkanCommandSemaphore *interfaceSemaphore = (VulkanCommandSemaphore *)(waitSemaphores[i]);
            waitSemaphoresVector.emplace_back(interfaceSemaphore->vk);
        }

        VkPresentInfoKHR presentInfo = {};
        presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        presentInfo.pSwapchains = &vk;
        presentInfo.swapchainCount = 1;
        presentInfo.pImageIndices = &textureIndex;
        presentInfo.pWaitSemaphores = !waitSemaphoresVector.empty() ? waitSemaphoresVector.data() : nullptr;
        presentInfo.waitSemaphoreCount = uint32_t(waitSemaphoresVector.size());

        VkPresentIdKHR presentId = {};
        if (desc.enablePresentWait) {
            assert(commandQueue->device->capabilities.presentWait && "Present wait must be supported by the RenderDevice.");

            currentPresentId++;
            presentId.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
            presentId.pPresentIds = &currentPresentId;
            presentId.swapchainCount = 1;
            presentInfo.pNext = &presentId;
        }
        
        VkResult res;
        {
            const std::scoped_lock queueLock(*commandQueue->queue->mutex);
            Tw2PlumeStageEnter(2);
            res = vkQueuePresentKHR(commandQueue->queue->vk, &presentInfo);
            Tw2PlumeStageExit();
        }
        Tw2NoteVkResult("vkQueuePresentKHR", res, commandQueue->device->vk,
                        commandQueue->device->deviceFaultEnabled, 2);  // 599

#if defined(__APPLE__)
        // Under MoltenVK, VK_SUBOPTIMAL_KHR does not result in a valid state for rendering. We intentionally
        // only check for this error during present to avoid having to synchronize manually against the semaphore
        // signalled by vkAcquireNextImageKHR.
        if (res != VK_SUCCESS) {
#else
        if ((res != VK_SUCCESS) && (res != VK_SUBOPTIMAL_KHR)) {
#endif
            return false;
        }

        return true;
    }

    void VulkanSwapChain::wait() {
        assert(desc.enablePresentWait && "Present wait should've been explicitly enabled during swap chain creation before using the wait function.");

        if (currentPresentId >= desc.maxFrameLatency) {
            constexpr uint64_t waitTimeout = 100000000;
            vkWaitForPresentKHR(commandQueue->device->vk, vk, currentPresentId - (desc.maxFrameLatency - 1), waitTimeout);
        }
    }

    bool VulkanSwapChain::resize() {
        if (Tw2ContainedDrop("vkCreateSwapchainKHR (resize)", 3))
            return false;  // 599 containment: no rebuild on a lost device
#if defined(__ANDROID__)
        // tw2de (2026-12-16): the window this swapchain presents to was replaced. The surface below was created from
        // the old window, whose buffer queue the framework destroyed, so every present against it answers
        // VK_ERROR_SURFACE_LOST_KHR and the screen stays black however good the frame is. Rebuild the surface from the
        // window that is current now. The device, the queue and every texture the guest owns stay as they are.
        if (windowChanged) {
            VulkanInterface *renderInterface = commandQueue->device->renderInterface;
            // The swapchain made from this surface goes first: Vulkan requires a VkSurfaceKHR to outlive every
            // swapchain created from it, and breaking that is what the 612 run answered with 1,476
            // VK_ERROR_NATIVE_WINDOW_IN_USE_KHR (0xC46535FF) failures, one a frame for eleven seconds at a time.
            releaseImageViews();
            releaseSwapChain();
            if (surface != VK_NULL_HANDLE) {
                vkDestroySurfaceKHR(renderInterface->instance, surface, nullptr);
                surface = VK_NULL_HANDLE;
            }
            VkAndroidSurfaceCreateInfoKHR surfaceCreateInfo = {};
            surfaceCreateInfo.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
            surfaceCreateInfo.window = pendingWindow;
            VkResult surfaceRes = vkCreateAndroidSurfaceKHR(renderInterface->instance, &surfaceCreateInfo, nullptr, &surface);
            if (surfaceRes != VK_SUCCESS) {
                fprintf(stderr, "TW2SwapChain: vkCreateAndroidSurfaceKHR on the new window failed with error code 0x%X.\n", surfaceRes);
                return false;
            }
            desc.renderWindow = pendingWindow;
            windowChanged = false;
            releaseSwapChain();
            releaseImageViews();
            // The format list and the present modes belong to the surface, not the device: ask the new one.
            uint32_t formatCount = 0;
            vkGetPhysicalDeviceSurfaceFormatsKHR(commandQueue->device->physicalDevice, surface, &formatCount, nullptr);
            std::vector<VkSurfaceFormatKHR> formats(formatCount);
            vkGetPhysicalDeviceSurfaceFormatsKHR(commandQueue->device->physicalDevice, surface, &formatCount, formats.data());
            uint32_t presentModeCount2 = 0;
            vkGetPhysicalDeviceSurfacePresentModesKHR(commandQueue->device->physicalDevice, surface, &presentModeCount2, nullptr);
            std::vector<VkPresentModeKHR> modes(presentModeCount2);
            vkGetPhysicalDeviceSurfacePresentModesKHR(commandQueue->device->physicalDevice, surface, &presentModeCount2, modes.data());
            immediatePresentModeSupported = std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR) != modes.end();
            mailboxPresentModeSupported = std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != modes.end();
            for (const VkSurfaceFormatKHR &offered : formats) {
                if (offered.format == pickedSurfaceFormat.format) {
                    pickedSurfaceFormat = offered;
                    break;
                }
            }
            fprintf(stderr, "TW2SwapChain: surface rebuilt for the window that replaced the old one (%u formats, %u present modes).\n",
                    formatCount, presentModeCount2);
        }
#endif
        getWindowSize(width, height);

        // Don't recreate the swap chain at all if the window doesn't have a valid size.
        if ((width == 0) || (height == 0)) {
            return false;
        }

        // Destroy any image view references to the current swap chain.
        releaseImageViews();

        // Query surface capabilities to get the valid extent bounds.
        VkSurfaceCapabilitiesKHR surfaceCapabilities = {};
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(commandQueue->device->physicalDevice, surface, &surfaceCapabilities);

        // Clamp the extent to the surface capabilities' min/max bounds.
        // This is required because the window size may differ from the valid surface extent
        // (e.g., due to window decorations, compositor behavior, or timing issues).
        width = std::clamp(width, surfaceCapabilities.minImageExtent.width, surfaceCapabilities.maxImageExtent.width);
        height = std::clamp(height, surfaceCapabilities.minImageExtent.height, surfaceCapabilities.maxImageExtent.height);

        createInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        createInfo.surface = surface;
        // Ask for the pinned request (re-clamped to this surface's
        // bounds), never for the previous actual count.
        const uint32_t requestedImageCount = imageCounts.RequestForCreate(
            surfaceCapabilities.minImageCount, surfaceCapabilities.maxImageCount);
        createInfo.minImageCount = requestedImageCount;
        createInfo.imageFormat = pickedSurfaceFormat.format;
        createInfo.imageColorSpace = pickedSurfaceFormat.colorSpace;
        createInfo.imageExtent.width = width;
        createInfo.imageExtent.height = height;
        createInfo.imageArrayLayers = 1;
        createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        createInfo.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        createInfo.compositeAlpha = pickedAlphaFlag;
        // Build 639: a rebuilt surface may not offer the mode the old one
        // did; never ask vkCreateSwapchainKHR for an unsupported mode.
        if (requiredPresentMode == VK_PRESENT_MODE_MAILBOX_KHR && !mailboxPresentModeSupported)
            requiredPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        if (requiredPresentMode == VK_PRESENT_MODE_IMMEDIATE_KHR && !immediatePresentModeSupported)
            requiredPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        createInfo.presentMode = requiredPresentMode;
        createInfo.clipped = VK_TRUE;
        createInfo.oldSwapchain = vk;

        Tw2PlumeStageEnter(5);
        VkResult res = vkCreateSwapchainKHR(commandQueue->device->vk, &createInfo, nullptr, &vk);
        Tw2PlumeStageExit();
        Tw2NoteVkResult("vkCreateSwapchainKHR", res, commandQueue->device->vk,
                        commandQueue->device->deviceFaultEnabled, 3);  // 599
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateSwapchainKHR failed with error code 0x%X.\n", res);
            return false;
        }

        // Store the chosen present mode to identify later whether the swapchain needs to be recreated.
        createdPresentMode = requiredPresentMode;

        // Reset present counter.
        presentCount = 1;

        if (createInfo.oldSwapchain != VK_NULL_HANDLE) {
            vkDestroySwapchainKHR(commandQueue->device->vk, createInfo.oldSwapchain, nullptr);
        }

        uint32_t retrievedImageCount = 0;
        vkGetSwapchainImagesKHR(commandQueue->device->vk, vk, &retrievedImageCount, nullptr);
        if (retrievedImageCount < requestedImageCount) {
            releaseSwapChain();
            fprintf(stderr, "Image count differs from the texture count.\n");
            return false;
        }

        std::vector<VkImage> images(retrievedImageCount);
        uint32_t imageCount = retrievedImageCount;
        res = vkGetSwapchainImagesKHR(commandQueue->device->vk, vk, &imageCount, images.data());
        if ((res != VK_SUCCESS) || (imageCount < requestedImageCount)) {
            releaseSwapChain();
            fprintf(stderr, "vkGetSwapchainImagesKHR failed with error code 0x%X.\n", res);
            return false;
        }

        // Actual count only: desc.textureCount / textures[] follow what
        // the driver handed back, imageCounts.requested stays pinned
        // so the next resize asks for the same minimum again.
        imageCounts.RecordRetrieved(imageCount);
        desc.textureCount = imageCount;
        fprintf(stderr, "TW2SwapChain: requested %u images, retrieved %u.\n",
                requestedImageCount, imageCount);

        // Assign the swap chain images to the buffer resources.
        textures.resize(desc.textureCount);

        for (uint32_t i = 0; i < desc.textureCount; i++) {
            textures[i] = VulkanTexture(commandQueue->device, images[i]);
            textures[i].desc.dimension = RenderTextureDimension::TEXTURE_2D;
            textures[i].desc.format = desc.format;
            textures[i].desc.width = width;
            textures[i].desc.height = height;
            textures[i].desc.depth = 1;
            textures[i].desc.mipLevels = 1;
            textures[i].desc.arraySize = 1;
            textures[i].desc.flags = RenderTextureFlag::RENDER_TARGET;
            textures[i].fillSubresourceRange();
            textures[i].createImageView(pickedSurfaceFormat.format);
        }

        return true;
    }

    bool VulkanSwapChain::needsResize() const {
#if defined(__ANDROID__)
        // tw2de (2026-12-16): once the window has been replaced, the old one is a released ANativeWindow and asking it
        // its size is a use-after-free. The answer is yes without asking it anything.
        if (windowChanged)
            return true;
#endif
        uint32_t windowWidth, windowHeight;
        getWindowSize(windowWidth, windowHeight);
        return (vk == VK_NULL_HANDLE) || (windowWidth != width) || (windowHeight != height) || (requiredPresentMode != createdPresentMode);
    }

    void VulkanSwapChain::setVsyncEnabled(bool vsyncEnabled) {
        // Immediate mode must be supported and the presentation mode will only be used on the next resize.
        // needsResize() will return as true as long as the created and required present mode do not match.
        if (immediatePresentModeSupported && !vsyncEnabled) {
            requiredPresentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
        // Root-fix movement (post-642): FIFO by default again (628/634
        // delivery: 51-59% duplicates, 15-16 new pictures/s; 642 with
        // MAILBOX+pacing: 69.4%, 12.2/s). Heavy/light presents bunch
        // (light render is cheap), and MAILBOX's single-entry queue
        // drops the queued-but-unshown frame of the pair, so which
        // picture reaches the panel depends on vsync phase. FIFO shows
        // every heavy frame in order; at ~21 presents/s on a 60/120 Hz
        // panel the queue cannot build up. MAILBOX opt-in
        // tw2-mailbox.txt; tw2-no-mailbox.txt still wins.
        else if (mailboxPresentModeSupported && TW2_FlagFilePresent &&
                 TW2_FlagFilePresent("tw2-mailbox.txt") &&
                 !TW2_FlagFilePresent("tw2-no-mailbox.txt")) {
            requiredPresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
            static bool said = false;
            if (!said) {
                said = true;
                TW2_PortLog("[present-mode] MAILBOX (opt-in tw2-mailbox.txt)");
            }
        }
        // FIFO is guaranteed to be supported.
        else {
            requiredPresentMode = VK_PRESENT_MODE_FIFO_KHR;
            static bool said_fifo = false;
            if (!said_fifo) {
                said_fifo = true;
                TW2_PortLog("[present-mode] FIFO (MAILBOX opt-in tw2-mailbox.txt)");
            }
        }
    }

    bool VulkanSwapChain::isVsyncEnabled() const {
        return (createdPresentMode == VK_PRESENT_MODE_FIFO_KHR) || (createdPresentMode == VK_PRESENT_MODE_MAILBOX_KHR);
    }

    uint32_t VulkanSwapChain::getWidth() const {
        return width;
    }

    uint32_t VulkanSwapChain::getHeight() const {
        return height;
    }

    RenderTexture *VulkanSwapChain::getTexture(uint32_t textureIndex) {
        return &textures[textureIndex];
    }

    uint32_t VulkanSwapChain::getTextureCount() const {
        return desc.textureCount;
    }

    RenderWindow VulkanSwapChain::getWindow() const {
        return desc.renderWindow;
    }

    void VulkanSwapChain::setRenderWindow(RenderWindow window) {
#if defined(__ANDROID__)
        if (window == desc.renderWindow)
            return;
        // tw2de (2026-12-16): recorded, not acted on: resize() is where a swapchain is allowed to change, and it runs
        // on the render thread with the frame's list already submitted.
        pendingWindow = window;
        windowChanged = true;
        fprintf(stderr, "TW2SwapChain: the window was replaced; the surface is rebuilt at the next resize.\n");
#else
        (void)window;
#endif
    }

    bool VulkanSwapChain::isEmpty() const {
        return (vk == VK_NULL_HANDLE) || (width == 0) || (height == 0);
    }

    uint32_t VulkanSwapChain::getRefreshRate() const {
        VkRefreshCycleDurationGOOGLE refreshCycle = {};
        VkResult res = vkGetRefreshCycleDurationGOOGLE(commandQueue->device->vk, vk, &refreshCycle);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkGetRefreshCycleDurationGOOGLE failed with error code 0x%X.\n", res);
            return 0;
        }

        return std::lround(1000000000.0 / refreshCycle.refreshDuration);
    }

    void VulkanSwapChain::getWindowSize(uint32_t &dstWidth, uint32_t &dstHeight) const {
#   if defined(_WIN32)
        RECT rect;
        GetClientRect(desc.renderWindow, &rect);
        dstWidth = rect.right - rect.left;
        dstHeight = rect.bottom - rect.top;
#   elif defined(PLUME_SDL_VULKAN_ENABLED)
        SDL_GetWindowSizeInPixels(desc.renderWindow, (int *)(&dstWidth), (int *)(&dstHeight));
#   elif defined(__SWITCH__)
        u32 w = 0, h = 0;
        nwindowGetDimensions(desc.renderWindow, &w, &h);
        dstWidth = w;
        dstHeight = h;
#   elif defined(__ANDROID__)
        dstWidth = ANativeWindow_getWidth(desc.renderWindow);
        dstHeight = ANativeWindow_getHeight(desc.renderWindow);
        // tw2de perf round 2 (2026-12-25): swapchain extent capped to fit
        // 1280x720, aspect preserved (src/tw2_perf_round2.h, F36). The
        // window's buffer geometry is set to the same extent in
        // RenutWindow::Set; capping here too keeps resize()/needsResize()
        // consistent whichever size getWidth reports. Opt-out latched in
        // TW2_SwapchainCapOn (tw2-no-swapchain-cap.txt).
        {
            if (TW2_SwapchainCapOn()) {
                // 688: same extent answer as RenutWindow::Set (reads the
                // tw2-swapchain-cap.txt fit, default 1920x898). The old
                // hard-coded fit 1280x720 never read the flag, so every
                // output-resolution/preset choice produced 1280x598 and
                // Lanczos stayed inside its +-3% gate (687 log).
                unsigned capped_w = dstWidth, capped_h = dstHeight;
                TW2_SwapchainCapExtent(dstWidth, dstHeight,
                                       &capped_w, &capped_h);
                dstWidth = capped_w;
                dstHeight = capped_h;
            }
        }
#   elif defined(__linux__)
        XWindowAttributes attributes;
        XGetWindowAttributes(desc.renderWindow.display, desc.renderWindow.window, &attributes);
        // The attributes width and height members do not include the border.
        dstWidth = attributes.width;
        dstHeight = attributes.height;
#   elif defined(__APPLE__)
        CocoaWindowAttributes attributes;
        windowWrapper->getWindowAttributes(&attributes);
        dstWidth = attributes.width;
        dstHeight = attributes.height;
#   endif
    }

    bool VulkanSwapChain::acquireTexture(RenderCommandSemaphore *signalSemaphore, uint32_t *textureIndex) {
        if (Tw2ContainedDrop("vkAcquireNextImageKHR", 1))
            return false;  // 599 containment
        assert(signalSemaphore != nullptr);

        VulkanCommandSemaphore *interfaceSemaphore = static_cast<VulkanCommandSemaphore *>(signalSemaphore);
        // tw2de (2026-12-25, 592): a finite timeout, not UINT64_MAX. The acquire runs on the render thread inside the
        // present, with State().mutex held (present.cpp:1864) and the item ahead of everything queued behind it - the
        // guest's callback markers and the fences that wait on them included. A surface that never hands an image back
        // (destroyed, occluded, replaced) therefore parked the whole queue for ever: the guest kept spinning on a fence
        // that could not complete and nothing in the log said why. 500 ms is two orders of magnitude above a 30 fps
        // frame's wait for a free image; on a healthy frame the acquire returns at once and nothing changes. VK_TIMEOUT
        // is already a false return here, so the present takes its existing rebuild-and-retry path (present.cpp:1569).
        static constexpr uint64_t kTw2AcquireTimeoutNs = 500ull * 1000ull * 1000ull;
        Tw2PlumeStageEnter(3);
        VkResult res = vkAcquireNextImageKHR(commandQueue->device->vk, vk, kTw2AcquireTimeoutNs, interfaceSemaphore->vk, VK_NULL_HANDLE, textureIndex);
        Tw2PlumeStageExit();
        Tw2NoteVkResult("vkAcquireNextImageKHR", res, commandQueue->device->vk,
                        commandQueue->device->deviceFaultEnabled, 1);  // 599: timeout logged, -4 latches
        if ((res != VK_SUCCESS) && (res != VK_SUBOPTIMAL_KHR)) {
            return false;
        }

        return true;
    }

    void VulkanSwapChain::releaseSwapChain() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroySwapchainKHR(commandQueue->device->vk, vk, nullptr);
            vk = VK_NULL_HANDLE;
        }
    }

    void VulkanSwapChain::releaseImageViews() {
        for (VulkanTexture &texture : textures) {
            if (texture.imageView != VK_NULL_HANDLE) {
                vkDestroyImageView(commandQueue->device->vk, texture.imageView, nullptr);
                texture.imageView = VK_NULL_HANDLE;
            }
        }
    }

    // VulkanFramebuffer
    
    VulkanFramebuffer::VulkanFramebuffer(VulkanDevice *device, const RenderFramebufferDesc &desc) {
        assert(device != nullptr);

        this->device = device;
        depthAttachmentReadOnly = desc.depthAttachmentReadOnly;

        VkResult res;
        std::vector<VkAttachmentDescription> attachments;
        std::vector<VkAttachmentReference> colorReferences;
        std::vector<VkImageView> imageViews;
        VkAttachmentReference depthReference = {};
        for (uint32_t i = 0; i < desc.colorAttachmentsCount; i++) {
            const VulkanTexture *colorAttachment;
            VkImageView colorAttachmentImageView;
            RenderFormat colorAttachmentFormat;
            if (desc.colorAttachmentViews && desc.colorAttachmentViews[i]) {
                const VulkanTextureView* colorAttachmentView = static_cast<const VulkanTextureView *>(desc.colorAttachmentViews[i]);
                colorAttachment = colorAttachmentView->texture;
                colorAttachmentImageView = colorAttachmentView->vk;
                colorAttachmentFormat = colorAttachmentView->desc.format;
            } else {
                colorAttachment = static_cast<const VulkanTexture *>(desc.colorAttachments[i]);
                colorAttachmentImageView = colorAttachment->imageView;
                colorAttachmentFormat = colorAttachment->desc.format;
            }
            assert((colorAttachment->desc.flags & RenderTextureFlag::RENDER_TARGET) && "Color attachment must be a render target.");
            colorAttachments.emplace_back(colorAttachment);
            imageViews.emplace_back(colorAttachmentImageView);

            if (i == 0) {
                width = uint32_t(colorAttachment->desc.width);
                height = colorAttachment->desc.height;
            }

            VkAttachmentReference reference = {};
            reference.attachment = uint32_t(attachments.size());
            reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            colorReferences.emplace_back(reference);

            VkAttachmentDescription attachment = {};
            attachment.format = toVk(colorAttachmentFormat);
            attachment.samples = VkSampleCountFlagBits(colorAttachment->desc.multisampling.sampleCount);
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachments.emplace_back(attachment);
        }

        if (desc.depthAttachment != nullptr || desc.depthAttachmentView != nullptr) {
            VkImageView depthAttachmentImageView;
            RenderTextureViewDesc depthAttachmentViewDesc;
            if (desc.depthAttachmentView != nullptr) {
                const VulkanTextureView* depthAttachmentView = static_cast<const VulkanTextureView *>(desc.depthAttachmentView);
                depthAttachment = depthAttachmentView->texture;
                depthAttachmentImageView = depthAttachmentView->vk;
                depthAttachmentViewDesc = depthAttachmentView->desc;
            } else {
                depthAttachment = static_cast<const VulkanTexture *>(desc.depthAttachment);
                depthAttachmentImageView = depthAttachment->imageView;
                depthAttachmentViewDesc.format = depthAttachment->desc.format;
                depthAttachmentViewDesc.dimension = RenderTextureDimensionToView(depthAttachment->desc.dimension);
            }
            if (RenderFormatIsDepth(depthAttachmentViewDesc.format) && RenderFormatIsStencil(depthAttachmentViewDesc.format)) {
                // Base image view is configured for sampling depth. For framebuffer attachment,
                // create a separate view configured for both depth and stencil.
                depthAttachmentView = std::make_unique<VulkanTextureView>(depthAttachment, depthAttachmentViewDesc);
                depthAttachmentImageView = depthAttachmentView->vk;
            }
            assert((depthAttachment->desc.flags & RenderTextureFlag::DEPTH_TARGET) && "Depth attachment must be a depth target.");
            imageViews.emplace_back(depthAttachmentImageView);

            if (desc.colorAttachmentsCount == 0) {
                width = uint32_t(depthAttachment->desc.width);
                height = depthAttachment->desc.height;
            }

            depthReference.attachment = uint32_t(attachments.size());
            depthReference.layout = desc.depthAttachmentReadOnly ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

            // Upgrade the operations to NONE if supported. Fixes the following validation issue: https://github.com/KhronosGroup/Vulkan-ValidationLayers/issues/2349
            // We prefer to just ignore this potential hazard on older Vulkan versions as it just seems to be an edge case for some hardware.
            const bool preferNoneForReadOnly = desc.depthAttachmentReadOnly && device->loadStoreOpNoneSupported;
            VkAttachmentDescription attachment = {};
            attachment.format = toVk(depthAttachmentViewDesc.format);
            attachment.samples = VkSampleCountFlagBits(depthAttachment->desc.multisampling.sampleCount);
            attachment.loadOp = preferNoneForReadOnly ? VK_ATTACHMENT_LOAD_OP_NONE_EXT : VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = preferNoneForReadOnly ? VK_ATTACHMENT_STORE_OP_NONE_EXT : VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp = attachment.loadOp;
            attachment.stencilStoreOp = attachment.storeOp;
            attachment.initialLayout = depthReference.layout;
            attachment.finalLayout = depthReference.layout;
            attachments.emplace_back(attachment);
        }

        VkSubpassDescription subpass = {};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.pColorAttachments = !colorReferences.empty() ? colorReferences.data() : nullptr;
        subpass.colorAttachmentCount = uint32_t(colorReferences.size());

        if (desc.depthAttachment != nullptr || desc.depthAttachmentView != nullptr) {
            subpass.pDepthStencilAttachment = &depthReference;
        }

        VkRenderPassCreateInfo passInfo = {};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        passInfo.pAttachments = attachments.data();
        passInfo.attachmentCount = uint32_t(attachments.size());
        passInfo.pSubpasses = &subpass;
        passInfo.subpassCount = 1;
        passInfo.pDependencies = Tw2ByRegionDeps(passInfo.dependencyCount);  // mandate1231d opt-in

        res = vkCreateRenderPass(device->vk, &passInfo, nullptr, &renderPass);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateRenderPass failed with error code 0x%X.\n", res);
            return;
        }
        attachmentDescs = attachments;  // tw2de clear-load variant base

        VkFramebufferCreateInfo fbInfo = {};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = renderPass;
        fbInfo.pAttachments = imageViews.data();
        fbInfo.attachmentCount = uint32_t(imageViews.size());
        fbInfo.width = width;
        fbInfo.height = height;
        fbInfo.layers = 1;

        res = vkCreateFramebuffer(device->vk, &fbInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateFramebuffer failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanFramebuffer::~VulkanFramebuffer() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(device->vk, vk, nullptr);
        }

        for (auto &entry : clearLoadPasses) {
            if (entry.second != VK_NULL_HANDLE) {
                vkDestroyRenderPass(device->vk, entry.second, nullptr);
            }
        }
        if (renderPass != VK_NULL_HANDLE) {
            vkDestroyRenderPass(device->vk, renderPass, nullptr);
        }
    }

    VkRenderPass VulkanFramebuffer::clearLoadRenderPass(uint32_t clearMask, uint32_t noneMask) const {
        const uint64_t key = uint64_t(clearMask) | (uint64_t(noneMask) << 32);
        const auto cached = clearLoadPasses.find(key);
        if (cached != clearLoadPasses.end()) {
            return cached->second;
        }
        // Copy the base descriptions and flip only the masked
        // attachments to CLEAR. Formats, samples, store ops, layouts
        // and the subpass are identical, so the variant is compatible
        // with this framebuffer and with pipelines created against the
        // base (or pipeline-owned LOAD) pass: render-pass
        // compatibility does not require matching load/store ops.
        std::vector<VkAttachmentDescription> attachments = attachmentDescs;
        std::vector<VkAttachmentReference> colorReferences;
        VkAttachmentReference depthReference = {};
        const uint32_t colorCount = uint32_t(colorAttachments.size());
        for (uint32_t i = 0; i < colorCount; i++) {
            VkAttachmentReference reference = {};
            reference.attachment = i;
            reference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            colorReferences.emplace_back(reference);
            if (clearMask & tw2_clear_load::ColorBit(i)) {
                attachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            } else if (noneMask & tw2_clear_load::ColorBit(i)) {
                // work689: bound, write-masked off, contents preserved.
                attachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_NONE_EXT;
                attachments[i].storeOp = VK_ATTACHMENT_STORE_OP_NONE_EXT;
            }
        }
        VkSubpassDescription subpass = {};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.pColorAttachments = !colorReferences.empty() ? colorReferences.data() : nullptr;
        subpass.colorAttachmentCount = uint32_t(colorReferences.size());
        if (depthAttachment != nullptr) {
            depthReference.attachment = colorCount;
            depthReference.layout = depthAttachmentReadOnly ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            subpass.pDepthStencilAttachment = &depthReference;
            if (clearMask & tw2_clear_load::kDepthBit) {
                attachments[colorCount].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                attachments[colorCount].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            } else if (noneMask & tw2_clear_load::kDepthBit) {
                attachments[colorCount].loadOp = VK_ATTACHMENT_LOAD_OP_NONE_EXT;
                attachments[colorCount].storeOp = VK_ATTACHMENT_STORE_OP_NONE_EXT;
                attachments[colorCount].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_NONE_EXT;
                attachments[colorCount].stencilStoreOp = VK_ATTACHMENT_STORE_OP_NONE_EXT;
            }
        }
        VkRenderPassCreateInfo passInfo = {};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        passInfo.pAttachments = !attachments.empty() ? attachments.data() : nullptr;
        passInfo.attachmentCount = uint32_t(attachments.size());
        passInfo.pSubpasses = &subpass;
        passInfo.subpassCount = 1;
        passInfo.pDependencies = Tw2ByRegionDeps(passInfo.dependencyCount);  // mandate1231d opt-in
        VkRenderPass variant = VK_NULL_HANDLE;
        const VkResult res = vkCreateRenderPass(device->vk, &passInfo, nullptr, &variant);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateRenderPass (clear-load) failed with error code 0x%X.\n", res);
            variant = VK_NULL_HANDLE;
        }
        clearLoadPasses.emplace(key, variant);
        return variant;
    }

    uint32_t VulkanFramebuffer::getWidth() const {
        return width;
    }

    uint32_t VulkanFramebuffer::getHeight() const {
        return height;
    }

    bool VulkanFramebuffer::contains(const VulkanTexture *attachment) const {
        assert(attachment != nullptr);

        for (uint32_t i = 0; i < colorAttachments.size(); i++) {
            if (colorAttachments[i] == attachment) {
                return true;
            }
        }

        return (depthAttachment == attachment);
    }

    // mandate1231e: pre-UBWC attachment bytes of one pass over this
    // framebuffer (the [pass-merge] avoided-traffic estimate; same
    // arithmetic as the [gpu-passes] accounting in
    // checkActiveRenderPass).
    static uint64_t Tw2FramebufferAttachmentBytes(const VulkanFramebuffer *framebuffer) {
        if (framebuffer == nullptr)
            return 0;
        const uint64_t area = uint64_t(framebuffer->width) * framebuffer->height;
        uint64_t bytes = 0;
        for (const VulkanTexture *tex : framebuffer->colorAttachments)
            bytes += area * RenderFormatSize(tex->desc.format) *
                     uint32_t(tex->desc.multisampling.sampleCount);
        if (framebuffer->depthAttachment != nullptr) {
            const VulkanTexture *tex = framebuffer->depthAttachment;
            bytes += area * RenderFormatSize(tex->desc.format) *
                     uint32_t(tex->desc.multisampling.sampleCount);
        }
        return bytes;
    }

    // VulkanQueryPool

    VulkanQueryPool::VulkanQueryPool(VulkanDevice *device, uint32_t queryCount) {
        assert(device != nullptr);
        assert(queryCount > 0);

        this->device = device;

        VkQueryPoolCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        createInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
        createInfo.queryCount = queryCount;
        
        VkResult res = vkCreateQueryPool(device->vk, &createInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateQueryPool failed with error code 0x%X.\n", res);
            return;
        }
        
        results.resize(queryCount);
    }

    VulkanQueryPool::~VulkanQueryPool() {
        vkDestroyQueryPool(device->vk, vk, nullptr);
    }

    void VulkanQueryPool::queryResults() {
	    VkResult res = vkGetQueryPoolResults(device->vk, vk, 0, uint32_t(results.size()), sizeof(uint64_t) * results.size(), results.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkGetQueryPoolResults failed with error code 0x%X.\n", res);
            return;
        }

        // Conversion sourced from Godot Engine's Vulkan Rendering Driver.
        auto mult64to128 = [](uint64_t u, uint64_t v, uint64_t &h, uint64_t &l) {
            uint64_t u1 = (u & 0xffffffff);
            uint64_t v1 = (v & 0xffffffff);
            uint64_t t = (u1 * v1);
            uint64_t w3 = (t & 0xffffffff);
            uint64_t k = (t >> 32);
    
            u >>= 32;
            t = (u * v1) + k;
            k = (t & 0xffffffff);
            uint64_t w1 = (t >> 32);
    
            v >>= 32;
            t = (u1 * v) + k;
            k = (t >> 32);
    
            h = (u * v) + w1 + k;
            l = (t << 32) + w3;
        };

        // Convert results to timestamps.
        constexpr uint64_t shift_bits = 16;
        double timestampPeriod = double(device->physicalDeviceProperties.limits.timestampPeriod);
        uint64_t h = 0, l = 0;
        for (uint64_t &result : results) {
            mult64to128(result, uint64_t(timestampPeriod * double(1 << shift_bits)), h, l);
            result = l;
            result >>= shift_bits;
            result |= h << (64 - shift_bits);
        }
    }

    const uint64_t *VulkanQueryPool::getResults() const {
        return results.data();
    }

    uint32_t VulkanQueryPool::getCount() const {
        return uint32_t(results.size());
    }

    // VulkanCommandList

    VulkanCommandList::VulkanCommandList(VulkanCommandQueue *queue) {
        assert(queue != nullptr);

        this->queue = queue;

        VkCommandPoolCreateInfo poolInfo = {};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = queue->device->queueFamilyIndices[toFamilyIndex(queue->type)];

        VkResult res = vkCreateCommandPool(queue->device->vk, &poolInfo, nullptr, &commandPool);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateCommandPool failed with error code 0x%X.\n", res);
            return;
        }

        VkCommandBufferAllocateInfo allocateInfo = {};
        allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocateInfo.commandPool = commandPool;
        allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocateInfo.commandBufferCount = 1;

        res = vkAllocateCommandBuffers(queue->device->vk, &allocateInfo, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkAllocateCommandBuffers failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanCommandList::~VulkanCommandList() {
        if (vk != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(queue->device->vk, commandPool, 1, &vk);
        }

        if (commandPool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(queue->device->vk, commandPool, nullptr);
        }
    }

    void VulkanCommandList::begin() {
        pendingClearMask = 0;  // reset discards recorded work, pending clears included
        pendingNoneMask = 0;   // work689: likewise
        vkResetCommandBuffer(vk, 0);

        VkCommandBufferBeginInfo beginInfo = {};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        VkResult res = vkBeginCommandBuffer(vk, &beginInfo);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkBeginCommandBuffer failed with error code 0x%X.\n", res);
            return;
        }
    }

    void VulkanCommandList::end() {
        endActiveRenderPass();

        VkResult res = vkEndCommandBuffer(vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkEndCommandBuffer failed with error code 0x%X.\n", res);
            return;
        }

        targetFramebuffer = nullptr;
        activeComputePipelineLayout = nullptr;
        activeGraphicsPipelineLayout = nullptr;
        activeRaytracingPipelineLayout = nullptr;
    }

    void VulkanCommandList::barriers(RenderBarrierStages stages, const RenderBufferBarrier *bufferBarriers, uint32_t bufferBarriersCount, const RenderTextureBarrier *textureBarriers, uint32_t textureBarriersCount) {
        assert((bufferBarriersCount == 0) || (bufferBarriers != nullptr));
        assert((textureBarriersCount == 0) || (textureBarriers != nullptr));

        if ((bufferBarriersCount == 0) && (textureBarriersCount == 0)) {
            return;
        }

        // mandate1231e pass-merge (see counters above): classify first.
        // A read->read barrier with no Vulkan layout change is dropped
        // in the loop below; if that is all there is, the pass (or the
        // pending clear) is left exactly as it was instead of paying
        // a STORE+LOAD break for a no-op. A real barrier that touches
        // none of the pending clear's attachments likewise leaves the
        // clear deferred; one that touches an attachment flushes it
        // first, in recorded order, as before.
        const bool merge = !Tw2PassMergeOptOut();
        auto droppable = [merge](const VulkanTexture *texture, RenderTextureLayout layout) {
            return merge && Tw2LayoutReadOnly(texture->textureLayout) && Tw2LayoutReadOnly(layout) &&
                   toImageLayout(texture->textureLayout) == toImageLayout(layout);
        };
        bool anyReal = bufferBarriersCount != 0;
        bool touchesTarget = false;
        for (uint32_t i = 0; i < textureBarriersCount; i++) {
            const VulkanTexture *texture = static_cast<const VulkanTexture *>(textureBarriers[i].texture);
            if (!droppable(texture, textureBarriers[i].layout))
                anyReal = true;
            if (targetFramebuffer != nullptr && targetFramebuffer->contains(texture))
                touchesTarget = true;
        }
        if (!anyReal) {
            for (uint32_t i = 0; i < textureBarriersCount; i++) {
                VulkanTexture *texture = static_cast<VulkanTexture *>(textureBarriers[i].texture);
                texture->textureLayout = textureBarriers[i].layout;
                texture->barrierStages = stages;
                g_tw2_merge_read_read.fetch_add(1, std::memory_order_relaxed);
            }
            Tw2PassMergeNote(0);
            return;
        }
        if (activeRenderPass != VK_NULL_HANDLE && !touchesTarget &&
            bufferBarriersCount == 0 && targetFramebuffer != nullptr) {
            const uint64_t breaks =
                g_tw2_barrier_pass_breaks.fetch_add(1, std::memory_order_relaxed) + 1;
            const uint64_t bytes = g_tw2_barrier_pass_break_bytes.fetch_add(
                                       Tw2FramebufferAttachmentBytes(targetFramebuffer),
                                       std::memory_order_relaxed) +
                                   Tw2FramebufferAttachmentBytes(targetFramebuffer);
            if (breaks <= 2 || (breaks % 8192) == 0) {
                char line[224];
                std::snprintf(line, sizeof(line),
                              "[pass-break] %llu barrier batches ended a pass touching none of "
                              "its attachments (~%llu MB attachment round-trip, pre-UBWC)",
                              static_cast<unsigned long long>(breaks),
                              static_cast<unsigned long long>(bytes >> 20));
                TW2_PortLog(line);
            }
        }
        if (merge && pendingClearMask != 0 && activeRenderPass == VK_NULL_HANDLE &&
            targetFramebuffer != nullptr && !touchesTarget) {
            g_tw2_merge_clear_survived.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
        } else {
            endActiveRenderPass();
        }
        g_tw2_barrier_calls.fetch_add(1, std::memory_order_relaxed);  // mandate1231d [gpu-passes]

        const bool geometryEnabled = queue->device->capabilities.geometryShader;
        const bool rtEnabled = queue->device->capabilities.raytracing;
        // tw2de lean barriers (F43): BOTTOM_OF_PIPE leaves the dst mask
        // when the declared stages name the next use; PRESENT targets
        // and undeclared stages keep the old maximal mask exactly.
        const bool leanOptOut = Tw2LeanBarrierOptOut();
        bool anyPresent = false;
        for (uint32_t i = 0; i < textureBarriersCount; i++)
            anyPresent |= textureBarriers[i].layout == RenderTextureLayout::PRESENT;
        const VkPipelineStageFlags declaredDstStages = toStageFlags(stages, geometryEnabled, rtEnabled);
        const bool dropDstBottom = tw2_lean_barrier::DropDstBottom(declaredDstStages != 0, anyPresent, leanOptOut);
        VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkPipelineStageFlags dstStageMask = (dropDstBottom ? 0 : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT) | declaredDstStages;
        bool narrowedAccess = false;
        thread_local std::vector<VkBufferMemoryBarrier> bufferMemoryBarriers;
        thread_local std::vector<VkImageMemoryBarrier> imageMemoryBarriers;
        bufferMemoryBarriers.clear();
        imageMemoryBarriers.clear();

        for (uint32_t i = 0; i < bufferBarriersCount; i++) {
            const RenderBufferBarrier &bufferBarrier = bufferBarriers[i];
            VulkanBuffer *interfaceBuffer = static_cast<VulkanBuffer *>(bufferBarrier.buffer);
            VkBufferMemoryBarrier bufferMemoryBarrier = {};
            bufferMemoryBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            bufferMemoryBarrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; // TODO
            bufferMemoryBarrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; // TODO
            bufferMemoryBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bufferMemoryBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bufferMemoryBarrier.buffer = interfaceBuffer->vk;
            bufferMemoryBarrier.offset = 0;
            bufferMemoryBarrier.size = interfaceBuffer->desc.size;
            bufferMemoryBarriers.emplace_back(bufferMemoryBarrier);
            srcStageMask |= toStageFlags(interfaceBuffer->barrierStages, geometryEnabled, rtEnabled);
            interfaceBuffer->barrierStages = stages;
        }

        for (uint32_t i = 0; i < textureBarriersCount; i++) {
            const RenderTextureBarrier &textureBarrier = textureBarriers[i];
            VulkanTexture *interfaceTexture = static_cast<VulkanTexture *>(textureBarrier.texture);
            if (droppable(interfaceTexture, textureBarrier.layout)) {
                // mandate1231e: read->read, same Vulkan layout (above).
                interfaceTexture->textureLayout = textureBarrier.layout;
                interfaceTexture->barrierStages = stages;
                g_tw2_merge_read_read.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            VkImageMemoryBarrier imageMemoryBarrier = {};
            imageMemoryBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            imageMemoryBarrier.image = interfaceTexture->vk;
            // tw2de lean barriers (F43): direction-only narrowing from
            // the layouts (src/tw2_lean_barrier.h). A read-only side
            // claims no writes; write sides stay maximal.
            const tw2_lean_barrier::Access srcAccess = tw2_lean_barrier::SrcAccess(
                Tw2LayoutReadOnly(interfaceTexture->textureLayout),
                interfaceTexture->textureLayout == RenderTextureLayout::UNKNOWN, leanOptOut);
            const tw2_lean_barrier::Access dstAccess = tw2_lean_barrier::DstAccess(
                Tw2LayoutReadOnly(textureBarrier.layout), leanOptOut);
            narrowedAccess |= srcAccess != tw2_lean_barrier::Access::Maximal ||
                              dstAccess != tw2_lean_barrier::Access::Maximal;
            imageMemoryBarrier.srcAccessMask = Tw2BarrierAccess(srcAccess);
            imageMemoryBarrier.dstAccessMask = Tw2BarrierAccess(dstAccess);
            imageMemoryBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            imageMemoryBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            imageMemoryBarrier.oldLayout = toImageLayout(interfaceTexture->textureLayout);
            imageMemoryBarrier.newLayout = toImageLayout(textureBarrier.layout);
            imageMemoryBarrier.subresourceRange.levelCount = interfaceTexture->desc.mipLevels;
            imageMemoryBarrier.subresourceRange.layerCount = interfaceTexture->desc.arraySize;
            imageMemoryBarrier.subresourceRange.aspectMask = toAspectFlags(interfaceTexture->desc.format, interfaceTexture->desc.flags);
            imageMemoryBarriers.emplace_back(imageMemoryBarrier);
            srcStageMask |= toStageFlags(interfaceTexture->barrierStages, geometryEnabled, rtEnabled);
            interfaceTexture->textureLayout = textureBarrier.layout;
            interfaceTexture->barrierStages = stages;
        }
        
        if (bufferMemoryBarriers.empty() && imageMemoryBarriers.empty()) {
            return;
        }

        Tw2LeanBarrierNote(narrowedAccess, dropDstBottom);
        vkCmdPipelineBarrier(vk, srcStageMask, dstStageMask, 0, 0, nullptr, uint32_t(bufferMemoryBarriers.size()), bufferMemoryBarriers.data(), uint32_t(imageMemoryBarriers.size()), imageMemoryBarriers.data());
    }

    void VulkanCommandList::dispatch(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ) {
        endActiveRenderPass();  // tw2de clear-load: flush pending clear in recorded order (also ends any pass, as Vulkan requires)
        assert(activeComputePipelineLayout != nullptr);

        vkCmdDispatch(vk, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
    }

    void VulkanCommandList::traceRays(uint32_t width, uint32_t height, uint32_t depth, RenderBufferReference shaderBindingTable, const RenderShaderBindingGroupsInfo &shaderBindingGroupsInfo) {
        endActiveRenderPass();  // tw2de clear-load: flush pending clear in recorded order (also ends any pass, as Vulkan requires)
        const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(shaderBindingTable.ref);
        assert(interfaceBuffer != nullptr);
        assert((interfaceBuffer->desc.flags & RenderBufferFlag::SHADER_BINDING_TABLE) && "Buffer must allow being used as a shader binding table.");
        assert(activeRaytracingPipelineLayout != nullptr);

        VkBufferDeviceAddressInfo tableAddressInfo = {};
        tableAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        tableAddressInfo.buffer = interfaceBuffer->vk;

        const VkDeviceAddress tableAddress = ResolveBufferDeviceAddress(queue->device, tableAddressInfo.buffer) + shaderBindingTable.offset;
        const RenderShaderBindingGroupInfo &rayGen = shaderBindingGroupsInfo.rayGen;
        const RenderShaderBindingGroupInfo &miss = shaderBindingGroupsInfo.miss;
        const RenderShaderBindingGroupInfo &hitGroup = shaderBindingGroupsInfo.hitGroup;
        const RenderShaderBindingGroupInfo &callable = shaderBindingGroupsInfo.callable;
        VkStridedDeviceAddressRegionKHR rayGenSbt = {};
        VkStridedDeviceAddressRegionKHR missSbt = {};
        VkStridedDeviceAddressRegionKHR hitSbt = {};
        VkStridedDeviceAddressRegionKHR callableSbt = {};
        rayGenSbt.deviceAddress = (rayGen.size > 0) ? (tableAddress + rayGen.offset + rayGen.startIndex * rayGen.stride) : 0;
        rayGenSbt.size = rayGen.stride; // RayGen is a special case where the size must be the same as the stride.
        rayGenSbt.stride = rayGen.stride;
        missSbt.deviceAddress = (miss.size > 0) ? (tableAddress + miss.offset + miss.startIndex * miss.stride) : 0;
        missSbt.size = miss.size;
        missSbt.stride = miss.stride;
        hitSbt.deviceAddress = (hitGroup.size > 0) ? (tableAddress + hitGroup.offset + hitGroup.startIndex * hitGroup.stride) : 0;
        hitSbt.size = hitGroup.size;
        hitSbt.stride = hitGroup.stride;
        callableSbt.deviceAddress = (callable.size > 0) ? (tableAddress + callable.offset + callable.startIndex * callable.stride) : 0;
        callableSbt.size = callable.size;
        callableSbt.stride = callable.stride;
        vkCmdTraceRaysKHR(vk, &rayGenSbt, &missSbt, &hitSbt, &callableSbt, width, height, depth);
    }

    void VulkanCommandList::drawInstanced(uint32_t vertexCountPerInstance, uint32_t instanceCount, uint32_t startVertexLocation, uint32_t startInstanceLocation) {
        assert(activeGraphicsPipelineLayout != nullptr);
        // mandate1231e: a zero-count draw writes nothing (and samples
        // no occlusion query); do not begin a pass -- LOAD+STORE of
        // every attachment -- to record it. A pending clear stays
        // deferred for the next real draw.
        if ((vertexCountPerInstance == 0 || instanceCount == 0) && !Tw2PassMergeOptOut()) {
            g_tw2_vk_draws.fetch_add(1, std::memory_order_relaxed);
            g_tw2_vk_draws_empty.fetch_add(1, std::memory_order_relaxed);
            g_tw2_merge_empty_draw.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(0);
            return;
        }
        checkActiveRenderPass();

        g_tw2_vk_draws.fetch_add(1, std::memory_order_relaxed);
        g_tw2_vk_draw_vertices.fetch_add(uint64_t(vertexCountPerInstance) * instanceCount, std::memory_order_relaxed);
        if (vertexCountPerInstance == 0 || instanceCount == 0)
            g_tw2_vk_draws_empty.fetch_add(1, std::memory_order_relaxed);
        vkCmdDraw(vk, vertexCountPerInstance, instanceCount, startVertexLocation, startInstanceLocation);
    }
    
    void VulkanCommandList::drawIndexedInstanced(uint32_t indexCountPerInstance, uint32_t instanceCount, uint32_t startIndexLocation, int32_t baseVertexLocation, uint32_t startInstanceLocation) {
        assert(activeGraphicsPipelineLayout != nullptr);
        if ((indexCountPerInstance == 0 || instanceCount == 0) && !Tw2PassMergeOptOut()) {
            g_tw2_vk_draw_indexed.fetch_add(1, std::memory_order_relaxed);
            g_tw2_vk_draw_indexed_empty.fetch_add(1, std::memory_order_relaxed);
            g_tw2_merge_empty_draw.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(0);
            return;
        }
        checkActiveRenderPass();

        g_tw2_vk_draw_indexed.fetch_add(1, std::memory_order_relaxed);
        g_tw2_vk_draw_indexed_indices.fetch_add(uint64_t(indexCountPerInstance) * instanceCount, std::memory_order_relaxed);
        if (indexCountPerInstance == 0 || instanceCount == 0)
            g_tw2_vk_draw_indexed_empty.fetch_add(1, std::memory_order_relaxed);
        vkCmdDrawIndexed(vk, indexCountPerInstance, instanceCount, startIndexLocation, baseVertexLocation, startInstanceLocation);
    }

    void VulkanCommandList::setPipeline(const RenderPipeline *pipeline) {
        assert(pipeline != nullptr);

        const VulkanPipeline *interfacePipeline = static_cast<const VulkanPipeline *>(pipeline);
        switch (interfacePipeline->type) {
        case VulkanPipeline::Type::Compute: {
            const VulkanComputePipeline *computePipeline = static_cast<const VulkanComputePipeline *>(interfacePipeline);
            vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_COMPUTE, computePipeline->vk);
            break;
        }
        case VulkanPipeline::Type::Graphics: {
            const VulkanGraphicsPipeline *graphicsPipeline = static_cast<const VulkanGraphicsPipeline *>(interfacePipeline);
            vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, graphicsPipeline->vk);
            break;
        }
        case VulkanPipeline::Type::Raytracing: {
            const VulkanRaytracingPipeline *raytracingPipeline = static_cast<const VulkanRaytracingPipeline *>(interfacePipeline);
            vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, raytracingPipeline->vk);
            break;
        }
        default:
            assert(false && "Unknown pipeline type.");
            break;
        }
    }

    void VulkanCommandList::setComputePipelineLayout(const RenderPipelineLayout *pipelineLayout) {
        assert(pipelineLayout != nullptr);

        activeComputePipelineLayout = static_cast<const VulkanPipelineLayout *>(pipelineLayout);
    }

    void VulkanCommandList::setComputePushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) {
        assert(activeComputePipelineLayout != nullptr);
        assert(rangeIndex < activeComputePipelineLayout->pushConstantRanges.size());
        
        const VkPushConstantRange &range = activeComputePipelineLayout->pushConstantRanges[rangeIndex];
        vkCmdPushConstants(vk, activeComputePipelineLayout->vk, range.stageFlags & VK_SHADER_STAGE_COMPUTE_BIT, range.offset + offset, size == 0 ? range.size : size, data);
    }

    void VulkanCommandList::setComputeDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        setDescriptorSet(VK_PIPELINE_BIND_POINT_COMPUTE, activeComputePipelineLayout, descriptorSet, setIndex);
    }

    void VulkanCommandList::setGraphicsPipelineLayout(const RenderPipelineLayout *pipelineLayout) {
        assert(pipelineLayout != nullptr);

        activeGraphicsPipelineLayout = static_cast<const VulkanPipelineLayout *>(pipelineLayout);
    }

    void VulkanCommandList::setGraphicsPushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) {
        assert(activeGraphicsPipelineLayout != nullptr);
        assert(rangeIndex < activeGraphicsPipelineLayout->pushConstantRanges.size());

        const VkPushConstantRange &range = activeGraphicsPipelineLayout->pushConstantRanges[rangeIndex];
        vkCmdPushConstants(vk, activeGraphicsPipelineLayout->vk, range.stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS, range.offset + offset, size == 0 ? range.size : size, data);
    }

    void VulkanCommandList::setGraphicsDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        setDescriptorSet(VK_PIPELINE_BIND_POINT_GRAPHICS, activeGraphicsPipelineLayout, descriptorSet, setIndex);
    }

    // Mandate 1231g movement (multi-set descriptor batch): the draw's constant
    // sets 1-3 each hold exactly one CONSTANT_BUFFER_DYNAMIC descriptor
    // (pipeline.cpp's layout: one addConstantBufferDynamic(0) per set), so a
    // run of changed consecutive sets binds with one vkCmdBindDescriptorSets
    // instead of one per set: firstSet + setCount, the sets in order, and
    // setCount dynamic offsets (Vulkan takes one offset per dynamic
    // descriptor in binding order; one per set here). Final bound state is
    // exactly the per-set binds'; no command is recorded between them, so
    // the intermediate state was unobservable. Anything outside that shape
    // (no layout, a null set, a run past the layout, >8 sets) falls back to
    // the per-set calls verbatim.
    void VulkanCommandList::setGraphicsDescriptorSetsDynamic(uint32_t firstSetIndex, RenderDescriptorSet *const *descriptorSets,
                                                             const uint32_t *dynamicOffsets, uint32_t setCount) {
        if (activeGraphicsPipelineLayout == nullptr || setCount == 0 || setCount > 8 ||
            firstSetIndex + setCount > activeGraphicsPipelineLayout->descriptorSetLayouts.size()) {
            for (uint32_t i = 0; i < setCount; i++)
                setGraphicsDescriptorSetDynamic(descriptorSets[i], firstSetIndex + i, &dynamicOffsets[i], 1);
            return;
        }
        VkDescriptorSet vkSets[8];
        for (uint32_t i = 0; i < setCount; i++) {
            if (descriptorSets[i] == nullptr) {
                for (uint32_t j = 0; j < setCount; j++)
                    setGraphicsDescriptorSetDynamic(descriptorSets[j], firstSetIndex + j, &dynamicOffsets[j], 1);
                return;
            }
            vkSets[i] = static_cast<const VulkanDescriptorSet *>(descriptorSets[i])->vk;
        }
        vkCmdBindDescriptorSets(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, activeGraphicsPipelineLayout->vk,
                                firstSetIndex, setCount, vkSets, setCount, dynamicOffsets);
    }

    void VulkanCommandList::setGraphicsRootDescriptor(RenderBufferReference bufferReference, uint32_t rootDescriptorIndex) {
        assert(false && "Root descriptors are not supported in Vulkan.");
    }

    void VulkanCommandList::setRaytracingPipelineLayout(const RenderPipelineLayout *pipelineLayout) {
        assert(pipelineLayout != nullptr);

        activeRaytracingPipelineLayout = static_cast<const VulkanPipelineLayout *>(pipelineLayout);
    }

    void VulkanCommandList::setRaytracingPushConstants(uint32_t rangeIndex, const void *data, uint32_t offset, uint32_t size) {
        assert(activeRaytracingPipelineLayout != nullptr);
        assert(rangeIndex < activeRaytracingPipelineLayout->pushConstantRanges.size());

        const VkPushConstantRange &range = activeRaytracingPipelineLayout->pushConstantRanges[rangeIndex];
        const VkShaderStageFlags raytracingStageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR |
            VK_SHADER_STAGE_MISS_BIT_KHR | VK_SHADER_STAGE_INTERSECTION_BIT_KHR | VK_SHADER_STAGE_CALLABLE_BIT_KHR;

        vkCmdPushConstants(vk, activeRaytracingPipelineLayout->vk, range.stageFlags & raytracingStageFlags, range.offset + offset, size == 0 ? range.size : size, data);
    }

    void VulkanCommandList::setRaytracingDescriptorSet(RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        setDescriptorSet(VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, activeRaytracingPipelineLayout, descriptorSet, setIndex);
    }

    void VulkanCommandList::setIndexBuffer(const RenderIndexBufferView *view) {
        if (view != nullptr) {
            const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(view->buffer.ref);
            vkCmdBindIndexBuffer(vk, (interfaceBuffer != nullptr) ? interfaceBuffer->vk : VK_NULL_HANDLE, view->buffer.offset, toIndexType(view->format));
        }
    }

    void VulkanCommandList::setVertexBuffers(uint32_t startSlot, const RenderVertexBufferView *views, uint32_t viewCount, const RenderInputSlot *inputSlots) {
        if ((views != nullptr) && (viewCount > 0)) {
            // Input slots aren't actually used by Vulkan as the stride is baked into the pipeline, but we validate it for the sake of consistency with D3D12.
            assert(inputSlots != nullptr);

            thread_local std::vector<VkBuffer> bufferVector;
            thread_local std::vector<VkDeviceSize> offsetVector;
            bufferVector.clear();
            offsetVector.clear();
            for (uint32_t i = 0; i < viewCount; i++) {
                const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(views[i].buffer.ref);
                if ((interfaceBuffer == nullptr) && !queue->device->nullDescriptorSupported) {
                    interfaceBuffer = static_cast<const VulkanBuffer *>(queue->device->nullBuffer.get());
                }

                bufferVector.emplace_back((interfaceBuffer != nullptr) ? interfaceBuffer->vk : VK_NULL_HANDLE);
                offsetVector.emplace_back(views[i].buffer.offset);
            }

            vkCmdBindVertexBuffers(vk, startSlot, viewCount, bufferVector.data(), offsetVector.data());
        }
    }

    void VulkanCommandList::setViewports(const RenderViewport *viewports, uint32_t count) {
        if (count > 1) {
            thread_local std::vector<VkViewport> viewportVector;
            viewportVector.clear();

            for (uint32_t i = 0; i < count; i++) {
                viewportVector.emplace_back(VkViewport{ viewports[i].x, viewports[i].y, viewports[i].width, viewports[i].height, viewports[i].minDepth, viewports[i].maxDepth });
            }

            if (!viewportVector.empty()) {
                vkCmdSetViewport(vk, 0, uint32_t(viewportVector.size()), viewportVector.data());
            }
        }
        else {
            // Single element fast path.
            VkViewport viewport = VkViewport{ viewports[0].x, viewports[0].y, viewports[0].width, viewports[0].height, viewports[0].minDepth, viewports[0].maxDepth };
            vkCmdSetViewport(vk, 0, 1, &viewport);
        }
    }

    void VulkanCommandList::setScissors(const RenderRect *scissorRects, uint32_t count) {
        if (count > 1) {
            thread_local std::vector<VkRect2D> scissorVector;
            scissorVector.clear();

            for (uint32_t i = 0; i < count; i++) {
                scissorVector.emplace_back(VkRect2D{ VkOffset2D{ scissorRects[i].left, scissorRects[i].top }, VkExtent2D{ uint32_t(scissorRects[i].right - scissorRects[i].left), uint32_t(scissorRects[i].bottom - scissorRects[i].top) } });
            }

            if (!scissorVector.empty()) {
                vkCmdSetScissor(vk, 0, uint32_t(scissorVector.size()), scissorVector.data());
            }
        }
        else {
            // Single element fast path.
            VkRect2D scissor = VkRect2D{ VkOffset2D{ scissorRects[0].left, scissorRects[0].top }, VkExtent2D{ uint32_t(scissorRects[0].right - scissorRects[0].left), uint32_t(scissorRects[0].bottom - scissorRects[0].top) } };
            vkCmdSetScissor(vk, 0, 1, &scissor);
        }
    }

    void VulkanCommandList::setFramebuffer(const RenderFramebuffer *framebuffer) {
        // mandate1231e: re-binding the target already bound ended the
        // pass for nothing (STORE now, LOAD at the next draw; or a
        // clear-only pass when a clear was pending). The target did
        // not change, so keep the pass / pending clear. Anything that
        // must observe the attachments still ends or flushes first:
        // barriers and copies/resolves touching them, a different
        // target, end().
        if (!Tw2PassMergeOptOut() &&
            static_cast<const VulkanFramebuffer *>(framebuffer) == targetFramebuffer) {
            if (activeRenderPass != VK_NULL_HANDLE || pendingClearMask != 0) {
                g_tw2_merge_same_fb.fetch_add(1, std::memory_order_relaxed);
                Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
            }
            return;
        }
        endActiveRenderPass();

        if (framebuffer != nullptr) {
            const VulkanFramebuffer *interfaceFramebuffer = static_cast<const VulkanFramebuffer *>(framebuffer);
            targetFramebuffer = interfaceFramebuffer;
        }
        else {
            targetFramebuffer = nullptr;
        }
    }

    void VulkanCommandList::setDepthBias(float depthBias, float depthBiasClamp, float slopeScaledDepthBias) {
        vkCmdSetDepthBias(vk, depthBias, depthBiasClamp, slopeScaledDepthBias);
    }

    static void clearCommonRectVector(uint32_t width, uint32_t height, const RenderRect *clearRects, uint32_t clearRectsCount, std::vector<VkClearRect> &rectVector) {
        rectVector.clear();

        if (clearRectsCount > 0) {
            for (uint32_t i = 0; i < clearRectsCount; i++) {
                VkClearRect clearRect;
                clearRect.rect.offset.x = clearRects[i].left;
                clearRect.rect.offset.y = clearRects[i].top;
                clearRect.rect.extent.width = clearRects[i].right - clearRects[i].left;
                clearRect.rect.extent.height = clearRects[i].bottom - clearRects[i].top;
                clearRect.baseArrayLayer = 0;
                clearRect.layerCount = 1;
                rectVector.emplace_back(clearRect);
            }
        }
        else {
            VkClearRect clearRect;
            clearRect.rect.offset.x = 0;
            clearRect.rect.offset.y = 0;
            clearRect.rect.extent.width = width;
            clearRect.rect.extent.height = height;
            clearRect.baseArrayLayer = 0;
            clearRect.layerCount = 1;
            rectVector.emplace_back(clearRect);
        }
    }

    // tw2de clear-load: does this clear cover every texel of the
    // framebuffer? No rects means the whole framebuffer (see
    // clearCommonRectVector); one covering rect counts, overshoot
    // included; several rects are left to the old path.
    static bool ClearCoversFramebuffer(const VulkanFramebuffer *framebuffer, const RenderRect *clearRects, uint32_t clearRectsCount) {
        if (clearRectsCount == 0) {
            return true;
        }
        if (clearRectsCount != 1) {
            return false;
        }
        return tw2_clear_load::RectCoversFramebuffer(clearRects[0].left, clearRects[0].top, clearRects[0].right, clearRects[0].bottom,
                                                     framebuffer->getWidth(), framebuffer->getHeight());
    }

    void VulkanCommandList::clearColor(uint32_t attachmentIndex, RenderColor colorValue, const RenderRect *clearRects, uint32_t clearRectsCount) {
        assert(targetFramebuffer != nullptr);
        assert(attachmentIndex < targetFramebuffer->colorAttachments.size());
        assert((clearRectsCount == 0) || (clearRects != nullptr));

        // Defer a full-framebuffer clear recorded before the pass
        // begins: it becomes loadOp CLEAR at the begin (checkActive-
        // RenderPass), discarding the LOAD it would have overwritten.
        // A repeat clear of the same attachment just replaces the
        // pending value, as two recorded clears would.
        if (tw2_clear_load::CanDeferColorClear(activeRenderPass != VK_NULL_HANDLE,
                                               ClearCoversFramebuffer(targetFramebuffer, clearRects, clearRectsCount),
                                               attachmentIndex, uint32_t(targetFramebuffer->colorAttachments.size()),
                                               Tw2ClearLoadOptOut())) {
            auto &rgba = pendingClearValues[attachmentIndex].color.float32;
            rgba[0] = colorValue.r;
            rgba[1] = colorValue.g;
            rgba[2] = colorValue.b;
            rgba[3] = colorValue.a;
            pendingClearMask |= tw2_clear_load::ColorBit(attachmentIndex);
            return;
        }

        checkActiveRenderPass();

        thread_local std::vector<VkClearRect> rectVector;
        clearCommonRectVector(targetFramebuffer->getWidth(), targetFramebuffer->getHeight(), clearRects, clearRectsCount, rectVector);

        VkClearAttachment attachment = {};
        auto &rgba = attachment.clearValue.color.float32;
        rgba[0] = colorValue.r;
        rgba[1] = colorValue.g;
        rgba[2] = colorValue.b;
        rgba[3] = colorValue.a;
        attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        attachment.colorAttachment = attachmentIndex;
        vkCmdClearAttachments(vk, 1, &attachment, uint32_t(rectVector.size()), rectVector.data());
    }

    void VulkanCommandList::clearDepthStencil(bool clearDepth, bool clearStencil, float depthValue, uint32_t stencilValue, const RenderRect *clearRects, uint32_t clearRectsCount) {
        assert(targetFramebuffer != nullptr);
        assert((clearRectsCount == 0) || (clearRects != nullptr));

        const VulkanTexture *depth = targetFramebuffer->depthAttachment;
        if (tw2_clear_load::CanDeferDepthClear(activeRenderPass != VK_NULL_HANDLE,
                                               ClearCoversFramebuffer(targetFramebuffer, clearRects, clearRectsCount),
                                               clearDepth, clearStencil,
                                               depth != nullptr && RenderFormatIsStencil(depth->desc.format),
                                               targetFramebuffer->depthAttachmentReadOnly,
                                               depth != nullptr, Tw2ClearLoadOptOut())) {
            auto &value = pendingClearValues[tw2_clear_load::DepthClearValueIndex(uint32_t(targetFramebuffer->colorAttachments.size()))].depthStencil;
            value.depth = depthValue;
            value.stencil = stencilValue;
            pendingClearMask |= tw2_clear_load::kDepthBit;
            return;
        }

        checkActiveRenderPass();

        thread_local std::vector<VkClearRect> rectVector;
        clearCommonRectVector(targetFramebuffer->getWidth(), targetFramebuffer->getHeight(), clearRects, clearRectsCount, rectVector);

        VkClearAttachment attachment = {};
        attachment.clearValue.depthStencil.depth = depthValue;
        attachment.clearValue.depthStencil.stencil = stencilValue;

        if (clearDepth) {
            attachment.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        }
        if (clearStencil) {
            attachment.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }

        vkCmdClearAttachments(vk, 1, &attachment, uint32_t(rectVector.size()), rectVector.data());
    }

    void VulkanCommandList::copyBufferRegion(RenderBufferReference dstBuffer, RenderBufferReference srcBuffer, uint64_t size) {
        // mandate1231e: buffer work cannot touch the pending clear's
        // attachments; keep the clear deferred (see barriers()).
        if (!Tw2PassMergeOptOut() && pendingClearMask != 0 &&
            activeRenderPass == VK_NULL_HANDLE && targetFramebuffer != nullptr) {
            g_tw2_merge_clear_survived.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
        } else {
            endActiveRenderPass();
        }

        assert(dstBuffer.ref != nullptr);
        assert(srcBuffer.ref != nullptr);

        const VulkanBuffer *interfaceDstBuffer = static_cast<const VulkanBuffer *>(dstBuffer.ref);
        const VulkanBuffer *interfaceSrcBuffer = static_cast<const VulkanBuffer *>(srcBuffer.ref);
        VkBufferCopy bufferCopy = {};
        bufferCopy.dstOffset = dstBuffer.offset;
        bufferCopy.srcOffset = srcBuffer.offset;
        bufferCopy.size = size;
        vkCmdCopyBuffer(vk, interfaceSrcBuffer->vk, interfaceDstBuffer->vk, 1, &bufferCopy);
    }

    void VulkanCommandList::copyTextureRegion(const RenderTextureCopyLocation &dstLocation, const RenderTextureCopyLocation &srcLocation, uint32_t dstX, uint32_t dstY, uint32_t dstZ, const RenderBox *srcBox) {
        assert(dstLocation.type != RenderTextureCopyType::UNKNOWN);
        assert(srcLocation.type != RenderTextureCopyType::UNKNOWN);

        const VulkanTexture *dstTexture = static_cast<const VulkanTexture *>(dstLocation.texture);
        const VulkanTexture *srcTexture = static_cast<const VulkanTexture *>(srcLocation.texture);
        // mandate1231e: a copy disjoint from the pending clear's
        // attachments leaves the clear deferred (see barriers()).
        if (!Tw2PassMergeOptOut() && pendingClearMask != 0 &&
            activeRenderPass == VK_NULL_HANDLE && targetFramebuffer != nullptr &&
            (dstTexture == nullptr || !targetFramebuffer->contains(dstTexture)) &&
            (srcTexture == nullptr || !targetFramebuffer->contains(srcTexture))) {
            g_tw2_merge_clear_survived.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
        } else {
            endActiveRenderPass();
        }
        const VulkanBuffer *dstBuffer = static_cast<const VulkanBuffer *>(dstLocation.buffer);
        const VulkanBuffer *srcBuffer = static_cast<const VulkanBuffer *>(srcLocation.buffer);
        if ((dstLocation.type == RenderTextureCopyType::SUBRESOURCE) && (srcLocation.type == RenderTextureCopyType::PLACED_FOOTPRINT)) {
            assert(dstTexture != nullptr);
            assert(srcBuffer != nullptr);

            const uint32_t blockWidth = RenderFormatBlockWidth(dstTexture->desc.format);
            VkBufferImageCopy imageCopy = {};
            imageCopy.bufferOffset = srcLocation.placedFootprint.offset;
            imageCopy.bufferRowLength = ((srcLocation.placedFootprint.rowWidth + blockWidth - 1) / blockWidth) * blockWidth;
            imageCopy.bufferImageHeight = ((srcLocation.placedFootprint.height + blockWidth - 1) / blockWidth) * blockWidth;
            imageCopy.imageSubresource.aspectMask = toAspectFlags(dstTexture->desc.format, dstTexture->desc.flags);
            imageCopy.imageSubresource.baseArrayLayer = dstLocation.subresource.arrayIndex;
            imageCopy.imageSubresource.layerCount = 1;
            imageCopy.imageSubresource.mipLevel = dstLocation.subresource.mipLevel;
            imageCopy.imageOffset.x = dstX;
            imageCopy.imageOffset.y = dstY;
            imageCopy.imageOffset.z = dstZ;
            imageCopy.imageExtent.width = srcLocation.placedFootprint.width;
            imageCopy.imageExtent.height = srcLocation.placedFootprint.height;
            imageCopy.imageExtent.depth = srcLocation.placedFootprint.depth;
            vkCmdCopyBufferToImage(vk, srcBuffer->vk, dstTexture->vk, toImageLayout(dstTexture->textureLayout), 1, &imageCopy);
        }
        else if ((dstLocation.type == RenderTextureCopyType::PLACED_FOOTPRINT) && (srcLocation.type == RenderTextureCopyType::SUBRESOURCE)) {
            // tw2de Tier 1 repro: image -> buffer readback was missing; it fell
            // into the image->image branch and dereferenced a null dstTexture.
            assert(srcTexture != nullptr);
            assert(dstBuffer != nullptr);

            const uint32_t blockWidth = RenderFormatBlockWidth(srcTexture->desc.format);
            VkBufferImageCopy imageCopy = {};
            imageCopy.bufferOffset = dstLocation.placedFootprint.offset;
            imageCopy.bufferRowLength = ((dstLocation.placedFootprint.rowWidth + blockWidth - 1) / blockWidth) * blockWidth;
            imageCopy.bufferImageHeight = ((dstLocation.placedFootprint.height + blockWidth - 1) / blockWidth) * blockWidth;
            imageCopy.imageSubresource.aspectMask = toAspectFlags(srcTexture->desc.format, srcTexture->desc.flags);
            imageCopy.imageSubresource.baseArrayLayer = srcLocation.subresource.arrayIndex;
            imageCopy.imageSubresource.layerCount = 1;
            imageCopy.imageSubresource.mipLevel = srcLocation.subresource.mipLevel;
            if (srcBox != nullptr) {
                imageCopy.imageOffset.x = srcBox->left;
                imageCopy.imageOffset.y = srcBox->top;
                imageCopy.imageOffset.z = srcBox->front;
                imageCopy.imageExtent.width = srcBox->right - srcBox->left;
                imageCopy.imageExtent.height = srcBox->bottom - srcBox->top;
                imageCopy.imageExtent.depth = srcBox->back - srcBox->front;
            } else {
                imageCopy.imageExtent.width = dstLocation.placedFootprint.width;
                imageCopy.imageExtent.height = dstLocation.placedFootprint.height;
                imageCopy.imageExtent.depth = dstLocation.placedFootprint.depth;
            }
            vkCmdCopyImageToBuffer(vk, srcTexture->vk, toImageLayout(srcTexture->textureLayout), dstBuffer->vk, 1, &imageCopy);
        }
        else {
            VkImageCopy imageCopy = {};
            imageCopy.srcSubresource.aspectMask = toAspectFlags(srcTexture->desc.format, srcTexture->desc.flags);
            imageCopy.srcSubresource.baseArrayLayer = srcLocation.subresource.arrayIndex;
            imageCopy.srcSubresource.layerCount = 1;
            imageCopy.srcSubresource.mipLevel = srcLocation.subresource.mipLevel;
            imageCopy.dstSubresource.aspectMask = toAspectFlags(dstTexture->desc.format, dstTexture->desc.flags);
            imageCopy.dstSubresource.baseArrayLayer = dstLocation.subresource.arrayIndex;
            imageCopy.dstSubresource.layerCount = 1;
            imageCopy.dstSubresource.mipLevel = dstLocation.subresource.mipLevel;
            imageCopy.dstOffset.x = dstX;
            imageCopy.dstOffset.y = dstY;
            imageCopy.dstOffset.z = dstZ;

            if (srcBox != nullptr) {
                imageCopy.srcOffset.x = srcBox->left;
                imageCopy.srcOffset.y = srcBox->top;
                imageCopy.srcOffset.z = srcBox->front;
                imageCopy.extent.width = srcBox->right - srcBox->left;
                imageCopy.extent.height = srcBox->bottom - srcBox->top;
                imageCopy.extent.depth = srcBox->back - srcBox->front;
            }
            else {
                imageCopy.srcOffset.x = 0;
                imageCopy.srcOffset.y = 0;
                imageCopy.srcOffset.z = 0;
                imageCopy.extent.width = srcTexture->desc.width;
                imageCopy.extent.height = srcTexture->desc.height;
                imageCopy.extent.depth = srcTexture->desc.depth;
            }

            vkCmdCopyImage(vk, srcTexture->vk, toImageLayout(srcTexture->textureLayout), dstTexture->vk, toImageLayout(dstTexture->textureLayout), 1, &imageCopy);
        }
    }

    void VulkanCommandList::copyBuffer(const RenderBuffer *dstBuffer, const RenderBuffer *srcBuffer) {
        if (!Tw2PassMergeOptOut() && pendingClearMask != 0 &&
            activeRenderPass == VK_NULL_HANDLE && targetFramebuffer != nullptr) {
            g_tw2_merge_clear_survived.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
        } else {
            endActiveRenderPass();
        }

        assert(dstBuffer != nullptr);
        assert(srcBuffer != nullptr);
        
        const VulkanBuffer *interfaceDstBuffer = static_cast<const VulkanBuffer *>(dstBuffer);
        const VulkanBuffer *interfaceSrcBuffer = static_cast<const VulkanBuffer *>(srcBuffer);
        VkBufferCopy bufferCopy = {};
        bufferCopy.dstOffset = 0;
        bufferCopy.srcOffset = 0;
        bufferCopy.size = interfaceDstBuffer->desc.size;
        vkCmdCopyBuffer(vk, interfaceSrcBuffer->vk, interfaceDstBuffer->vk, 1, &bufferCopy);
    }

    void VulkanCommandList::copyTexture(const RenderTexture *dstTexture, const RenderTexture *srcTexture) {
        if (!Tw2PassMergeOptOut() && pendingClearMask != 0 &&
            activeRenderPass == VK_NULL_HANDLE && targetFramebuffer != nullptr &&
            !targetFramebuffer->contains(static_cast<const VulkanTexture *>(dstTexture)) &&
            !targetFramebuffer->contains(static_cast<const VulkanTexture *>(srcTexture))) {
            g_tw2_merge_clear_survived.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
        } else {
            endActiveRenderPass();
        }

        assert(dstTexture != nullptr);
        assert(srcTexture != nullptr);

        thread_local std::vector<VkImageCopy> imageCopies;
        imageCopies.clear();

        const VulkanTexture *dst = static_cast<const VulkanTexture *>(dstTexture);
        const VulkanTexture *src = static_cast<const VulkanTexture *>(srcTexture);
        VkImageLayout srcLayout = toImageLayout(src->textureLayout);
        VkImageLayout dstLayout = toImageLayout(dst->textureLayout);
        VkImageCopy imageCopy = {};
        imageCopy.srcSubresource.aspectMask = toAspectFlags(src->desc.format, src->desc.flags);
        imageCopy.srcSubresource.baseArrayLayer = 0;
        imageCopy.srcSubresource.layerCount = 1;
        imageCopy.dstSubresource.aspectMask = toAspectFlags(dst->desc.format, dst->desc.flags);
        imageCopy.dstSubresource.baseArrayLayer = 0;
        imageCopy.dstSubresource.layerCount = 1;
        imageCopy.extent.width = uint32_t(dst->desc.width);
        imageCopy.extent.height = dst->desc.height;
        imageCopy.extent.depth = dst->desc.depth;

        assert(dst->desc.mipLevels > 0);
        assert(src->desc.mipLevels == dst->desc.mipLevels);

        for (uint32_t i = 0; i < dst->desc.mipLevels; i++) {
            imageCopy.srcSubresource.mipLevel = i;
            imageCopy.dstSubresource.mipLevel = i;
            imageCopies.emplace_back(imageCopy);
        }

        vkCmdCopyImage(vk, src->vk, srcLayout, dst->vk, dstLayout, uint32_t(imageCopies.size()), imageCopies.data());
    }

    void VulkanCommandList::resolveTexture(const RenderTexture *dstTexture, const RenderTexture *srcTexture) {
        resolveTextureRegion(dstTexture, 0, 0, srcTexture, nullptr, RenderResolveMode::AVERAGE);
    }

    void VulkanCommandList::resolveTextureRegion(const RenderTexture *dstTexture, uint32_t dstX, uint32_t dstY, const RenderTexture *srcTexture, const RenderRect *srcRect, RenderResolveMode resolveMode) {
        assert(dstTexture != nullptr);
        assert(srcTexture != nullptr);
        assert(resolveMode == RenderResolveMode::AVERAGE && "Vulkan only supports AVERAGE resolve mode.");

        thread_local std::vector<VkImageResolve> imageResolves;
        imageResolves.clear();

        const VulkanTexture *dst = static_cast<const VulkanTexture *>(dstTexture);
        const VulkanTexture *src = static_cast<const VulkanTexture *>(srcTexture);
        // mandate1231e: vkCmdResolveImage is illegal inside a render
        // pass and must observe a pending clear of its source; this
        // was the one copy entry point that never ended/flushed
        // (callers' preceding RESOLVE_SOURCE barrier masked it). A
        // resolve disjoint from the pending clear's attachments
        // leaves the clear deferred, like the other copies.
        if (!Tw2PassMergeOptOut() && pendingClearMask != 0 &&
            activeRenderPass == VK_NULL_HANDLE && targetFramebuffer != nullptr &&
            !targetFramebuffer->contains(dst) && !targetFramebuffer->contains(src)) {
            g_tw2_merge_clear_survived.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
        } else {
            endActiveRenderPass();
        }
        VkImageLayout srcLayout = toImageLayout(src->textureLayout);
        VkImageLayout dstLayout = toImageLayout(dst->textureLayout);
        VkImageResolve imageResolve = {};
        imageResolve.srcSubresource.aspectMask = toAspectFlags(src->desc.format, src->desc.flags);
        imageResolve.srcSubresource.baseArrayLayer = 0;
        imageResolve.srcSubresource.layerCount = 1;
        imageResolve.dstOffset.x = dstX;
        imageResolve.dstOffset.y = dstY;
        imageResolve.dstSubresource.aspectMask = toAspectFlags(dst->desc.format, dst->desc.flags);
        imageResolve.dstSubresource.baseArrayLayer = 0;
        imageResolve.dstSubresource.layerCount = 1;
        imageResolve.extent.depth = dst->desc.depth;

        if (srcRect != nullptr) {
            imageResolve.srcOffset.x = srcRect->left;
            imageResolve.srcOffset.y = srcRect->top;
            imageResolve.extent.width = (srcRect->right - srcRect->left);
            imageResolve.extent.height = (srcRect->bottom - srcRect->top);
        }
        else {
            imageResolve.extent.width = uint32_t(dst->desc.width);
            imageResolve.extent.height = dst->desc.height;
        }

        assert(dst->desc.mipLevels > 0);
        assert(src->desc.mipLevels == dst->desc.mipLevels);

        for (uint32_t i = 0; i < dst->desc.mipLevels; i++) {
            imageResolve.srcSubresource.mipLevel = i;
            imageResolve.dstSubresource.mipLevel = i;
            imageResolves.emplace_back(imageResolve);
        }

        vkCmdResolveImage(vk, src->vk, srcLayout, dst->vk, dstLayout, uint32_t(imageResolves.size()), imageResolves.data());
    }
    
    void VulkanCommandList::buildBottomLevelAS(const RenderAccelerationStructure *dstAccelerationStructure, RenderBufferReference scratchBuffer, const RenderBottomLevelASBuildInfo &buildInfo) {
        endActiveRenderPass();  // tw2de clear-load: flush pending clear in recorded order (also ends any pass, as Vulkan requires)
        assert(dstAccelerationStructure != nullptr);
        assert(scratchBuffer.ref != nullptr);

        const VulkanAccelerationStructure *interfaceAccelerationStructure = static_cast<const VulkanAccelerationStructure *>(dstAccelerationStructure);
        assert(interfaceAccelerationStructure->type == RenderAccelerationStructureType::BOTTOM_LEVEL);

        const VulkanBuffer *interfaceScratchBuffer = static_cast<const VulkanBuffer *>(scratchBuffer.ref);
        assert((interfaceScratchBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_SCRATCH) && "Scratch buffer must be allowed.");

        VkBufferDeviceAddressInfo scratchAddressInfo = {};
        scratchAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        scratchAddressInfo.buffer = interfaceScratchBuffer->vk;

        VkAccelerationStructureBuildGeometryInfoKHR buildGeometryInfo = {};
        buildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildGeometryInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        buildGeometryInfo.flags = toRTASBuildFlags(buildInfo.preferFastBuild, buildInfo.preferFastTrace);
        buildGeometryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildGeometryInfo.dstAccelerationStructure = interfaceAccelerationStructure->vk;
        buildGeometryInfo.scratchData.deviceAddress = ResolveBufferDeviceAddress(queue->device, scratchAddressInfo.buffer) + scratchBuffer.offset;
        buildGeometryInfo.pGeometries = reinterpret_cast<const VkAccelerationStructureGeometryKHR *>(buildInfo.buildData.data());
        buildGeometryInfo.geometryCount = buildInfo.meshCount;

        VkAccelerationStructureBuildRangeInfoKHR buildRangeInfo = {};
        buildRangeInfo.primitiveCount = buildInfo.primitiveCount;
        buildRangeInfo.primitiveOffset = 0;
        buildRangeInfo.firstVertex = 0;
        buildRangeInfo.transformOffset = 0;

        VkAccelerationStructureBuildRangeInfoKHR *buildRangeInfoPtr = &buildRangeInfo;
        vkCmdBuildAccelerationStructuresKHR(vk, 1, &buildGeometryInfo, &buildRangeInfoPtr);
    }

    void VulkanCommandList::buildTopLevelAS(const RenderAccelerationStructure *dstAccelerationStructure, RenderBufferReference scratchBuffer, RenderBufferReference instancesBuffer, const RenderTopLevelASBuildInfo &buildInfo) {
        endActiveRenderPass();  // tw2de clear-load: flush pending clear in recorded order (also ends any pass, as Vulkan requires)
        assert(dstAccelerationStructure != nullptr);
        assert(scratchBuffer.ref != nullptr);
        assert(instancesBuffer.ref != nullptr);

        const VulkanAccelerationStructure *interfaceAccelerationStructure = static_cast<const VulkanAccelerationStructure *>(dstAccelerationStructure);
        assert(interfaceAccelerationStructure->type == RenderAccelerationStructureType::TOP_LEVEL);

        const VulkanBuffer *interfaceScratchBuffer = static_cast<const VulkanBuffer *>(scratchBuffer.ref);
        assert((interfaceScratchBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_SCRATCH) && "Scratch buffer must be allowed.");

        VkBufferDeviceAddressInfo scratchAddressInfo = {};
        scratchAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        scratchAddressInfo.buffer = interfaceScratchBuffer->vk;

        const VulkanBuffer *interfaceInstancesBuffer = static_cast<const VulkanBuffer *>(instancesBuffer.ref);
        assert((interfaceInstancesBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT) && "Acceleration structure input must be allowed.");

        VkBufferDeviceAddressInfo instancesAddressInfo = {};
        instancesAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        instancesAddressInfo.buffer = interfaceInstancesBuffer->vk;

        VkAccelerationStructureGeometryKHR topGeometry = {};
        topGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        topGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;

        VkAccelerationStructureGeometryInstancesDataKHR &instancesData = topGeometry.geometry.instances;
        instancesData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        instancesData.data.deviceAddress = ResolveBufferDeviceAddress(queue->device, instancesAddressInfo.buffer) + instancesBuffer.offset;

        VkAccelerationStructureBuildGeometryInfoKHR buildGeometryInfo = {};
        buildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildGeometryInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        buildGeometryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildGeometryInfo.dstAccelerationStructure = interfaceAccelerationStructure->vk;
        buildGeometryInfo.scratchData.deviceAddress = ResolveBufferDeviceAddress(queue->device, scratchAddressInfo.buffer) + scratchBuffer.offset;
        buildGeometryInfo.pGeometries = &topGeometry;
        buildGeometryInfo.geometryCount = 1;

        VkAccelerationStructureBuildRangeInfoKHR buildRangeInfo = {};
        buildRangeInfo.primitiveCount = buildInfo.instanceCount;
        buildRangeInfo.primitiveOffset = 0;
        buildRangeInfo.firstVertex = 0;
        buildRangeInfo.transformOffset = 0;

        VkAccelerationStructureBuildRangeInfoKHR *buildRangeInfoPtr = &buildRangeInfo;
        vkCmdBuildAccelerationStructuresKHR(vk, 1, &buildGeometryInfo, &buildRangeInfoPtr);
    }

    void VulkanCommandList::discardTexture(const RenderTexture* texture) {
        // Not required in Vulkan.
    }

    void VulkanCommandList::preserveAttachment(const RenderTexture* texture) {
        // work689: only meaningful before the pass begins, on an
        // attachment of the bound framebuffer. Anything else is the
        // old LOAD+STORE exactly (never DONT_CARE: contents survive).
        if (texture == nullptr || targetFramebuffer == nullptr ||
            activeRenderPass != VK_NULL_HANDLE ||
            !queue->device->loadStoreOpNoneSupported) {
            return;
        }
        const VulkanTexture *attachment = static_cast<const VulkanTexture *>(texture);
        for (uint32_t i = 0; i < targetFramebuffer->colorAttachments.size(); i++) {
            if (targetFramebuffer->colorAttachments[i] == attachment) {
                pendingNoneMask |= tw2_clear_load::ColorBit(i);
                return;
            }
        }
        if (targetFramebuffer->depthAttachment == attachment)
            pendingNoneMask |= tw2_clear_load::kDepthBit;
    }

    void VulkanCommandList::resetQueryPool(const RenderQueryPool *queryPool, uint32_t queryFirstIndex, uint32_t queryCount) {
        assert(queryPool != nullptr);

        const VulkanQueryPool *interfaceQueryPool = static_cast<const VulkanQueryPool *>(queryPool);
        vkCmdResetQueryPool(vk, interfaceQueryPool->vk, queryFirstIndex, queryCount);
    }

    void VulkanCommandList::writeTimestamp(const RenderQueryPool *queryPool, uint32_t queryIndex) {
        assert(queryPool != nullptr);

        const VulkanQueryPool *interfaceQueryPool = static_cast<const VulkanQueryPool *>(queryPool);
        vkCmdWriteTimestamp(vk, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, interfaceQueryPool->vk, queryIndex);
    }

    void VulkanCommandList::checkActiveRenderPass() {
        assert(targetFramebuffer != nullptr);

        if (activeRenderPass == VK_NULL_HANDLE) {
            VkRenderPassBeginInfo beginInfo = {};
            beginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            beginInfo.renderPass = targetFramebuffer->renderPass;
            beginInfo.framebuffer = targetFramebuffer->vk;
            beginInfo.renderArea.extent.width = targetFramebuffer->width;
            beginInfo.renderArea.extent.height = targetFramebuffer->height;
            // tw2de clear-load: pending full-framebuffer clears ride
            // the begin as loadOp CLEAR on the variant pass. If the
            // variant could not be created, fall back to the base
            // pass and replay the clears as clear-attachments ops --
            // the old picture either way.
            const uint32_t clearMask = pendingClearMask;
            // work689: NONE bits ride the same variant; a clear bit
            // wins, and without VK_EXT_load_store_op_none the bits are
            // dropped (old LOAD+STORE, never DONT_CARE).
            uint32_t noneMask = pendingNoneMask & ~clearMask;
            if (!queue->device->loadStoreOpNoneSupported)
                noneMask = 0;
            VkRenderPass variant = VK_NULL_HANDLE;
            if (clearMask != 0 || noneMask != 0) {
                variant = targetFramebuffer->clearLoadRenderPass(clearMask, noneMask);
                if (variant != VK_NULL_HANDLE) {
                    beginInfo.renderPass = variant;
                    beginInfo.clearValueCount = uint32_t(targetFramebuffer->attachmentDescs.size());
                    beginInfo.pClearValues = pendingClearValues;
                }
            }
            vkCmdBeginRenderPass(vk, &beginInfo, VkSubpassContents::VK_SUBPASS_CONTENTS_INLINE);
            activeRenderPass = beginInfo.renderPass;
            // mandate1231d: price this pass break (see counters above).
            // Clear-masked attachments load nothing; every attachment
            // stores (storeOp STORE everywhere at head).
            if (!Tw2PassAccountingOptOut()) {
                uint64_t loadBytes = 0, storeBytes = 0;
                const uint64_t area = uint64_t(targetFramebuffer->width) * targetFramebuffer->height;
                for (uint32_t i = 0; i < targetFramebuffer->colorAttachments.size(); i++) {
                    const VulkanTexture *tex = targetFramebuffer->colorAttachments[i];
                    const uint64_t bytes = area * RenderFormatSize(tex->desc.format) *
                                           uint32_t(tex->desc.multisampling.sampleCount);
                    if (!(noneMask & tw2_clear_load::ColorBit(i)))
                        storeBytes += bytes;
                    if (!(clearMask & tw2_clear_load::ColorBit(i)) &&
                        !(noneMask & tw2_clear_load::ColorBit(i)))
                        loadBytes += bytes;
                }
                if (targetFramebuffer->depthAttachment != nullptr) {
                    const VulkanTexture *tex = targetFramebuffer->depthAttachment;
                    const uint64_t bytes = area * RenderFormatSize(tex->desc.format) *
                                           uint32_t(tex->desc.multisampling.sampleCount);
                    if (!(noneMask & tw2_clear_load::kDepthBit))
                        storeBytes += bytes;
                    if (!(clearMask & tw2_clear_load::kDepthBit) &&
                        !(noneMask & tw2_clear_load::kDepthBit))
                        loadBytes += bytes;
                }
                Tw2PassNote(loadBytes, storeBytes);
            }
            pendingClearMask = 0;
            pendingNoneMask = 0;
            if (noneMask != 0 && variant != VK_NULL_HANDLE) {
                const uint64_t area = uint64_t(targetFramebuffer->width) * targetFramebuffer->height;
                uint64_t avoided = 0;
                for (uint32_t i = 0; i < targetFramebuffer->colorAttachments.size(); i++)
                    if (noneMask & tw2_clear_load::ColorBit(i))
                        avoided += 2 * area *
                                   RenderFormatSize(targetFramebuffer->colorAttachments[i]->desc.format) *
                                   uint32_t(targetFramebuffer->colorAttachments[i]->desc.multisampling.sampleCount);
                if ((noneMask & tw2_clear_load::kDepthBit) && targetFramebuffer->depthAttachment != nullptr)
                    avoided += 2 * area * RenderFormatSize(targetFramebuffer->depthAttachment->desc.format) *
                               uint32_t(targetFramebuffer->depthAttachment->desc.multisampling.sampleCount);
                Tw2NoneAttachmentNote(avoided);
            }
            if (clearMask != 0 && variant != VK_NULL_HANDLE) {
                uint32_t clears = 0;
                uint64_t bytes = 0;
                for (uint32_t i = 0; i < targetFramebuffer->colorAttachments.size(); i++) {
                    if (clearMask & tw2_clear_load::ColorBit(i)) {
                        clears++;
                        const VulkanTexture *tex = targetFramebuffer->colorAttachments[i];
                        bytes += tw2_clear_load::LoadBytesAvoided(targetFramebuffer->width, targetFramebuffer->height,
                                                                  RenderFormatSize(tex->desc.format),
                                                                  uint32_t(tex->desc.multisampling.sampleCount));
                    }
                }
                if ((clearMask & tw2_clear_load::kDepthBit) && targetFramebuffer->depthAttachment != nullptr) {
                    clears++;
                    const VulkanTexture *tex = targetFramebuffer->depthAttachment;
                    bytes += tw2_clear_load::LoadBytesAvoided(targetFramebuffer->width, targetFramebuffer->height,
                                                              RenderFormatSize(tex->desc.format),
                                                              uint32_t(tex->desc.multisampling.sampleCount));
                }
                Tw2ClearLoadNote(clears, bytes);
            }
            else if (clearMask != 0) {
                VkClearRect rect = {};
                rect.rect.extent.width = targetFramebuffer->width;
                rect.rect.extent.height = targetFramebuffer->height;
                rect.layerCount = 1;
                for (uint32_t i = 0; i < targetFramebuffer->colorAttachments.size(); i++) {
                    if (clearMask & tw2_clear_load::ColorBit(i)) {
                        VkClearAttachment attachment = {};
                        attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                        attachment.colorAttachment = i;
                        attachment.clearValue = pendingClearValues[i];
                        vkCmdClearAttachments(vk, 1, &attachment, 1, &rect);
                    }
                }
                if (clearMask & tw2_clear_load::kDepthBit) {
                    VkClearAttachment attachment = {};
                    attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
                    attachment.clearValue = pendingClearValues[tw2_clear_load::DepthClearValueIndex(uint32_t(targetFramebuffer->colorAttachments.size()))];
                    vkCmdClearAttachments(vk, 1, &attachment, 1, &rect);
                }
            }
        }
    }

    void VulkanCommandList::endActiveRenderPass() {
        // tw2de clear-load: a pending clear with no pass begun yet
        // (barrier/copy/target switch/end came next) still has to land
        // before whatever follows, in recorded order: begin the pass
        // with the clear, then end it. That clear-only pass is the old
        // LOAD + clear-attachments + STORE minus the load.
        if (pendingClearMask != 0 && activeRenderPass == VK_NULL_HANDLE && targetFramebuffer != nullptr) {
            checkActiveRenderPass();
        }
        if (activeRenderPass != VK_NULL_HANDLE) {
            vkCmdEndRenderPass(vk);
            activeRenderPass = VK_NULL_HANDLE;
        }
        pendingNoneMask = 0;  // work689: never leak into a later pass
    }

    void VulkanCommandList::setDescriptorSet(VkPipelineBindPoint bindPoint, const VulkanPipelineLayout *pipelineLayout, const RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        assert(pipelineLayout != nullptr);
        assert(descriptorSet != nullptr);
        assert(setIndex < pipelineLayout->descriptorSetLayouts.size());

        const VulkanDescriptorSet *interfaceSet = static_cast<const VulkanDescriptorSet *>(descriptorSet);
        vkCmdBindDescriptorSets(vk, bindPoint, pipelineLayout->vk, setIndex, 1, &interfaceSet->vk, 0, nullptr);
    }

    // VulkanCommandFence

    VulkanCommandFence::VulkanCommandFence(VulkanDevice *device) {
        assert(device != nullptr);

        this->device = device;

        VkFenceCreateInfo fenceInfo = {};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

        VkResult res = vkCreateFence(device->vk, &fenceInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateFence failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanCommandFence::~VulkanCommandFence() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroyFence(device->vk, vk, nullptr);
        }
    }

    // VulkanCommandSemaphore

    VulkanCommandSemaphore::VulkanCommandSemaphore(VulkanDevice *device) {
        assert(device != nullptr);

        this->device = device;

        VkSemaphoreCreateInfo semaphoreInfo = {};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

        VkResult res = vkCreateSemaphore(device->vk, &semaphoreInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateSemaphore failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanCommandSemaphore::~VulkanCommandSemaphore() {
        if (vk != VK_NULL_HANDLE) {
            vkDestroySemaphore(device->vk, vk, nullptr);
        }
    }

    // VulkanCommandQueue

    VulkanCommandQueue::VulkanCommandQueue(VulkanDevice *device, RenderCommandListType type) {
        assert(device != nullptr);
        assert(type != RenderCommandListType::UNKNOWN);

        this->device = device;
        this->type = type;

        familyIndex = device->queueFamilyIndices[toFamilyIndex(type)];
        device->queueFamilies[familyIndex].add(this);
    }

    VulkanCommandQueue::~VulkanCommandQueue() {
        device->queueFamilies[familyIndex].remove(this);
    }

    std::unique_ptr<RenderCommandList> VulkanCommandQueue::createCommandList() {
        return std::make_unique<VulkanCommandList>(this);
    }

    std::unique_ptr<RenderSwapChain> VulkanCommandQueue::createSwapChain(const RenderSwapChainDesc &desc) {
        return std::make_unique<VulkanSwapChain>(this, desc);
    }

    void VulkanCommandQueue::executeCommandLists(const RenderCommandList **commandLists, uint32_t commandListCount, RenderCommandSemaphore **waitSemaphores, uint32_t waitSemaphoreCount, RenderCommandSemaphore **signalSemaphores, uint32_t signalSemaphoreCount, RenderCommandFence *signalFence) {
        if (Tw2ContainedDrop("vkQueueSubmit", 0))
            return;  // 599 containment: slot still advances in video.cpp, guest completions flow
        assert(commandLists != nullptr);
        assert(commandListCount > 0);

        thread_local std::vector<VkSemaphore> waitSemaphoreVector;
        thread_local std::vector<VkSemaphore> signalSemaphoreVector;
        thread_local std::vector<VkCommandBuffer> commandBuffers;
        waitSemaphoreVector.clear();
        signalSemaphoreVector.clear();
        commandBuffers.clear();

        for (uint32_t i = 0; i < waitSemaphoreCount; i++) {
            VulkanCommandSemaphore *interfaceSemaphore = static_cast<VulkanCommandSemaphore *>(waitSemaphores[i]);
            waitSemaphoreVector.emplace_back(interfaceSemaphore->vk);
        }

        for (uint32_t i = 0; i < signalSemaphoreCount; i++) {
            VulkanCommandSemaphore *interfaceSemaphore = static_cast<VulkanCommandSemaphore *>(signalSemaphores[i]);
            signalSemaphoreVector.emplace_back(interfaceSemaphore->vk);
        }

        for (uint32_t i = 0; i < commandListCount; i++) {
            assert(commandLists[i] != nullptr);

            const VulkanCommandList *interfaceCommandList = static_cast<const VulkanCommandList *>(commandLists[i]);
            commandBuffers.emplace_back(interfaceCommandList->vk);
        }

        VkSubmitInfo submitInfo = {};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.pCommandBuffers = commandBuffers.data();
        submitInfo.commandBufferCount = uint32_t(commandBuffers.size());

        const VkPipelineStageFlags waitStages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        if (!waitSemaphoreVector.empty()) {
            submitInfo.pWaitSemaphores = waitSemaphoreVector.data();
            submitInfo.waitSemaphoreCount = uint32_t(waitSemaphoreVector.size());
            submitInfo.pWaitDstStageMask = &waitStages;
        }

        if (!signalSemaphoreVector.empty()) {
            submitInfo.pSignalSemaphores = signalSemaphoreVector.data();
            submitInfo.signalSemaphoreCount = uint32_t(signalSemaphoreVector.size());
        }

        VkFence submitFence = VK_NULL_HANDLE;
        if (signalFence != nullptr) {
            VulkanCommandFence *interfaceFence = static_cast<VulkanCommandFence *>(signalFence);
            submitFence = interfaceFence->vk;
        }

        Tw2BreadcrumbPush(commandListCount, waitSemaphoreCount, signalSemaphoreCount);  // 599
        VkResult res;
        {
            const std::scoped_lock queueLock(*queue->mutex);
            Tw2PlumeStageEnter(1);
            res = vkQueueSubmit(queue->vk, 1, &submitInfo, submitFence);
            Tw2PlumeStageExit();
        }
        Tw2BreadcrumbSetResult(res);  // 599
        Tw2NoteVkResult("vkQueueSubmit", res, device->vk, device->deviceFaultEnabled, 0);  // 599

        if (res != VK_SUCCESS) {
            // 599-submit: stderr is discarded on Android; a DEVICE_LOST
            // returned by the submit itself (vs. the fence wait) was
            // invisible in tw2-renut.log. Log it where it can be read.
            // (Containment's Tw2NoteVkResult above already latched/dumped
            // the breadcrumb ring; this adds lists/waits/signals/fence.)
            char line[192];
            std::snprintf(line, sizeof(line),
                          "[submit] vkQueueSubmit failed VkResult %d (0x%X): %u command list(s), "
                          "%u wait / %u signal semaphore(s), fence %s",
                          int(res), unsigned(res), commandListCount, waitSemaphoreCount,
                          signalSemaphoreCount, submitFence != VK_NULL_HANDLE ? "yes" : "no");
            TW2_PortLog(line);
            fprintf(stderr, "vkQueueSubmit failed with error code 0x%X.\n", res);
            return;
        }
    }
    
    bool VulkanCommandQueue::waitForCommandFence(RenderCommandFence *fence) {
        if (Tw2ContainedDrop("vkWaitForFences", 4))
            return false;  // 599 containment: caller marks the slot done, never retires it
        assert(fence != nullptr);

        // 592 (audit A): this was vkWaitForFences(UINT64_MAX) inside the present item, holding
        // State().mutex, with callback markers and fence completions queued behind it on the
        // render ring: one fence that never signals parked the whole completion path forever
        // (591 bounded the swapchain acquire, not this). Wait in 100 ms slices, say so at
        // 500 ms, and at 2 s declare the slot lost: return false WITHOUT resetting the fence
        // (its submit may still be in flight; resetting/reusing it is UB). The caller retires
        // the slot's fence/lists/semaphore and requests a swapchain rebuild, so the ring drains
        // and markers/fences behind the present can complete. Healthy frames: first slice
        // returns VK_SUCCESS exactly as before.
        VulkanCommandFence *interfaceFence = static_cast<VulkanCommandFence *>(fence);
        const auto start = std::chrono::steady_clock::now();
        bool said_slow = false;
        for (;;) {
            Tw2PlumeStageEnter(4);
            VkResult res = vkWaitForFences(device->vk, 1, &interfaceFence->vk, VK_TRUE, 100000000ull);
            Tw2PlumeStageExit();
            if (res == VK_SUCCESS) {
                vkResetFences(device->vk, 1, &interfaceFence->vk);
                return true;
            }
            const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count();
            if (res != VK_TIMEOUT) {
                // 599: -4 here is the 598 freeze (GPU hang), not a timeout: latch + breadcrumb + fault.
                Tw2NoteVkResult("vkWaitForFences", res, device->vk, device->deviceFaultEnabled, 4);
                char line[200];
                std::snprintf(line, sizeof(line),
                              "[fence] vkWaitForFences failed VkResult %d after %lld ms: slot declared lost, "
                              "fence NOT reset/reused",
                              int(res), ms);
                TW2_PortLog(line);
                return false;
            }
            if (!said_slow && ms >= 500) {
                said_slow = true;
                char line[200];
                std::snprintf(line, sizeof(line),
                              "[fence] GPU fence still pending after %lld ms (bounded 100 ms slices); "
                              "giving up at 2000 ms if it never signals",
                              ms);
                TW2_PortLog(line);
            }
            if (ms >= 2000) {
                char line[220];
                std::snprintf(line, sizeof(line),
                              "[fence] GPU fence VK_TIMEOUT after %lld ms (not device-lost, latch stays off): "
                              "slot declared lost, fence NOT reset/reused, render ring unblocked so "
                              "callbacks/fences behind it can drain",
                              ms);
                TW2_PortLog(line);
                return false;
            }
        }
    }

    // VulkanPool

    VulkanPool::VulkanPool(VulkanDevice *device, const RenderPoolDesc &desc) {
        assert(device != nullptr);

        this->device = device;

        VmaAllocationCreateInfo memoryInfo = {};
        switch (desc.heapType) {
        case RenderHeapType::DEFAULT:
            memoryInfo.preferredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            break;
        case RenderHeapType::UPLOAD:
            memoryInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            break;
        case RenderHeapType::READBACK:
            memoryInfo.flags |= VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
            break;
        default:
            assert(false && "Unknown heap type.");
            break;
        }

        uint32_t memoryTypeIndex = 0;
        VkResult res = vmaFindMemoryTypeIndex(device->allocator, UINT32_MAX, &memoryInfo, &memoryTypeIndex);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vmaFindMemoryTypeIndex failed with error code 0x%X.\n", res);
            return;
        }

        VmaPoolCreateInfo createInfo = {};
        createInfo.memoryTypeIndex = memoryTypeIndex;
        createInfo.minBlockCount = desc.minBlockCount;
        createInfo.maxBlockCount = desc.maxBlockCount;
        createInfo.flags |= desc.useLinearAlgorithm ? VMA_POOL_CREATE_LINEAR_ALGORITHM_BIT : 0;

        res = vmaCreatePool(device->allocator, &createInfo, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vmaCreatePool failed with error code 0x%X.\n", res);
            return;
        }
    }

    VulkanPool::~VulkanPool() {
        if (vk != VK_NULL_HANDLE) {
            vmaDestroyPool(device->allocator, vk);
        }
    }

    std::unique_ptr<RenderBuffer> VulkanPool::createBuffer(const RenderBufferDesc &desc) {
        return std::make_unique<VulkanBuffer>(device, this, desc);
    }

    std::unique_ptr<RenderTexture> VulkanPool::createTexture(const RenderTextureDesc &desc) {
        return std::make_unique<VulkanTexture>(device, this, desc);
    }
    
    // VulkanQueueFamily

    void VulkanQueueFamily::add(VulkanCommandQueue *virtualQueue) {
        assert(virtualQueue != nullptr);

        // Insert virtual queue into the queue with the least amount of virtual queues.
        uint32_t queueIndex = 0;
        uint32_t lowestCount = UINT_MAX;
        for (uint32_t i = 0; i < queues.size(); i++) {
            uint32_t virtualQueueCount = uint32_t(queues[i].virtualQueues.size());
            if (virtualQueueCount < lowestCount) {
                queueIndex = i;
                lowestCount = virtualQueueCount;
            }
        }

        if (queues[queueIndex].mutex == nullptr) {
            queues[queueIndex].mutex = std::make_unique<std::mutex>();
        }

        virtualQueue->queue = &queues[queueIndex];
        virtualQueue->queueIndex = queueIndex;
        queues[queueIndex].virtualQueues.insert(virtualQueue);
    }

    void VulkanQueueFamily::remove(VulkanCommandQueue *virtualQueue) {
        assert(virtualQueue != nullptr);

        queues[virtualQueue->queueIndex].virtualQueues.erase(virtualQueue);
    }

    // VulkanDevice
    
    VulkanDevice::VulkanDevice(VulkanInterface *renderInterface, const std::string &preferredDeviceName) {
        assert(renderInterface != nullptr);

        this->renderInterface = renderInterface;

        uint32_t deviceCount = 0;
        vkEnumeratePhysicalDevices(renderInterface->instance, &deviceCount, nullptr);
        if (deviceCount == 0) {
            fprintf(stderr, "Unable to find devices that support Vulkan.\n");
            return;
        }
        
        std::vector<VkPhysicalDevice> physicalDevices(deviceCount);
        vkEnumeratePhysicalDevices(renderInterface->instance, &deviceCount, physicalDevices.data());

        uint32_t currentDeviceTypeScore = 0;
        uint32_t deviceTypeScoreTable[] = {
            0,  // VK_PHYSICAL_DEVICE_TYPE_OTHER
            3,  // VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
            4,  // VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
            2,  // VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU
            1   // VK_PHYSICAL_DEVICE_TYPE_CPU
        };

        for (uint32_t i = 0; i < deviceCount; i++) {
            VkPhysicalDeviceProperties deviceProperties;
            vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProperties);

            uint32_t deviceTypeIndex = deviceProperties.deviceType;
            if (deviceTypeIndex > 4) {
                continue;
            }

            std::string deviceName(deviceProperties.deviceName);
            uint32_t deviceTypeScore = deviceTypeScoreTable[deviceTypeIndex];
            bool preferDeviceTypeScore = (deviceTypeScore > currentDeviceTypeScore);
            bool preferUserChoice = preferredDeviceName == deviceName;
            bool preferOption = preferDeviceTypeScore || preferUserChoice;
            if (preferOption) {
                physicalDevice = physicalDevices[i];
                description.name = deviceName;
                description.type = toDeviceType(deviceProperties.deviceType);
                description.driverVersion = deviceProperties.driverVersion;
                description.vendor = RenderDeviceVendor(deviceProperties.vendorID);
                currentDeviceTypeScore = deviceTypeScore;

                if (preferUserChoice) {
                    break;
                }
            }
        }

        if (physicalDevice == VK_NULL_HANDLE) {
            fprintf(stderr, "Unable to find a device with the required features.\n");
            return;
        }

        // Check for extensions.
        uint32_t extensionCount;
        vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, nullptr);

        std::vector<VkExtensionProperties> availableExtensions(extensionCount);
        vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, availableExtensions.data());

        std::unordered_set<std::string> missingRequiredExtensions = RequiredDeviceExtensions;
        std::unordered_set<std::string> supportedOptionalExtensions;
#   if DLSS_ENABLED
        const std::unordered_set<std::string> dlssExtensions = DLSS::getRequiredDeviceExtensionsVulkan(this);
#   endif
        for (uint32_t i = 0; i < extensionCount; i++) {
            const std::string extensionName(availableExtensions[i].extensionName);
            missingRequiredExtensions.erase(extensionName);

            if (OptionalDeviceExtensions.find(extensionName) != OptionalDeviceExtensions.end()) {
                supportedOptionalExtensions.insert(extensionName);
            }
#       if DLSS_ENABLED
            else if (dlssExtensions.find(extensionName) != dlssExtensions.end()) {
                supportedOptionalExtensions.insert(extensionName);
            }
#       endif
        }
        
        if (!missingRequiredExtensions.empty()) {
            for (const std::string &extension : missingRequiredExtensions) {
                fprintf(stderr, "Missing required extension: %s.\n", extension.c_str());
            }

            fprintf(stderr, "Unable to create device. Required extensions are missing.\n");
            return;
        }

        // Store properties.
        vkGetPhysicalDeviceProperties(physicalDevice, &physicalDeviceProperties);

        // Check for supported features.
        void *featuresChain = nullptr;
        VkPhysicalDeviceDescriptorIndexingFeatures indexingFeatures = {};
        const bool descriptorIndexingFound = supportedOptionalExtensions.find(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (descriptorIndexingFound) {
            indexingFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
            featuresChain = &indexingFeatures;
        }

        VkPhysicalDeviceScalarBlockLayoutFeatures layoutFeatures = {};
        const bool scalarBlockLayoutFound = supportedOptionalExtensions.find(VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (scalarBlockLayoutFound) {
            layoutFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES;
            layoutFeatures.pNext = featuresChain;
            featuresChain = &layoutFeatures;
        }

        VkPhysicalDevicePresentIdFeaturesKHR presentIdFeatures = {};
        VkPhysicalDevicePresentWaitFeaturesKHR presentWaitFeatures = {};
        const bool presentWaitFound = supportedOptionalExtensions.find(VK_KHR_PRESENT_ID_EXTENSION_NAME) != supportedOptionalExtensions.end() && supportedOptionalExtensions.find(VK_KHR_PRESENT_WAIT_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (presentWaitFound) {
            presentIdFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
            presentIdFeatures.pNext = featuresChain;
            featuresChain = &presentIdFeatures;

            presentWaitFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
            presentWaitFeatures.pNext = featuresChain;
            featuresChain = &presentWaitFeatures;
        }

        VkPhysicalDeviceRobustness2FeaturesEXT robustnessFeatures = {};
        const bool robustnessFound = supportedOptionalExtensions.find(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (robustnessFound) {
            robustnessFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
            robustnessFeatures.pNext = featuresChain;
            featuresChain = &robustnessFeatures;
        }

        // 599: VK_EXT_device_fault (own struct/string, see Tw2FaultFeatures).
        Tw2FaultFeatures faultFeatures = {};
        faultFeatures.sType = VkStructureType(1000341000);
        const bool faultFound = supportedOptionalExtensions.find("VK_EXT_device_fault") != supportedOptionalExtensions.end();
        if (faultFound) {
            faultFeatures.pNext = featuresChain;
            featuresChain = &faultFeatures;
        }

        VkPhysicalDeviceBufferDeviceAddressFeatures bufferDeviceAddressFeatures = {};
        const bool bufferDeviceAddressFound = supportedOptionalExtensions.find(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (bufferDeviceAddressFound) {
            bufferDeviceAddressFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
            bufferDeviceAddressFeatures.pNext = featuresChain;
            featuresChain = &bufferDeviceAddressFeatures;
        }

        VkPhysicalDevicePortabilitySubsetFeaturesKHR portabilityFeatures = {};
        const bool portabilityFound = supportedOptionalExtensions.find(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (portabilityFound) {
            portabilityFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR;
            portabilityFeatures.pNext = featuresChain;
            featuresChain = &portabilityFeatures;
        }

        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingPipelineFeatures = {};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures = {};
        const bool rayTracingFound = (supportedOptionalExtensions.find(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) != supportedOptionalExtensions.end()) && (supportedOptionalExtensions.find(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) != supportedOptionalExtensions.end());
        if (rayTracingFound) {
            rayTracingPipelineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
            rayTracingPipelineFeatures.pNext = featuresChain;
            featuresChain = &rayTracingPipelineFeatures;

            accelerationStructureFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
            accelerationStructureFeatures.pNext = featuresChain;
            featuresChain = &accelerationStructureFeatures;
        }

        VkPhysicalDeviceFeatures2 deviceFeatures = {};
        deviceFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        deviceFeatures.pNext = featuresChain;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &deviceFeatures);

        // Check for properties.
        if (rayTracingFound) {
            rtPipelineProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;

            VkPhysicalDeviceProperties2 deviceProperties2 = {};
            deviceProperties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            deviceProperties2.pNext = &rtPipelineProperties;
            vkGetPhysicalDeviceProperties2(physicalDevice, &deviceProperties2);
        }

        const bool sampleLocationsFound = supportedOptionalExtensions.find(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME) != supportedOptionalExtensions.end();
        if (sampleLocationsFound) {
            sampleLocationProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT;

            VkPhysicalDeviceProperties2 deviceProperties2 = {};
            deviceProperties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            deviceProperties2.pNext = &sampleLocationProperties;
            vkGetPhysicalDeviceProperties2(physicalDevice, &deviceProperties2);
        }

        // Build the device creation chain.
        void *createDeviceChain = nullptr;
        const bool rayTracingSupported = rayTracingPipelineFeatures.rayTracingPipeline && accelerationStructureFeatures.accelerationStructure;
        if (rayTracingSupported) {
            rayTracingPipelineFeatures.pNext = createDeviceChain;
            createDeviceChain = &rayTracingPipelineFeatures;

            accelerationStructureFeatures.pNext = createDeviceChain;
            createDeviceChain = &accelerationStructureFeatures;
        }

        // tw2de Tier 1 repro: lavapipe has descriptor indexing, the Adreno 640/Turnip does not.
        // TW2_FORCE_PLAIN_DESCRIPTORS=1 forces phone-shaped plain layouts on a host driver so
        // PARTIALLY_BOUND cannot mask unwritten descriptors in the synthetic menu repro.
        // Env-gated and inert unless set; the phone never sets it.
        const char *forcePlain = std::getenv("TW2_FORCE_PLAIN_DESCRIPTORS");
        const bool forcePlainOn = forcePlain && forcePlain[0] && forcePlain[0] != '0';
        const bool descriptorIndexingSupported = !forcePlainOn &&
            indexingFeatures.descriptorBindingPartiallyBound && indexingFeatures.descriptorBindingVariableDescriptorCount && indexingFeatures.runtimeDescriptorArray;
        if (descriptorIndexingSupported) {
            indexingFeatures.pNext = createDeviceChain;
            createDeviceChain = &indexingFeatures;
        } else if (forcePlainOn && descriptorIndexingFound) {
            // Host-only divergence: CI glslang emits RuntimeDescriptorArray /
            // SampledImageArrayNonUniformIndexing capabilities for the heap
            // form, so those shader features stay enabled, but every
            // layout-affecting bit (partially-bound, variable count,
            // update-after-bind) is off and capabilities.descriptorIndexing
            // stays false, keeping layouts phone-shaped plain.
            indexingFeatures.descriptorBindingPartiallyBound = VK_FALSE;
            indexingFeatures.descriptorBindingVariableDescriptorCount = VK_FALSE;
            indexingFeatures.descriptorBindingUniformBufferUpdateAfterBind = VK_FALSE;
            indexingFeatures.descriptorBindingSampledImageUpdateAfterBind = VK_FALSE;
            indexingFeatures.descriptorBindingStorageImageUpdateAfterBind = VK_FALSE;
            indexingFeatures.descriptorBindingStorageBufferUpdateAfterBind = VK_FALSE;
            indexingFeatures.descriptorBindingUniformTexelBufferUpdateAfterBind = VK_FALSE;
            indexingFeatures.descriptorBindingStorageTexelBufferUpdateAfterBind = VK_FALSE;
            indexingFeatures.descriptorBindingUpdateUnusedWhilePending = VK_FALSE;
            indexingFeatures.pNext = createDeviceChain;
            createDeviceChain = &indexingFeatures;
        }

        const bool scalarBlockLayoutSupported = layoutFeatures.scalarBlockLayout;
        if (scalarBlockLayoutSupported) {
            layoutFeatures.pNext = createDeviceChain;
            createDeviceChain = &layoutFeatures;
        }

        const bool presentWaitSupported = presentIdFeatures.presentId && presentWaitFeatures.presentWait;
        if (presentWaitSupported) {
            presentIdFeatures.pNext = createDeviceChain;
            createDeviceChain = &presentIdFeatures;

            presentWaitFeatures.pNext = createDeviceChain;
            createDeviceChain = &presentWaitFeatures;
        }

        // 599: enable deviceFault only (vendor binary off) when offered+featured.
        deviceFaultEnabled = faultFound && faultFeatures.deviceFault == VK_TRUE;
        if (deviceFaultEnabled) {
            faultFeatures.deviceFault = VK_TRUE;
            faultFeatures.deviceFaultVendorBinary = VK_FALSE;
            faultFeatures.pNext = createDeviceChain;
            createDeviceChain = &faultFeatures;
        }

        nullDescriptorSupported = robustnessFeatures.nullDescriptor;
        if (nullDescriptorSupported) {
            robustnessFeatures.pNext = createDeviceChain;
            createDeviceChain = &robustnessFeatures;
        }

        const bool bufferDeviceAddressSupported = bufferDeviceAddressFeatures.bufferDeviceAddress;
        if (bufferDeviceAddressSupported) {
            bufferDeviceAddressFeatures.pNext = createDeviceChain;
            createDeviceChain = &bufferDeviceAddressFeatures;
        }
        
        if (portabilityFound) {
            portabilityFeatures.pNext = createDeviceChain;
            createDeviceChain = &portabilityFeatures;
        }

        // Retrieve the information for the queue families.
        uint32_t queueFamilyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount, nullptr);

        std::vector<VkQueueFamilyProperties> queueFamilyProperties(queueFamilyCount);
        std::vector<bool> queueFamilyUsed(queueFamilyCount, false);
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, &queueFamilyCount, queueFamilyProperties.data());

        auto pickFamilyQueue = [&](RenderCommandListType type, VkQueueFlags flags) {
            uint32_t familyIndex = 0;
            uint32_t familySetBits = sizeof(uint32_t) * 8;
            uint32_t familyQueueCount = 0;
            bool familyUsed = false;
            for (uint32_t i = 0; i < queueFamilyCount; i++) {
                const VkQueueFamilyProperties &props = queueFamilyProperties[i];

                // The family queue flags must contain all the flags required by the command list type.
                if ((props.queueFlags & flags) != flags) {
                    continue;
                }

                // Prefer picking the queues with the least amount of bits set that match the mask we're looking for.
                // If the queue families have matching capabilities but one is already used, prefer the unused one.
                uint32_t setBits = numberOfSetBits(props.queueFlags);
                bool used = queueFamilyUsed[i];
                if ((setBits < familySetBits) || ((setBits == familySetBits) && ((props.queueCount > familyQueueCount) || (familyUsed && !used)))) {
                    familyIndex = i;
                    familySetBits = setBits;
                    familyQueueCount = props.queueCount;
                    familyUsed = used;
                }
            }

            queueFamilyIndices[toFamilyIndex(type)] = familyIndex;
            queueFamilyUsed[familyIndex] = true;
        };

        // Pick the family queues for each type of command list.
        pickFamilyQueue(RenderCommandListType::DIRECT, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT);
        pickFamilyQueue(RenderCommandListType::COMPUTE, VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT);
        pickFamilyQueue(RenderCommandListType::COPY, VK_QUEUE_TRANSFER_BIT);

        // Create the struct to store the virtual queues.
        queueFamilies.resize(queueFamilyCount);

        // Create the logical device with the desired family queues.
        std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
        std::vector<float> queuePriorities(MaxQueuesPerFamilyCount, 1.0f);
        queueCreateInfos.reserve(queueFamilyCount);
        for (uint32_t i = 0; i < queueFamilyCount; i++) {
            if (queueFamilyUsed[i]) {
                VkDeviceQueueCreateInfo queueCreateInfo = {};
                queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
                queueCreateInfo.queueCount = std::min(queueFamilyProperties[i].queueCount, MaxQueuesPerFamilyCount);
                queueCreateInfo.queueFamilyIndex = i;
                queueCreateInfo.pQueuePriorities = queuePriorities.data();
                queueCreateInfos.emplace_back(queueCreateInfo);
                queueFamilies[i].queues.resize(queueCreateInfo.queueCount);
            }
        }

        std::vector<const char *> enabledExtensions;
        for (const std::string &extension : RequiredDeviceExtensions) {
            enabledExtensions.push_back(extension.c_str());
        }

        for (const std::string &extension : supportedOptionalExtensions) {
            enabledExtensions.push_back(extension.c_str());
        }

        VkDeviceCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        createInfo.pNext = createDeviceChain;
        createInfo.pQueueCreateInfos = queueCreateInfos.data();
        createInfo.queueCreateInfoCount = uint32_t(queueCreateInfos.size());
        createInfo.ppEnabledExtensionNames = enabledExtensions.data();
        createInfo.enabledExtensionCount = uint32_t(enabledExtensions.size());
        createInfo.pEnabledFeatures = &deviceFeatures.features;

        VkResult res = vkCreateDevice(physicalDevice, &createInfo, nullptr, &vk);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateDevice failed with error code 0x%X.\n", res);
            return;
        }

        // tw2de (2026-12-07): the device entry points must be loaded through
        // vkGetDeviceProcAddr once the device exists; volkLoadInstance alone leaves
        // everything that only a device can resolve null (extensions, and on a 1.1
        // driver the 1.2 core names).
        volkLoadDevice(vk);
        {  // 599: one line at creation so the loss log is read against it
            char line[160];
            std::snprintf(line, sizeof(line),
                          "[device-fault] VK_EXT_device_fault offered %d feature %d enabled %d",
                          faultFound ? 1 : 0, faultFeatures.deviceFault == VK_TRUE ? 1 : 0,
                          deviceFaultEnabled ? 1 : 0);
            TW2_PortLog(line);
        }

#if defined(__ANDROID__)
        // tw2de (2026-12-08): the driver's own numbers and the features that were enabled, printed before anything
        // is created. vkCreatePipelineLayout faults inside this driver, so the next log is read against these.
        {
            VkPhysicalDeviceDescriptorIndexingProperties idxProps = {};
            idxProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES;
            VkPhysicalDeviceProperties2 props2 = {};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &idxProps;
            vkGetPhysicalDeviceProperties2(physicalDevice, &props2);
            const VkPhysicalDeviceProperties &props = props2.properties;
            const VkPhysicalDeviceLimits &limits = props.limits;
            fprintf(stderr,
                    "TW2Device: %s api=%u.%u.%u driver=%u.%u.%u type=%u\n"
                    "TW2Device: limits push=%u stgSampled=%u setSampled=%u stgUABSampled=%u setUABSampled=%u "
                    "stgSampler=%u setSampler=%u stgUABSampler=%u setUABSampler=%u stgStorage=%u "
                    "maxMemAlloc=%u maxPerStageResources=%u maxBoundSets=%u "
                    "maxVertexInputAttributes=%u maxVertexInputBindings=%u\n"
                    "TW2Device: indexing found=%d enabled=%d sampledUAB=%d storageUAB=%d uniformUAB=%d "
                    "partiallyBound=%d variableCount=%d runtimeArray=%d unusedWhilePending=%d "
                    "nonUniformSampled=%d nonUniformSampler=%d\n",
                    props.deviceName, VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
                    VK_VERSION_PATCH(props.apiVersion), VK_VERSION_MAJOR(props.driverVersion),
                    VK_VERSION_MINOR(props.driverVersion), VK_VERSION_PATCH(props.driverVersion),
                    unsigned(props.deviceType), limits.maxPushConstantsSize,
                    limits.maxPerStageDescriptorSampledImages, limits.maxDescriptorSetSampledImages,
                    idxProps.maxPerStageDescriptorUpdateAfterBindSampledImages,
                    idxProps.maxDescriptorSetUpdateAfterBindSampledImages, limits.maxPerStageDescriptorSamplers,
                    limits.maxDescriptorSetSamplers, idxProps.maxPerStageDescriptorUpdateAfterBindSamplers,
                    idxProps.maxDescriptorSetUpdateAfterBindSamplers, limits.maxPerStageDescriptorStorageBuffers,
                    limits.maxMemoryAllocationCount, limits.maxPerStageResources, limits.maxBoundDescriptorSets,
                    limits.maxVertexInputAttributes, limits.maxVertexInputBindings, int(descriptorIndexingFound),
                    int(descriptorIndexingSupported), int(indexingFeatures.descriptorBindingSampledImageUpdateAfterBind),
                    int(indexingFeatures.descriptorBindingStorageBufferUpdateAfterBind),
                    int(indexingFeatures.descriptorBindingUniformBufferUpdateAfterBind),
                    int(indexingFeatures.descriptorBindingPartiallyBound),
                    int(indexingFeatures.descriptorBindingVariableDescriptorCount),
                    int(indexingFeatures.runtimeDescriptorArray),
                    int(indexingFeatures.descriptorBindingUpdateUnusedWhilePending),
                    int(indexingFeatures.shaderSampledImageArrayNonUniformIndexing),
                    int(indexingFeatures.shaderUniformBufferArrayNonUniformIndexing));
            // tw2de (2026-12-22): one line that answers "can this driver carry the renderer at all", so a black screen
            // is never the only evidence. The draw layout holds four descriptor sets and its texture heaps are plain
            // descriptor arrays; a driver without descriptor indexing, or with fewer than four bound sets, cannot
            // carry it, and what it draws samples nothing. Zandatsu's port refuses its native renderer outright in
            // that case and keeps the emulated one; this port has no such fallback, so it says it and carries on.
            {
                const bool indexing = descriptorIndexingSupported != 0;
                const bool sets = limits.maxBoundDescriptorSets >= 4;
                fprintf(stderr,
                        "TW2Device: renderer verdict: %s (descriptorIndexing %d, maxBoundDescriptorSets %u, "
                        "updateAfterBindSampledImages %u, vulkan %u.%u)\n",
                        indexing && sets ? "usable" : "MISSING A REQUIREMENT", int(indexing),
                        limits.maxBoundDescriptorSets,
                        idxProps.maxDescriptorSetUpdateAfterBindSampledImages,
                        VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion));
            }
        }
#endif

        for (uint32_t i = 0; i < queueFamilyCount; i++) {
            for (uint32_t j = 0; j < queueFamilies[i].queues.size(); j++) {
                vkGetDeviceQueue(vk, i, j, &queueFamilies[i].queues[j].vk);
            }
        }

        VmaVulkanFunctions vmaFunctions = {};
        vmaFunctions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
        vmaFunctions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
        vmaFunctions.vkAllocateMemory = vkAllocateMemory;
        vmaFunctions.vkBindBufferMemory = vkBindBufferMemory;
        vmaFunctions.vkBindImageMemory = vkBindImageMemory;
        vmaFunctions.vkCreateBuffer = vkCreateBuffer;
        vmaFunctions.vkCreateImage = vkCreateImage;
        vmaFunctions.vkDestroyBuffer = vkDestroyBuffer;
        vmaFunctions.vkDestroyImage = vkDestroyImage;
        vmaFunctions.vkFlushMappedMemoryRanges = vkFlushMappedMemoryRanges;
        vmaFunctions.vkFreeMemory = vkFreeMemory;
        vmaFunctions.vkGetBufferMemoryRequirements = vkGetBufferMemoryRequirements;
        vmaFunctions.vkGetImageMemoryRequirements = vkGetImageMemoryRequirements;
        vmaFunctions.vkGetPhysicalDeviceMemoryProperties = vkGetPhysicalDeviceMemoryProperties;
        vmaFunctions.vkGetPhysicalDeviceProperties = vkGetPhysicalDeviceProperties;
        vmaFunctions.vkInvalidateMappedMemoryRanges = vkInvalidateMappedMemoryRanges;
        vmaFunctions.vkMapMemory = vkMapMemory;
        vmaFunctions.vkUnmapMemory = vkUnmapMemory;
        vmaFunctions.vkCmdCopyBuffer = vkCmdCopyBuffer;

        VmaAllocatorCreateInfo allocatorInfo = {};
        allocatorInfo.flags |= bufferDeviceAddressSupported ? VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT : 0;
        allocatorInfo.physicalDevice = physicalDevice;
        allocatorInfo.device = vk;
        allocatorInfo.pVulkanFunctions = &vmaFunctions;
        allocatorInfo.instance = renderInterface->instance;
        allocatorInfo.vulkanApiVersion = renderInterface->appInfo.apiVersion;

        res = vmaCreateAllocator(&allocatorInfo, &allocator);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vmaCreateAllocator failed with error code 0x%X.\n", res);
            release();
            return;
        }

        // Find the biggest device local memory available on the device.
        VkDeviceSize memoryHeapSize = 0;
        const VkPhysicalDeviceMemoryProperties *memoryProps = nullptr;
        vmaGetMemoryProperties(allocator, &memoryProps);

        constexpr VkMemoryPropertyFlags uploadHeapPropertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        bool hasHostVisibleDeviceLocalMemory = false;
        for (uint32_t i = 0; i < memoryProps->memoryTypeCount; i++) {
            if ((memoryProps->memoryTypes[i].propertyFlags & uploadHeapPropertyFlags) == uploadHeapPropertyFlags) {
                hasHostVisibleDeviceLocalMemory = true;
            }
        }

        for (uint32_t i = 0; i < memoryProps->memoryHeapCount; i++) {
            if (memoryProps->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                memoryHeapSize = std::max(memoryProps->memoryHeaps[i].size, memoryHeapSize);
            }
        }

        // Fill description.
        description.dedicatedVideoMemory = memoryHeapSize;

        // Fill capabilities.
        capabilities.geometryShader = deviceFeatures.features.geometryShader;
        capabilities.raytracing = rayTracingSupported;
        capabilities.raytracingStateUpdate = false;
        capabilities.sampleLocations = (sampleLocationProperties.sampleLocationSampleCounts != 0);
        capabilities.resolveRegion = true;
        capabilities.resolveModes = false;
        capabilities.descriptorIndexing = descriptorIndexingSupported;
        // tw2de (build 636): the feature as enabled above (the queried
        // struct is passed whole; the plain-descriptor force path zeroes
        // it, and descriptorIndexingSupported is false there too).
        capabilities.storageBufferUpdateAfterBind =
            descriptorIndexingSupported &&
            indexingFeatures.descriptorBindingStorageBufferUpdateAfterBind;
        capabilities.maxBoundDescriptorSets = physicalDeviceProperties.limits.maxBoundDescriptorSets;
        capabilities.scalarBlockLayout = scalarBlockLayoutSupported;
        capabilities.bufferDeviceAddress = bufferDeviceAddressSupported;
        capabilities.samplerMirrorClampToEdge = supportedOptionalExtensions.find(VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME) != supportedOptionalExtensions.end();
        capabilities.presentWait = presentWaitSupported;
        capabilities.displayTiming = supportedOptionalExtensions.find(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME) != supportedOptionalExtensions.end();
        capabilities.maxTextureSize = physicalDeviceProperties.limits.maxImageDimension2D;
        capabilities.preferHDR = memoryHeapSize > (512 * 1024 * 1024);
        capabilities.dynamicDepthBias = true;
        capabilities.queryPools = true;
        capabilities.uma = (description.type == RenderDeviceType::INTEGRATED) && hasHostVisibleDeviceLocalMemory;
        capabilities.gpuUploadHeap = capabilities.uma;

#   if defined(__APPLE__)
        // MoltenVK supports triangle fans but does so via compute shaders to translate to lists, since it has to
        // support all cases including indirect draw. This results in renderpass restarts that can harm performance,
        // so force disable native triangle fan support and rely on the game to emulate fans if needed.
        capabilities.triangleFan = false;
#   else
        capabilities.triangleFan = true;
#   endif

        // Fill Vulkan-only capabilities.
        loadStoreOpNoneSupported = supportedOptionalExtensions.find(VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME) != supportedOptionalExtensions.end();

        if (!nullDescriptorSupported) {
            nullBuffer = createBuffer(RenderBufferDesc::DefaultBuffer(16, RenderBufferFlag::VERTEX));
        }
    }

    VulkanDevice::~VulkanDevice() {
        release();
    }

    std::unique_ptr<RenderDescriptorSet> VulkanDevice::createDescriptorSet(const RenderDescriptorSetDesc &desc) {
        return std::make_unique<VulkanDescriptorSet>(this, desc);
    }

    std::unique_ptr<RenderShader> VulkanDevice::createShader(const void *data, uint64_t size, const char *entryPointName, RenderShaderFormat format) {
        return std::make_unique<VulkanShader>(this, data, size, entryPointName, format);
    }

    std::unique_ptr<RenderSampler> VulkanDevice::createSampler(const RenderSamplerDesc &desc) {
        return std::make_unique<VulkanSampler>(this, desc);
    }

    std::unique_ptr<RenderPipeline> VulkanDevice::createComputePipeline(const RenderComputePipelineDesc &desc) {
        return std::make_unique<VulkanComputePipeline>(this, desc);
    }

    std::unique_ptr<RenderPipeline> VulkanDevice::createGraphicsPipeline(const RenderGraphicsPipelineDesc &desc) {
        return std::make_unique<VulkanGraphicsPipeline>(this, desc);
    }

    std::unique_ptr<RenderPipeline> VulkanDevice::createRaytracingPipeline(const RenderRaytracingPipelineDesc &desc, const RenderPipeline *previousPipeline) {
        return std::make_unique<VulkanRaytracingPipeline>(this, desc, previousPipeline);
    }

    std::unique_ptr<RenderCommandQueue> VulkanDevice::createCommandQueue(RenderCommandListType type) {
        return std::make_unique<VulkanCommandQueue>(this, type);
    }

    std::unique_ptr<RenderBuffer> VulkanDevice::createBuffer(const RenderBufferDesc &desc) {
        return std::make_unique<VulkanBuffer>(this, nullptr, desc);
    }

    std::unique_ptr<RenderTexture> VulkanDevice::createTexture(const RenderTextureDesc &desc) {
        return std::make_unique<VulkanTexture>(this, nullptr, desc);
    }

    std::unique_ptr<RenderAccelerationStructure> VulkanDevice::createAccelerationStructure(const RenderAccelerationStructureDesc &desc) {
        return std::make_unique<VulkanAccelerationStructure>(this, desc);
    }

    std::unique_ptr<RenderPool> VulkanDevice::createPool(const RenderPoolDesc &desc) {
        return std::make_unique<VulkanPool>(this, desc);
    }

    std::unique_ptr<RenderPipelineLayout> VulkanDevice::createPipelineLayout(const RenderPipelineLayoutDesc &desc) {
        return std::make_unique<VulkanPipelineLayout>(this, desc);
    }

    std::unique_ptr<RenderCommandFence> VulkanDevice::createCommandFence() {
        return std::make_unique<VulkanCommandFence>(this);
    }

    std::unique_ptr<RenderCommandSemaphore> VulkanDevice::createCommandSemaphore() {
        return std::make_unique<VulkanCommandSemaphore>(this);
    }

    std::unique_ptr<RenderFramebuffer> VulkanDevice::createFramebuffer(const RenderFramebufferDesc &desc) {
        return std::make_unique<VulkanFramebuffer>(this, desc);
    }

    std::unique_ptr<RenderQueryPool> VulkanDevice::createQueryPool(uint32_t queryCount) {
        return std::make_unique<VulkanQueryPool>(this, queryCount);
    }

    void VulkanDevice::setBottomLevelASBuildInfo(RenderBottomLevelASBuildInfo &buildInfo, const RenderBottomLevelASMesh *meshes, uint32_t meshCount, bool preferFastBuild, bool preferFastTrace) {
        assert(meshes != nullptr);
        assert(meshCount > 0);

        uint32_t primitiveCount = 0;
        thread_local std::vector<uint32_t> geometryPrimitiveCounts;
        geometryPrimitiveCounts.resize(meshCount);

        buildInfo.buildData.resize(sizeof(VkAccelerationStructureGeometryKHR) * meshCount);
        VkAccelerationStructureGeometryKHR *geometries = reinterpret_cast<VkAccelerationStructureGeometryKHR *>(buildInfo.buildData.data());
        for (uint32_t i = 0; i < meshCount; i++) {
            const RenderBottomLevelASMesh &mesh = meshes[i];
            VkAccelerationStructureGeometryKHR &geometry = geometries[i];
            geometry = {};
            geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geometry.flags = VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
            geometry.flags |= mesh.isOpaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;

            const VulkanBuffer *interfaceVertexBuffer = static_cast<const VulkanBuffer *>(mesh.vertexBuffer.ref);
            const VulkanBuffer *interfaceIndexBuffer = static_cast<const VulkanBuffer *>(mesh.indexBuffer.ref);
            assert((interfaceIndexBuffer == nullptr) || ((interfaceIndexBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT) && "Acceleration structure input allowed on index buffer."));
            assert((interfaceVertexBuffer == nullptr) || ((interfaceVertexBuffer->desc.flags & RenderBufferFlag::ACCELERATION_STRUCTURE_INPUT) && "Acceleration structure input allowed on vertex buffer."));

            VkAccelerationStructureGeometryTrianglesDataKHR &triangles = geometry.geometry.triangles;
            triangles = {};
            triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            triangles.vertexFormat = toVk(mesh.vertexFormat);
            triangles.vertexStride = mesh.vertexStride;
            triangles.maxVertex = mesh.vertexCount - 1;

            if (interfaceVertexBuffer != nullptr) {
                VkBufferDeviceAddressInfo vertexAddressInfo = {};
                vertexAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
                vertexAddressInfo.buffer = interfaceVertexBuffer->vk;
                triangles.vertexData.deviceAddress = vkGetBufferDeviceAddress(vk, &vertexAddressInfo) + mesh.vertexBuffer.offset;
            }

            if (interfaceIndexBuffer != nullptr) {
                triangles.indexType = toIndexType(mesh.indexFormat);

                VkBufferDeviceAddressInfo indexAddressInfo = {};
                indexAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
                indexAddressInfo.buffer = interfaceIndexBuffer->vk;
                triangles.indexData.deviceAddress = vkGetBufferDeviceAddress(vk, &indexAddressInfo) + mesh.indexBuffer.offset;
                geometryPrimitiveCounts[i] = mesh.indexCount / 3;
            }
            else {
                triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
                geometryPrimitiveCounts[i] = mesh.vertexCount / 3;
            }

            primitiveCount += geometryPrimitiveCounts[i];
        }

        VkAccelerationStructureBuildGeometryInfoKHR buildGeometryInfo = {};
        buildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildGeometryInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        buildGeometryInfo.flags = toRTASBuildFlags(preferFastBuild, preferFastTrace);
        buildGeometryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildGeometryInfo.pGeometries = geometries;
        buildGeometryInfo.geometryCount = meshCount;

        VkAccelerationStructureBuildSizesInfoKHR buildSizesInfo = {};
        buildSizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        vkGetAccelerationStructureBuildSizesKHR(vk, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildGeometryInfo, geometryPrimitiveCounts.data(), &buildSizesInfo);

        buildInfo.meshCount = meshCount;
        buildInfo.primitiveCount = primitiveCount;
        buildInfo.preferFastBuild = preferFastBuild;
        buildInfo.preferFastTrace = preferFastTrace;
        buildInfo.scratchSize = roundUp(buildSizesInfo.buildScratchSize, AccelerationStructureBufferAlignment);
        buildInfo.accelerationStructureSize = roundUp(buildSizesInfo.accelerationStructureSize, AccelerationStructureBufferAlignment);
    }

    void VulkanDevice::setTopLevelASBuildInfo(RenderTopLevelASBuildInfo &buildInfo, const RenderTopLevelASInstance *instances, uint32_t instanceCount, bool preferFastBuild, bool preferFastTrace) {
        assert(instances != nullptr);
        assert(instanceCount > 0);

        // Build the instance data to be uploaded.
        buildInfo.instancesBufferData.resize(sizeof(VkAccelerationStructureInstanceKHR) * instanceCount, 0);
        VkAccelerationStructureInstanceKHR *bufferInstances = reinterpret_cast<VkAccelerationStructureInstanceKHR *>(buildInfo.instancesBufferData.data());
        for (uint32_t i = 0; i < instanceCount; i++) {
            const RenderTopLevelASInstance &instance = instances[i];
            const VulkanBuffer *interfaceBottomLevelAS = static_cast<const VulkanBuffer *>(instance.bottomLevelAS.ref);
            assert(interfaceBottomLevelAS != nullptr);

            VkAccelerationStructureInstanceKHR &bufferInstance = bufferInstances[i];
            bufferInstance.instanceCustomIndex = instance.instanceID;
            bufferInstance.mask = instance.instanceMask;
            bufferInstance.instanceShaderBindingTableRecordOffset = instance.instanceContributionToHitGroupIndex;
            bufferInstance.flags = instance.cullDisable ? VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR : 0;
            memcpy(bufferInstance.transform.matrix, instance.transform.m, sizeof(bufferInstance.transform.matrix));

            VkBufferDeviceAddressInfo blasAddressInfo = {};
            blasAddressInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
            blasAddressInfo.buffer = interfaceBottomLevelAS->vk;
            bufferInstance.accelerationStructureReference = vkGetBufferDeviceAddress(vk, &blasAddressInfo) + instance.bottomLevelAS.offset;
        }

        // Retrieve the size the TLAS will require.
        VkAccelerationStructureGeometryKHR topGeometry = {};
        topGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        topGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;

        VkAccelerationStructureGeometryInstancesDataKHR &instancesData = topGeometry.geometry.instances;
        instancesData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;

        VkAccelerationStructureBuildGeometryInfoKHR buildGeometryInfo = {};
        buildGeometryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildGeometryInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        buildGeometryInfo.flags = toRTASBuildFlags(preferFastBuild, preferFastTrace);
        buildGeometryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildGeometryInfo.pGeometries = &topGeometry;
        buildGeometryInfo.geometryCount = 1;

        VkAccelerationStructureBuildSizesInfoKHR buildSizesInfo = {};
        buildSizesInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        vkGetAccelerationStructureBuildSizesKHR(vk, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildGeometryInfo, &instanceCount, &buildSizesInfo);

        buildInfo.instanceCount = instanceCount;
        buildInfo.preferFastBuild = preferFastBuild;
        buildInfo.preferFastTrace = preferFastTrace;
        buildInfo.scratchSize = roundUp(buildSizesInfo.buildScratchSize, AccelerationStructureBufferAlignment);
        buildInfo.accelerationStructureSize = roundUp(buildSizesInfo.accelerationStructureSize, AccelerationStructureBufferAlignment);
    }
    
    void VulkanDevice::setShaderBindingTableInfo(RenderShaderBindingTableInfo &tableInfo, const RenderShaderBindingGroups &groups, const RenderPipeline *pipeline, RenderDescriptorSet **descriptorSets, uint32_t descriptorSetCount) {
        assert(pipeline != nullptr);
        assert((descriptorSets != nullptr) && "Vulkan doesn't require descriptor sets, but they should be passed to keep consistency with D3D12.");

        const VulkanRaytracingPipeline *raytracingPipeline = static_cast<const VulkanRaytracingPipeline *>(pipeline);
        assert((raytracingPipeline->type == VulkanPipeline::Type::Raytracing) && "Only raytracing pipelines can be used to build shader binding tables.");
        assert((raytracingPipeline->descriptorSetCount <= descriptorSetCount) && "There must be enough descriptor sets available for the pipeline.");

        const uint32_t handleSize = rtPipelineProperties.shaderGroupHandleSize;
        thread_local std::vector<uint8_t> groupHandles;
        groupHandles.clear();
        groupHandles.resize(raytracingPipeline->groupCount * handleSize, 0);
        VkResult res = vkGetRayTracingShaderGroupHandlesKHR(vk, raytracingPipeline->vk, 0, raytracingPipeline->groupCount, groupHandles.size(), groupHandles.data());
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkGetRayTracingShaderGroupHandlesKHR failed with error code 0x%X.\n", res);
            return;
        }
        
        const uint32_t handleSizeAligned = roundUp(handleSize, rtPipelineProperties.shaderGroupHandleAlignment);
        const uint32_t regionAlignment = roundUp(handleSizeAligned, rtPipelineProperties.shaderGroupBaseAlignment);
        uint64_t tableSize = 0;

        auto setGroup = [&](RenderShaderBindingGroupInfo &groupInfo, const RenderShaderBindingGroup &renderGroup) {
            groupInfo.startIndex = 0;

            if (renderGroup.pipelineProgramsCount == 0) {
                groupInfo.stride = 0;
                groupInfo.offset = 0;
                groupInfo.size = 0;
            }
            else {
                groupInfo.stride = regionAlignment;
                groupInfo.offset = tableSize;
                groupInfo.size = groupInfo.stride * renderGroup.pipelineProgramsCount;
                tableSize += groupInfo.size;
            }
        };

        setGroup(tableInfo.groups.rayGen, groups.rayGen);
        setGroup(tableInfo.groups.miss, groups.miss);
        setGroup(tableInfo.groups.hitGroup, groups.hitGroup);
        setGroup(tableInfo.groups.callable, groups.callable);

        tableSize = roundUp(tableSize, ShaderBindingTableAlignment);
        tableInfo.tableBufferData.clear();
        tableInfo.tableBufferData.resize(tableSize, 0);

        auto copyGroupData = [&](RenderShaderBindingGroupInfo &groupInfo, const RenderShaderBindingGroup &renderGroup) {
            for (uint32_t i = 0; i < renderGroup.pipelineProgramsCount; i++) {
                const uint8_t *shaderId = groupHandles.data() + renderGroup.pipelinePrograms[i].programIndex * handleSize;
                const uint64_t tableOffset = groupInfo.offset + i * groupInfo.stride;
                memcpy(&tableInfo.tableBufferData[tableOffset], shaderId, handleSize);
            }
        };

        copyGroupData(tableInfo.groups.rayGen, groups.rayGen);
        copyGroupData(tableInfo.groups.miss, groups.miss);
        copyGroupData(tableInfo.groups.hitGroup, groups.hitGroup);
        copyGroupData(tableInfo.groups.callable, groups.callable);
    }

    const RenderDeviceCapabilities &VulkanDevice::getCapabilities() const {
        return capabilities;
    }

    const RenderDeviceDescription &VulkanDevice::getDescription() const {
        return description;
    }

    RenderSampleCounts VulkanDevice::getSampleCountsSupported(RenderFormat format) const {
        if (RenderFormatIsDepth(format)) {
            return RenderSampleCounts(physicalDeviceProperties.limits.framebufferDepthSampleCounts);
        }
        else {
            return RenderSampleCounts(physicalDeviceProperties.limits.framebufferColorSampleCounts);
        }
    }

    void VulkanDevice::release() {
        nullBuffer = nullptr; // force destruction before destroying allocator

        if (allocator != VK_NULL_HANDLE) {
            vmaDestroyAllocator(allocator);
            allocator = VK_NULL_HANDLE;
        }

        if (vk != VK_NULL_HANDLE) {
            vkDestroyDevice(vk, nullptr);
            vk = VK_NULL_HANDLE;
        }
    }

    bool VulkanDevice::isValid() const {
        return vk != nullptr;
    }

    bool VulkanDevice::beginCapture() {
        assert(false && "Captures are not currently implemented in Vulkan.");
        return false;
    }

    bool VulkanDevice::endCapture() {
        assert(false && "Captures are not currently implemented in Vulkan.");
        return false;
    }

    // VulkanInterface

#if PLUME_SDL_VULKAN_ENABLED
    VulkanInterface::VulkanInterface(RenderWindow sdlWindow) {
#else
    VulkanInterface::VulkanInterface() {
#endif
        // The host may have loaded volk already (custom driver via volkInitializeCustom).
        VkResult res = vkGetInstanceProcAddr != nullptr ? VK_SUCCESS : volkInitialize();
        if (res != VK_SUCCESS) {
            fprintf(stderr, "volkInitialize failed with error code 0x%X.\n", res);
            return;
        }

        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "plume";
        appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
        appInfo.pEngineName = "plume";
        appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
        appInfo.apiVersion = VK_API_VERSION_1_2;

        VkInstanceCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        createInfo.pApplicationInfo = &appInfo;
        createInfo.ppEnabledLayerNames = nullptr;
        createInfo.enabledLayerCount = 0;

#   ifdef __APPLE__
        createInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
#   endif

        // Check for extensions.
        uint32_t extensionCount;
        vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr);

        std::vector<VkExtensionProperties> availableExtensions(extensionCount);
        vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, availableExtensions.data());

        std::unordered_set<std::string> requiredExtensions = RequiredInstanceExtensions;
        std::unordered_set<std::string> supportedOptionalExtensions;
#   if DLSS_ENABLED
        const std::unordered_set<std::string> dlssExtensions = DLSS::getRequiredInstanceExtensionsVulkan();
#   endif

#   if PLUME_SDL_VULKAN_ENABLED
        // Push the extensions specified by SDL as required.
        // SDL2 has this awkward requirement for the window to pull the extensions from. 
        // This can be removed when upgrading to SDL3.
        if (sdlWindow != nullptr) {
            uint32_t sdlVulkanExtensionCount = 0;
            if (SDL_Vulkan_GetInstanceExtensions(sdlWindow, &sdlVulkanExtensionCount, nullptr)) {
                std::vector<char *> sdlVulkanExtensions;
                sdlVulkanExtensions.resize(sdlVulkanExtensionCount);
                if (SDL_Vulkan_GetInstanceExtensions(sdlWindow, &sdlVulkanExtensionCount, (const char **)(sdlVulkanExtensions.data()))) {
                    for (char *sdlVulkanExtension : sdlVulkanExtensions) {
                        requiredExtensions.insert(sdlVulkanExtension);
                    }
                }
            }
        }
#   endif

        std::unordered_set<std::string> missingRequiredExtensions = requiredExtensions;
        for (uint32_t i = 0; i < extensionCount; i++) {
            const std::string extensionName(availableExtensions[i].extensionName);
            missingRequiredExtensions.erase(extensionName);

            if (OptionalInstanceExtensions.find(extensionName) != OptionalInstanceExtensions.end()) {
                supportedOptionalExtensions.insert(extensionName);
            }
#       if DLSS_ENABLED
            else if (dlssExtensions.find(extensionName) != dlssExtensions.end()) {
                supportedOptionalExtensions.insert(extensionName);
            }
#       endif
        }

        if (!missingRequiredExtensions.empty()) {
            for (const std::string &extension : missingRequiredExtensions) {
                fprintf(stderr, "Missing required extension: %s.\n", extension.c_str());
            }

            fprintf(stderr, "Unable to create instance. Required extensions are missing.\n");
            return;
        }

        std::vector<const char *> enabledExtensions;
        for (const std::string &extension : requiredExtensions) {
            enabledExtensions.push_back(extension.c_str());
        }

        for (const std::string &extension : supportedOptionalExtensions) {
            enabledExtensions.push_back(extension.c_str());
        }

        createInfo.ppEnabledExtensionNames = enabledExtensions.data();
        createInfo.enabledExtensionCount = uint32_t(enabledExtensions.size());

#   ifdef VULKAN_VALIDATION_LAYER_ENABLED
        // Search for validation layer and enabled it.
        uint32_t layerCount;
        vkEnumerateInstanceLayerProperties(&layerCount, nullptr);

        std::vector<VkLayerProperties> availableLayers(layerCount);
        vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());
        
        const char validationLayerName[] = "VK_LAYER_KHRONOS_validation";
        const char *enabledLayerNames[] = { validationLayerName };
        for (const VkLayerProperties &layerProperties : availableLayers) {
            if (strcmp(layerProperties.layerName, validationLayerName) == 0) {
                createInfo.ppEnabledLayerNames = enabledLayerNames;
                createInfo.enabledLayerCount = 1;
                break;
            }
        }
#   endif
        
        res = vkCreateInstance(&createInfo, nullptr, &instance);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkCreateInstance failed with error code 0x%X.\n", res);
            return;
        }

        volkLoadInstance(instance);

        // Fill capabilities.
        capabilities.shaderFormat = RenderShaderFormat::SPIRV;

        // Fill device names.
        uint32_t deviceCount = 0;
        vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);
        if (deviceCount > 0) {
            std::vector<VkPhysicalDevice> physicalDevices(deviceCount);
            vkEnumeratePhysicalDevices(instance, &deviceCount, physicalDevices.data());

            for (uint32_t i = 0; i < deviceCount; i++) {
                VkPhysicalDeviceProperties deviceProperties;
                vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProperties);
                uint32_t deviceTypeIndex = deviceProperties.deviceType;
                if (deviceTypeIndex <= 4) {
                    deviceNames.emplace_back(deviceProperties.deviceName);
                }
            }
        }
    }

    VulkanInterface::~VulkanInterface() {
        if (instance != nullptr) {
            vkDestroyInstance(instance, nullptr);
        }
    }

    std::unique_ptr<RenderDevice> VulkanInterface::createDevice(const std::string &preferredDeviceName) {
        std::unique_ptr<VulkanDevice> createdDevice = std::make_unique<VulkanDevice>(this, preferredDeviceName);
        return createdDevice->isValid() ? std::move(createdDevice) : nullptr;
    }

    const RenderInterfaceCapabilities &VulkanInterface::getCapabilities() const {
        return capabilities;
    }

    const std::vector<std::string> &VulkanInterface::getDeviceNames() const {
        return deviceNames;
    }

    bool VulkanInterface::isValid() const {
        return instance != nullptr;
    }

    // Global creation function.

#if PLUME_SDL_VULKAN_ENABLED
    std::unique_ptr<RenderInterface> CreateVulkanInterface(RenderWindow sdlWindow) {
        std::unique_ptr<VulkanInterface> createdInterface = std::make_unique<VulkanInterface>(sdlWindow);
        return createdInterface->isValid() ? std::move(createdInterface) : nullptr;
    }
#else
    std::unique_ptr<RenderInterface> CreateVulkanInterface() {
        std::unique_ptr<VulkanInterface> createdInterface = std::make_unique<VulkanInterface>();
        return createdInterface->isValid() ? std::move(createdInterface) : nullptr;
    }
#endif
};
