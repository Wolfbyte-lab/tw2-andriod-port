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
#include "../src/tw2_loadstore733.h"  // work733: load/store/liveness contract decisions
#include "../src/tw2_frame_timeline.h"  // work1001 frame timeline census (log-only)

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

// work1001 frame timeline GPU leg (log-only; design work997). The
// consultant shape, adapted to this tree: video.cpp (which owns the
// slot ring and the old GPU field) is not in the overlay, so each
// command list carries its own 2-query pool -- reset+TOP_OF_PIPE at
// begin(), BOTTOM_OF_PIPE at end(), attributed at submit, read late
// at the next begin() of the same list, which is after the slot's
// fence wait in every healthy path. Read is 64-bit + AVAILABILITY,
// never WAIT: a not-ready pair is counted and dropped, never waited
// on, so the census cannot stall the render thread it measures.
// Durations only: GPU ticks are never mapped onto the wall clock
// (calibrated timestamps may be absent on KGSL/Turnip), and the
// difference is masked to timestampValidBits before conversion.
// validBits==0 disables the leg and says so once; it never fabricates.
namespace plume {
namespace {
uint32_t Tw2TimestampValidBits(VulkanDevice *device, uint32_t familyIndex) {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device->physicalDevice, &count, nullptr);
    if (familyIndex >= count)
        return 0;
    std::vector<VkQueueFamilyProperties> props(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device->physicalDevice, &count, props.data());
    return props[familyIndex].timestampValidBits;
}
uint64_t Tw2TimestampMask(uint32_t validBits) {
    return validBits >= 64 ? ~0ull : ((1ull << validBits) - 1ull);
}
void Tw2TimelineProbe(VulkanCommandList *list) {
    if (list->tlState != 0)
        return;
    list->tlState = 2;  // disabled until proven usable below
    if (!tw2_timeline::On())
        return;
    VulkanDevice *device = list->queue->device;
    list->tlValidBits = Tw2TimestampValidBits(device, list->queue->familyIndex);
    list->tlPeriodNs = device->physicalDeviceProperties.limits.timestampPeriod;
    if (list->tlValidBits == 0 || list->tlPeriodNs <= 0.0f) {
        tw2_timeline::OnGpuNoValidBits();
        static std::atomic<bool> said{false};
        if (!said.exchange(true, std::memory_order_relaxed)) {
            char line[192];
            std::snprintf(line, sizeof(line),
                          "[frame-timeline] GPU leg disabled: family %u "
                          "timestampValidBits=%u period=%.3fns (no fabricated GPU time)",
                          list->queue->familyIndex, list->tlValidBits,
                          double(list->tlPeriodNs));
            TW2_PortLog(line);
        }
        return;
    }
    VkQueryPoolCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = 2;
    if (vkCreateQueryPool(device->vk, &info, nullptr, &list->tlPool) != VK_SUCCESS) {
        list->tlPool = VK_NULL_HANDLE;
        tw2_timeline::OnGpuSkip(false);
        return;
    }
    list->tlState = 1;
    static std::atomic<bool> said{false};
    if (!said.exchange(true, std::memory_order_relaxed)) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "[frame-timeline] GPU leg on: family %u validBits=%u "
                      "period=%.3fns per-list pool, read-late no-WAIT",
                      list->queue->familyIndex, list->tlValidBits,
                      double(list->tlPeriodNs));
        TW2_PortLog(line);
    }
}
void Tw2TimelineReadLate(VulkanCommandList *list) {
    if (!list->tlPending || list->tlPool == VK_NULL_HANDLE)
        return;
    list->tlPending = false;
    uint64_t raw[4] = {};  // value, availability, value, availability
    const VkResult res = vkGetQueryPoolResults(
        list->queue->device->vk, list->tlPool, 0, 2, sizeof(raw), raw,
        sizeof(uint64_t) * 2,
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if ((res != VK_SUCCESS && res != VK_NOT_READY) || raw[1] == 0 || raw[3] == 0) {
        tw2_timeline::OnGpuSkip(true);
        return;
    }
    const uint64_t mask = Tw2TimestampMask(list->tlValidBits);
    const uint64_t ticks = (raw[2] - raw[0]) & mask;
    tw2_timeline::OnGpuMs(list->tlFrameId,
                          double(ticks) * double(list->tlPeriodNs) / 1.0e6);
}
}  // namespace
}  // namespace plume


// work771 census (log-only, held): allocator/upload-path blindness.
// Every plume buffer/image allocation discards its VmaAllocationInfo:
// textures are created with VmaAllocationCreateInfo.usage left 0
// (VMA_MEMORY_USAGE_UNKNOWN) + preferredFlags DEVICE_LOCAL only, buffers
// with AUTO + preferred-only for DEFAULT, and every Color/Depth target
// desc is committed=true -> VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT,
// i.e. its own vkAllocateMemory bypassing suballocation. Nothing has
// ever logged the granted memory type/property flags, dedicated vs
// suballocated split, allocation-size waste, live dedicated count vs
// maxMemoryAllocationCount, create latency, descriptor-pool/layout/
// sampler create churn, map/unmap calls, or GENERAL-layout barriers.
// This census counts exactly those, windowed per 512 alloc events.
// Log-only: no allocation parameter, order, or lifetime changes.
// Escape tw2-no-alloc-census.txt: register in tw2_graphics_selftest.cpp
// kFlags + MainActivity.java Reset when folded; never hand to Yousef.
namespace census771 {
inline bool On() {
    static const bool on = !TW2_FlagFilePresent || !TW2_FlagFilePresent("tw2-no-alloc-census.txt");
    return on;
}
inline uint64_t NowUs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
struct Acc {
    std::atomic<uint64_t> buf{0}, img{0}, bufDed{0}, imgDed{0}, sub{0};
    std::atomic<uint64_t> reqKB{0}, allocKB{0}, wasteKB{0}, imgAllocKB{0};
    std::atomic<uint64_t> devLocal{0}, hostVis{0}, hostCoh{0}, hostCached{0}, lazy{0};
    std::atomic<uint64_t> imgNotDevLocal{0}, imgHostVis{0}, bufDefaultNotDevLocal{0};
    std::atomic<uint64_t> createUs{0}, createMaxUs{0}, slow1ms{0};
    std::atomic<uint64_t> descSets{0}, samplers{0}, layouts{0}, maps{0}, unmaps{0}, general{0};
    std::atomic<uint64_t> heap[4]{};  // DEFAULT/UPLOAD/READBACK/GPU_UPLOAD buffers
};
Acc g;
std::atomic<uint64_t> g_events{0}, g_window_start_us{0};
std::atomic<int64_t> g_live_dedicated{0}, g_peak_dedicated{0};
std::atomic<bool> g_announced{false};
inline void BumpMax(std::atomic<uint64_t> &a, uint64_t v) {
    uint64_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}
inline void Flush() {
    const uint64_t now = NowUs();
    const uint64_t start = g_window_start_us.exchange(now, std::memory_order_relaxed);
    char line[768];
    std::snprintf(line, sizeof(line),
        "[alloc771] winMs %llu buf %llu img %llu bufDed %llu imgDed %llu suballocOffNZ %llu "
        "liveDed %lld peakDed %lld heap D/U/R/G %llu/%llu/%llu/%llu reqKB %llu allocKB %llu "
        "wasteKB %llu imgAllocKB %llu granted devLocal %llu hostVis %llu hostCoh %llu hostCached %llu lazy %llu "
        "imgNotDevLocal %llu imgHostVis %llu bufDefaultNotDevLocal %llu createUs %llu createMaxUs %llu slow1ms %llu "
        "descSets %llu samplers %llu layouts %llu maps %llu unmaps %llu generalBarriers %llu",
        (unsigned long long)(start ? (now - start) / 1000 : 0),
        (unsigned long long)g.buf.exchange(0), (unsigned long long)g.img.exchange(0),
        (unsigned long long)g.bufDed.exchange(0), (unsigned long long)g.imgDed.exchange(0),
        (unsigned long long)g.sub.exchange(0),
        (long long)g_live_dedicated.load(), (long long)g_peak_dedicated.load(),
        (unsigned long long)g.heap[0].exchange(0), (unsigned long long)g.heap[1].exchange(0),
        (unsigned long long)g.heap[2].exchange(0), (unsigned long long)g.heap[3].exchange(0),
        (unsigned long long)g.reqKB.exchange(0), (unsigned long long)g.allocKB.exchange(0),
        (unsigned long long)g.wasteKB.exchange(0), (unsigned long long)g.imgAllocKB.exchange(0),
        (unsigned long long)g.devLocal.exchange(0), (unsigned long long)g.hostVis.exchange(0),
        (unsigned long long)g.hostCoh.exchange(0), (unsigned long long)g.hostCached.exchange(0),
        (unsigned long long)g.lazy.exchange(0),
        (unsigned long long)g.imgNotDevLocal.exchange(0), (unsigned long long)g.imgHostVis.exchange(0),
        (unsigned long long)g.bufDefaultNotDevLocal.exchange(0),
        (unsigned long long)g.createUs.exchange(0), (unsigned long long)g.createMaxUs.exchange(0),
        (unsigned long long)g.slow1ms.exchange(0),
        (unsigned long long)g.descSets.exchange(0), (unsigned long long)g.samplers.exchange(0),
        (unsigned long long)g.layouts.exchange(0), (unsigned long long)g.maps.exchange(0),
        (unsigned long long)g.unmaps.exchange(0), (unsigned long long)g.general.exchange(0));
    TW2_PortLog(line);
}
inline void Tick() {
    if (!g_announced.exchange(true)) {
        g_window_start_us.store(NowUs(), std::memory_order_relaxed);
        TW2_PortLog("[alloc771] ON (escape tw2-no-alloc-census.txt)");
    }
    if (g_events.fetch_add(1, std::memory_order_relaxed) % 512 == 511)
        Flush();
}
// kind: 0 buffer, 1 image. heap: RenderHeapType value for buffers, 0 images.
inline void NoteAlloc(int kind, uint32_t heap, bool committed, uint64_t requested,
                      const VmaAllocationInfo &info, VmaAllocator allocator, uint64_t us) {
    if (!On())
        return;
    const VkPhysicalDeviceMemoryProperties *props = nullptr;
    vmaGetMemoryProperties(allocator, &props);
    VkMemoryPropertyFlags flags = 0;
    if (props && info.memoryType < props->memoryTypeCount)
        flags = props->memoryTypes[info.memoryType].propertyFlags;
    if (kind == 0) {
        g.buf.fetch_add(1, std::memory_order_relaxed);
        if (heap >= 1 && heap <= 4)  // RenderHeapType: UNKNOWN=0, DEFAULT=1..
            g.heap[heap - 1].fetch_add(1, std::memory_order_relaxed);
        g.reqKB.fetch_add(requested / 1024, std::memory_order_relaxed);
        g.allocKB.fetch_add(info.size / 1024, std::memory_order_relaxed);
        if (info.size > requested)
            g.wasteKB.fetch_add((info.size - requested) / 1024, std::memory_order_relaxed);
        if (heap == 1 && !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            g.bufDefaultNotDevLocal.fetch_add(1, std::memory_order_relaxed);
    } else {
        g.img.fetch_add(1, std::memory_order_relaxed);
        g.imgAllocKB.fetch_add(info.size / 1024, std::memory_order_relaxed);
        if (!(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            g.imgNotDevLocal.fetch_add(1, std::memory_order_relaxed);
        if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
            g.imgHostVis.fetch_add(1, std::memory_order_relaxed);
    }
    if (committed) {
        (kind == 0 ? g.bufDed : g.imgDed).fetch_add(1, std::memory_order_relaxed);
        const int64_t live = g_live_dedicated.fetch_add(1, std::memory_order_relaxed) + 1;
        int64_t peak = g_peak_dedicated.load(std::memory_order_relaxed);
        while (live > peak && !g_peak_dedicated.compare_exchange_weak(peak, live, std::memory_order_relaxed)) {}
    } else if (info.offset != 0) {
        g.sub.fetch_add(1, std::memory_order_relaxed);
    }
    if (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) g.devLocal.fetch_add(1, std::memory_order_relaxed);
    if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) g.hostVis.fetch_add(1, std::memory_order_relaxed);
    if (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) g.hostCoh.fetch_add(1, std::memory_order_relaxed);
    if (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) g.hostCached.fetch_add(1, std::memory_order_relaxed);
    if (flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) g.lazy.fetch_add(1, std::memory_order_relaxed);
    g.createUs.fetch_add(us, std::memory_order_relaxed);
    BumpMax(g.createMaxUs, us);
    if (us >= 1000)
        g.slow1ms.fetch_add(1, std::memory_order_relaxed);
    Tick();
}
inline void NoteDestroy(bool committed) {
    if (committed && On())
        g_live_dedicated.fetch_sub(1, std::memory_order_relaxed);
}
inline void NoteCreate(int what) {  // 2 descSet(+pool+layout) 3 sampler 4 layout 5 map 6 unmap 7 general
    if (!On())
        return;
    std::atomic<uint64_t> *dst = what == 2 ? &g.descSets : what == 3 ? &g.samplers :
        what == 4 ? &g.layouts : what == 5 ? &g.maps : what == 6 ? &g.unmaps : &g.general;
    dst->fetch_add(1, std::memory_order_relaxed);
    Tick();  // work792: create/map/general counts flush even with no allocs
}
}  // namespace census771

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

// work760 census (log-only, escape tw2-no-hostcached-census.txt): the
// RenderBufferFlag::HOST_CACHED contract (plume_render_interface_types.h:
// CPU-cached upload memory, published with unmap(range), read after
// map(range)) is never read by this backend -- VulkanBuffer creation keys
// only on heapType, and map/unmap ignore their ranges and call
// vmaMapMemory/vmaUnmapMemory. Count what that costs in occurrence terms:
// HOST_CACHED buffers created (with the memory type VMA actually chose and
// its property flags: HOST_CACHED bit = 0x8, HOST_COHERENT = 0x4,
// HOST_VISIBLE = 0x2, DEVICE_LOCAL = 0x1) and map/unmap call volume split
// by ranged (cache-maintenance idiom) vs unranged. No behaviour change.
namespace {
std::atomic<uint64_t> g_tw2_hc_buffers{0}, g_tw2_hc_bytes{0};
std::atomic<uint64_t> g_tw2_hc_maps{0}, g_tw2_hc_unmaps{0};
std::atomic<uint64_t> g_tw2_hc_range_maps{0}, g_tw2_hc_range_unmaps{0};
bool Tw2HostCachedCensusOn() {
    static const bool on = [] {
        const bool off = TW2_FlagFilePresent != nullptr &&
                         TW2_FlagFilePresent("tw2-no-hostcached-census.txt");
        TW2_PortLog(off ? "[hostcached760] census OFF (tw2-no-hostcached-census.txt)"
                        : "[hostcached760] census ON (escape tw2-no-hostcached-census.txt)");
        return !off;
    }();
    return on;
}
void Tw2HostCachedCensusCreate(int heap_type, uint32_t flags, uint64_t size,
                               uint32_t memory_type, uint32_t property_flags) {
    if (!Tw2HostCachedCensusOn())
        return;
    const bool host_cached = (flags & (1u << 11)) != 0;  // HOST_CACHED
    if (host_cached) {
        g_tw2_hc_buffers.fetch_add(1, std::memory_order_relaxed);
        g_tw2_hc_bytes.fetch_add(size, std::memory_order_relaxed);
    }
    static std::atomic<unsigned> said{0};
    if ((host_cached || heap_type != 1) &&  // 1 = RenderHeapType::DEFAULT
        said.fetch_add(1, std::memory_order_relaxed) < 24) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[hostcached760] buffer heap %d flags %08X size %llu "
                      "hostCached %d memType %u props %02X (DL %d HV %d COH %d CACHED %d)",
                      heap_type, flags, (unsigned long long)size, host_cached ? 1 : 0,
                      memory_type, property_flags, (property_flags & 0x1u) ? 1 : 0,
                      (property_flags & 0x2u) ? 1 : 0, (property_flags & 0x4u) ? 1 : 0,
                      (property_flags & 0x8u) ? 1 : 0);
        TW2_PortLog(line);
    }
}
void Tw2HostCachedCensusMapUnmap(bool is_map, bool ranged) {
    if (!Tw2HostCachedCensusOn())
        return;
    const uint64_t n = (is_map ? g_tw2_hc_maps : g_tw2_hc_unmaps)
                           .fetch_add(1, std::memory_order_relaxed) + 1;
    if (ranged)
        (is_map ? g_tw2_hc_range_maps : g_tw2_hc_range_unmaps)
            .fetch_add(1, std::memory_order_relaxed);
    if ((n & 8191u) == 0) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[hostcached760] maps %llu (ranged %llu) unmaps %llu (ranged %llu) "
                      "hostCachedBuffers %llu bytes %llu",
                      (unsigned long long)g_tw2_hc_maps.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_hc_range_maps.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_hc_unmaps.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_hc_range_unmaps.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_hc_buffers.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_hc_bytes.load(std::memory_order_relaxed));
        TW2_PortLog(line);
    }
}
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
// work733 pass census (LOG-ONLY, default ON, escape
// tw2-no-pass-census.txt): price pass merging / load-store contract
// exactly from one device log. [gpu-passes] totals cannot say which
// STOREs were ever read: a store whose next touch is a LOAD of the
// same attachment with no sampled/copy/present read between is a
// redundant pair (merging/deferral removes both directions); a store
// whose next touch is CLEAR / copy-overwrite / discard is a dead
// store (storeOp DONT_CARE removes it); a store read via SHADER_READ
// / COPY_SOURCE / RESOLVE_SOURCE / PRESENT first is sampled-later
// (only subpass/input-attachment or sample-in-place handover could
// remove it -- priced separately, never counted redundant).
// Sampled-later is inferred from barrier layout, not descriptor
// binds (plume cannot see descriptor contents): a transition to a
// read layout that is never actually sampled counts sampled-later,
// so redundant pairs are a lower bound. Epoch = 300 successful
// presents; recording runs ahead of present, so a window is a
// recording slice whose per-swap means are exact in steady state
// and smeared by frames-ahead at transients. Pair/dead/sampled
// events attribute to the window where the next touch resolves
// them. Zero picture effect: no Vulkan call, layout or bookkeeping
// changes; one mutex + hash lookup per attachment begin/end,
// barrier texture and copy/resolve (~400/swap, no draw hook).
// Log capped at 40 windows (12000 presents) + ON/OFF banner.
namespace {
bool Tw2PassCensusOn() {
    static const bool on = [] {
        const bool off = TW2_FlagFilePresent != nullptr &&
                         TW2_FlagFilePresent("tw2-no-pass-census.txt");
        TW2_PortLog(off ? "[pass-census] OFF (tw2-no-pass-census.txt)"
                        : "[pass-census] ON (escape tw2-no-pass-census.txt)");
        return !off;
    }();
    return on;
}
struct Tw2PcTex {
    VkImage image = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    int format = 0;
    bool pending = false;       // stored (or copy-written), not yet resolved
    bool pendingCopy = false;   // pending write was a copy/resolve dest
    bool readSince = false;     // read layout/copy-src/present since store
    uint64_t pendingBytes = 0;
    uint32_t pendingArea = 0;
    bool open = false;          // attachment of the currently open pass
    bool openStore = false;
    uint64_t openBytes = 0;
    uint32_t openArea = 0;
    // work1009c: framebuffer identity of the open / pending-store pass,
    // so a redundant pair can be split same-fb (defer-addressable
    // shape: break, then re-begin the same target) vs A->B->A (needs
    // draw reordering, defer cannot touch it). Log-only.
    const void *openFb = nullptr;
    const void *pendingFb = nullptr;
};
struct Tw2PcAgg {
    uint64_t begins = 0, barrierBatches = 0, barrierTextures = 0;
    uint64_t loadOps[4] = {};   // LOAD, CLEAR, NONE, DISCARD (attachment-level)
    uint64_t loadBytes = 0, storeBytes = 0;
    uint64_t pairCount = 0, pairBytes = 0;          // one-way bytes
    uint64_t pairFullCount = 0, pairFullBytes = 0;  // area >= 800k
    uint64_t pairSameFbCount = 0, pairSameFbBytes = 0;  // work1009c
    uint64_t deadClear = 0, deadCopy = 0, deadDiscard = 0, deadBytes = 0;
    uint64_t sampledCount = 0, sampledBytes = 0;
    uint64_t sampledShader = 0, sampledCopySrc = 0, sampledPresent = 0;
    uint64_t copyOps = 0, copyBytes = 0, resolveOps = 0, resolveBytes = 0;
    uint64_t copyDstSampled = 0, loadAfterCopy = 0, loadAfterCopyBytes = 0;
    uint64_t bucketBegins[4] = {}, bucketLoad[4] = {}, bucketStore[4] = {};
    uint64_t fmtAtt[3] = {}, fmtLoad[3] = {};  // >=8B, 4B, <4B per texel
    uint64_t overlaps = 0, resets = 0, overflow = 0, unresolvedDestroy = 0;
};
std::mutex g_tw2_pc_mutex;
std::unordered_map<const void *, Tw2PcTex> g_tw2_pc_tex;
std::vector<const void *> g_tw2_pc_open;
const void *g_tw2_pc_open_cmd = nullptr;
Tw2PcAgg g_tw2_pc_agg;
uint64_t g_tw2_pc_presents = 0, g_tw2_pc_window = 0, g_tw2_pc_windows_logged = 0;
uint64_t g_tw2_pc_draws_at_window = 0;
// work1009c: disjoint-barrier pass breaks (the defer-addressable
// population) are counted cumulatively beside [gpu-passes]; snapshot
// them per census window so the rate lands in the same gameplay
// windows as pairs/dead instead of a whole-run average.
uint64_t g_tw2_pc_breaks_at_window = 0, g_tw2_pc_break_bytes_at_window = 0;
bool g_tw2_pc_cap_said = false;
// work1027b: cache hit/miss totals (plain, census-mutex held at
// every Tw2PcGet call site; snapshotted in Tw2PassCensusPresent).
uint64_t g_tw2_pc_cache_hits = 0, g_tw2_pc_cache_misses = 0;
// Caller holds g_tw2_pc_mutex. Returns nullptr past the map cap
// (counted as overflow; that attachment is simply not tracked).
// work1027b: the state node is cached on the texture itself, so
// the steady-state touch is a pointer load instead of an
// unordered_map find (hash + bucket + node chase). The map stays
// the owner: unordered_map nodes are address-stable across
// rehash, the only erase is Tw2PassCensusDestroy (which clears
// the cache first), and the identity check below still runs on
// every touch, so image/desc reuse resets exactly as before.
// Tw2PassCensusEnd deliberately still finds by key: its open list
// holds texture pointers that may already be destroyed, so it
// must never dereference them to reach the cache.
Tw2PcTex *Tw2PcGet(const plume::VulkanTexture *tex, bool create) {
    Tw2PcTex *cached = static_cast<Tw2PcTex *>(tex->tw2PassCensusState);
    if (cached != nullptr) {
        g_tw2_pc_cache_hits++;
    } else {
        g_tw2_pc_cache_misses++;
        auto it = g_tw2_pc_tex.find(tex);
        if (it == g_tw2_pc_tex.end()) {
            if (!create)
                return nullptr;
            if (g_tw2_pc_tex.size() >= 4096) {
                g_tw2_pc_agg.overflow++;
                return nullptr;
            }
            it = g_tw2_pc_tex.emplace(tex, Tw2PcTex{}).first;
        }
        cached = &it->second;
        tex->tw2PassCensusState = cached;
    }
    Tw2PcTex &state = *cached;
    if (state.image != tex->vk || state.width != uint32_t(tex->desc.width) ||
        state.height != tex->desc.height || state.format != int(tex->desc.format)) {
        if (state.pending || state.open)
            g_tw2_pc_agg.resets++;  // pointer/handle reuse with live state
        const bool wasOpen = state.open;
        state = Tw2PcTex{};
        state.open = wasOpen;
        state.image = tex->vk;
        state.width = uint32_t(tex->desc.width);
        state.height = tex->desc.height;
        state.format = int(tex->desc.format);
    }
    return &state;
}
void Tw2PcNoteReadLocked(Tw2PcTex *state, int kind) {
    // kind: 0 shader/depth read, 1 copy/resolve source, 2 present.
    if (state == nullptr || !state->pending || state->readSince)
        return;
    state->readSince = true;
    if (state->pendingCopy) {
        g_tw2_pc_agg.copyDstSampled++;
        return;
    }
    g_tw2_pc_agg.sampledCount++;
    g_tw2_pc_agg.sampledBytes += state->pendingBytes;
    if (kind == 0)
        g_tw2_pc_agg.sampledShader++;
    else if (kind == 1)
        g_tw2_pc_agg.sampledCopySrc++;
    else
        g_tw2_pc_agg.sampledPresent++;
}
void Tw2PassCensusBegin(const void *cmd, const plume::VulkanFramebuffer *fb,
                        uint32_t clearMask, uint32_t noneMask, uint32_t discardMask,
                        uint32_t storeDiscardMask, bool variantOk,
                        uint32_t renderAreaW, uint32_t renderAreaH) {
    if (!Tw2PassCensusOn() || fb == nullptr)
        return;
    std::lock_guard<std::mutex> lock(g_tw2_pc_mutex);
    Tw2PcAgg &agg = g_tw2_pc_agg;
    agg.begins++;
    const uint64_t area = uint64_t(fb->width) * fb->height;
    // work792: load/store bytes scale with the render area begun, not
    // the whole framebuffer (tightened areas paid only inside it).
    const uint64_t renderArea = uint64_t(renderAreaW) * renderAreaH;
    const int bucket = area >= 1500000 ? 0 : area >= 800000 ? 1 : area >= 200000 ? 2 : 3;
    agg.bucketBegins[bucket]++;
    if (!g_tw2_pc_open.empty() && g_tw2_pc_open_cmd != cmd)
        agg.overlaps++;  // interleaved recording of two lists
    g_tw2_pc_open_cmd = cmd;
    const uint32_t colorCount = uint32_t(fb->colorAttachments.size());
    for (uint32_t i = 0; i <= colorCount; i++) {
        const bool depth = i == colorCount;
        if (depth && fb->depthAttachment == nullptr)
            break;
        const plume::VulkanTexture *tex =
            depth ? fb->depthAttachment : fb->colorAttachments[i];
        const uint32_t bit = depth ? tw2_clear_load::kDepthBit
                                   : tw2_clear_load::ColorBit(i);
        const uint32_t texel = plume::RenderFormatSize(tex->desc.format);
        const uint64_t bytes = renderArea * texel *
                               uint32_t(tex->desc.multisampling.sampleCount);
        // Effective ops: variant masks when the variant pass exists,
        // else the base attachment description (depth read-only may
        // already be NONE_EXT there).
        int loadOp = 0;  // 0 LOAD, 1 CLEAR, 2 NONE, 3 DISCARD (DONT_CARE load)
        bool store = true;
        // work792: variant creation failed -> base pass LOAD+STOREs and
        // the deferred clear replays as clear-attachments after begin,
        // so a pending store is dead, not a redundant pair. Discard /
        // store-discard masks were not passed at all before: a DONT_CARE
        // load was counted LOAD (pair) and a DONT_CARE store counted
        // stored (pending for a later pair/dead verdict).
        const bool replayClear = !variantOk && (clearMask & bit) != 0;
        if (variantOk && (clearMask & bit)) {
            loadOp = 1;
        } else if (variantOk && (noneMask & bit)) {
            loadOp = 2;
            store = false;
        } else if (variantOk && (discardMask & bit)) {
            loadOp = 3;
        } else if (i < fb->attachmentDescs.size() &&
                   fb->attachmentDescs[i].loadOp == VK_ATTACHMENT_LOAD_OP_NONE_EXT) {
            loadOp = 2;
            store = fb->attachmentDescs[i].storeOp != VK_ATTACHMENT_STORE_OP_NONE_EXT;
        }
        if (variantOk && (storeDiscardMask & bit))
            store = false;
        agg.loadOps[loadOp]++;
        const int fmtClass = texel >= 8 ? 0 : texel == 4 ? 1 : 2;
        agg.fmtAtt[fmtClass]++;
        if (loadOp == 0) {
            agg.loadBytes += bytes;
            agg.bucketLoad[bucket] += bytes;
            agg.fmtLoad[fmtClass] += bytes;
        }
        if (store) {
            agg.storeBytes += bytes;
            agg.bucketStore[bucket] += bytes;
        }
        Tw2PcTex *state = Tw2PcGet(tex, true);
        if (state == nullptr)
            continue;
        if (state->open) {
            agg.overlaps++;
            if (state->openStore) {
                state->pending = true;
                state->pendingCopy = false;
                state->readSince = false;
                state->pendingBytes = state->openBytes;
                state->pendingArea = state->openArea;
                state->pendingFb = state->openFb;  // work1009c
            }
            state->open = false;
        }
        if (state->pending && loadOp != 2) {
            if (!state->readSince) {
                if (replayClear) {
                    agg.deadClear++;
                    agg.deadBytes += state->pendingBytes;
                } else if (loadOp == 0 && !state->pendingCopy) {
                    agg.pairCount++;
                    agg.pairBytes += state->pendingBytes;
                    if (state->pendingArea >= 800000) {
                        agg.pairFullCount++;
                        agg.pairFullBytes += state->pendingBytes;
                    }
                    if (state->pendingFb == fb) {  // work1009c
                        agg.pairSameFbCount++;
                        agg.pairSameFbBytes += state->pendingBytes;
                    }
                } else if (loadOp == 0) {
                    agg.loadAfterCopy++;
                    agg.loadAfterCopyBytes += state->pendingBytes;
                } else {
                    agg.deadClear++;
                    agg.deadBytes += state->pendingBytes;
                }
            }
            state->pending = false;
            state->readSince = false;
        }
        // loadOp NONE preserves contents: any pending store stays
        // pending for its eventual reader, exactly as the image does.
        state->open = true;
        state->openStore = store;
        state->openFb = fb;  // work1009c
        state->openBytes = bytes;
        state->openArea = uint32_t(renderArea > 0xFFFFFFFFull ? 0xFFFFFFFFull : renderArea);
        g_tw2_pc_open.push_back(tex);
    }
}
void Tw2PassCensusEnd(const void *cmd) {
    if (!Tw2PassCensusOn())
        return;
    std::lock_guard<std::mutex> lock(g_tw2_pc_mutex);
    if (g_tw2_pc_open_cmd != nullptr && g_tw2_pc_open_cmd != cmd &&
        !g_tw2_pc_open.empty())
        g_tw2_pc_agg.overlaps++;
    for (const void *key : g_tw2_pc_open) {
        auto it = g_tw2_pc_tex.find(key);
        if (it == g_tw2_pc_tex.end()) {
            g_tw2_pc_agg.resets++;
            continue;
        }
        Tw2PcTex &state = it->second;
        state.open = false;
        if (state.openStore) {
            state.pending = true;
            state.pendingCopy = false;
            state.readSince = false;
            state.pendingBytes = state.openBytes;
            state.pendingArea = state.openArea;
            state.pendingFb = state.openFb;  // work1009c
        }
    }
    g_tw2_pc_open.clear();
    g_tw2_pc_open_cmd = nullptr;
}
// work1025b: one census lock per barriers() batch, not 1 + N (the
// batch counter plus one lock_guard per texture). Same counts, same
// per-texture order, same read classification; the only change is
// that another thread's census event can no longer interleave
// between two textures of one batch (that interleaving was
// scheduling noise, never a recording order). Log-only either way.
std::atomic<uint64_t> g_tw2_pc_barrier_batches1025{0};
void Tw2PassCensusBarrierLocked(const plume::VulkanTexture *tex,
                                plume::RenderTextureLayout layout) {
    // Caller holds g_tw2_pc_mutex; tex is non-null.
    const bool read = layout == plume::RenderTextureLayout::SHADER_READ ||
                      layout == plume::RenderTextureLayout::DEPTH_READ ||
                      layout == plume::RenderTextureLayout::COPY_SOURCE ||
                      layout == plume::RenderTextureLayout::RESOLVE_SOURCE;
    g_tw2_pc_agg.barrierTextures++;
    if (!read && layout != plume::RenderTextureLayout::PRESENT)
        return;
    Tw2PcNoteReadLocked(
        Tw2PcGet(tex, false),
        layout == plume::RenderTextureLayout::PRESENT
            ? 2
            : (layout == plume::RenderTextureLayout::COPY_SOURCE ||
                       layout == plume::RenderTextureLayout::RESOLVE_SOURCE
                   ? 1
                   : 0));  // work792: copy-source barriers are not shader reads
}
void Tw2PassCensusBarrierBatchTextures(
    const plume::RenderTextureBarrier *textureBarriers,
    uint32_t textureBarriersCount) {
    if (!Tw2PassCensusOn())
        return;
    {
        std::lock_guard<std::mutex> lock(g_tw2_pc_mutex);
        g_tw2_pc_agg.barrierBatches++;
        for (uint32_t i = 0; i < textureBarriersCount; i++) {
            const plume::VulkanTexture *tex =
                static_cast<const plume::VulkanTexture *>(
                    textureBarriers[i].texture);
            if (tex != nullptr)  // null entries were never counted
                Tw2PassCensusBarrierLocked(tex, textureBarriers[i].layout);
        }
    }
    const uint64_t batches =
        g_tw2_pc_barrier_batches1025.fetch_add(1, std::memory_order_relaxed) + 1;
    if (batches <= 2 || (batches % 8192) == 0) {
        char line[160];
        std::snprintf(line, sizeof(line),
                      "[barrier-census1025] %llu barrier batches counted "
                      "under one census lock each (last batch %u textures)",
                      static_cast<unsigned long long>(batches),
                      textureBarriersCount);
        TW2_PortLog(line);
    }
}
void Tw2PassCensusCopy(const plume::VulkanTexture *dst,
                       const plume::VulkanTexture *src, uint32_t extentW,
                       uint32_t extentH, bool resolve) {
    if (!Tw2PassCensusOn())
        return;
    std::lock_guard<std::mutex> lock(g_tw2_pc_mutex);
    Tw2PcAgg &agg = g_tw2_pc_agg;
    if (src != nullptr)
        Tw2PcNoteReadLocked(Tw2PcGet(src, false), 1);
    if (dst == nullptr)
        return;
    const uint64_t bytes = uint64_t(extentW) * extentH *
                           plume::RenderFormatSize(dst->desc.format);
    if (resolve) {
        agg.resolveOps++;
        agg.resolveBytes += bytes;
    } else {
        agg.copyOps++;
        agg.copyBytes += bytes;
    }
    Tw2PcTex *state = Tw2PcGet(dst, true);
    if (state == nullptr)
        return;
    if (state->pending && !state->readSince) {
        agg.deadCopy++;
        agg.deadBytes += bytes < state->pendingBytes ? bytes
                                                     : state->pendingBytes;
    }
    state->pending = true;
    state->pendingCopy = true;
    state->pendingFb = nullptr;  // work1009c
    state->readSince = false;
    state->pendingBytes = bytes;
    state->pendingArea = uint32_t(std::min<uint64_t>(uint64_t(extentW) * extentH, 0xFFFFFFFFull));
}
void Tw2PassCensusDiscard(const plume::VulkanTexture *tex) {
    if (!Tw2PassCensusOn() || tex == nullptr)
        return;
    std::lock_guard<std::mutex> lock(g_tw2_pc_mutex);
    Tw2PcTex *state = Tw2PcGet(tex, false);
    if (state == nullptr || !state->pending)
        return;
    if (!state->readSince) {
        g_tw2_pc_agg.deadDiscard++;
        g_tw2_pc_agg.deadBytes += state->pendingBytes;
    }
    state->pending = false;
    state->readSince = false;
}
void Tw2PassCensusDestroy(const plume::VulkanTexture *tex) {
    if (!Tw2PassCensusOn() || tex == nullptr)
        return;
    std::lock_guard<std::mutex> lock(g_tw2_pc_mutex);
    tex->tw2PassCensusState = nullptr;  // work1027b: before erase
    auto it = g_tw2_pc_tex.find(tex);
    if (it == g_tw2_pc_tex.end())
        return;
    if (it->second.pending && !it->second.readSince)
        g_tw2_pc_agg.unresolvedDestroy++;
    g_tw2_pc_tex.erase(it);
}
void Tw2PassCensusPresent() {
    if (!Tw2PassCensusOn())
        return;
    Tw2PcAgg agg;
    uint64_t presents = 0, draws = 0, pendingCount = 0, pendingBytes = 0;
    uint64_t windowBreaks = 0, windowBreakBytes = 0;  // work1009c
    uint64_t pcCacheHits = 0, pcCacheMisses = 0;  // work1027b
    bool log = false, capLine = false;
    {
        std::lock_guard<std::mutex> lock(g_tw2_pc_mutex);
        g_tw2_pc_presents++;
        if (++g_tw2_pc_window < 300)
            return;
        agg = g_tw2_pc_agg;
        g_tw2_pc_agg = Tw2PcAgg{};
        presents = g_tw2_pc_presents;
        const uint64_t drawsNow =
            g_tw2_vk_draws.load(std::memory_order_relaxed) +
            g_tw2_vk_draw_indexed.load(std::memory_order_relaxed);
        draws = drawsNow - g_tw2_pc_draws_at_window;
        g_tw2_pc_draws_at_window = drawsNow;
        const uint64_t breaksNow =
            g_tw2_barrier_pass_breaks.load(std::memory_order_relaxed);
        const uint64_t breakBytesNow =
            g_tw2_barrier_pass_break_bytes.load(std::memory_order_relaxed);
        windowBreaks = breaksNow - g_tw2_pc_breaks_at_window;
        windowBreakBytes = breakBytesNow - g_tw2_pc_break_bytes_at_window;
        g_tw2_pc_breaks_at_window = breaksNow;
        g_tw2_pc_break_bytes_at_window = breakBytesNow;
        pcCacheHits = g_tw2_pc_cache_hits;  // work1027b cumulative
        pcCacheMisses = g_tw2_pc_cache_misses;
        g_tw2_pc_window = 0;
        for (const auto &entry : g_tw2_pc_tex) {
            if (entry.second.pending && !entry.second.readSince) {
                pendingCount++;
                pendingBytes += entry.second.pendingBytes;
            }
        }
        if (g_tw2_pc_windows_logged < 40) {
            g_tw2_pc_windows_logged++;
            log = true;
        } else if (!g_tw2_pc_cap_said) {
            g_tw2_pc_cap_said = true;
            capLine = true;
        }
    }
    if (capLine) {
        TW2_PortLog("[pass-census] log cap reached (40 windows); counting continues");
        return;
    }
    if (!log)
        return;
    const double swaps = 300.0;
    char line[768];  // work1009c: appended sameFb/breaks fields
    std::snprintf(
        line, sizeof(line),
        "[pass-census] presents %llu window 300 draws/swap %.0f begins/swap %.1f "
        "loadMB/swap %.1f storeMB/swap %.1f loadOps L%llu C%llu N%llu D%llu "
        "pairs/swap %.2f pairMB/swap %.1f fullPairs/swap %.2f fullPairMB/swap %.1f "
        "dead/swap %.2f deadMB/swap %.1f (clear %llu copy %llu discard %llu) "
        "sampled/swap %.2f sampledMB/swap %.1f (shader %llu copysrc %llu present %llu) "
        "barriers/swap %.1f pending %llu/%.1fMB bad ov%llu rs%llu of%llu ud%llu "
        "sameFbPairs/swap %.2f sameFbPairMB/swap %.1f breaks/swap %.2f breakMB/swap %.1f",
        (unsigned long long)presents, draws / swaps, agg.begins / swaps,
        agg.loadBytes / swaps / 1048576.0, agg.storeBytes / swaps / 1048576.0,
        (unsigned long long)agg.loadOps[0], (unsigned long long)agg.loadOps[1],
        (unsigned long long)agg.loadOps[2], (unsigned long long)agg.loadOps[3],
        agg.pairCount / swaps,
        agg.pairBytes / swaps / 1048576.0, agg.pairFullCount / swaps,
        agg.pairFullBytes / swaps / 1048576.0,
        (agg.deadClear + agg.deadCopy + agg.deadDiscard) / swaps,
        agg.deadBytes / swaps / 1048576.0, (unsigned long long)agg.deadClear,
        (unsigned long long)agg.deadCopy, (unsigned long long)agg.deadDiscard,
        agg.sampledCount / swaps, agg.sampledBytes / swaps / 1048576.0,
        (unsigned long long)agg.sampledShader,
        (unsigned long long)agg.sampledCopySrc,
        (unsigned long long)agg.sampledPresent, agg.barrierBatches / swaps,
        (unsigned long long)pendingCount, pendingBytes / 1048576.0,
        (unsigned long long)agg.overlaps, (unsigned long long)agg.resets,
        (unsigned long long)agg.overflow,
        (unsigned long long)agg.unresolvedDestroy,
        agg.pairSameFbCount / swaps,
        agg.pairSameFbBytes / swaps / 1048576.0, windowBreaks / swaps,
        windowBreakBytes / swaps / 1048576.0);
    TW2_PortLog(line);
    std::snprintf(
        line, sizeof(line),
        "[pass-census-buckets] presents %llu begins present/full/half/small "
        "%llu/%llu/%llu/%llu loadMB %.1f/%.1f/%.1f/%.1f storeMB %.1f/%.1f/%.1f/%.1f "
        "fmtAtt 8B+/4B/<4B %llu/%llu/%llu fmtLoadMB %.1f/%.1f/%.1f "
        "copy/swap %.2f copyMB/swap %.1f resolve/swap %.2f resolveMB/swap %.1f "
        "copyDstSampled %llu loadAfterCopy %llu/%.1fMB "
        "pcCache1027 hit %llu miss %llu",
        (unsigned long long)presents, (unsigned long long)agg.bucketBegins[0],
        (unsigned long long)agg.bucketBegins[1],
        (unsigned long long)agg.bucketBegins[2],
        (unsigned long long)agg.bucketBegins[3],
        agg.bucketLoad[0] / swaps / 1048576.0,
        agg.bucketLoad[1] / swaps / 1048576.0,
        agg.bucketLoad[2] / swaps / 1048576.0,
        agg.bucketLoad[3] / swaps / 1048576.0,
        agg.bucketStore[0] / swaps / 1048576.0,
        agg.bucketStore[1] / swaps / 1048576.0,
        agg.bucketStore[2] / swaps / 1048576.0,
        agg.bucketStore[3] / swaps / 1048576.0,
        (unsigned long long)agg.fmtAtt[0], (unsigned long long)agg.fmtAtt[1],
        (unsigned long long)agg.fmtAtt[2],
        agg.fmtLoad[0] / swaps / 1048576.0,
        agg.fmtLoad[1] / swaps / 1048576.0,
        agg.fmtLoad[2] / swaps / 1048576.0, agg.copyOps / swaps,
        agg.copyBytes / swaps / 1048576.0, agg.resolveOps / swaps,
        agg.resolveBytes / swaps / 1048576.0,
        (unsigned long long)agg.copyDstSampled,
        (unsigned long long)agg.loadAfterCopy,
        agg.loadAfterCopyBytes / swaps / 1048576.0,
        (unsigned long long)pcCacheHits,
        (unsigned long long)pcCacheMisses);
    TW2_PortLog(line);
}
}  // namespace
// work744 LRZ census (log-only, escape tw2-no-lrz-census.txt):
// Adreno 640 is pre-a650; Mesa freedreno LRZ doc: changing depth
// comparison direction invalidates LRZ for the rest of the render
// pass. Occurrence in the TW2 chain is unpriced (work743). Count
// direction flips inside a pass, passes containing a flip, and the
// share of draws recorded after a flip (those draws lose LRZ
// regardless of alpha-spec). Behaviour unchanged.
namespace {
std::atomic<uint64_t> g_tw2_lrz_passes{0};
std::atomic<uint64_t> g_tw2_lrz_passes_flipped{0};
std::atomic<uint64_t> g_tw2_lrz_flips{0};
std::atomic<uint64_t> g_tw2_lrz_draws{0};
std::atomic<uint64_t> g_tw2_lrz_draws_after_flip{0};
std::atomic<uint64_t> g_tw2_lrz_draws_less{0};
std::atomic<uint64_t> g_tw2_lrz_draws_greater{0};
std::atomic<uint64_t> g_tw2_lrz_draws_neutral{0};
std::atomic<uint64_t> g_tw2_lrz_draws_write{0};
// work864 depth-resume census: on pre-a650 (Adreno 640) a depth pass
// resumed with loadOp LOAD has no LRZ for the whole pass (Turnip
// tu_lrz.cc, work860). Count depth begins, LOAD resumes, and draws
// recorded inside resumed passes -- the share pass-merging can win
// back by not ending the pass in the first place.
std::atomic<uint64_t> g_tw2_lrz_depth_begins{0};
std::atomic<uint64_t> g_tw2_lrz_depth_resumes{0};
std::atomic<uint64_t> g_tw2_lrz_draws_resume{0};
bool Tw2LrzCensusOff() {
    // work1031b: plain byte latch (DiagDraw pattern); called per
    // recorded draw, a function-local static paid a __cxa_guard
    // acquire load each call. Same answer, read once.
    static int8_t state = 0;  // 1 off, -1 on, 0 not read yet
    if (state)
        return state > 0;
    const bool off = TW2_FlagFilePresent != nullptr &&
                     TW2_FlagFilePresent("tw2-no-lrz-census.txt");
    state = off ? 1 : -1;
    return off;
}
void Tw2LrzPassEnd(bool flipped) {
    const uint64_t passes = g_tw2_lrz_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (flipped)
        g_tw2_lrz_passes_flipped.fetch_add(1, std::memory_order_relaxed);
    if (passes <= 2 || (passes % 8192) == 0) {
        const uint64_t draws = g_tw2_lrz_draws.load(std::memory_order_relaxed);
        const uint64_t after = g_tw2_lrz_draws_after_flip.load(std::memory_order_relaxed);
        char line[448];
        std::snprintf(line, sizeof(line),
                      "[lrz-census] %llu passes, %llu flipped (%llu%%), %llu flips | "
                      "%llu draws, %llu after flip (%llu%%), less %llu greater %llu "
                      "neutral %llu, depth-write %llu | depth begins %llu resumes %llu (%llu%%) "
                      "draws-in-resume %llu (escape tw2-no-lrz-census.txt)",
                      (unsigned long long)passes,
                      (unsigned long long)g_tw2_lrz_passes_flipped.load(std::memory_order_relaxed),
                      (unsigned long long)(passes ? g_tw2_lrz_passes_flipped.load(std::memory_order_relaxed) * 100 / passes : 0),
                      (unsigned long long)g_tw2_lrz_flips.load(std::memory_order_relaxed),
                      (unsigned long long)draws, (unsigned long long)after,
                      (unsigned long long)(draws ? after * 100 / draws : 0),
                      (unsigned long long)g_tw2_lrz_draws_less.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_lrz_draws_greater.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_lrz_draws_neutral.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_lrz_draws_write.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_lrz_depth_begins.load(std::memory_order_relaxed),
                      (unsigned long long)g_tw2_lrz_depth_resumes.load(std::memory_order_relaxed),
                      (unsigned long long)(g_tw2_lrz_depth_begins.load(std::memory_order_relaxed) ? g_tw2_lrz_depth_resumes.load(std::memory_order_relaxed) * 100 / g_tw2_lrz_depth_begins.load(std::memory_order_relaxed) : 0),
                      (unsigned long long)g_tw2_lrz_draws_resume.load(std::memory_order_relaxed));
        TW2_PortLog(line);
    }
}
}  // namespace
// work768 census (log-only, escape tw2-no-stencil-census.txt ->
// TW2_NO_STENCIL_CENSUS=1 env, same latch pattern as pass accounting):
// every depth attachment's stencil load/store ops mirror depth
// (LOAD/STORE, or CLEAR on a deferred clear) in both renderpass
// creators, yet no pass is ever classified by whether any draw in it
// actually enables the stencil test. A pass with a stencil-bearing
// depth attachment, zero stencil-enabled draws and no stencil clear
// still pays stencil-plane LOAD+STORE (nominal 1 B/px each way,
// pre-UBWC; D32FS8 padding may make the real plane larger, the
// DEPTH-only attachment view at head may make it zero -- the census
// prices the upper bound and the share, it does not claim either).
// Classification happens at endActiveRenderPass; recording is
// otherwise byte-identical.
namespace {
std::atomic<uint64_t> g_tw2_stencil_passes{0};        // depth+stencil passes ended
std::atomic<uint64_t> g_tw2_stencil_dead_passes{0};   // ...no stencil draw/clear
std::atomic<uint64_t> g_tw2_stencil_dead_bytes{0};    // nominal load+store upper bound
std::atomic<uint64_t> g_tw2_stencil_live_passes{0};   // ...>=1 stencil draw or clear
std::atomic<uint64_t> g_tw2_stencil_draws{0};         // stencil-enabled draws in such passes
bool Tw2StencilCensusOptOut() {
    // work792: the registered flag file alone never set the env (no
    // mapping in the stack), so the escape was broken; read it directly.
    static const bool flag_off = TW2_FlagFilePresent != nullptr &&
                                 TW2_FlagFilePresent("tw2-no-stencil-census.txt");
    static const bool latched = Tw2EnvOptOut("TW2_NO_STENCIL_CENSUS");
    return flag_off ||
           (Tw2EnvLatchOff() ? Tw2EnvOptOut("TW2_NO_STENCIL_CENSUS") : latched);
}
void Tw2StencilCensusNote(bool dead, uint64_t deadBytes, uint32_t stencilDraws) {
    const uint64_t passes = g_tw2_stencil_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (dead) {
        g_tw2_stencil_dead_passes.fetch_add(1, std::memory_order_relaxed);
        g_tw2_stencil_dead_bytes.fetch_add(deadBytes, std::memory_order_relaxed);
    } else {
        g_tw2_stencil_live_passes.fetch_add(1, std::memory_order_relaxed);
    }
    g_tw2_stencil_draws.fetch_add(stencilDraws, std::memory_order_relaxed);
    if (passes <= 2 || (passes % 8192) == 0) {
        char line[320];
        std::snprintf(line, sizeof(line),
                      "[stencil768] %llu depth+stencil passes, %llu dead (no stencil draw/clear, "
                      "~%llu MB nominal stencil load+store upper bound pre-UBWC), %llu live, "
                      "%llu stencil draws",
                      static_cast<unsigned long long>(passes),
                      static_cast<unsigned long long>(g_tw2_stencil_dead_passes.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_tw2_stencil_dead_bytes.load(std::memory_order_relaxed) >> 20),
                      static_cast<unsigned long long>(g_tw2_stencil_live_passes.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_tw2_stencil_draws.load(std::memory_order_relaxed)));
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
// work774 census (log-only, [deadattach774]): attachments bound in a
// pass that no draw or clear in the pass accesses still LOAD+STORE
// their whole image (base render pass, plume_vulkan.cpp framebuffer
// creator). work689's preserveAttachment/NONE covers two utility
// callers that know in advance; guest passes are never classified:
// a depth-prepass/shadow pass can carry a colour target every draw
// write-masks off, a post pass can carry the depth target with the
// depth test off, an MRT pass can carry a target no draw writes.
// This census prices that population; it changes no recording.
// Escape tw2-no-deadattach-census.txt -> TW2_NO_DEADATTACH_CENSUS=1
// (env latch, same pattern as pass accounting; register the flag in
// tw2_graphics_selftest.cpp kFlags + MainActivity.java Reset and the
// backend env mapping when folded; never hand it to Yousef).
namespace {
std::atomic<uint64_t> g_census774_passes{0};
std::atomic<uint64_t> g_census774_dead_color_passes{0};
std::atomic<uint64_t> g_census774_dead_depth_passes{0};
std::atomic<uint64_t> g_census774_dead_bytes{0};
std::atomic<uint64_t> g_census774_dead_full_bytes{0};
std::atomic<uint64_t> g_census774_total_bytes{0};
std::atomic<uint64_t> g_census774_draws{0};
std::atomic<uint64_t> g_census774_subset_changes{0};
std::atomic<uint64_t> g_census774_empty_passes{0};
std::atomic<uint64_t> g_census774_overflow_passes{0};
bool Census774On() {
    static const bool flag_off = TW2_FlagFilePresent != nullptr &&
                                 TW2_FlagFilePresent("tw2-no-deadattach-census.txt");
    static const bool latched = Tw2EnvOptOut("TW2_NO_DEADATTACH_CENSUS");
    return !flag_off &&
           !(Tw2EnvLatchOff() ? Tw2EnvOptOut("TW2_NO_DEADATTACH_CENSUS") : latched);
}
// Pure classification (host-harness extracted). Bytes are one-way
// attachment bytes (area x format size x samples, pre-UBWC). Paid
// traffic: NONE attachment 0, cleared attachment store only, every
// other attachment load+store. Dead: paid load+store, never written
// by a draw, never cleared, not NONE. Cleared-but-undrawn is not
// dead (the store carries the clear value); blend reads with write
// mask 0 need no destination, so mask-0 is no access.
struct Census774Result {
    uint64_t deadBytes = 0;
    uint64_t totalBytes = 0;
    uint32_t deadColorMask = 0;
    bool deadDepth = false;
};
Census774Result Census774Classify(uint32_t colorCount, const uint64_t *colorBytes, bool hasDepth,
                                  uint64_t depthBytes, uint32_t clearColorMask, bool clearDepth,
                                  uint32_t noneColorMask, bool noneDepth, uint32_t writtenColorMask,
                                  bool depthAccessed, uint32_t discardColorMask = 0,
                                  bool discardDepth = false, uint32_t storeDiscardColorMask = 0,
                                  bool storeDiscardDepth = false) {
    // work792: discard (DONT_CARE load) / store-discard (DONT_CARE
    // store) sides pay nothing; the paid side of an unwritten,
    // uncleared attachment is still dead traffic.
    Census774Result r;
    for (uint32_t i = 0; i < colorCount; i++) {
        const uint32_t bit = 1u << i;
        if (noneColorMask & bit)
            continue;
        const uint64_t paid =
            uint64_t(((clearColorMask | discardColorMask) & bit) ? 0 : 1) +
            uint64_t((storeDiscardColorMask & bit) ? 0 : 1);
        r.totalBytes += paid * colorBytes[i];
        if (!(writtenColorMask & bit) && !(clearColorMask & bit) && paid) {
            r.deadColorMask |= bit;
            r.deadBytes += paid * colorBytes[i];
        }
    }
    if (hasDepth && !noneDepth) {
        const uint64_t paid = uint64_t(clearDepth || discardDepth ? 0 : 1) +
                              uint64_t(storeDiscardDepth ? 0 : 1);
        r.totalBytes += paid * depthBytes;
        if (!depthAccessed && !clearDepth && paid) {
            r.deadDepth = true;
            r.deadBytes += paid * depthBytes;
        }
    }
    return r;
}
void Census774Note(const Census774Result &r, bool fullSize, uint32_t draws, uint32_t subsetChanges) {
    const uint64_t passes = g_census774_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (r.deadColorMask)
        g_census774_dead_color_passes.fetch_add(1, std::memory_order_relaxed);
    if (r.deadDepth)
        g_census774_dead_depth_passes.fetch_add(1, std::memory_order_relaxed);
    g_census774_dead_bytes.fetch_add(r.deadBytes, std::memory_order_relaxed);
    if (fullSize)
        g_census774_dead_full_bytes.fetch_add(r.deadBytes, std::memory_order_relaxed);
    g_census774_total_bytes.fetch_add(r.totalBytes, std::memory_order_relaxed);
    g_census774_draws.fetch_add(draws, std::memory_order_relaxed);
    g_census774_subset_changes.fetch_add(subsetChanges, std::memory_order_relaxed);
    if (draws == 0)
        g_census774_empty_passes.fetch_add(1, std::memory_order_relaxed);
    if (passes <= 2 || (passes % 8192) == 0) {
        char line[320];
        std::snprintf(line, sizeof(line),
                      "[deadattach774] %llu passes deadColorPasses %llu deadDepthPasses %llu "
                      "dead ~%llu MB (full-size ~%llu MB) of total ~%llu MB load+store pre-UBWC, "
                      "%llu draws, %llu subsetChanges, %llu emptyPasses, %llu overflowPasses",
                      static_cast<unsigned long long>(passes),
                      static_cast<unsigned long long>(g_census774_dead_color_passes.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census774_dead_depth_passes.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census774_dead_bytes.load(std::memory_order_relaxed) >> 20),
                      static_cast<unsigned long long>(g_census774_dead_full_bytes.load(std::memory_order_relaxed) >> 20),
                      static_cast<unsigned long long>(g_census774_total_bytes.load(std::memory_order_relaxed) >> 20),
                      static_cast<unsigned long long>(g_census774_draws.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census774_subset_changes.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census774_empty_passes.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census774_overflow_passes.load(std::memory_order_relaxed)));
        TW2_PortLog(line);
    }
}
// One recorded non-empty draw inside the armed pass: accumulate the
// bound pipeline's access mask. subsetChanges counts access-mask
// transitions between consecutive draws of the pass (the pass-break
// price a subset-framebuffer fix would pay where access is mixed).
void Census774Draw(plume::VulkanCommandList *list) {
    if (!list->census774Active || !list->census774BoundValid)
        return;
    list->census774WrittenColorMask |= list->census774BoundColorMask;
    list->census774DepthAccessed = list->census774DepthAccessed || list->census774BoundDepthAccess;
    const uint32_t access = list->census774BoundColorMask | (list->census774BoundDepthAccess ? 0x100u : 0u);
    if (list->census774LastAccessValid && access != list->census774LastAccess)
        list->census774SubsetChanges++;
    list->census774LastAccess = access;
    list->census774LastAccessValid = true;
    list->census774Draws++;
}
}  // namespace
// work775 census (log-only, [inertstate775]): pipeline state that is
// semantically inert -- it cannot change any texel -- but is emitted
// to Vulkan in its LRZ/blend-hostile form. Qualcomm's Adreno list
// (work743) names blending, stencil and masked writes as LRZ/Early-Z
// killers; the driver sees only the pipeline state, so a stencil test
// that always passes and never writes, or a blend whose written
// channels are all identity (ONE/ZERO or ZERO/ONE ADD) or masked off,
// may still cost the LRZ contribution / destination read of a live
// one. The depth-ALWAYS-no-write case is already stripped at
// pipeline build (pipeline.cpp); stencil and blend have no such
// strip, and nobody has counted their inert population. This census
// prices it (draws + vertex/index work, split by depth-write draws
// where LRZ matters); it changes no recording. Escape
// tw2-no-inertstate-census.txt -> TW2_NO_INERTSTATE_CENSUS=1 (env
// latch, same pattern as pass accounting; register the flag in
// tw2_graphics_selftest.cpp kFlags + MainActivity.java Reset and the
// backend env mapping when folded; never hand it to Yousef).
namespace {
// Plain-int snapshot of the desc fields the classification reads
// (enum values as in plume_render_interface_types.h), so the pure
// classifier below is host-harness extractable.
struct Census775Input {
    bool depthEnabled = false;
    bool depthWriteEnabled = false;
    bool stencilEnabled = false;
    bool depthFormatUnknown = true;
    // Per face: compare, readMask, writeMask, fail/pass/depthFail ops.
    uint32_t stencilCompare[2] = {};
    uint32_t stencilReadMask[2] = {};
    uint32_t stencilWriteMask[2] = {};
    uint32_t stencilOps[2][3] = {};
    uint32_t targetCount = 0;
    bool blendEnabled[8] = {};
    uint32_t blendSrc[8] = {}, blendDst[8] = {}, blendOp[8] = {};
    uint32_t blendSrcAlpha[8] = {}, blendDstAlpha[8] = {}, blendOpAlpha[8] = {};
    uint32_t writeMask[8] = {};
};
enum Census775Flag : uint32_t {
    kCensus775StencilInert = 1u << 0,
    kCensus775StencilLive = 1u << 1,
    kCensus775BlendInert = 1u << 2,
    kCensus775BlendLive = 1u << 3,
    kCensus775PartialMask = 1u << 4,
    kCensus775DepthWrite = 1u << 5,
};
// RenderComparisonFunction / RenderStencilOp / RenderBlend /
// RenderBlendOperation values (plume_render_interface_types.h).
constexpr uint32_t kCensus775CmpEqual = 3, kCensus775CmpLessEqual = 4,
                   kCensus775CmpGreaterEqual = 7, kCensus775CmpAlways = 8;
constexpr uint32_t kCensus775OpKeep = 1;
constexpr uint32_t kCensus775BlendZero = 1, kCensus775BlendOne = 2;
constexpr uint32_t kCensus775BlendAdd = 1;
// A face cannot fail: compare ALWAYS, or readMask 0 (both sides
// mask to 0) with a compare that 0-vs-0 passes.
bool Census775FaceAlwaysPasses(uint32_t compare, uint32_t readMask) {
    if (compare == kCensus775CmpAlways)
        return true;
    return (readMask & 0xFFu) == 0 &&
           (compare == kCensus775CmpEqual || compare == kCensus775CmpLessEqual ||
            compare == kCensus775CmpGreaterEqual);
}
bool Census775FaceNeverWrites(const Census775Input &in, uint32_t face) {
    if ((in.stencilWriteMask[face] & 0xFFu) == 0)
        return true;
    return in.stencilOps[face][0] == kCensus775OpKeep &&
           in.stencilOps[face][1] == kCensus775OpKeep &&
           in.stencilOps[face][2] == kCensus775OpKeep;
}
// One blend channel group is the identity: ONE/ZERO ADD (source
// replaces) or ZERO/ONE ADD (destination kept).
bool Census775BlendIdentity(uint32_t src, uint32_t dst, uint32_t op) {
    return op == kCensus775BlendAdd &&
           ((src == kCensus775BlendOne && dst == kCensus775BlendZero) ||
            (src == kCensus775BlendZero && dst == kCensus775BlendOne));
}
uint32_t Census775Classify(const Census775Input &in) {
    uint32_t flags = 0;
    if (in.depthEnabled && in.depthWriteEnabled)
        flags |= kCensus775DepthWrite;
    if (in.stencilEnabled) {
        const bool inert =
            in.depthFormatUnknown ||
            (Census775FaceAlwaysPasses(in.stencilCompare[0], in.stencilReadMask[0]) &&
             Census775FaceAlwaysPasses(in.stencilCompare[1], in.stencilReadMask[1]) &&
             Census775FaceNeverWrites(in, 0) && Census775FaceNeverWrites(in, 1));
        flags |= inert ? kCensus775StencilInert : kCensus775StencilLive;
    }
    for (uint32_t i = 0; i < in.targetCount && i < 8; i++) {
        const uint32_t mask = in.writeMask[i] & 0xFu;
        // Upper bound: a mask short of 0xF on a format with fewer
        // channels (R8, RG) is full for that format; the desc alone
        // does not price that here.
        if (mask != 0 && mask != 0xFu)
            flags |= kCensus775PartialMask;
        if (!in.blendEnabled[i])
            continue;
        const bool colorInert = (mask & 7u) == 0 ||
                                Census775BlendIdentity(in.blendSrc[i], in.blendDst[i], in.blendOp[i]);
        const bool alphaInert = (mask & 8u) == 0 ||
                                Census775BlendIdentity(in.blendSrcAlpha[i], in.blendDstAlpha[i],
                                                       in.blendOpAlpha[i]);
        flags |= (colorInert && alphaInert) ? kCensus775BlendInert : kCensus775BlendLive;
    }
    return flags;
}
std::atomic<uint64_t> g_census775_draws{0}, g_census775_work{0};
std::atomic<uint64_t> g_census775_stencil_inert{0}, g_census775_stencil_live{0};
std::atomic<uint64_t> g_census775_blend_inert{0}, g_census775_blend_live{0};
std::atomic<uint64_t> g_census775_partial_mask{0};
std::atomic<uint64_t> g_census775_depth_write{0};
std::atomic<uint64_t> g_census775_inert_dw{0}, g_census775_inert_dw_work{0};
std::atomic<uint64_t> g_census775_partial_dw{0};
bool Census775On() {
    // work1018b: verdict collected on 698 (blendInert/partialMask/
    // inert+depthWrite all 0); default OFF, opt-in
    // tw2-inertstate-census.txt, flag+env escapes still honoured.
    // work1031b: plain byte latch -- Census775Draw asks per
    // recorded draw and the three function-local statics paid
    // three __cxa_guard acquire loads a call (named work1028b).
    // The tw2-no-env-latch.txt harness path keeps its per-call
    // getenv exactly: while it is on nothing is latched here.
    static int8_t state = 0;  // 1 on, -1 off, 0 not read yet
    if (state)
        return state > 0;
    const bool opt_in = TW2_FlagFilePresent != nullptr &&
                        TW2_FlagFilePresent("tw2-inertstate-census.txt");
    const bool flag_off = TW2_FlagFilePresent != nullptr &&
                          TW2_FlagFilePresent("tw2-no-inertstate-census.txt");
    if (Tw2EnvLatchOff())
        return opt_in && !flag_off &&
               !Tw2EnvOptOut("TW2_NO_INERTSTATE_CENSUS");
    const bool on = opt_in && !flag_off &&
                    !Tw2EnvOptOut("TW2_NO_INERTSTATE_CENSUS");
    state = on ? 1 : -1;
    return on;
}
void Census775Draw(uint32_t flags, uint64_t work) {
    if (!Census775On())
        return;
    const uint64_t draws = g_census775_draws.fetch_add(1, std::memory_order_relaxed) + 1;
    g_census775_work.fetch_add(work, std::memory_order_relaxed);
    if (flags & kCensus775StencilInert)
        g_census775_stencil_inert.fetch_add(1, std::memory_order_relaxed);
    if (flags & kCensus775StencilLive)
        g_census775_stencil_live.fetch_add(1, std::memory_order_relaxed);
    if (flags & kCensus775BlendInert)
        g_census775_blend_inert.fetch_add(1, std::memory_order_relaxed);
    if (flags & kCensus775BlendLive)
        g_census775_blend_live.fetch_add(1, std::memory_order_relaxed);
    if (flags & kCensus775PartialMask)
        g_census775_partial_mask.fetch_add(1, std::memory_order_relaxed);
    if (flags & kCensus775DepthWrite) {
        g_census775_depth_write.fetch_add(1, std::memory_order_relaxed);
        if (flags & (kCensus775StencilInert | kCensus775BlendInert)) {
            g_census775_inert_dw.fetch_add(1, std::memory_order_relaxed);
            g_census775_inert_dw_work.fetch_add(work, std::memory_order_relaxed);
        }
        if (flags & kCensus775PartialMask)
            g_census775_partial_dw.fetch_add(1, std::memory_order_relaxed);
    }
    if (draws <= 2 || (draws % 65536) == 0) {
        char line[384];
        std::snprintf(line, sizeof(line),
                      "[inertstate775] %llu draws (%llu kwork) stencilInert %llu stencilLive %llu "
                      "blendInert %llu blendLive %llu partialMask %llu depthWrite %llu "
                      "inert+depthWrite %llu (%llu kwork) partial+depthWrite %llu",
                      static_cast<unsigned long long>(draws),
                      static_cast<unsigned long long>(g_census775_work.load(std::memory_order_relaxed) >> 10),
                      static_cast<unsigned long long>(g_census775_stencil_inert.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census775_stencil_live.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census775_blend_inert.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census775_blend_live.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census775_partial_mask.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census775_depth_write.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census775_inert_dw.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(g_census775_inert_dw_work.load(std::memory_order_relaxed) >> 10),
                      static_cast<unsigned long long>(g_census775_partial_dw.load(std::memory_order_relaxed)));
        TW2_PortLog(line);
    }
}
}  // namespace
// work733 (movement/GPU): load/store/liveness contract. Plume had no
// way for a caller to say an attachment's contents are undefined
// (discardTexture was a no-op), dead after the pass, or untouched by
// a clear-only flush, so every pass LOAD+STOREd every attachment and
// every render area was the whole framebuffer (694: 35 begins/swap,
// ~304 MB/swap pre-UBWC, GPU 38-41 ms). The decisions live in
// src/tw2_loadstore733.h; each component is default ON with its own
// latched escape (restart to toggle), announced once, counters
// throttled like [clear-load]/[none-attachment] above.
namespace {
bool Tw2LoadStore733Escape(const char *flag, const char *what) {
    const bool off = TW2_FlagFilePresent != nullptr && TW2_FlagFilePresent(flag);
    char line[160];
    std::snprintf(line, sizeof(line), "[loadstore733] %s %s (escape %s)", what,
                  off ? "OFF" : "ON", flag);
    TW2_PortLog(line);
    return off;
}
bool Tw2DiscardLoadOff() {
    static const bool off =
        Tw2LoadStore733Escape("tw2-no-discard-load733.txt", "discard-load");
    return off;
}
bool Tw2StoreDiscardOff() {
    static const bool off =
        Tw2LoadStore733Escape("tw2-no-store-discard733.txt", "store-discard");
    return off;
}
bool Tw2ClearOnlyNoneOff() {
    static const bool off =
        Tw2LoadStore733Escape("tw2-no-clearonly-none733.txt", "clearonly-none");
    return off;
}
bool Tw2RenderAreaOff() {
    static const bool off =
        Tw2LoadStore733Escape("tw2-no-renderarea733.txt", "renderarea");
    return off;
}
std::atomic<uint64_t> g_tw2_ls733_discard_passes{0};
std::atomic<uint64_t> g_tw2_ls733_discard_bytes{0};
std::atomic<uint64_t> g_tw2_ls733_store_passes{0};
std::atomic<uint64_t> g_tw2_ls733_store_bytes{0};
std::atomic<uint64_t> g_tw2_ls733_clearonly_passes{0};
std::atomic<uint64_t> g_tw2_ls733_clearonly_bytes{0};
std::atomic<uint64_t> g_tw2_ls733_area_passes{0};
std::atomic<uint64_t> g_tw2_ls733_area_bytes{0};
void Tw2LoadStore733Note(std::atomic<uint64_t> &passes_counter,
                         std::atomic<uint64_t> &bytes_counter, uint64_t avoided,
                         const char *what) {
    const uint64_t passes = passes_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t total =
        bytes_counter.fetch_add(avoided, std::memory_order_relaxed) + avoided;
    if (passes <= 2 || (passes % 8192) == 0) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[loadstore733] %s: %llu passes (~%llu MB load/store avoided, pre-UBWC)",
                      what, static_cast<unsigned long long>(passes),
                      static_cast<unsigned long long>(total >> 20));
        TW2_PortLog(line);
    }
}
}  // namespace
// mandate1231d (GPU root): every render pass at head was created with
// dependencyCount 0, so the driver owes the strongest implicit
// external dependency -- a full flush/serialisation at every pass
// break on a tile GPU. The explicit form below says only what is
// true: attachment accesses in this pass must be ordered against
// attachment accesses outside it, tile-locally (BY_REGION). Texture
// reads/writes of a finished target still go through barriers()
// with maximal access masks, which carry their own availability, so
// the dependencies only have to cover the attachment-to-attachment
// path (previous pass store -> this pass load/blend/depth test, and
// vice versa) -- including the src access mask, which the opt-in
// form left 0 (no availability for a previous attachment write when
// no barrier intervenes, e.g. re-binding the same target layout).
// work733: default ON (the opt-in TW2_GPU_BY_REGION env from
// tw2-gpu-by-region.txt is superseded and harmless); escape
// tw2-no-by-region733.txt restores dependencyCount 0 exactly and
// wins over the launcher setting. Render-pass compatibility ignores
// dependencies, so pipeline/framebuffer/variant passes may differ.
namespace {
bool Tw2ByRegionOn() {
    static const bool on = [] {
        const bool off = TW2_FlagFilePresent != nullptr &&
                         TW2_FlagFilePresent("tw2-no-by-region733.txt");
        TW2_PortLog(off ? "[loadstore733] by-region OFF (tw2-no-by-region733.txt)"
                        : "[loadstore733] by-region ON (escape tw2-no-by-region733.txt)");
        return !off;
    }();
    return on;
}
const VkSubpassDependency *Tw2ByRegionDeps(uint32_t &count) {
    static const VkPipelineStageFlags kAttachmentStages =
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    static const VkAccessFlags kAttachmentAccess =
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    static const VkSubpassDependency deps[2] = {
        {VK_SUBPASS_EXTERNAL, 0, kAttachmentStages, kAttachmentStages,
         kAttachmentAccess, kAttachmentAccess, VK_DEPENDENCY_BY_REGION_BIT},
        {0, VK_SUBPASS_EXTERNAL, kAttachmentStages, kAttachmentStages,
         kAttachmentAccess, kAttachmentAccess, VK_DEPENDENCY_BY_REGION_BIT},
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
// work860: exact access for a declared image layout, replacing the
// maximal MEMORY_READ|MEMORY_WRITE the lean narrowing kept on every
// write side (and MEMORY_READ on read sides). A layout admits only
// the accesses named here -- an image in COLOR_ATTACHMENT_OPTIMAL
// cannot be sampled, one in TRANSFER_DST_OPTIMAL cannot be shaded --
// and plume has no input attachments, so no INPUT_ATTACHMENT_READ
// case exists. GENERAL and PRESENT keep the maximal mask (storage /
// scan-out accesses are not provable from the layout), as does an
// UNKNOWN destination; an UNKNOWN source is UNDEFINED oldLayout,
// whose contents are discarded, so no availability is owed.
// Returns false when the caller must keep the lean mask exactly.
bool Tw2ExactLayoutAccess(plume::RenderTextureLayout layout, bool srcSide,
                          VkAccessFlags &access) {
    switch (layout) {
    case plume::RenderTextureLayout::SHADER_READ:
        access = VK_ACCESS_SHADER_READ_BIT;
        return true;
    case plume::RenderTextureLayout::COLOR_WRITE:
        access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        return true;
    case plume::RenderTextureLayout::DEPTH_WRITE:
        access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        return true;
    case plume::RenderTextureLayout::DEPTH_READ:
        // Read-only depth attachment and/or sampled depth.
        access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                 VK_ACCESS_SHADER_READ_BIT;
        return true;
    case plume::RenderTextureLayout::COPY_SOURCE:
    case plume::RenderTextureLayout::RESOLVE_SOURCE:
        access = VK_ACCESS_TRANSFER_READ_BIT;
        return true;
    case plume::RenderTextureLayout::COPY_DEST:
    case plume::RenderTextureLayout::RESOLVE_DEST:
        access = VK_ACCESS_TRANSFER_WRITE_BIT;
        return true;
    case plume::RenderTextureLayout::UNKNOWN:
        if (srcSide) {
            access = 0;
            return true;
        }
        return false;
    default:
        return false;  // GENERAL, PRESENT: maximal, as before
    }
}
// work860: exact access for a declared buffer access (the TODO the
// buffer-barrier emission carried). READ-only and WRITE-only
// declarations narrow to the matching MEMORY bit; NONE, READ|WRITE
// and an undeclared previous access keep the maximal mask.
VkAccessFlags Tw2DeclaredBufferAccess(uint32_t declared, bool valid) {
    if (valid && declared == plume::RenderBufferAccess::READ)
        return VK_ACCESS_MEMORY_READ_BIT;
    if (valid && declared == plume::RenderBufferAccess::WRITE)
        return VK_ACCESS_MEMORY_WRITE_BIT;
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

// work771 hunt (log-only census, held): buffer barriers ignore the
// declared access. RenderBufferBarrier carries accessBits (READ/WRITE
// for the next use) and VulkanBuffer::barrierAccess exists to remember
// the last declaration, but barriers() never reads either: every
// buffer entry emits a whole-buffer VkBufferMemoryBarrier with
// MEMORY_READ|MEMORY_WRITE on BOTH sides (the // TODO at the emission
// site), and any buffer entry makes the batch "real", so even a
// declared read->read buffer barrier ends the active render pass and
// flushes a pending clear -- exactly the no-op shape pass-merge drops
// for textures. This census prices the declared transitions (and the
// pass-break / clear-flush subsets) before any narrowing or dropping
// is attempted. Log-only: it updates only the dead barrierAccess
// field; no barrier, pass, or submit behaviour changes. Escape
// tw2-no-bufbar-census.txt (registration deferred to fold) restores
// the exact old path, barrierAccess untouched.
// [bufbar771] begin
namespace {
std::atomic<uint64_t> g_tw2_bufbar_batches{0};
std::atomic<uint64_t> g_tw2_bufbar_entries{0};
std::atomic<uint64_t> g_tw2_bufbar_rr{0};
std::atomic<uint64_t> g_tw2_bufbar_wr{0};
std::atomic<uint64_t> g_tw2_bufbar_rw{0};
std::atomic<uint64_t> g_tw2_bufbar_ww{0};
std::atomic<uint64_t> g_tw2_bufbar_other{0};
std::atomic<uint64_t> g_tw2_bufbar_src_over{0};
std::atomic<uint64_t> g_tw2_bufbar_dst_over{0};
std::atomic<uint64_t> g_tw2_bufbar_dup{0};
std::atomic<uint64_t> g_tw2_bufbar_bytes{0};
std::atomic<uint64_t> g_tw2_bufbar_rr_bytes{0};
std::atomic<uint64_t> g_tw2_bufbar_all_rr_batches{0};
std::atomic<uint64_t> g_tw2_bufbar_empty_batches{0};
std::atomic<uint64_t> g_tw2_bufbar_pass_breaks{0};
std::atomic<uint64_t> g_tw2_bufbar_pass_break_bytes{0};
std::atomic<uint64_t> g_tw2_bufbar_clear_flushes{0};
std::atomic<uint64_t> g_tw2_bufbar_buffer_only{0};
std::atomic<uint64_t> g_tw2_bufbar_stages_none{0};
bool Tw2BufbarCensusOff() {
    static const bool off =
        TW2_FlagFilePresent != nullptr &&
        TW2_FlagFilePresent("tw2-no-bufbar-census.txt");
    return off;
}
// 0 other (NONE involved), 1 read->read, 2 write->read,
// 3 read->write, 4 write->write. WRITE means the WRITE bit is set
// (WRITE or READ|WRITE); read means exactly READ.
int Tw2BufbarClass(uint32_t prev, uint32_t next) {
    const uint32_t read = plume::RenderBufferAccess::READ;
    const uint32_t write = plume::RenderBufferAccess::WRITE;
    if (prev == 0 || next == 0)
        return 0;
    if (prev == read && next == read)
        return 1;
    if ((prev & write) && next == read)
        return 2;
    if (prev == read && (next & write))
        return 3;
    if ((prev & write) && (next & write))
        return 4;
    return 0;
}
struct Tw2BufbarBatch {
    uint32_t entries = 0, rr = 0, wr = 0, rw = 0, ww = 0, other = 0;
    uint32_t src_over = 0, dst_over = 0, dup = 0;
    uint64_t bytes = 0, rr_bytes = 0;
    bool all_rr = false, empty_candidate = false;
    bool pass_break = false, clear_flush = false;
    bool buffer_only = false, stages_none = false;
    uint64_t pass_break_bytes = 0;
};
void Tw2BufbarNote(const Tw2BufbarBatch &b) {
    const uint64_t batches =
        g_tw2_bufbar_batches.fetch_add(1, std::memory_order_relaxed) + 1;
    g_tw2_bufbar_entries.fetch_add(b.entries, std::memory_order_relaxed);
    g_tw2_bufbar_rr.fetch_add(b.rr, std::memory_order_relaxed);
    g_tw2_bufbar_wr.fetch_add(b.wr, std::memory_order_relaxed);
    g_tw2_bufbar_rw.fetch_add(b.rw, std::memory_order_relaxed);
    g_tw2_bufbar_ww.fetch_add(b.ww, std::memory_order_relaxed);
    g_tw2_bufbar_other.fetch_add(b.other, std::memory_order_relaxed);
    g_tw2_bufbar_src_over.fetch_add(b.src_over, std::memory_order_relaxed);
    g_tw2_bufbar_dst_over.fetch_add(b.dst_over, std::memory_order_relaxed);
    g_tw2_bufbar_dup.fetch_add(b.dup, std::memory_order_relaxed);
    g_tw2_bufbar_bytes.fetch_add(b.bytes, std::memory_order_relaxed);
    g_tw2_bufbar_rr_bytes.fetch_add(b.rr_bytes, std::memory_order_relaxed);
    if (b.all_rr)
        g_tw2_bufbar_all_rr_batches.fetch_add(1, std::memory_order_relaxed);
    if (b.empty_candidate)
        g_tw2_bufbar_empty_batches.fetch_add(1, std::memory_order_relaxed);
    if (b.pass_break) {
        g_tw2_bufbar_pass_breaks.fetch_add(1, std::memory_order_relaxed);
        g_tw2_bufbar_pass_break_bytes.fetch_add(b.pass_break_bytes,
                                               std::memory_order_relaxed);
    }
    if (b.clear_flush)
        g_tw2_bufbar_clear_flushes.fetch_add(1, std::memory_order_relaxed);
    if (b.buffer_only)
        g_tw2_bufbar_buffer_only.fetch_add(1, std::memory_order_relaxed);
    if (b.stages_none)
        g_tw2_bufbar_stages_none.fetch_add(1, std::memory_order_relaxed);
    if (batches == 1)
        TW2_PortLog("[bufbar771] ON (escape tw2-no-bufbar-census.txt)");
    if (batches <= 2 || (batches % 8192) == 0) {
        char line[384];
        std::snprintf(
            line, sizeof(line),
            "[bufbar771] %llu batches %llu entries rr %llu wr %llu rw %llu "
            "ww %llu other %llu src-over %llu dst-over %llu dup %llu "
            "bytes ~%llu MB rr-bytes ~%llu MB all-rr %llu empty-cand %llu "
            "pass-break-cand %llu (~%llu MB attach) clear-flush-cand %llu "
            "buffer-only %llu stages-none %llu",
            static_cast<unsigned long long>(batches),
            static_cast<unsigned long long>(
                g_tw2_bufbar_entries.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_rr.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_wr.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_rw.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_ww.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_other.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_src_over.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_dst_over.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_dup.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_bytes.load(std::memory_order_relaxed) >> 20),
            static_cast<unsigned long long>(
                g_tw2_bufbar_rr_bytes.load(std::memory_order_relaxed) >> 20),
            static_cast<unsigned long long>(
                g_tw2_bufbar_all_rr_batches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_empty_batches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_pass_breaks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_pass_break_bytes.load(
                    std::memory_order_relaxed) >>
                20),
            static_cast<unsigned long long>(
                g_tw2_bufbar_clear_flushes.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_buffer_only.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_stages_none.load(std::memory_order_relaxed)));
        TW2_PortLog(line);
    }
}
// work1022b: opt-in drop of a whole barrier batch that is only
// declared buffer read->read entries (plus droppable texture
// read->read entries). Such a batch today still ends the active
// render pass (a vkCmdPipelineBarrier cannot record inside one)
// and flushes a pending clear, paying a GMEM STORE+LOAD pair for
// a memory dependency with no write on either side: the barrier
// that first declared READ already made prior writes visible to
// reads in its stages, so a later read in stages that barrier
// already covered owes no new availability/visibility, and reads
// need no execution wait on prior reads. Strict shape only:
// previous access known and exactly READ, next exactly READ,
// declared stages non-NONE and covered by the stages the buffer
// was last declared for, lean barriers on (declared access is
// honoured, work860) and pass-merge on. Anything else records
// exactly as before. Default OFF; escape wins; restart to toggle.
bool Tw2BufbarRrDropOn() {
    static const bool on =
        TW2_FlagFilePresent != nullptr &&
        TW2_FlagFilePresent("tw2-bufbar-rr-drop.txt") &&
        !TW2_FlagFilePresent("tw2-no-bufbar-rr-drop.txt");
    return on;
}
bool Tw2BufbarRrEntryDroppable(uint32_t prev, bool prev_valid,
                               uint32_t next, uint32_t prev_stages,
                               uint32_t stages) {
    return prev_valid && prev == plume::RenderBufferAccess::READ &&
           next == plume::RenderBufferAccess::READ && stages != 0 &&
           (prev_stages & stages) == stages;
}
std::atomic<uint64_t> g_tw2_bufbar_rr_dropped{0};
std::atomic<uint64_t> g_tw2_bufbar_rr_drop_pass_breaks{0};
std::atomic<uint64_t> g_tw2_bufbar_rr_drop_bytes{0};
void Tw2BufbarRrDropNote(bool pass_break, uint64_t bytes) {
    const uint64_t dropped =
        g_tw2_bufbar_rr_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
    if (pass_break) {
        g_tw2_bufbar_rr_drop_pass_breaks.fetch_add(
            1, std::memory_order_relaxed);
        g_tw2_bufbar_rr_drop_bytes.fetch_add(bytes,
                                             std::memory_order_relaxed);
    }
    if (dropped <= 2 || (dropped % 8192) == 0) {
        char line[256];
        std::snprintf(
            line, sizeof(line),
            "[bufbar-rr-drop] %llu batches dropped, %llu pass breaks "
            "avoided (~%llu MB attachment round-trip, pre-UBWC)",
            static_cast<unsigned long long>(dropped),
            static_cast<unsigned long long>(
                g_tw2_bufbar_rr_drop_pass_breaks.load(
                    std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_tw2_bufbar_rr_drop_bytes.load(
                    std::memory_order_relaxed) >>
                20));
        TW2_PortLog(line);
    }
}
}  // namespace
// [bufbar771] end
// work1023b: plume redundant-state filtering. The header has
// carried the cache fields and a resetStateCache() declaration
// since before head f6b8e1c, but nothing defined or read them:
// every setPipeline/setIndexBuffer/setVertexBuffers/setViewports/
// setScissors/setDepthBias recorded its vkCmd* unconditionally,
// including exact repeats of the state already bound on this
// list (draw.cpp dedupes on the render thread, but its g_bound
// invalidation -- layout rebind, utility passes, list-generation
// change -- re-emits identical state, and utility recording
// bypasses it). Vulkan state lives until the command buffer is
// reset, so a repeat bind changes nothing observable; skipping
// it is the standard translator filter (DXVK/Zink class).
// Viewport/scissor are dynamic in every plume graphics pipeline
// and depth-bias only where desc.dynamicDepthBiasEnabled, so a
// recorded bind of a static-depth-bias pipeline invalidates the
// cached bias (its static values clobbered the dynamic state);
// a skipped pipeline bind changes no state and invalidates
// nothing. Descriptor sets are deliberately NOT filtered: a
// rebind-after-write is load-bearing without UPDATE_AFTER_BIND
// and plume cannot see set contents. Default ON; escape
// tw2-no-plume-state-cache.txt records exactly as before
// (restart to toggle). Counters price the redundant share:
// [state-cache1023] skips/emits per class.
namespace {
bool Tw2StateCacheOff() {
    static const bool off = TW2_FlagFilePresent != nullptr &&
                            TW2_FlagFilePresent("tw2-no-plume-state-cache.txt");
    return off;
}
// work1026b: descriptor-bind cache escape; the state-cache escape
// disables it too (that flag means record exactly as before 1023b).
bool Tw2DescBindCacheOff() {
    static const bool off =
        Tw2StateCacheOff() ||
        (TW2_FlagFilePresent != nullptr &&
         TW2_FlagFilePresent("tw2-no-desc-bind-cache.txt"));
    return off;
}
bool Tw2ViewportEqual(const VkViewport &a, const VkViewport &b) {
    return a.x == b.x && a.y == b.y && a.width == b.width &&
           a.height == b.height && a.minDepth == b.minDepth &&
           a.maxDepth == b.maxDepth;
}
bool Tw2ScissorEqual(const VkRect2D &a, const VkRect2D &b) {
    return a.offset.x == b.offset.x && a.offset.y == b.offset.y &&
           a.extent.width == b.extent.width &&
           a.extent.height == b.extent.height;
}
bool Tw2VertexRangeCached(uint32_t mask, uint32_t start, uint32_t count) {
    if (count == 0 || start >= 16 || count > 16 - start)
        return false;
    const uint32_t want = ((1u << count) - 1u) << start;
    return (mask & want) == want;
}
std::atomic<uint64_t> g_tw2_state_cache_skips[6]{};
std::atomic<uint64_t> g_tw2_state_cache_emits[6]{};
void Tw2StateCacheFlush(plume::VulkanCommandList *list) {
    uint64_t totalSkips = 0;
    bool any = false;
    for (int i = 0; i < 6; i++) {
        if (list->stateCacheSkips[i] != 0 || list->stateCacheEmits[i] != 0)
            any = true;
        totalSkips += g_tw2_state_cache_skips[i].fetch_add(
                          list->stateCacheSkips[i],
                          std::memory_order_relaxed) +
                      list->stateCacheSkips[i];
        g_tw2_state_cache_emits[i].fetch_add(list->stateCacheEmits[i],
                                             std::memory_order_relaxed);
        list->stateCacheSkips[i] = 0;
        list->stateCacheEmits[i] = 0;
    }
    // work1026b: descriptor-bind / stencil-reference counters ride
    // the same flush sites (begin/end/destruction).
    static std::atomic<uint64_t> g_tw2_desc_bind_skips{0};
    static std::atomic<uint64_t> g_tw2_desc_bind_emits{0};
    static std::atomic<uint64_t> g_tw2_stencil_ref_skips{0};
    static std::atomic<uint64_t> g_tw2_stencil_ref_emits{0};
    const bool anyDesc = list->descBindSkips != 0 ||
                         list->descBindEmits != 0 ||
                         list->stencilRefSkips != 0 ||
                         list->stencilRefEmits != 0;
    if (anyDesc) {
        g_tw2_desc_bind_skips.fetch_add(list->descBindSkips,
                                        std::memory_order_relaxed);
        g_tw2_desc_bind_emits.fetch_add(list->descBindEmits,
                                        std::memory_order_relaxed);
        g_tw2_stencil_ref_skips.fetch_add(list->stencilRefSkips,
                                          std::memory_order_relaxed);
        g_tw2_stencil_ref_emits.fetch_add(list->stencilRefEmits,
                                          std::memory_order_relaxed);
        list->descBindSkips = list->descBindEmits = 0;
        list->stencilRefSkips = list->stencilRefEmits = 0;
    }
    if (!any && !anyDesc)
        return;
    static std::atomic<uint64_t> flushes{0};
    const uint64_t n = flushes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 2 || (n % 512) == 0) {
        char line[320];
        std::snprintf(
            line, sizeof(line),
            "[state-cache1023] skips pipe %llu idx %llu vtx %llu vp %llu "
            "sc %llu bias %llu | emits pipe %llu idx %llu vtx %llu vp %llu "
            "sc %llu bias %llu (escape tw2-no-plume-state-cache.txt)",
            (unsigned long long)g_tw2_state_cache_skips[0].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_skips[1].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_skips[2].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_skips[3].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_skips[4].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_skips[5].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_emits[0].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_emits[1].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_emits[2].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_emits[3].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_emits[4].load(std::memory_order_relaxed),
            (unsigned long long)g_tw2_state_cache_emits[5].load(std::memory_order_relaxed));
        (void)totalSkips;
        TW2_PortLog(line);
        if (anyDesc) {
            char descLine[224];
            std::snprintf(
                descLine, sizeof(descLine),
                "[desc-bind1026] skips desc %llu stencil-ref %llu | "
                "emits desc %llu stencil-ref %llu "
                "(escape tw2-no-desc-bind-cache.txt)",
                (unsigned long long)g_tw2_desc_bind_skips.load(
                    std::memory_order_relaxed),
                (unsigned long long)g_tw2_stencil_ref_skips.load(
                    std::memory_order_relaxed),
                (unsigned long long)g_tw2_desc_bind_emits.load(
                    std::memory_order_relaxed),
                (unsigned long long)g_tw2_stencil_ref_emits.load(
                    std::memory_order_relaxed));
            TW2_PortLog(descLine);
        }
    }
}
// work1024b: flush the per-list plain draw counters (see header).
// Every global total ends exactly as the per-draw fetch_adds left
// it; only the timing moves to pass/list boundaries, which is
// before every reader (LRZ pass-end log, submit breadcrumbs,
// Tw2VulkanDrawCounters, pass-census present window -- a list is
// ended before it is submitted/presented). Zero fields skip their
// fetch_add, so an empty flush is 14 plain loads.
std::atomic<uint64_t> g_tw2_draw_count_batched{0};
void Tw2DrawCountFlush(plume::VulkanCommandList *list) {
    uint64_t *fields[14] = {&list->dcVkDraws, &list->dcVkVertices,
                            &list->dcVkEmpty, &list->dcVkIndexed,
                            &list->dcVkIndices, &list->dcVkIndexedEmpty,
                            &list->dcLrzDraws, &list->dcLrzLess,
                            &list->dcLrzGreater, &list->dcLrzNeutral,
                            &list->dcLrzWrite, &list->dcLrzResume,
                            &list->dcLrzFlips, &list->dcLrzAfterFlip};
    std::atomic<uint64_t> *globals[14] = {
        &g_tw2_vk_draws, &g_tw2_vk_draw_vertices, &g_tw2_vk_draws_empty,
        &g_tw2_vk_draw_indexed, &g_tw2_vk_draw_indexed_indices,
        &g_tw2_vk_draw_indexed_empty, &g_tw2_lrz_draws,
        &g_tw2_lrz_draws_less, &g_tw2_lrz_draws_greater,
        &g_tw2_lrz_draws_neutral, &g_tw2_lrz_draws_write,
        &g_tw2_lrz_draws_resume, &g_tw2_lrz_flips,
        &g_tw2_lrz_draws_after_flip};
    uint64_t batched = 0;
    for (int i = 0; i < 14; i++) {
        if (*fields[i] == 0)
            continue;
        globals[i]->fetch_add(*fields[i], std::memory_order_relaxed);
        if (i == 0 || i == 3)
            batched += *fields[i];
        *fields[i] = 0;
    }
    if (batched == 0)
        return;
    const uint64_t total =
        g_tw2_draw_count_batched.fetch_add(batched,
                                          std::memory_order_relaxed) +
        batched;
    static std::atomic<uint64_t> flushes{0};
    const uint64_t n = flushes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 2 || (n % 512) == 0) {
        char line[160];
        std::snprintf(line, sizeof(line),
                      "[draw-count1024] %llu draws counted per-list "
                      "(%llu flushes)",
                      (unsigned long long)total, (unsigned long long)n);
        TW2_PortLog(line);
    }
}
}  // namespace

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
#if defined(__ANDROID__)
#include <dlfcn.h>  // work1020b: ANativeWindow_setFrameRate via dlsym
#endif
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

    // work738 pass-merge defer: forward declarations (definitions with
    // the stash machinery before VulkanCommandList::begin below).
    // work792: the descriptor-content tracking is global and mutex-
    // guarded, NOT thread_local. Descriptor writes (setTexture /
    // setDescriptors) are immediate vkUpdateDescriptorSets calls made
    // by the render thread; they are not record-proxy ops, so they
    // never reach the record worker that plays the real command list
    // (tw2de_renut_record.cpp). A thread_local map therefore stayed
    // empty on the recording thread and Tw2DeferBeforeDraw could
    // never see a sampled stashed texture. Per-set texture refcounts
    // keep the before-draw test O(stash x bound sets) instead of
    // O(tracked heap slots x stash).
    namespace {
    bool Tw2PassMergeDeferOn();
    struct Tw2DeferSetTextures {
        std::unordered_map<uint32_t, const VulkanTexture *> byIndex;
        std::unordered_map<const VulkanTexture *, uint32_t> refs;
    };
    std::mutex g_tw2_defer_track_mutex;
    std::unordered_map<const VulkanDescriptorSet *, Tw2DeferSetTextures>
        g_tw2_defer_set_textures;
    void Tw2DeferTrackTexture(const VulkanDescriptorSet *set, uint32_t index,
                              const VulkanTexture *texture) {
        std::lock_guard<std::mutex> lock(g_tw2_defer_track_mutex);
        Tw2DeferSetTextures &tracked = g_tw2_defer_set_textures[set];
        const auto it = tracked.byIndex.find(index);
        if (it != tracked.byIndex.end()) {
            if (it->second == texture)
                return;
            const auto ref = tracked.refs.find(it->second);
            if (ref != tracked.refs.end() && --ref->second == 0)
                tracked.refs.erase(ref);
            it->second = texture;
        } else {
            tracked.byIndex.emplace(index, texture);
        }
        ++tracked.refs[texture];
    }
    void Tw2DeferForgetSet(const VulkanDescriptorSet *set) {
        std::lock_guard<std::mutex> lock(g_tw2_defer_track_mutex);
        g_tw2_defer_set_textures.erase(set);
    }
    // work1009c: a destroyed texture must not leave refs behind: a new
    // texture allocated at the same address would inherit them (false
    // flushes at best; the stash itself still dereferences the raw
    // pointer at flush, which is the pre-existing baseline hazard of
    // destroying an image a recorded barrier references). Opt-in only,
    // destroys are not per-draw.
    void Tw2DeferForgetTexture(const VulkanTexture *texture) {
        std::lock_guard<std::mutex> lock(g_tw2_defer_track_mutex);
        for (auto &entry : g_tw2_defer_set_textures) {
            Tw2DeferSetTextures &tracked = entry.second;
            if (tracked.refs.erase(texture) == 0)
                continue;
            for (auto it = tracked.byIndex.begin();
                 it != tracked.byIndex.end();) {
                if (it->second == texture)
                    it = tracked.byIndex.erase(it);
                else
                    ++it;
            }
        }
    }
    void Tw2DeferForgetList(VulkanCommandList *list);
    }  // namespace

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
        // work766 (work720 row): was absent, so D24_UNORM_S8_UINT fell to
        // UNDEFINED; the depth24 opt-in must never create such an image.
        case RenderFormat::D24_UNORM_S8_UINT:
            return VK_FORMAT_D24_UNORM_S8_UINT;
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

        const uint64_t census771_t0 = census771::NowUs();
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
        census771::NoteAlloc(0, uint32_t(desc.heapType), desc.committed, desc.size, allocationInfo, device->allocator, census771::NowUs() - census771_t0);
        // work760 census (log-only): what memory type this buffer actually got.
        {
            const VkPhysicalDeviceMemoryProperties *props = nullptr;
            vmaGetMemoryProperties(device->allocator, &props);
            const uint32_t property_flags =
                (props != nullptr && allocationInfo.memoryType < props->memoryTypeCount)
                    ? props->memoryTypes[allocationInfo.memoryType].propertyFlags
                    : 0u;
            Tw2HostCachedCensusCreate(int(desc.heapType), desc.flags, desc.size,
                                      allocationInfo.memoryType, property_flags);
        }
    }

    VulkanBuffer::~VulkanBuffer() {
        if (vk != VK_NULL_HANDLE) {
            census771::NoteDestroy(desc.committed);
            vmaDestroyBuffer(device->allocator, vk, allocation);
        }
    }

    void *VulkanBuffer::map(uint32_t subresource, const RenderRange *readRange) {
        census771::NoteCreate(5);
        Tw2HostCachedCensusMapUnmap(true, readRange != nullptr);  // work760 census
        void *data = nullptr;
        VkResult res = vmaMapMemory(device->allocator, allocation, &data);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vmaMapMemory failed with error code 0x%X.\n", res);
            return nullptr;
        }

        return data;
    }

    void VulkanBuffer::unmap(uint32_t subresource, const RenderRange *writtenRange) {
        census771::NoteCreate(6);
        Tw2HostCachedCensusMapUnmap(false, writtenRange != nullptr);  // work760 census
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

        const uint64_t census771_t0 = census771::NowUs();
        VkResult res = vmaCreateImage(device->allocator, &imageInfo, &createInfo, &vk, &allocation, &allocationInfo);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vmaCreateImage failed with error code 0x%X.\n", res);
            return;
        }
        census771::NoteAlloc(1, 0, desc.committed, 0, allocationInfo, device->allocator, census771::NowUs() - census771_t0);

        createImageView(imageInfo.format);
    }

    VulkanTexture::VulkanTexture(VulkanDevice *device, VkImage image) {
        assert(device != nullptr);
        assert(image != VK_NULL_HANDLE);

        this->device = device;
        vk = image;
    }

    VulkanTexture::~VulkanTexture() {
        Tw2PassCensusDestroy(this);  // work733 pass census (log-only)
        if (Tw2PassMergeDeferOn())  // work1009c: no dangling tracking refs
            Tw2DeferForgetTexture(this);
        if (imageView != VK_NULL_HANDLE) {
            vkDestroyImageView(device->vk, imageView, nullptr);
        }

        if (ownership && (vk != VK_NULL_HANDLE)) {
            census771::NoteDestroy(desc.committed);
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
        census771::NoteCreate(4);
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
        census771::NoteCreate(3);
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
        // work775 census: classify before the contained-drop return
        // (a draw bound to a failed pipeline still records its state).
        {
            Census775Input in;
            in.depthEnabled = desc.depthEnabled;
            in.depthWriteEnabled = desc.depthWriteEnabled;
            in.stencilEnabled = desc.stencilEnabled;
            in.depthFormatUnknown = desc.depthTargetFormat == RenderFormat::UNKNOWN;
            in.stencilCompare[0] = uint32_t(desc.stencilFrontFace.compareFunction);
            in.stencilCompare[1] = uint32_t(desc.stencilBackFace.compareFunction);
            in.stencilReadMask[0] = desc.stencilReadMask;
            in.stencilReadMask[1] = desc.stencilReadMaskBack == 0xFFFFFFFFu
                                        ? desc.stencilReadMask : desc.stencilReadMaskBack;
            in.stencilWriteMask[0] = desc.stencilWriteMask;
            in.stencilWriteMask[1] = desc.stencilWriteMaskBack == 0xFFFFFFFFu
                                         ? desc.stencilWriteMask : desc.stencilWriteMaskBack;
            in.stencilOps[0][0] = uint32_t(desc.stencilFrontFace.failOp);
            in.stencilOps[0][1] = uint32_t(desc.stencilFrontFace.passOp);
            in.stencilOps[0][2] = uint32_t(desc.stencilFrontFace.depthFailOp);
            in.stencilOps[1][0] = uint32_t(desc.stencilBackFace.failOp);
            in.stencilOps[1][1] = uint32_t(desc.stencilBackFace.passOp);
            in.stencilOps[1][2] = uint32_t(desc.stencilBackFace.depthFailOp);
            in.targetCount = desc.renderTargetCount;
            for (uint32_t i = 0; i < desc.renderTargetCount && i < 8; i++) {
                const RenderBlendDesc &b = desc.renderTargetBlend[i];
                in.blendEnabled[i] = b.blendEnabled;
                in.blendSrc[i] = uint32_t(b.srcBlend);
                in.blendDst[i] = uint32_t(b.dstBlend);
                in.blendOp[i] = uint32_t(b.blendOp);
                in.blendSrcAlpha[i] = uint32_t(b.srcBlendAlpha);
                in.blendDstAlpha[i] = uint32_t(b.dstBlendAlpha);
                in.blendOpAlpha[i] = uint32_t(b.blendOpAlpha);
                in.writeMask[i] = b.renderTargetWriteMask;
            }
            census775Flags = Census775Classify(in);
        }
        // work774 census: retain the access mask even if creation is
        // contained-dropped below (a draw bound to a failed pipeline
        // must not read as accessing nothing).
        for (uint32_t i = 0; i < desc.renderTargetCount && i < RenderGraphicsPipelineDesc::MaxRenderTargets; i++)
            if (desc.renderTargetBlend[i].renderTargetWriteMask != 0)
                census774ColorWriteMask |= 1u << i;
        census774DepthAccess = desc.stencilEnabled ||
                               (desc.depthEnabled &&
                                (desc.depthWriteEnabled ||
                                 desc.depthFunction != RenderComparisonFunction::ALWAYS));
        stencilEnabled = desc.stencilEnabled;  // work768 census
        // work744 LRZ census: direction from the desc, before any
        // contained-drop early return can skip it.
        if (desc.depthEnabled) {
            switch (desc.depthFunction) {
            case RenderComparisonFunction::LESS:
            case RenderComparisonFunction::LESS_EQUAL:
                tw2DepthDir = 1;
                break;
            case RenderComparisonFunction::GREATER:
            case RenderComparisonFunction::GREATER_EQUAL:
                tw2DepthDir = 2;
                break;
            default:
                tw2DepthDir = 0;
                break;
            }
            tw2DepthWrite = desc.depthWriteEnabled;
        }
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
        passInfo.pDependencies = Tw2ByRegionDeps(passInfo.dependencyCount);  // work733 default-on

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
        census771::NoteCreate(2);
        assert(device != nullptr);

        this->device = device;
        // work1026b: unique generation seed per set object (see
        // header); writes increment the low half.
        static std::atomic<uint64_t> tw2SetSerial{0};
        tw2WriteGen.store(
            (tw2SetSerial.fetch_add(1, std::memory_order_relaxed) + 1)
                << 32,
            std::memory_order_relaxed);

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
        if (Tw2PassMergeDeferOn())  // work792: no dangling tracking key
            Tw2DeferForgetSet(this);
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
        if (Tw2PassMergeDeferOn())  // work738 sample tracking (work792: global)
            Tw2DeferTrackTexture(this, descriptorIndex,
                                 static_cast<const VulkanTexture *>(texture));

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
        tw2WriteGen.fetch_add(1, std::memory_order_relaxed);  // work1026b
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
                if (Tw2PassMergeDeferOn())  // work738 sample tracking (work792: global)
                    Tw2DeferTrackTexture(this, write.descriptorIndex, interfaceTexture);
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
            tw2WriteGen.fetch_add(1, std::memory_order_relaxed);  // work1026b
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
        // work859: collect every entry with the requested format, not just
        // the first. The same format is commonly offered under several
        // colour spaces (sRGB, Display P3, BT.709, extended sRGB); breaking
        // on the first match made the sRGB preference below dead code and
        // left the picture's colour-space interpretation to list order.
        for (uint32_t i = 0; i < surfaceFormatCount; i++) {
            if (surfaceFormats[i].format == requestedFormat) {
                compatibleSurfaceFormats.emplace_back(surfaceFormats[i]);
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
                // work859: same colour-space preference as the main path --
                // an sRGB entry for this format wins over an earlier
                // wide-gamut entry for the same format.
                for (uint32_t pass = 0; pass < 2 && pickedSurfaceFormat.format == VK_FORMAT_UNDEFINED; pass++) {
                    for (uint32_t i = 0; i < surfaceFormatCount; i++) {
                        if (surfaceFormats[i].format == candidateFormat &&
                            (pass == 1 || surfaceFormats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)) {
                            pickedSurfaceFormat = surfaceFormats[i];
                            this->desc.format = candidate;
                            break;
                        }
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
#if defined(__ANDROID__)
        // work859: name the chosen pair, so a device log proves which
        // colour space the picture is interpreted in (the offered list
        // above alone cannot: the pick used to be list order).
        fprintf(stderr, "TW2SwapChain: picked format=%u colorSpace=%u\n", unsigned(pickedSurfaceFormat.format),
                unsigned(pickedSurfaceFormat.colorSpace));
#endif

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
            // work1001: present-call span incl queue-mutex wait (log-only).
            const uint64_t tl_wall = tw2_timeline::NowWallNs();
            const std::scoped_lock queueLock(*commandQueue->queue->mutex);
            Tw2PlumeStageEnter(2);
            res = vkQueuePresentKHR(commandQueue->queue->vk, &presentInfo);
            Tw2PlumeStageExit();
            tw2_timeline::AddSpan(tw2_timeline::Span::kPresentCall,
                                  tw2_timeline::NowWallNs() - tl_wall, 0);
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

        Tw2PassCensusPresent();  // work733 pass census (log-only)
        return true;
    }

    void VulkanSwapChain::wait() {
        assert(desc.enablePresentWait && "Present wait should've been explicitly enabled during swap chain creation before using the wait function.");

        if (currentPresentId >= desc.maxFrameLatency) {
            constexpr uint64_t waitTimeout = 100000000;
            vkWaitForPresentKHR(commandQueue->device->vk, vk, currentPresentId - (desc.maxFrameLatency - 1), waitTimeout);
        }
    }

#if defined(__ANDROID__)
    namespace {
    // work1020b opt-in present-cadence lever (default OFF, escape
    // tw2-no-window-framerate60.txt wins, restart to toggle; flag
    // must be on disk before process start): ask SurfaceFlinger for
    // a 60 fps fixed-source surface via ANativeWindow_setFrameRate
    // (API 30+, resolved by dlsym so older/minSdk builds still load).
    // Rationale: gameplay refresh was seen dropping 120 -> 89.79 Hz
    // (687), where the synthetic 60 Hz guest vblank alternates
    // 22.2/11.1 ms (work1006) and a 33.3 ms guest frame is 2.7
    // refreshes; a 60 vote steers the panel to a 60/120 mode where
    // both are even. No vote is cast by default, so baseline
    // behaviour is byte-identical until opted in. Called once per
    // successful swapchain (re)create for that window; the result
    // is logged so engagement is provable from one log.
    void Tw2WindowFrameRate60(RenderWindow window) {
        static const bool on = TW2_FlagFilePresent != nullptr &&
            TW2_FlagFilePresent("tw2-window-framerate60.txt") &&
            !TW2_FlagFilePresent("tw2-no-window-framerate60.txt");
        if (!on || window == nullptr)
            return;
        using SetFrameRateFn = int (*)(ANativeWindow *, float, int8_t);
        static const SetFrameRateFn set_frame_rate = [] {
            // The symbol lives in libnativewindow (API 30+); try the
            // global scope first (libandroid is already linked for
            // ANativeWindow_getWidth), then dlopen it by name.
            void *sym = dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
            if (sym == nullptr) {
                if (void *lib = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL))
                    sym = dlsym(lib, "ANativeWindow_setFrameRate");
            }
            return reinterpret_cast<SetFrameRateFn>(sym);
        }();
        static RenderWindow voted_window = nullptr;
        static int voted_result = 0;
        if (window == voted_window)
            return;
        // FRAME_RATE_COMPATIBILITY_FIXED_SOURCE = 1 (android/native_window.h).
        voted_result = set_frame_rate ? set_frame_rate(window, 60.0f, int8_t(1)) : -1;
        voted_window = window;
        char line[192];
        std::snprintf(line, sizeof(line),
                      "[window-framerate60] ANativeWindow_setFrameRate(60, FIXED_SOURCE) "
                      "result %d%s (opt-in tw2-window-framerate60.txt)",
                      voted_result,
                      set_frame_rate ? "" : " (symbol absent, pre-API30)");
        TW2_PortLog(line);
    }
    }  // namespace
#endif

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
            // work859: keep the chosen colour space across a window
            // rebuild -- exact format+colour-space first, then sRGB for
            // the format, then any entry for the format (the old first
            // match silently reverted the constructor's preference).
            {
                const VkSurfaceFormatKHR wanted = pickedSurfaceFormat;
                const VkSurfaceFormatKHR *fallback = nullptr;
                for (const VkSurfaceFormatKHR &offered : formats) {
                    if (offered.format != wanted.format)
                        continue;
                    if (offered.colorSpace == wanted.colorSpace) {
                        fallback = &offered;
                        break;
                    }
                    if (fallback == nullptr || offered.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                        fallback = &offered;
                }
                if (fallback != nullptr)
                    pickedSurfaceFormat = *fallback;
            }
            fprintf(stderr, "TW2SwapChain: surface rebuilt for the window that replaced the old one (%u formats, %u present modes).\n",
                    formatCount, presentModeCount2);
        }
#endif
        getWindowSize(width, height);
        // work872: remember what the window asked for; the clamp below
        // may shrink width/height, and needsResize() must not read that
        // difference as a window change on every following frame.
        requestedWidth = width;
        requestedHeight = height;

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
        // work872: preTransform must be one of supportedTransforms.
        // IDENTITY was hardcoded unchecked; on a surface that does not
        // offer it the create is invalid usage and can fail outright
        // (black screen). Fall back to the surface's currentTransform,
        // the one transform every surface supports. Unchanged wherever
        // IDENTITY is offered (the census below names both either way).
        createInfo.preTransform =
            (surfaceCapabilities.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                : surfaceCapabilities.currentTransform;
        // work754 census (log-only, no behaviour change): preTransform is
        // hardcoded IDENTITY and currentTransform has never been read or
        // logged in any build. If the surface's currentTransform is
        // ROTATE_90/270 (portrait panel, landscape window), SurfaceFlinger
        // must rotate every presented buffer; whether HWC does that in an
        // overlay or SF falls back to GPU client composition is unknown.
        // One line per swapchain create names it. Escape:
        // tw2-no-surface-transform-census.txt (register with the other
        // tw2-no-*.txt escapes when folded; do not hand to Yousef).
        if (TW2_FlagFilePresent == nullptr || !TW2_FlagFilePresent("tw2-no-surface-transform-census.txt")) {
            fprintf(stderr,
                "TW2Port: [surface-transform754] currentTransform 0x%X supportedTransforms 0x%X "
                "preTransform 0x%X currentExtent %ux%u minExtent %ux%u maxExtent %ux%u "
                "chosenExtent %ux%u minImageCount %u maxImageCount %u compositeAlpha 0x%X\n",
                (unsigned)surfaceCapabilities.currentTransform,
                (unsigned)surfaceCapabilities.supportedTransforms,
                (unsigned)createInfo.preTransform,
                surfaceCapabilities.currentExtent.width, surfaceCapabilities.currentExtent.height,
                surfaceCapabilities.minImageExtent.width, surfaceCapabilities.minImageExtent.height,
                surfaceCapabilities.maxImageExtent.width, surfaceCapabilities.maxImageExtent.height,
                width, height,
                surfaceCapabilities.minImageCount, surfaceCapabilities.maxImageCount,
                (unsigned)surfaceCapabilities.supportedCompositeAlpha);
        }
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

#if defined(__ANDROID__)
        Tw2WindowFrameRate60(desc.renderWindow);  // work1020b opt-in, see helper
#endif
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
        // work872: against the requested (pre-clamp) size; width/height
        // hold the clamped extent actually created. Before the first
        // resize requestedWidth is 0 and vk is null, so this still
        // answers yes exactly as before.
        return (vk == VK_NULL_HANDLE) || (windowWidth != requestedWidth) || (windowHeight != requestedHeight) || (requiredPresentMode != createdPresentMode);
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
        // work1001: acquire wait span, previously folded into render busy.
        const uint64_t tl_wall = tw2_timeline::NowWallNs();
        Tw2PlumeStageEnter(3);
        VkResult res = vkAcquireNextImageKHR(commandQueue->device->vk, vk, kTw2AcquireTimeoutNs, interfaceSemaphore->vk, VK_NULL_HANDLE, textureIndex);
        Tw2PlumeStageExit();
        tw2_timeline::AddSpan(tw2_timeline::Span::kAcquire,
                              tw2_timeline::NowWallNs() - tl_wall, 0);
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
                // work861: a mip-level view's extent is the level's,
                // not the whole texture's (gen-mips mip targets);
                // the framebuffer/render area must fit the view.
                const uint32_t mipSlice =
                    (desc.colorAttachmentViews && desc.colorAttachmentViews[i])
                        ? static_cast<const VulkanTextureView *>(desc.colorAttachmentViews[i])->desc.mipSlice
                        : 0;
                width = uint32_t(colorAttachment->desc.width) >> mipSlice;
                height = colorAttachment->desc.height >> mipSlice;
                if (width == 0 && colorAttachment->desc.width != 0)
                    width = 1;
                if (height == 0 && colorAttachment->desc.height != 0)
                    height = 1;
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
                // work861: same mip-view extent rule as colour above.
                width = uint32_t(depthAttachment->desc.width) >> depthAttachmentViewDesc.mipSlice;
                height = depthAttachment->desc.height >> depthAttachmentViewDesc.mipSlice;
                if (width == 0 && depthAttachment->desc.width != 0)
                    width = 1;
                if (height == 0 && depthAttachment->desc.height != 0)
                    height = 1;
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
        passInfo.pDependencies = Tw2ByRegionDeps(passInfo.dependencyCount);  // work733 default-on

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

    VkRenderPass VulkanFramebuffer::clearLoadRenderPass(uint32_t clearMask, uint32_t noneMask,
                                                         uint32_t discardMask,
                                                         uint32_t storeDiscardMask,
                                                         uint32_t depthClearAspects) const {
        // work861: aspects only distinguish variants that clear depth.
        if ((clearMask & tw2_clear_load::kDepthBit) == 0)
            depthClearAspects = 0;
        else if (depthClearAspects == 0)
            depthClearAspects = 3;
        const VariantKey key{clearMask, noneMask, discardMask, storeDiscardMask,
                             depthClearAspects};
        const auto cached = clearLoadPasses.find(key);
        if (cached != clearLoadPasses.end()) {
            return cached->second;
        }
        // Copy the base descriptions and flip only the masked
        // attachments. Formats, samples, layouts and the subpass are
        // identical, so the variant is compatible with this
        // framebuffer and with pipelines created against the base
        // (or pipeline-owned LOAD) pass: render-pass compatibility
        // does not require matching load/store ops. Masks arrive
        // resolved (tw2_loadstore733::ResolveMasks): clear > none >
        // discard, none > store-discard. An attachment whose base
        // ops are already NONE_EXT (read-only depth) is left exactly
        // as base whatever the masks say.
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
            } else if (discardMask & tw2_clear_load::ColorBit(i)) {
                // work733: caller declared the contents undefined.
                attachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            }
            if (!(noneMask & tw2_clear_load::ColorBit(i)) &&
                (storeDiscardMask & tw2_clear_load::ColorBit(i))) {
                // work733: transient; nothing reads the result.
                attachments[i].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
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
            VkAttachmentDescription &depth = attachments[colorCount];
            if (clearMask & tw2_clear_load::kDepthBit) {
                // work861: clear only the aspects the guest cleared;
                // the other aspect keeps base LOAD (a depth-only
                // clear must not destroy stencil, and vice versa).
                if (depthClearAspects & 1u)
                    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                if (depthClearAspects & 2u)
                    depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            } else if (noneMask & tw2_clear_load::kDepthBit) {
                depth.loadOp = VK_ATTACHMENT_LOAD_OP_NONE_EXT;
                depth.storeOp = VK_ATTACHMENT_STORE_OP_NONE_EXT;
                depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_NONE_EXT;
                depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_NONE_EXT;
            } else if ((discardMask & tw2_clear_load::kDepthBit) &&
                       !depthAttachmentReadOnly &&
                       depth.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
                // work788: read-only depth is never flipped, even
                // without VK_EXT_load_store_op_none (where its base
                // ops are LOAD+STORE, so the base-op check alone let
                // DONT_CARE onto a DEPTH_STENCIL_READ_ONLY layout).
                depth.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            }
            if (!(noneMask & tw2_clear_load::kDepthBit) &&
                (storeDiscardMask & tw2_clear_load::kDepthBit) &&
                !depthAttachmentReadOnly &&
                depth.storeOp == VK_ATTACHMENT_STORE_OP_STORE) {
                depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            }
        }
        VkRenderPassCreateInfo passInfo = {};
        passInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        passInfo.pAttachments = !attachments.empty() ? attachments.data() : nullptr;
        passInfo.attachmentCount = uint32_t(attachments.size());
        passInfo.pSubpasses = &subpass;
        passInfo.subpassCount = 1;
        passInfo.pDependencies = Tw2ByRegionDeps(passInfo.dependencyCount);  // work733 default-on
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
        // work1001: latch the graphics family's valid bits so results
        // can be masked (see queryResults). Legacy pools keep their
        // old behaviour when this is 0; only the timeline leg refuses
        // to fabricate GPU time from an untimestampable family.
        timestampValidBits =
            Tw2TimestampValidBits(device, device->queueFamilyIndices[0]);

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
        // work1001: availability + valid-bits masking. The old read
        // took every result at face value: an unwritten query came
        // back undefined/stale and the high bits above
        // timestampValidBits are undefined, so a converted sum could
        // be garbage with no sign in the log. Unavailable queries
        // now read 0. VK_NOT_READY with availability set means some
        // queries are still pending; the available ones are valid.
        std::vector<uint64_t> raw(results.size() * 2, 0);
	    VkResult res = vkGetQueryPoolResults(device->vk, vk, 0, uint32_t(results.size()), sizeof(uint64_t) * raw.size(), raw.data(), sizeof(uint64_t) * 2, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (res != VK_SUCCESS && res != VK_NOT_READY) {
            fprintf(stderr, "vkGetQueryPoolResults failed with error code 0x%X.\n", res);
            return;
        }
        const uint64_t mask = timestampValidBits ? Tw2TimestampMask(timestampValidBits) : ~0ull;
        for (size_t i = 0; i < results.size(); i++)
            results[i] = raw[i * 2 + 1] ? (raw[i * 2] & mask) : 0;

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

    // work1019a command-pool mode + census (held). Every list owns a
    // pool with exactly one primary buffer (constructor below; no
    // other allocation from commandPool anywhere in the tree), yet
    // the pool is created RESET_COMMAND_BUFFER and begin() resets
    // the buffer individually. Khronos' command-buffer-usage sample:
    // the RESET bit forces separate internal allocators per buffer
    // and frequent vkResetCommandBuffer is more expensive than a
    // pool reset; TRANSIENT hints short-lived buffers. On Mesa's
    // common pool the saving may be ~0 -- that is what the census
    // prices: reset/begin/end spans are currently unattributed
    // (timeline1001 prices submit/fence/acquire/present, not these).
    // Opt-in tw2-cmdpool-reset.txt (escape tw2-no-cmdpool-reset.txt
    // wins, restart to toggle; pool flags are creation-time): pool
    // created TRANSIENT without RESET, begin() vkResetCommandPool.
    // Semantics identical for a one-buffer pool: same precondition
    // (buffer not pending -- begin() already reset it), same
    // initial state after, vkFreeCommandBuffers in the destructor
    // needs no RESET bit. Census log-only default ON, escape
    // tw2-no-cmdpool-census.txt; both flags kFlags+Reset registered.
    namespace {
    bool Tw2CmdPoolResetOn() {
        static const bool on = TW2_FlagFilePresent != nullptr &&
            TW2_FlagFilePresent("tw2-cmdpool-reset.txt") &&
            !TW2_FlagFilePresent("tw2-no-cmdpool-reset.txt");
        return on;
    }
    bool Tw2CmdPoolCensusOn() {
        static const bool on = TW2_FlagFilePresent == nullptr ||
            !TW2_FlagFilePresent("tw2-no-cmdpool-census.txt");
        return on;
    }
    std::atomic<uint64_t> g_tw2_cp_begins{0}, g_tw2_cp_ends{0};
    std::atomic<uint64_t> g_tw2_cp_reset_ns{0}, g_tw2_cp_begin_ns{0},
        g_tw2_cp_end_ns{0};
    std::atomic<uint64_t> g_tw2_cp_reset_max{0}, g_tw2_cp_begin_max{0},
        g_tw2_cp_end_max{0};
    inline uint64_t Tw2CpNowNs() {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    }
    inline void Tw2CpNoteMax(std::atomic<uint64_t> &slot, uint64_t v) {
        uint64_t cur = slot.load(std::memory_order_relaxed);
        while (v > cur && !slot.compare_exchange_weak(
                              cur, v, std::memory_order_relaxed)) {
        }
    }
    void Tw2CpLogIfDue(uint64_t begins) {
        if (begins == 0 || (begins % 4096) != 0)
            return;
        const uint64_t ends = g_tw2_cp_ends.load(std::memory_order_relaxed);
        char line[384];
        std::snprintf(
            line, sizeof(line),
            "[cmdpool1019] mode=%s begins %llu ends %llu reset avg %.2f "
            "max %.1f us, begin avg %.2f max %.1f us, end avg %.2f max "
            "%.1f us (opt-in tw2-cmdpool-reset.txt, escape "
            "tw2-no-cmdpool-census.txt)",
            Tw2CmdPoolResetOn() ? "pool" : "buffer",
            (unsigned long long)begins, (unsigned long long)ends,
            double(g_tw2_cp_reset_ns.load(std::memory_order_relaxed)) /
                double(begins) / 1000.0,
            double(g_tw2_cp_reset_max.load(std::memory_order_relaxed)) / 1000.0,
            double(g_tw2_cp_begin_ns.load(std::memory_order_relaxed)) /
                double(begins) / 1000.0,
            double(g_tw2_cp_begin_max.load(std::memory_order_relaxed)) / 1000.0,
            ends ? double(g_tw2_cp_end_ns.load(std::memory_order_relaxed)) /
                       double(ends) / 1000.0
                 : 0.0,
            double(g_tw2_cp_end_max.load(std::memory_order_relaxed)) / 1000.0);
        TW2_PortLog(line);
    }
    }  // namespace

    // VulkanCommandList

    VulkanCommandList::VulkanCommandList(VulkanCommandQueue *queue) {
        assert(queue != nullptr);

        this->queue = queue;

        VkCommandPoolCreateInfo poolInfo = {};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.flags = Tw2CmdPoolResetOn()
                             ? VK_COMMAND_POOL_CREATE_TRANSIENT_BIT
                             : VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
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
        Tw2StateCacheFlush(this);  // work1023b: un-ended recording still counts
        Tw2DrawCountFlush(this);   // work1024b: likewise
        Tw2DeferForgetList(this);  // work792: no dangling stash owner/bound key
        if (tlPool != VK_NULL_HANDLE) {  // work1001 timeline pool
            if (tlPending)
                tw2_timeline::OnGpuSkip(false);
            vkDestroyQueryPool(queue->device->vk, tlPool, nullptr);
        }
        if (vk != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(queue->device->vk, commandPool, 1, &vk);
        }

        if (commandPool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(queue->device->vk, commandPool, nullptr);
        }
    }


    // work738 pass-merging (DORMANT, opt-in tw2-pass-merge-defer.txt,
    // escape tw2-no-pass-merge-defer.txt wins; restart to toggle).
    // Gate: build/ride ONLY if pass-census733 prices redundant+dead
    // >=60 MB/swap or >=8 full-size pairs/swap over >=2 gameplay
    // windows. Below that this stays unmerged dead code by design.
    // Mechanism: a texture-barrier batch that touches none of the
    // active pass's attachments (the [pass-break] subclass, 4.3/swap
    // in 694) currently ends the pass: STORE every attachment, LOAD
    // them again at the next draw. Vulkan forbids recording the
    // layout transition inside the pass (oldLayout must equal
    // newLayout in a render pass instance), so the batch is stashed
    // and the pass stays open. The stash is recorded verbatim, in
    // order, at the first moment it could be observed: a draw whose
    // bound descriptor sets contain a stashed texture, any
    // dispatch/copy/resolve/clear/target-switch/end, or a barrier
    // batch that is not itself stashable or overlaps the stash.
    // Draws that sample none of the stashed textures record inside
    // the still-open pass -- that is the eliminated STORE+LOAD pair.
    // Descriptor contents are tracked per index (setTexture /
    // setDescriptors) only while opted in; stale entries can only
    // cause an early flush, never a missed one. One stash per
    // recording thread; a different owner flushes first.
    namespace {
    bool Tw2PassMergeDeferOn() {
        static const bool on = TW2_FlagFilePresent != nullptr &&
            TW2_FlagFilePresent("tw2-pass-merge-defer.txt") &&
            !TW2_FlagFilePresent("tw2-no-pass-merge-defer.txt");
        return on;
    }
    std::atomic<uint64_t> g_tw2_defer_stashed{0};
    std::atomic<uint64_t> g_tw2_defer_flush_sample{0};
    std::atomic<uint64_t> g_tw2_defer_flush_other{0};
    std::atomic<uint64_t> g_tw2_defer_survived_draws{0};
    std::atomic<uint64_t> g_tw2_defer_avoided_bytes{0};
    struct Tw2DeferStash {
        VulkanCommandList *owner = nullptr;
        RenderBarrierStages stages = 0;
        std::vector<RenderTextureBarrier> barriers;
        uint64_t survivedDraws = 0;
        uint64_t fbBytes = 0;
    };
    thread_local Tw2DeferStash g_tw2_defer;
    thread_local bool g_tw2_defer_flushing = false;  // re-stash guard
    // work792: set-texture tracking lives with the forward declarations
    // above (global, mutex-guarded); bound sets stay per recording thread.
    thread_local std::unordered_map<const VulkanCommandList *,
        std::unordered_map<uint32_t, const VulkanDescriptorSet *>> g_tw2_defer_bound_sets;
    void Tw2DeferNote() {
        const uint64_t n = g_tw2_defer_stashed.load(std::memory_order_relaxed);
        if (n <= 2 || (n % 8192) == 0) {
            char line[256];
            std::snprintf(line, sizeof(line),
                "[pass-merge-defer] stashed %llu flush-sample %llu flush-other %llu "
                "survived-draws %llu (~%llu MB STORE+LOAD avoided, pre-UBWC)",
                (unsigned long long)n,
                (unsigned long long)g_tw2_defer_flush_sample.load(std::memory_order_relaxed),
                (unsigned long long)g_tw2_defer_flush_other.load(std::memory_order_relaxed),
                (unsigned long long)g_tw2_defer_survived_draws.load(std::memory_order_relaxed),
                (unsigned long long)(g_tw2_defer_avoided_bytes.load(std::memory_order_relaxed) >> 20));
            TW2_PortLog(line);
        }
    }
    // Record the stash now, in guest order. Clears first so the
    // barriers() call below cannot re-stash or recurse.
    void Tw2DeferFlush(bool sampled) {
        if (g_tw2_defer.owner == nullptr || g_tw2_defer.barriers.empty())
            return;
        Tw2DeferStash stash = std::move(g_tw2_defer);
        g_tw2_defer = Tw2DeferStash{};
        if (sampled)
            g_tw2_defer_flush_sample.fetch_add(1, std::memory_order_relaxed);
        else
            g_tw2_defer_flush_other.fetch_add(1, std::memory_order_relaxed);
        if (stash.survivedDraws != 0)
            // work1009c: fbBytes is one-way attachment bytes; the
            // eliminated pair is STORE+LOAD, so count both directions
            // (the old line undercounted its own label by 2x).
            g_tw2_defer_avoided_bytes.fetch_add(2 * stash.fbBytes,
                                                std::memory_order_relaxed);
        g_tw2_defer_flushing = true;
        stash.owner->barriers(stash.stages, nullptr, 0,
                              stash.barriers.data(), uint32_t(stash.barriers.size()));
        g_tw2_defer_flushing = false;
        Tw2DeferNote();
    }
    // work792: flush whichever list owns the stash, not only `list`.
    // Interleaved recording of two lists on this thread otherwise left
    // list A's barriers deferred past list B's draws/copies/end, which
    // could sample a stashed texture in its pre-barrier layout; the
    // header comment always promised "a different owner flushes
    // first". Recording the flush into A from here is safe: same
    // thread, and A cannot have ended (end() flushes) or be recording
    // concurrently on this thread.
    void Tw2DeferFlushIfOwner(VulkanCommandList *list) {
        (void)list;
        if (g_tw2_defer.owner != nullptr)
            Tw2DeferFlush(false);
    }
    void Tw2DeferForgetList(VulkanCommandList *list) {
        g_tw2_defer_bound_sets.erase(list);
        if (g_tw2_defer.owner == list)
            g_tw2_defer = Tw2DeferStash{};  // abandoned recording: drop, never record into a dying list
    }
    // Before a draw: flush only if a bound graphics set samples a
    // stashed texture; otherwise the draw survives inside the pass.
    void Tw2DeferBeforeDraw(VulkanCommandList *list) {
        if (g_tw2_defer.barriers.empty())
            return;
        if (g_tw2_defer.owner != list) {  // work792: interleaved list, see above
            Tw2DeferFlush(false);
            return;
        }
        bool sampled = false;
        {
            std::lock_guard<std::mutex> lock(g_tw2_defer_track_mutex);
            const auto bound = g_tw2_defer_bound_sets.find(list);
            if (bound != g_tw2_defer_bound_sets.end()) {
                for (const RenderTextureBarrier &b : g_tw2_defer.barriers) {
                    const auto *texture =
                        static_cast<const VulkanTexture *>(b.texture);
                    for (const auto &setEntry : bound->second) {
                        const auto textures =
                            g_tw2_defer_set_textures.find(setEntry.second);
                        if (textures != g_tw2_defer_set_textures.end() &&
                            textures->second.refs.count(texture) != 0) {
                            sampled = true;
                            break;
                        }
                    }
                    if (sampled)
                        break;
                }
            }
        }
        if (sampled) {
            Tw2DeferFlush(true);
            return;
        }
        g_tw2_defer.survivedDraws++;
        g_tw2_defer_survived_draws.fetch_add(1, std::memory_order_relaxed);
    }
    }  // namespace

    // work864: record a graphics bound set for Tw2DeferBeforeDraw.
    // The dynamic-offset bind paths (batch in this file, singular in
    // plume_vulkan_tw2de_ext.cpp) bypassed setDescriptorSet, so the
    // bound-set map kept a stale entry: a later draw could sample a
    // stashed texture bound through a dynamic path without flushing
    // (pre-barrier layout), and stale texture sets caused false
    // flushes. Track every graphics bind, whatever the path.
    void Tw2DeferNoteBoundGraphicsSet(VulkanCommandList *list, uint32_t setIndex,
                                      const VulkanDescriptorSet *set) {
        if (Tw2PassMergeDeferOn())
            g_tw2_defer_bound_sets[list][setIndex] = set;
    }

    // work1023b: definition for the long-declared header method;
    // command-buffer reset drops every bound/dynamic state, so
    // the cache must not survive begin().
    void VulkanCommandList::resetStateCache() {
        boundGraphicsPipeline = VK_NULL_HANDLE;
        boundComputePipeline = VK_NULL_HANDLE;
        boundIndexBuffer = VK_NULL_HANDLE;
        boundIndexOffset = 0;
        boundIndexType = VK_INDEX_TYPE_MAX_ENUM;
        indexBufferBound = false;
        for (uint32_t i = 0; i < MaxCachedVertexBuffers; i++) {
            boundVertexBuffers[i] = VK_NULL_HANDLE;
            boundVertexOffsets[i] = 0;
        }
        boundVertexBufferMask = 0;
        boundViewport = VkViewport{};
        viewportBound = false;
        boundViewportCount = 0;
        boundScissor = VkRect2D{};
        scissorBound = false;
        boundScissorCount = 0;
        boundDepthBias[0] = boundDepthBias[1] = boundDepthBias[2] = 0.0f;
        depthBiasBound = false;
        // work1026b: reset drops descriptor/stencil bindings too.
        for (auto &perPoint : descBindCache)
            for (auto &entry : perPoint)
                entry = Tw2DescBindEntry{};
        descBindLayout[0] = descBindLayout[1] = VK_NULL_HANDLE;
        stencilReferenceBound = false;
    }

    // work1026b: see header. Returns true only for an exact repeat:
    // same bind point/index/set/layout/dynamic offsets and no
    // descriptor write since this list bound it. A layout change
    // clears the bind point first (disturbed bindings), so the
    // first bind under a new layout always records.
    bool VulkanCommandList::tw2DescBindCached(
        VkPipelineBindPoint bindPoint, const VulkanPipelineLayout *layout,
        const VulkanDescriptorSet *set, uint32_t setIndex,
        const uint32_t *dynamicOffsets, uint32_t dynamicCount,
        bool countSkip) {
        if (Tw2DescBindCacheOff() || layout == nullptr || set == nullptr ||
            setIndex >= 8 || dynamicCount > 4 ||
            (dynamicCount != 0 && dynamicOffsets == nullptr) ||
            (bindPoint != VK_PIPELINE_BIND_POINT_GRAPHICS &&
             bindPoint != VK_PIPELINE_BIND_POINT_COMPUTE))
            return false;
        const uint32_t point =
            bindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0 : 1;
        if (descBindLayout[point] != layout->vk) {
            for (auto &entry : descBindCache[point])
                entry = Tw2DescBindEntry{};
            descBindLayout[point] = layout->vk;
            return false;
        }
        const Tw2DescBindEntry &entry = descBindCache[point][setIndex];
        if (!entry.valid || entry.set != set || entry.vk != set->vk ||
            entry.layout != layout->vk ||
            entry.dynamicCount != dynamicCount ||
            entry.writeGen !=
                set->tw2WriteGen.load(std::memory_order_relaxed))
            return false;
        for (uint32_t i = 0; i < dynamicCount; i++)
            if (entry.dynamicOffsets[i] != dynamicOffsets[i])
                return false;
        if (countSkip)
            descBindSkips++;
        return true;
    }

    void VulkanCommandList::tw2DescBindNote(
        VkPipelineBindPoint bindPoint, const VulkanPipelineLayout *layout,
        const VulkanDescriptorSet *set, uint32_t setIndex,
        const uint32_t *dynamicOffsets, uint32_t dynamicCount) {
        descBindEmits++;
        if (layout == nullptr || set == nullptr || setIndex >= 8 ||
            dynamicCount > 4 ||
            (dynamicCount != 0 && dynamicOffsets == nullptr) ||
            (bindPoint != VK_PIPELINE_BIND_POINT_GRAPHICS &&
             bindPoint != VK_PIPELINE_BIND_POINT_COMPUTE))
            return;
        const uint32_t point =
            bindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0 : 1;
        if (descBindLayout[point] != layout->vk) {
            for (auto &entry : descBindCache[point])
                entry = Tw2DescBindEntry{};
            descBindLayout[point] = layout->vk;
        }
        Tw2DescBindEntry &entry = descBindCache[point][setIndex];
        entry.set = set;
        entry.vk = set->vk;
        entry.layout = layout->vk;
        entry.writeGen =
            set->tw2WriteGen.load(std::memory_order_relaxed);
        entry.dynamicCount = dynamicCount;
        for (uint32_t i = 0; i < dynamicCount; i++)
            entry.dynamicOffsets[i] = dynamicOffsets[i];
        entry.valid = true;
    }

    void VulkanCommandList::begin() {
        Tw2StateCacheFlush(this);  // work1023b: discarded recording counts
        Tw2DrawCountFlush(this);   // work1024b: likewise
        resetStateCache();         // work1023b: reset drops bound state
        // work1001: read the previous submission's GPU timestamps
        // before this reset discards them (read-late, no WAIT).
        Tw2TimelineProbe(this);
        Tw2TimelineReadLate(this);
        tlRecording = false;
        Tw2DeferFlushIfOwner(this);  // work738: never carry a stash across lists
        pendingClearMask = 0;  // reset discards recorded work, pending clears included
        pendingDepthClearAspects = 0;  // work861
        pendingNoneMask = 0;   // work689: likewise
        census775BoundValid = false;  // work775 census: bind state resets with the buffer
        census774Active = false;  // work774: discarded recording, unclassified
        census774BoundValid = false;
        census768PassDepthStencil = false;  // work768 census
        census768StencilClearPending = false;
        census768BoundStencil = false;
        tw2LrzBoundDir = 0;  // work792: bind state resets with the buffer
        tw2LrzBoundWrite = false;
        tw2LrzPassDir = 0;
        tw2LrzPassFlipped = false;
        tw2LrzPassDepthResume = false;  // work864
        pendingDiscardMask = 0;       // work733: likewise
        pendingStoreDiscardMask = 0;  // work733: likewise
        scissorValid = false;         // work733: no scissor set for any target yet
        activeRenderAreaTightened = false;
        clearOnlyFlush = false;
        const bool cp_census = Tw2CmdPoolCensusOn();
        const uint64_t cp_t0 = cp_census ? Tw2CpNowNs() : 0;
        if (Tw2CmdPoolResetOn())
            vkResetCommandPool(queue->device->vk, commandPool, 0);
        else
            vkResetCommandBuffer(vk, 0);
        const uint64_t cp_t1 = cp_census ? Tw2CpNowNs() : 0;

        VkCommandBufferBeginInfo beginInfo = {};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        VkResult res = vkBeginCommandBuffer(vk, &beginInfo);
        if (cp_census) {
            const uint64_t cp_t2 = Tw2CpNowNs();
            g_tw2_cp_reset_ns.fetch_add(cp_t1 - cp_t0,
                                        std::memory_order_relaxed);
            g_tw2_cp_begin_ns.fetch_add(cp_t2 - cp_t1,
                                        std::memory_order_relaxed);
            Tw2CpNoteMax(g_tw2_cp_reset_max, cp_t1 - cp_t0);
            Tw2CpNoteMax(g_tw2_cp_begin_max, cp_t2 - cp_t1);
            Tw2CpLogIfDue(g_tw2_cp_begins.fetch_add(
                              1, std::memory_order_relaxed) + 1);
        }
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkBeginCommandBuffer failed with error code 0x%X.\n", res);
            return;
        }
        // work1001: outside any render pass, first commands recorded.
        if (tlState == 1) {
            vkCmdResetQueryPool(vk, tlPool, 0, 2);
            vkCmdWriteTimestamp(vk, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, tlPool, 0);
            tlRecording = true;
        }
    }

    void VulkanCommandList::end() {
        Tw2StateCacheFlush(this);  // work1023b
        Tw2DrawCountFlush(this);   // work1024b: before submit readers
        Tw2DeferFlushIfOwner(this);  // work738
        endActiveRenderPass();
        // work1001: BOTTOM stamp after the last pass has ended.
        if (tlRecording) {
            vkCmdWriteTimestamp(vk, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, tlPool, 1);
            tlRecording = false;
        }

        const bool cp_census = Tw2CmdPoolCensusOn();
        const uint64_t cp_t0 = cp_census ? Tw2CpNowNs() : 0;
        VkResult res = vkEndCommandBuffer(vk);
        if (cp_census) {
            const uint64_t cp_dt = Tw2CpNowNs() - cp_t0;
            g_tw2_cp_end_ns.fetch_add(cp_dt, std::memory_order_relaxed);
            Tw2CpNoteMax(g_tw2_cp_end_max, cp_dt);
            g_tw2_cp_ends.fetch_add(1, std::memory_order_relaxed);
        }
        if (res != VK_SUCCESS) {
            fprintf(stderr, "vkEndCommandBuffer failed with error code 0x%X.\n", res);
            return;
        }

        targetFramebuffer = nullptr;
        scissorValid = false;  // work733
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
        // work1022b: a buffer batch is not automatically real; see
        // Tw2BufbarRrDropOn. Decided after the prev-access capture
        // and touchesTarget below, before anyReal is consumed.
        bool anyReal = bufferBarriersCount != 0;
        bool bufbarRrDrop = false;
        // work860: previous declared access per buffer entry, captured
        // before the bufbar census below overwrites barrierAccess.
        // A repeated buffer in one batch chains off the earlier
        // entry's declaration, exactly as the census classifies it.
        // Local, not thread_local: the deferred-barrier flush below
        // re-enters barriers() on this thread and would clobber it.
        // work1022b: stack arrays for the common small batch (the
        // two vectors allocated on every buffer-barrier batch,
        // work1018b); heap only past 16 entries, same values.
        uint32_t bufferPrevAccessStack[16];
        char bufferPrevValidStack[16];
        std::vector<uint32_t> bufferPrevAccessHeap;
        std::vector<char> bufferPrevValidHeap;
        uint32_t *bufferPrevAccess = bufferPrevAccessStack;
        char *bufferPrevValid = bufferPrevValidStack;
        if (bufferBarriersCount > 16) {
            bufferPrevAccessHeap.resize(bufferBarriersCount);
            bufferPrevValidHeap.resize(bufferBarriersCount);
            bufferPrevAccess = bufferPrevAccessHeap.data();
            bufferPrevValid = bufferPrevValidHeap.data();
        }
        for (uint32_t i = 0; i < bufferBarriersCount; i++) {
            uint32_t prev = 0;
            bool valid = false;
            for (uint32_t j = 0; j < i; j++) {
                if (bufferBarriers[j].buffer == bufferBarriers[i].buffer) {
                    prev = bufferBarriers[j].accessBits;
                    valid = true;
                }
            }
            if (!valid) {
                const VulkanBuffer *buffer =
                    static_cast<const VulkanBuffer *>(bufferBarriers[i].buffer);
                prev = buffer->barrierAccess;
                valid = buffer->barrierAccessValid;
            }
            bufferPrevAccess[i] = prev;
            bufferPrevValid[i] = valid ? 1 : 0;
        }
        bool touchesTarget = false;
        for (uint32_t i = 0; i < textureBarriersCount; i++) {
            const VulkanTexture *texture = static_cast<const VulkanTexture *>(textureBarriers[i].texture);
            if (!droppable(texture, textureBarriers[i].layout))
                anyReal = true;
            if (targetFramebuffer != nullptr && targetFramebuffer->contains(texture))
                touchesTarget = true;
        }
// work771 census (log-only, see [bufbar771] above): classify
        // the declared buffer transitions before anyReal/pass handling
        // consumes the batch. Updates only the dead barrierAccess.
        if (bufferBarriersCount != 0 && !Tw2BufbarCensusOff()) {
            Tw2BufbarBatch census;
            census.entries = bufferBarriersCount;
            census.buffer_only = textureBarriersCount == 0;
            census.stages_none = stages == RenderBarrierStage::NONE;
            bool textures_droppable = true;
            for (uint32_t i = 0; i < textureBarriersCount; i++) {
                const VulkanTexture *texture =
                    static_cast<const VulkanTexture *>(textureBarriers[i].texture);
                if (!droppable(texture, textureBarriers[i].layout))
                    textures_droppable = false;
            }
            for (uint32_t i = 0; i < bufferBarriersCount; i++) {
                VulkanBuffer *buffer =
                    static_cast<VulkanBuffer *>(bufferBarriers[i].buffer);
                const uint32_t prev = buffer->barrierAccessValid ? buffer->barrierAccess : 0;  // work792: first declaration is unknown, not READ|WRITE
                const uint32_t next = bufferBarriers[i].accessBits;
                switch (Tw2BufbarClass(prev, next)) {
                case 1: census.rr++; census.rr_bytes += buffer->desc.size; break;
                case 2: census.wr++; break;
                case 3: census.rw++; break;
                case 4: census.ww++; break;
                default: census.other++; break;
                }
                if (prev == RenderBufferAccess::READ)
                    census.src_over++;
                if (next == RenderBufferAccess::READ)
                    census.dst_over++;
                census.bytes += buffer->desc.size;
                for (uint32_t j = 0; j < i; j++)
                    if (bufferBarriers[j].buffer == bufferBarriers[i].buffer) {
                        census.dup++;  // work792: duplicate entries, not pairs
                        break;
                    }
                buffer->barrierAccess = next;
                buffer->barrierAccessValid = true;
            }
            census.all_rr = census.rr == bufferBarriersCount;
            census.empty_candidate = census.all_rr && textures_droppable;
            census.pass_break =
                census.empty_candidate && activeRenderPass != VK_NULL_HANDLE;
            if (census.pass_break)
                census.pass_break_bytes =
                    Tw2FramebufferAttachmentBytes(targetFramebuffer);
            census.clear_flush = census.empty_candidate &&
                                 activeRenderPass == VK_NULL_HANDLE &&
                                 pendingClearMask != 0 && touchesTarget;
            Tw2BufbarNote(census);
        }
        // work733: a barrier to a read layout (or PRESENT) reads the
        // contents as defined, so a recorded discard intent for that
        // texture is stale and must not turn a later attachment load
        // into DONT_CARE over defined content (e.g. a resolve
        // destination hardware-resolved, sampled, then drawn into
        // partially). Barriers to write layouts define nothing and
        // keep the intent: the attachment pass is its consumer.
        for (uint32_t i = 0; i < textureBarriersCount; i++) {
            VulkanTexture *texture = static_cast<VulkanTexture *>(textureBarriers[i].texture);
            if (texture != nullptr &&
                (Tw2LayoutReadOnly(textureBarriers[i].layout) ||
                 textureBarriers[i].layout == RenderTextureLayout::PRESENT))
                texture->discardPending = false;
        }
        if (anyReal && bufferBarriersCount != 0 && merge &&
            !Tw2LeanBarrierOptOut() && Tw2BufbarRrDropOn()) {
            // Every texture entry must already be droppable and
            // every buffer entry strict read->read (above); a
            // duplicate buffer entry chains off the earlier
            // entry's READ, with the same stage coverage.
            bufbarRrDrop = true;
            for (uint32_t i = 0; i < textureBarriersCount && bufbarRrDrop; i++) {
                const VulkanTexture *texture =
                    static_cast<const VulkanTexture *>(textureBarriers[i].texture);
                bufbarRrDrop = droppable(texture, textureBarriers[i].layout);
            }
            for (uint32_t i = 0; i < bufferBarriersCount && bufbarRrDrop; i++) {
                const VulkanBuffer *buffer =
                    static_cast<const VulkanBuffer *>(bufferBarriers[i].buffer);
                bufbarRrDrop = Tw2BufbarRrEntryDroppable(
                    bufferPrevAccess[i], bufferPrevValid[i] != 0,
                    bufferBarriers[i].accessBits, buffer->barrierStages,
                    stages);
            }
            if (bufbarRrDrop)
                anyReal = false;
        }
        if (!anyReal) {
            if (bufbarRrDrop) {
                // Bookkeeping exactly as the emission path would
                // leave it, minus the recorded barrier and the
                // pass break / clear flush it forced.
                for (uint32_t i = 0; i < bufferBarriersCount; i++) {
                    VulkanBuffer *buffer =
                        static_cast<VulkanBuffer *>(bufferBarriers[i].buffer);
                    buffer->barrierAccess = bufferBarriers[i].accessBits;
                    buffer->barrierAccessValid = true;
                    buffer->barrierStages = stages;
                }
                Tw2BufbarRrDropNote(
                    activeRenderPass != VK_NULL_HANDLE,
                    activeRenderPass != VK_NULL_HANDLE &&
                            targetFramebuffer != nullptr
                        ? Tw2FramebufferAttachmentBytes(targetFramebuffer)
                        : 0);
            }
            for (uint32_t i = 0; i < textureBarriersCount; i++) {
                VulkanTexture *texture = static_cast<VulkanTexture *>(textureBarriers[i].texture);
                texture->textureLayout = textureBarriers[i].layout;
                texture->barrierStages = stages;
            }
            // work1025b: one fetch_add for the batch (was per texture);
            // still before Tw2PassMergeNote reads the total.
            if (textureBarriersCount != 0)
                g_tw2_merge_read_read.fetch_add(textureBarriersCount,
                                                std::memory_order_relaxed);
            Tw2PassMergeNote(0);
            // work1025b: one census lock for the whole batch.
            Tw2PassCensusBarrierBatchTextures(textureBarriers,
                                              textureBarriersCount);
            return;
        }
        // work738: stash a disjoint texture-barrier batch instead of
        // breaking the pass (opt-in; see Tw2DeferStash above). A
        // pending stash flushes first unless this batch can coalesce
        // into it (disjoint from target and from the stash itself).
        if (Tw2PassMergeDeferOn() && !g_tw2_defer_flushing &&
            activeRenderPass != VK_NULL_HANDLE &&
            !touchesTarget && bufferBarriersCount == 0 &&
            targetFramebuffer != nullptr && anyReal) {
            bool overlaps = false;
            for (uint32_t i = 0; i < textureBarriersCount && !overlaps; i++)
                for (const RenderTextureBarrier &b : g_tw2_defer.barriers)
                    overlaps |= b.texture == textureBarriers[i].texture;
            if (!overlaps && (g_tw2_defer.owner == nullptr || g_tw2_defer.owner == this)) {
                if (g_tw2_defer.owner == nullptr) {
                    g_tw2_defer.owner = this;
                    g_tw2_defer.fbBytes = Tw2FramebufferAttachmentBytes(targetFramebuffer);
                }
                g_tw2_defer.stages |= stages;
                uint32_t droppableCount1025 = 0;  // work1025b batching
                for (uint32_t i = 0; i < textureBarriersCount; i++) {
                    VulkanTexture *texture =
                        static_cast<VulkanTexture *>(textureBarriers[i].texture);
                    if (droppable(texture, textureBarriers[i].layout)) {
                        // work792: read->read, same Vulkan layout: no GPU
                        // op is owed, so apply the bookkeeping now like
                        // the !anyReal path above. Dropping it left
                        // textureLayout/barrierStages stale, and the
                        // next barrier's srcStageMask is built from
                        // barrierStages.
                        texture->textureLayout = textureBarriers[i].layout;
                        texture->barrierStages = stages;
                        droppableCount1025++;
                    } else {
                        g_tw2_defer.barriers.push_back(textureBarriers[i]);
                    }
                }
                if (droppableCount1025 != 0)
                    g_tw2_merge_read_read.fetch_add(
                        droppableCount1025, std::memory_order_relaxed);
                g_tw2_defer_stashed.fetch_add(1, std::memory_order_relaxed);
                Tw2DeferNote();
                return;
            }
        }
        Tw2DeferFlushIfOwner(this);  // work738: non-stashable batch observes order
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
        if (merge && (pendingClearMask | pendingNoneMask | pendingDiscardMask |
                      pendingStoreDiscardMask) != 0 &&
            activeRenderPass == VK_NULL_HANDLE &&
            targetFramebuffer != nullptr && !touchesTarget) {
            g_tw2_merge_clear_survived.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
        } else {
            endActiveRenderPass();
        }
        g_tw2_barrier_calls.fetch_add(1, std::memory_order_relaxed);  // mandate1231d [gpu-passes]
        // work1025b: one census lock for the whole batch.
        Tw2PassCensusBarrierBatchTextures(textureBarriers,
                                          textureBarriersCount);

        const bool geometryEnabled = queue->device->capabilities.geometryShader;
        const bool rtEnabled = queue->device->capabilities.raytracing;
        // tw2de lean barriers (F43): BOTTOM_OF_PIPE leaves the dst mask
        // when the declared stages name the next use; PRESENT targets
        // and undeclared stages keep the old maximal mask exactly.
        const bool leanOptOut = Tw2LeanBarrierOptOut();
        bool anyPresent = false;
        for (uint32_t i = 0; i < textureBarriersCount; i++)
            anyPresent |= textureBarriers[i].layout == RenderTextureLayout::PRESENT;
        for (uint32_t i = 0; i < textureBarriersCount; i++)
            if (textureBarriers[i].layout == RenderTextureLayout::GENERAL)
                census771::NoteCreate(7);
        const VkPipelineStageFlags declaredDstStages = toStageFlags(stages, geometryEnabled, rtEnabled);
        const bool dropDstBottom = tw2_lean_barrier::DropDstBottom(declaredDstStages != 0, anyPresent, leanOptOut);
        VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkPipelineStageFlags dstStageMask = (dropDstBottom ? 0 : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT) | declaredDstStages;
        bool narrowedAccess = false;
        // work1023b: the header's per-list scratch vectors (the
        // thread_local pair cost a TLS lookup per access and was
        // shared by interleaved lists on one thread). Re-entry is
        // safe: the deferred-barrier flush above completes before
        // these are touched, and no path below re-enters barriers()
        // on this list.
        std::vector<VkBufferMemoryBarrier> &bufferMemoryBarriers =
            scratchBufferBarriers;
        std::vector<VkImageMemoryBarrier> &imageMemoryBarriers =
            scratchImageBarriers;
        bufferMemoryBarriers.clear();
        imageMemoryBarriers.clear();

        for (uint32_t i = 0; i < bufferBarriersCount; i++) {
            const RenderBufferBarrier &bufferBarrier = bufferBarriers[i];
            VulkanBuffer *interfaceBuffer = static_cast<VulkanBuffer *>(bufferBarrier.buffer);
            VkBufferMemoryBarrier bufferMemoryBarrier = {};
            bufferMemoryBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            // work860: honour the declared access (was maximal on
            // both sides, the old TODO); the lean opt-out restores
            // the maximal masks exactly. barrierAccess is updated
            // here so the next batch's src side is known even when
            // the bufbar census escape is set.
            if (leanOptOut) {
                bufferMemoryBarrier.srcAccessMask =
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                bufferMemoryBarrier.dstAccessMask =
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            } else {
                bufferMemoryBarrier.srcAccessMask = Tw2DeclaredBufferAccess(
                    bufferPrevAccess[i], bufferPrevValid[i] != 0);
                bufferMemoryBarrier.dstAccessMask = Tw2DeclaredBufferAccess(
                    bufferBarrier.accessBits, true);
                narrowedAccess |=
                    bufferMemoryBarrier.srcAccessMask !=
                        (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT) ||
                    bufferMemoryBarrier.dstAccessMask !=
                        (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
                interfaceBuffer->barrierAccess = bufferBarrier.accessBits;
                interfaceBuffer->barrierAccessValid = true;
            }
            bufferMemoryBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bufferMemoryBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bufferMemoryBarrier.buffer = interfaceBuffer->vk;
            bufferMemoryBarrier.offset = 0;
            bufferMemoryBarrier.size = interfaceBuffer->desc.size;
            bufferMemoryBarriers.emplace_back(bufferMemoryBarrier);
            srcStageMask |= toStageFlags(interfaceBuffer->barrierStages, geometryEnabled, rtEnabled);
            interfaceBuffer->barrierStages = stages;
        }

        uint32_t droppableCount1025 = 0;  // work1025b batching
        for (uint32_t i = 0; i < textureBarriersCount; i++) {
            const RenderTextureBarrier &textureBarrier = textureBarriers[i];
            VulkanTexture *interfaceTexture = static_cast<VulkanTexture *>(textureBarrier.texture);
            if (droppable(interfaceTexture, textureBarrier.layout)) {
                // mandate1231e: read->read, same Vulkan layout (above).
                interfaceTexture->textureLayout = textureBarrier.layout;
                interfaceTexture->barrierStages = stages;
                droppableCount1025++;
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
            // work860: exact layout access where provable (see
            // Tw2ExactLayoutAccess); lean opt-out keeps the masks
            // above exactly.
            if (!leanOptOut) {
                VkAccessFlags exact = 0;
                if (Tw2ExactLayoutAccess(interfaceTexture->textureLayout,
                                         true, exact)) {
                    narrowedAccess |= exact != imageMemoryBarrier.srcAccessMask;
                    imageMemoryBarrier.srcAccessMask = exact;
                }
                if (Tw2ExactLayoutAccess(textureBarrier.layout, false,
                                         exact)) {
                    narrowedAccess |= exact != imageMemoryBarrier.dstAccessMask;
                    imageMemoryBarrier.dstAccessMask = exact;
                }
            }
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
        // work1025b: one fetch_add for the batch (was per droppable
        // texture); before the empty-barriers early return below.
        if (droppableCount1025 != 0)
            g_tw2_merge_read_read.fetch_add(droppableCount1025,
                                            std::memory_order_relaxed);

        if (bufferMemoryBarriers.empty() && imageMemoryBarriers.empty()) {
            return;
        }

        Tw2LeanBarrierNote(narrowedAccess, dropDstBottom);
        vkCmdPipelineBarrier(vk, srcStageMask, dstStageMask, 0, 0, nullptr, uint32_t(bufferMemoryBarriers.size()), bufferMemoryBarriers.data(), uint32_t(imageMemoryBarriers.size()), imageMemoryBarriers.data());
    }

    void VulkanCommandList::dispatch(uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ) {
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
        endActiveRenderPass();  // tw2de clear-load: flush pending clear in recorded order (also ends any pass, as Vulkan requires)
        assert(activeComputePipelineLayout != nullptr);

        vkCmdDispatch(vk, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
    }

    void VulkanCommandList::traceRays(uint32_t width, uint32_t height, uint32_t depth, RenderBufferReference shaderBindingTable, const RenderShaderBindingGroupsInfo &shaderBindingGroupsInfo) {
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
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
            dcVkDraws++;  // work1024b
            dcVkEmpty++;
            g_tw2_merge_empty_draw.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(0);
            return;
        }
        Tw2DeferBeforeDraw(this);  // work738
        checkActiveRenderPass();
        // work744 LRZ census (log-only).
        if (!Tw2LrzCensusOff()) {
            dcLrzDraws++;  // work1024b: plain, flushed at pass end
            if (tw2LrzBoundDir == 1)
                dcLrzLess++;
            else if (tw2LrzBoundDir == 2)
                dcLrzGreater++;
            else
                dcLrzNeutral++;
            if (tw2LrzBoundWrite)
                dcLrzWrite++;
            if (tw2LrzPassDepthResume)
                dcLrzResume++;
            if (tw2LrzBoundDir != 0) {
                if (tw2LrzPassDir == 0)
                    tw2LrzPassDir = tw2LrzBoundDir;
                else if (tw2LrzPassDir != tw2LrzBoundDir) {
                    // work792: count every direction change, not only
                    // the first (flips duplicated flipped-passes before).
                    tw2LrzPassFlipped = true;
                    tw2LrzPassDir = tw2LrzBoundDir;
                    dcLrzFlips++;  // work1024b
                }
            }
            if (tw2LrzPassFlipped)
                dcLrzAfterFlip++;  // work1024b
        }
        if (census768PassDepthStencil) {
            census768PassDraws++;
            if (census768BoundStencil)
                census768PassStencilDraws++;
        }
        if (vertexCountPerInstance != 0 && instanceCount != 0)
            Census774Draw(this);  // work774 census, log-only
        if (census775BoundValid && vertexCountPerInstance != 0 && instanceCount != 0)
            Census775Draw(census775BoundFlags, uint64_t(vertexCountPerInstance) * instanceCount);

        dcVkDraws++;  // work1024b
        dcVkVertices += uint64_t(vertexCountPerInstance) * instanceCount;
        if (vertexCountPerInstance == 0 || instanceCount == 0)
            dcVkEmpty++;
        vkCmdDraw(vk, vertexCountPerInstance, instanceCount, startVertexLocation, startInstanceLocation);
    }
    
    void VulkanCommandList::drawIndexedInstanced(uint32_t indexCountPerInstance, uint32_t instanceCount, uint32_t startIndexLocation, int32_t baseVertexLocation, uint32_t startInstanceLocation) {
        assert(activeGraphicsPipelineLayout != nullptr);
        if ((indexCountPerInstance == 0 || instanceCount == 0) && !Tw2PassMergeOptOut()) {
            dcVkIndexed++;  // work1024b
            dcVkIndexedEmpty++;
            g_tw2_merge_empty_draw.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(0);
            return;
        }
        Tw2DeferBeforeDraw(this);  // work738
        checkActiveRenderPass();
        // work744 LRZ census (log-only).
        if (!Tw2LrzCensusOff()) {
            dcLrzDraws++;  // work1024b: plain, flushed at pass end
            if (tw2LrzBoundDir == 1)
                dcLrzLess++;
            else if (tw2LrzBoundDir == 2)
                dcLrzGreater++;
            else
                dcLrzNeutral++;
            if (tw2LrzBoundWrite)
                dcLrzWrite++;
            if (tw2LrzPassDepthResume)
                dcLrzResume++;
            if (tw2LrzBoundDir != 0) {
                if (tw2LrzPassDir == 0)
                    tw2LrzPassDir = tw2LrzBoundDir;
                else if (tw2LrzPassDir != tw2LrzBoundDir) {
                    // work792: count every direction change, not only
                    // the first (flips duplicated flipped-passes before).
                    tw2LrzPassFlipped = true;
                    tw2LrzPassDir = tw2LrzBoundDir;
                    dcLrzFlips++;  // work1024b
                }
            }
            if (tw2LrzPassFlipped)
                dcLrzAfterFlip++;  // work1024b
        }
        if (census768PassDepthStencil) {
            census768PassDraws++;
            if (census768BoundStencil)
                census768PassStencilDraws++;
        }
        if (indexCountPerInstance != 0 && instanceCount != 0)
            Census774Draw(this);  // work774 census, log-only
        if (census775BoundValid && indexCountPerInstance != 0 && instanceCount != 0)
            Census775Draw(census775BoundFlags, uint64_t(indexCountPerInstance) * instanceCount);

        dcVkIndexed++;  // work1024b
        dcVkIndices += uint64_t(indexCountPerInstance) * instanceCount;
        if (indexCountPerInstance == 0 || instanceCount == 0)
            dcVkIndexedEmpty++;
        vkCmdDrawIndexed(vk, indexCountPerInstance, instanceCount, startIndexLocation, baseVertexLocation, startInstanceLocation);
    }

    void VulkanCommandList::setPipeline(const RenderPipeline *pipeline) {
        assert(pipeline != nullptr);

        const VulkanPipeline *interfacePipeline = static_cast<const VulkanPipeline *>(pipeline);
        switch (interfacePipeline->type) {
        case VulkanPipeline::Type::Compute: {
            const VulkanComputePipeline *computePipeline = static_cast<const VulkanComputePipeline *>(interfacePipeline);
            census774BoundValid = false;  // work774 census
            census775BoundValid = false;  // work775 census
            census768BoundStencil = false;  // work792
            tw2LrzBoundDir = 0;
            tw2LrzBoundWrite = false;
            if (!Tw2StateCacheOff() &&
                boundComputePipeline == computePipeline->vk) {
                stateCacheSkips[0]++;  // work1023b
            } else {
                stateCacheEmits[0]++;
                vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_COMPUTE, computePipeline->vk);
                boundComputePipeline = computePipeline->vk;
            }
            break;
        }
        case VulkanPipeline::Type::Graphics: {
            const VulkanGraphicsPipeline *graphicsPipeline = static_cast<const VulkanGraphicsPipeline *>(interfacePipeline);
            census774BoundColorMask = graphicsPipeline->census774ColorWriteMask;  // work774 census
            census774BoundDepthAccess = graphicsPipeline->census774DepthAccess;
            census774BoundValid = true;
            census775BoundFlags = graphicsPipeline->census775Flags;  // work775 census
            census775BoundValid = true;
            census768BoundStencil = graphicsPipeline->stencilEnabled;
            tw2LrzBoundDir = graphicsPipeline->tw2DepthDir;
            tw2LrzBoundWrite = graphicsPipeline->tw2DepthWrite;
            if (!Tw2StateCacheOff() &&
                boundGraphicsPipeline == graphicsPipeline->vk) {
                stateCacheSkips[0]++;  // work1023b: state unchanged
            } else {
                stateCacheEmits[0]++;
                vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, graphicsPipeline->vk);
                boundGraphicsPipeline = graphicsPipeline->vk;
                // work1023b: a static-depth-bias pipeline's bind
                // clobbered the dynamic bias; viewport/scissor are
                // dynamic in every plume pipeline and persist.
                if (!graphicsPipeline->dynamicDepthBias)
                    depthBiasBound = false;
                stencilReferenceBound = false;  // work1026b: static ref clobbered
            }
            break;
        }
        case VulkanPipeline::Type::Raytracing: {
            const VulkanRaytracingPipeline *raytracingPipeline = static_cast<const VulkanRaytracingPipeline *>(interfacePipeline);
            census774BoundValid = false;  // work774 census
            census775BoundValid = false;  // work775 census
            census768BoundStencil = false;  // work792
            tw2LrzBoundDir = 0;
            tw2LrzBoundWrite = false;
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
        for (uint32_t i = 0; i < setCount; i++)  // work864: track bound sets (see helper)
            Tw2DeferNoteBoundGraphicsSet(this, firstSetIndex + i,
                static_cast<const VulkanDescriptorSet *>(descriptorSets[i]));
        // work1026b: skip the whole run only when every set in it is
        // an exact repeat (a partial run would need re-splitting;
        // the constant offsets usually change anyway). Probes do not
        // count; a fully cached run counts one skip per set.
        bool allCached = true;
        for (uint32_t i = 0; i < setCount && allCached; i++)
            allCached = tw2DescBindCached(
                VK_PIPELINE_BIND_POINT_GRAPHICS, activeGraphicsPipelineLayout,
                static_cast<const VulkanDescriptorSet *>(descriptorSets[i]),
                firstSetIndex + i, &dynamicOffsets[i], 1, false);
        if (allCached) {
            descBindSkips += setCount;
            return;
        }
        vkCmdBindDescriptorSets(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, activeGraphicsPipelineLayout->vk,
                                firstSetIndex, setCount, vkSets, setCount, dynamicOffsets);
        for (uint32_t i = 0; i < setCount; i++)
            tw2DescBindNote(
                VK_PIPELINE_BIND_POINT_GRAPHICS, activeGraphicsPipelineLayout,
                static_cast<const VulkanDescriptorSet *>(descriptorSets[i]),
                firstSetIndex + i, &dynamicOffsets[i], 1);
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
            const VkBuffer handle = (interfaceBuffer != nullptr) ? interfaceBuffer->vk : VK_NULL_HANDLE;
            const VkIndexType type = toIndexType(view->format);
            if (!Tw2StateCacheOff() && indexBufferBound &&
                boundIndexBuffer == handle &&
                boundIndexOffset == view->buffer.offset &&
                boundIndexType == type) {
                stateCacheSkips[1]++;  // work1023b
                return;
            }
            stateCacheEmits[1]++;
            vkCmdBindIndexBuffer(vk, handle, view->buffer.offset, type);
            boundIndexBuffer = handle;
            boundIndexOffset = view->buffer.offset;
            boundIndexType = type;
            indexBufferBound = true;
        }
    }

    void VulkanCommandList::setVertexBuffers(uint32_t startSlot, const RenderVertexBufferView *views, uint32_t viewCount, const RenderInputSlot *inputSlots) {
        if ((views != nullptr) && (viewCount > 0)) {
            // Input slots aren't actually used by Vulkan as the stride is baked into the pipeline, but we validate it for the sake of consistency with D3D12.
            assert(inputSlots != nullptr);

            // work1023b: stack arrays for the common small run
            // (was two thread_local vectors); heap only past 16.
            VkBuffer bufferStack[16];
            VkDeviceSize offsetStack[16];
            std::vector<VkBuffer> bufferHeap;
            std::vector<VkDeviceSize> offsetHeap;
            VkBuffer *bufferVector = bufferStack;
            VkDeviceSize *offsetVector = offsetStack;
            if (viewCount > 16) {
                bufferHeap.resize(viewCount);
                offsetHeap.resize(viewCount);
                bufferVector = bufferHeap.data();
                offsetVector = offsetHeap.data();
            }
            for (uint32_t i = 0; i < viewCount; i++) {
                const VulkanBuffer *interfaceBuffer = static_cast<const VulkanBuffer *>(views[i].buffer.ref);
                if ((interfaceBuffer == nullptr) && !queue->device->nullDescriptorSupported) {
                    interfaceBuffer = static_cast<const VulkanBuffer *>(queue->device->nullBuffer.get());
                }

                bufferVector[i] = (interfaceBuffer != nullptr) ? interfaceBuffer->vk : VK_NULL_HANDLE;
                offsetVector[i] = views[i].buffer.offset;
            }

            // work1023b: whole run already bound identically.
            bool cached = !Tw2StateCacheOff() &&
                          Tw2VertexRangeCached(boundVertexBufferMask,
                                               startSlot, viewCount);
            for (uint32_t i = 0; cached && i < viewCount; i++)
                cached = boundVertexBuffers[startSlot + i] == bufferVector[i] &&
                         boundVertexOffsets[startSlot + i] == offsetVector[i];
            if (cached) {
                stateCacheSkips[2]++;
                return;
            }
            stateCacheEmits[2]++;
            vkCmdBindVertexBuffers(vk, startSlot, viewCount, bufferVector, offsetVector);
            for (uint32_t i = 0; i < viewCount && startSlot + i < MaxCachedVertexBuffers; i++) {
                boundVertexBuffers[startSlot + i] = bufferVector[i];
                boundVertexOffsets[startSlot + i] = offsetVector[i];
                boundVertexBufferMask |= 1u << (startSlot + i);
            }
        }
    }

    void VulkanCommandList::setViewports(const RenderViewport *viewports, uint32_t count) {
        // work1023b: no viewports changes no state (the old code
        // fell into the single-element path and read viewports[0],
        // the setScissors work788 shape).
        if (count == 0 || viewports == nullptr)
            return;
        const VkViewport first{viewports[0].x, viewports[0].y, viewports[0].width,
                               viewports[0].height, viewports[0].minDepth,
                               viewports[0].maxDepth};
        bool allSame = true;
        for (uint32_t i = 1; i < count; i++)
            allSame &= viewports[i].x == viewports[0].x &&
                       viewports[i].y == viewports[0].y &&
                       viewports[i].width == viewports[0].width &&
                       viewports[i].height == viewports[0].height &&
                       viewports[i].minDepth == viewports[0].minDepth &&
                       viewports[i].maxDepth == viewports[0].maxDepth;
        // work1023b: replicated set already bound at this width.
        if (!Tw2StateCacheOff() && viewportBound && allSame &&
            count <= boundViewportCount &&
            Tw2ViewportEqual(boundViewport, first)) {
            stateCacheSkips[3]++;
            return;
        }
        stateCacheEmits[3]++;
        if (count > 1) {
            VkViewport viewportStack[16];
            std::vector<VkViewport> viewportHeap;
            VkViewport *viewportVector = viewportStack;
            if (count > 16) {
                viewportHeap.resize(count);
                viewportVector = viewportHeap.data();
            }
            for (uint32_t i = 0; i < count; i++)
                viewportVector[i] = VkViewport{viewports[i].x, viewports[i].y, viewports[i].width, viewports[i].height, viewports[i].minDepth, viewports[i].maxDepth};
            vkCmdSetViewport(vk, 0, count, viewportVector);
        } else {
            vkCmdSetViewport(vk, 0, 1, &first);
        }
        boundViewport = first;
        viewportBound = true;
        boundViewportCount = allSame ? count : 1;
    }

    void VulkanCommandList::setScissors(const RenderRect *scissorRects, uint32_t count) {
        // work788: no rects changes no state (the old code fell into
        // the single-element path and read scissorRects[0]).
        if (count == 0 || scissorRects == nullptr)
            return;
        // work733 renderArea: remember the single scissor set since
        // this framebuffer was bound; checkActiveRenderPass may
        // tighten the pass render area to it. If a tightened pass is
        // already active and the new scissor reaches outside its
        // area, end the pass first -- the next draw re-begins with
        // the new area instead of being clipped by the old one.
        // work788: draw.cpp replicates one guest scissor across all
        // MRT viewports (SetViewport, count = colour count), so an
        // all-identical multi-scissor set is the same single scissor
        // for tightening; differing rects never tighten, and an
        // expansion through any of them ends a tightened pass (the
        // old multi branch skipped that guard and the render area
        // clipped the expanded draw).
        bool allSame = true;
        for (uint32_t i = 1; i < count; i++)
            allSame &= scissorRects[i].left == scissorRects[0].left &&
                       scissorRects[i].top == scissorRects[0].top &&
                       scissorRects[i].right == scissorRects[0].right &&
                       scissorRects[i].bottom == scissorRects[0].bottom;
        if (activeRenderPass != VK_NULL_HANDLE && activeRenderAreaTightened &&
            targetFramebuffer != nullptr && !Tw2RenderAreaOff()) {
            const tw2_loadstore733::Rect area{
                activeRenderArea.offset.x, activeRenderArea.offset.y,
                activeRenderArea.offset.x + int32_t(activeRenderArea.extent.width),
                activeRenderArea.offset.y + int32_t(activeRenderArea.extent.height)};
            for (uint32_t i = 0; i < count; i++) {
                const tw2_loadstore733::Rect clamped =
                    tw2_loadstore733::ClampToFramebuffer(
                        {scissorRects[i].left, scissorRects[i].top,
                         scissorRects[i].right, scissorRects[i].bottom},
                        targetFramebuffer->width, targetFramebuffer->height);
                if (!clamped.Empty() && !tw2_loadstore733::RectWithin(clamped, area)) {
                    // work1009c: guest order was barrier, then scissor.
                    // Ending the pass with a stash pending recorded the
                    // barrier after the re-begin LOAD it was meant to
                    // eliminate (pair not saved, avoided-bytes still
                    // counted the survived draw). Flush first, exactly
                    // as every other pass-ending path does.
                    Tw2DeferFlushIfOwner(this);
                    endActiveRenderPass();
                    break;
                }
            }
        }
        if (allSame) {
            boundScissorRect = VkRect2D{
                VkOffset2D{scissorRects[0].left, scissorRects[0].top},
                VkExtent2D{uint32_t(scissorRects[0].right - scissorRects[0].left),
                           uint32_t(scissorRects[0].bottom - scissorRects[0].top)}};
            // An empty/inverted scissor never tightens (full area).
            scissorValid = scissorRects[0].right > scissorRects[0].left &&
                           scissorRects[0].bottom > scissorRects[0].top;
        } else {
            scissorValid = false;
        }
        // work1023b: replicated set already bound at this width
        // (bookkeeping above already ran exactly as before).
        const VkRect2D firstScissor{
            VkOffset2D{scissorRects[0].left, scissorRects[0].top},
            VkExtent2D{uint32_t(scissorRects[0].right - scissorRects[0].left),
                       uint32_t(scissorRects[0].bottom - scissorRects[0].top)}};
        if (!Tw2StateCacheOff() && scissorBound && allSame &&
            count <= boundScissorCount &&
            Tw2ScissorEqual(boundScissor, firstScissor)) {
            stateCacheSkips[4]++;
            return;
        }
        stateCacheEmits[4]++;
        if (count > 1) {
            VkRect2D scissorStack[16];
            std::vector<VkRect2D> scissorHeap;
            VkRect2D *scissorVector = scissorStack;
            if (count > 16) {
                scissorHeap.resize(count);
                scissorVector = scissorHeap.data();
            }
            for (uint32_t i = 0; i < count; i++)
                scissorVector[i] = VkRect2D{VkOffset2D{scissorRects[i].left, scissorRects[i].top}, VkExtent2D{uint32_t(scissorRects[i].right - scissorRects[i].left), uint32_t(scissorRects[i].bottom - scissorRects[i].top)}};
            vkCmdSetScissor(vk, 0, count, scissorVector);
        } else {
            vkCmdSetScissor(vk, 0, 1, &firstScissor);
        }
        boundScissor = firstScissor;
        scissorBound = true;
        boundScissorCount = allSame ? count : 1;
    }

    void VulkanCommandList::setFramebuffer(const RenderFramebuffer *framebuffer) {
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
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
        scissorValid = false;  // work733: a scissor set for the old target must not tighten this one

        if (framebuffer != nullptr) {
            const VulkanFramebuffer *interfaceFramebuffer = static_cast<const VulkanFramebuffer *>(framebuffer);
            targetFramebuffer = interfaceFramebuffer;
        }
        else {
            targetFramebuffer = nullptr;
        }
    }

    void VulkanCommandList::setDepthBias(float depthBias, float depthBiasClamp, float slopeScaledDepthBias) {
        // work1023b: same triple already set (exact float equality;
        // NaN never matches and always records, as before).
        if (!Tw2StateCacheOff() && depthBiasBound &&
            boundDepthBias[0] == depthBias &&
            boundDepthBias[1] == depthBiasClamp &&
            boundDepthBias[2] == slopeScaledDepthBias) {
            stateCacheSkips[5]++;
            return;
        }
        stateCacheEmits[5]++;
        vkCmdSetDepthBias(vk, depthBias, depthBiasClamp, slopeScaledDepthBias);
        boundDepthBias[0] = depthBias;
        boundDepthBias[1] = depthBiasClamp;
        boundDepthBias[2] = slopeScaledDepthBias;
        depthBiasBound = true;
    }

    static void clearCommonRectVector(uint32_t width, uint32_t height, const RenderRect *clearRects, uint32_t clearRectsCount, std::vector<VkClearRect> &rectVector) {
        rectVector.clear();

        if (clearRectsCount > 0) {
            for (uint32_t i = 0; i < clearRectsCount; i++) {
                // work861: guest clear rects may overshoot the
                // framebuffer (draw.cpp passes the raw scaled rect);
                // VkClearRect must be contained in the render area
                // and have non-zero extent, so clamp and drop
                // empty rects instead of recording invalid ones.
                const tw2_loadstore733::Rect clamped =
                    tw2_loadstore733::ClampToFramebuffer(
                        {clearRects[i].left, clearRects[i].top,
                         clearRects[i].right, clearRects[i].bottom},
                        width, height);
                if (clamped.Empty())
                    continue;
                VkClearRect clearRect;
                clearRect.rect.offset.x = clamped.left;
                clearRect.rect.offset.y = clamped.top;
                clearRect.rect.extent.width = uint32_t(clamped.right - clamped.left);
                clearRect.rect.extent.height = uint32_t(clamped.bottom - clamped.top);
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

    // work733 renderArea: a clear rect is not scissor-clipped, so a
    // clear reaching outside a tightened active render area (or the
    // area the next begin would tighten to) must not be clipped by
    // it. Active pass: end it; the clear then defers/begins exactly
    // as recorded. No pass yet: drop the scissor tightening for the
    // coming begin (full area), the clear rect defines the extent.
    static bool ClearRectsWithin(const RenderRect *clearRects, uint32_t clearRectsCount,
                                 tw2_loadstore733::Rect area, uint32_t width, uint32_t height) {
        if (clearRectsCount == 0)  // whole framebuffer
            return tw2_loadstore733::CoversFramebuffer(area, width, height) &&
                   area.left <= 0 && area.top <= 0;
        for (uint32_t i = 0; i < clearRectsCount; i++) {
            const tw2_loadstore733::Rect r = tw2_loadstore733::ClampToFramebuffer(
                {clearRects[i].left, clearRects[i].top, clearRects[i].right,
                 clearRects[i].bottom},
                width, height);
            if (!r.Empty() && !tw2_loadstore733::RectWithin(r, area))
                return false;
        }
        return true;
    }

    void VulkanCommandList::clearColor(uint32_t attachmentIndex, RenderColor colorValue, const RenderRect *clearRects, uint32_t clearRectsCount) {
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
        assert(targetFramebuffer != nullptr);
        if (!Tw2RenderAreaOff() && targetFramebuffer != nullptr) {
            if (activeRenderPass != VK_NULL_HANDLE && activeRenderAreaTightened) {
                const tw2_loadstore733::Rect area{
                    activeRenderArea.offset.x, activeRenderArea.offset.y,
                    activeRenderArea.offset.x + int32_t(activeRenderArea.extent.width),
                    activeRenderArea.offset.y + int32_t(activeRenderArea.extent.height)};
                if (!ClearRectsWithin(clearRects, clearRectsCount, area,
                                      targetFramebuffer->width, targetFramebuffer->height)) {
                    endActiveRenderPass();
                    // work861: the next begin must not re-tighten to
                    // the scissor this clear reaches outside of, or
                    // the clear rect falls outside the render area.
                    scissorValid = false;
                }
            } else if (activeRenderPass == VK_NULL_HANDLE && scissorValid &&
                       pendingClearMask == 0) {
                const tw2_loadstore733::Rect area = tw2_loadstore733::ClampToFramebuffer(
                    {boundScissorRect.offset.x, boundScissorRect.offset.y,
                     boundScissorRect.offset.x + int32_t(boundScissorRect.extent.width),
                     boundScissorRect.offset.y + int32_t(boundScissorRect.extent.height)},
                    targetFramebuffer->width, targetFramebuffer->height);
                if (!area.Empty() &&
                    !ClearRectsWithin(clearRects, clearRectsCount, area,
                                      targetFramebuffer->width, targetFramebuffer->height))
                    scissorValid = false;
            }
        }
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

        thread_local std::vector<VkClearRect> rectVector;
        clearCommonRectVector(targetFramebuffer->getWidth(), targetFramebuffer->getHeight(), clearRects, clearRectsCount, rectVector);
        if (rectVector.empty())
            return;  // work861: every rect clamped away; no clear, no pass

        checkActiveRenderPass();
        if (census774Active && attachmentIndex < 8)  // work774 census
            census774WrittenColorMask |= 1u << attachmentIndex;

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
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
        if (clearStencil) {
            // work768: immediate clear inside the armed pass marks it
            // live directly; a deferred clear is consumed at begin.
            if (activeRenderPass != VK_NULL_HANDLE)
                census768PassStencilClear = true;
            else
                census768StencilClearPending = true;
        }
        assert(targetFramebuffer != nullptr);
        // work733: same renderArea guard as clearColor.
        if (!Tw2RenderAreaOff() && targetFramebuffer != nullptr) {
            if (activeRenderPass != VK_NULL_HANDLE && activeRenderAreaTightened) {
                const tw2_loadstore733::Rect area{
                    activeRenderArea.offset.x, activeRenderArea.offset.y,
                    activeRenderArea.offset.x + int32_t(activeRenderArea.extent.width),
                    activeRenderArea.offset.y + int32_t(activeRenderArea.extent.height)};
                if (!ClearRectsWithin(clearRects, clearRectsCount, area,
                                      targetFramebuffer->width, targetFramebuffer->height)) {
                    endActiveRenderPass();
                    // work861: the next begin must not re-tighten to
                    // the scissor this clear reaches outside of, or
                    // the clear rect falls outside the render area.
                    scissorValid = false;
                }
            } else if (activeRenderPass == VK_NULL_HANDLE && scissorValid &&
                       pendingClearMask == 0) {
                const tw2_loadstore733::Rect area = tw2_loadstore733::ClampToFramebuffer(
                    {boundScissorRect.offset.x, boundScissorRect.offset.y,
                     boundScissorRect.offset.x + int32_t(boundScissorRect.extent.width),
                     boundScissorRect.offset.y + int32_t(boundScissorRect.extent.height)},
                    targetFramebuffer->width, targetFramebuffer->height);
                if (!area.Empty() &&
                    !ClearRectsWithin(clearRects, clearRectsCount, area,
                                      targetFramebuffer->width, targetFramebuffer->height))
                    scissorValid = false;
            }
        }
        assert((clearRectsCount == 0) || (clearRects != nullptr));

        const VulkanTexture *depth = targetFramebuffer->depthAttachment;
        // work861: aspect-split deferral. CanDeferDepthClear required
        // both aspects (one loadOp CLEAR cleared both), so a
        // depth-only or stencil-only full clear -- the guest issues
        // them independently (draw.cpp flags 0x10/0x20) -- paid LOAD
        // of both aspects plus a clear-attachments op. The variant
        // now clears only the declared aspects. Same clear-load
        // escape; colour count capped so the depth clear value
        // stays inside pendingClearValues[17].
        const uint32_t clearAspects =
            (clearDepth ? 1u : 0u) |
            ((clearStencil && depth != nullptr &&
              RenderFormatIsStencil(depth->desc.format))
                 ? 2u
                 : 0u);
        if (!Tw2ClearLoadOptOut() && activeRenderPass == VK_NULL_HANDLE &&
            ClearCoversFramebuffer(targetFramebuffer, clearRects, clearRectsCount) &&
            depth != nullptr && !targetFramebuffer->depthAttachmentReadOnly &&
            clearAspects != 0 &&
            targetFramebuffer->colorAttachments.size() < 17) {
            auto &value = pendingClearValues[tw2_clear_load::DepthClearValueIndex(uint32_t(targetFramebuffer->colorAttachments.size()))].depthStencil;
            if ((pendingClearMask & tw2_clear_load::kDepthBit) == 0) {
                value.depth = depthValue;
                value.stencil = stencilValue;
                pendingDepthClearAspects = clearAspects;
            } else {
                // Repeat clear: merge per aspect, latest value wins
                // for the aspects this clear actually clears.
                if (clearAspects & 1u)
                    value.depth = depthValue;
                if (clearAspects & 2u)
                    value.stencil = stencilValue;
                pendingDepthClearAspects |= clearAspects;
            }
            pendingClearMask |= tw2_clear_load::kDepthBit;
            return;
        }

        thread_local std::vector<VkClearRect> rectVector;
        clearCommonRectVector(targetFramebuffer->getWidth(), targetFramebuffer->getHeight(), clearRects, clearRectsCount, rectVector);
        if (rectVector.empty())
            return;  // work861: every rect clamped away; no clear, no pass

        checkActiveRenderPass();
        if (census774Active && (clearDepth || clearStencil))  // work774 census
            census774DepthAccessed = true;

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
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
        // mandate1231e: buffer work cannot touch the pending clear's
        // attachments; keep the clear deferred (see barriers()).
        if (!Tw2PassMergeOptOut() &&
            (pendingClearMask | pendingNoneMask | pendingDiscardMask |
             pendingStoreDiscardMask) != 0 &&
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
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
        assert(dstLocation.type != RenderTextureCopyType::UNKNOWN);
        assert(srcLocation.type != RenderTextureCopyType::UNKNOWN);

        const VulkanTexture *dstTexture = static_cast<const VulkanTexture *>(dstLocation.texture);
        const VulkanTexture *srcTexture = static_cast<const VulkanTexture *>(srcLocation.texture);
        // work733: a copy defines the destination and reads the
        // source; either invalidates a recorded discard intent.
        if (dstTexture != nullptr)
            const_cast<VulkanTexture *>(dstTexture)->discardPending = false;
        if (srcTexture != nullptr)
            const_cast<VulkanTexture *>(srcTexture)->discardPending = false;
        // mandate1231e: a copy disjoint from the pending clear's
        // attachments leaves the clear deferred (see barriers()).
        if (!Tw2PassMergeOptOut() &&
            (pendingClearMask | pendingNoneMask | pendingDiscardMask |
             pendingStoreDiscardMask) != 0 &&
            activeRenderPass == VK_NULL_HANDLE && targetFramebuffer != nullptr &&
            (dstTexture == nullptr || !targetFramebuffer->contains(dstTexture)) &&
            (srcTexture == nullptr || !targetFramebuffer->contains(srcTexture))) {
            g_tw2_merge_clear_survived.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
        } else {
            endActiveRenderPass();
        }
        {  // work733 pass census (log-only)
            uint32_t censusW = 0, censusH = 0;
            if (srcBox != nullptr) {
                censusW = uint32_t(srcBox->right - srcBox->left);
                censusH = uint32_t(srcBox->bottom - srcBox->top);
            } else if (dstLocation.type == RenderTextureCopyType::PLACED_FOOTPRINT) {
                censusW = dstLocation.placedFootprint.width;
                censusH = dstLocation.placedFootprint.height;
            } else if (srcLocation.type == RenderTextureCopyType::PLACED_FOOTPRINT) {
                censusW = srcLocation.placedFootprint.width;
                censusH = srcLocation.placedFootprint.height;
            } else if (srcTexture != nullptr) {
                censusW = uint32_t(srcTexture->desc.width);
                censusH = srcTexture->desc.height;
            }
            Tw2PassCensusCopy(dstTexture, srcTexture, censusW, censusH, false);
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
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
        if (!Tw2PassMergeOptOut() &&
            (pendingClearMask | pendingNoneMask | pendingDiscardMask |
             pendingStoreDiscardMask) != 0 &&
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
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
        if (!Tw2PassMergeOptOut() &&
            (pendingClearMask | pendingNoneMask | pendingDiscardMask |
             pendingStoreDiscardMask) != 0 &&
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
        Tw2PassCensusCopy(static_cast<const VulkanTexture *>(dstTexture),
                          static_cast<const VulkanTexture *>(srcTexture),
                          uint32_t(static_cast<const VulkanTexture *>(dstTexture)->desc.width),
                          static_cast<const VulkanTexture *>(dstTexture)->desc.height,
                          false);  // work733

        thread_local std::vector<VkImageCopy> imageCopies;
        imageCopies.clear();

        const VulkanTexture *dst = static_cast<const VulkanTexture *>(dstTexture);
        const VulkanTexture *src = static_cast<const VulkanTexture *>(srcTexture);
        // work733: see copyTextureRegion.
        const_cast<VulkanTexture *>(dst)->discardPending = false;
        const_cast<VulkanTexture *>(src)->discardPending = false;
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
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
        resolveTextureRegion(dstTexture, 0, 0, srcTexture, nullptr, RenderResolveMode::AVERAGE);
    }

    void VulkanCommandList::resolveTextureRegion(const RenderTexture *dstTexture, uint32_t dstX, uint32_t dstY, const RenderTexture *srcTexture, const RenderRect *srcRect, RenderResolveMode resolveMode) {
        Tw2DeferFlushIfOwner(this);  // work738: observes barrier order
        assert(dstTexture != nullptr);
        assert(srcTexture != nullptr);
        assert(resolveMode == RenderResolveMode::AVERAGE && "Vulkan only supports AVERAGE resolve mode.");

        thread_local std::vector<VkImageResolve> imageResolves;
        imageResolves.clear();

        const VulkanTexture *dst = static_cast<const VulkanTexture *>(dstTexture);
        const VulkanTexture *src = static_cast<const VulkanTexture *>(srcTexture);
        // work733: see copyTextureRegion.
        const_cast<VulkanTexture *>(dst)->discardPending = false;
        const_cast<VulkanTexture *>(src)->discardPending = false;
        // mandate1231e: vkCmdResolveImage is illegal inside a render
        // pass and must observe a pending clear of its source; this
        // was the one copy entry point that never ended/flushed
        // (callers' preceding RESOLVE_SOURCE barrier masked it). A
        // resolve disjoint from the pending clear's attachments
        // leaves the clear deferred, like the other copies.
        if (!Tw2PassMergeOptOut() &&
            (pendingClearMask | pendingNoneMask | pendingDiscardMask |
             pendingStoreDiscardMask) != 0 &&
            activeRenderPass == VK_NULL_HANDLE && targetFramebuffer != nullptr &&
            !targetFramebuffer->contains(dst) && !targetFramebuffer->contains(src)) {
            g_tw2_merge_clear_survived.fetch_add(1, std::memory_order_relaxed);
            Tw2PassMergeNote(Tw2FramebufferAttachmentBytes(targetFramebuffer));
        } else {
            endActiveRenderPass();
        }
        Tw2PassCensusCopy(dst, src,
                          srcRect != nullptr
                              ? uint32_t(srcRect->right - srcRect->left)
                              : uint32_t(dst->desc.width),
                          srcRect != nullptr
                              ? uint32_t(srcRect->bottom - srcRect->top)
                              : dst->desc.height,
                          true);  // work733 pass census (log-only)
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
        Tw2DeferFlushIfOwner(this);  // work864: AS build observes barrier order (was missing)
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
        Tw2DeferFlushIfOwner(this);  // work864: AS build observes barrier order (was missing)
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
        // work1009c: defer keeps the pass open across a barrier that
        // used to end it, so the active-pass early return below would
        // swallow a discard the baseline armed, and the flush's read
        // barrier would clear discardPending recorded after it
        // (guest order inverted). Flush first: baseline state exactly.
        Tw2DeferFlushIfOwner(this);
        // work733 pass census (log-only): a discard after a store
        // nobody read prices that store dead. Before the loadstore
        // early returns so the census counts every guest discard.
        Tw2PassCensusDiscard(static_cast<const VulkanTexture *>(texture));
        // work733: record the discard intent (was a no-op: "Not
        // required in Vulkan" dropped exactly the information a
        // tile GPU needs to skip the attachment load). Bound
        // framebuffer, no pass begun: applies to the next begun
        // pass only. Otherwise it rides the texture until the next
        // pass begun on it, invalidated by copies/resolves/read
        // barriers (see barriers/copyTextureRegion). While a pass
        // containing it is active it is ignored: too late for that
        // pass, and that pass is defining the contents.
        if (texture == nullptr || Tw2DiscardLoadOff())
            return;
        VulkanTexture *attachment =
            const_cast<VulkanTexture *>(static_cast<const VulkanTexture *>(texture));
        if (targetFramebuffer != nullptr && targetFramebuffer->contains(attachment)) {
            if (activeRenderPass != VK_NULL_HANDLE)
                return;
            for (uint32_t i = 0; i < targetFramebuffer->colorAttachments.size(); i++) {
                if (targetFramebuffer->colorAttachments[i] == attachment) {
                    pendingDiscardMask |= tw2_loadstore733::ColorBit(i);
                    attachment->discardPending = false;
                    return;
                }
            }
            if (targetFramebuffer->depthAttachment == attachment) {
                pendingDiscardMask |= tw2_loadstore733::kDepthBit;
                attachment->discardPending = false;
                return;
            }
        }
        attachment->discardPending = true;
    }

    void VulkanCommandList::discardStoreAttachment(const RenderTexture* texture) {
        Tw2DeferFlushIfOwner(this);  // work1009c: see discardTexture
        // work733: transient declaration, bound framebuffer only,
        // before the pass begins (the preserveAttachment shape).
        // Anything else is the old STORE exactly.
        if (texture == nullptr || targetFramebuffer == nullptr ||
            activeRenderPass != VK_NULL_HANDLE || Tw2StoreDiscardOff()) {
            return;
        }
        const VulkanTexture *attachment = static_cast<const VulkanTexture *>(texture);
        for (uint32_t i = 0; i < targetFramebuffer->colorAttachments.size(); i++) {
            if (targetFramebuffer->colorAttachments[i] == attachment) {
                pendingStoreDiscardMask |= tw2_loadstore733::ColorBit(i);
                return;
            }
        }
        if (targetFramebuffer->depthAttachment == attachment)
            pendingStoreDiscardMask |= tw2_loadstore733::kDepthBit;
    }

    void VulkanCommandList::preserveAttachment(const RenderTexture* texture) {
        Tw2DeferFlushIfOwner(this);  // work1009c: see discardTexture
        // work689: only meaningful before the pass begins, on an
        // attachment of the bound framebuffer. Anything else is the
        // old LOAD+STORE exactly (never DONT_CARE: contents survive).
        if (texture == nullptr || targetFramebuffer == nullptr ||
            activeRenderPass != VK_NULL_HANDLE) {
            return;
        }
        VulkanTexture *attachment =
            const_cast<VulkanTexture *>(static_cast<const VulkanTexture *>(texture));
        // work733: preserve supersedes any discard intent for the
        // same texture -- the contents must survive, never DONT_CARE.
        // work788: that supersession must happen even without
        // VK_EXT_load_store_op_none; the old early return left a
        // prior discard/store-discard armed, so the fallback was
        // DONT_CARE instead of the promised LOAD+STORE.
        attachment->discardPending = false;
        const bool noneSupported = queue->device->loadStoreOpNoneSupported;
        for (uint32_t i = 0; i < targetFramebuffer->colorAttachments.size(); i++) {
            if (targetFramebuffer->colorAttachments[i] == attachment) {
                if (noneSupported)
                    pendingNoneMask |= tw2_clear_load::ColorBit(i);
                pendingDiscardMask &= ~tw2_loadstore733::ColorBit(i);
                pendingStoreDiscardMask &= ~tw2_loadstore733::ColorBit(i);
                return;
            }
        }
        if (targetFramebuffer->depthAttachment == attachment) {
            if (noneSupported)
                pendingNoneMask |= tw2_clear_load::kDepthBit;
            pendingDiscardMask &= ~tw2_loadstore733::kDepthBit;
            pendingStoreDiscardMask &= ~tw2_loadstore733::kDepthBit;
        }
    }

    void VulkanCommandList::resetQueryPool(const RenderQueryPool *queryPool, uint32_t queryFirstIndex, uint32_t queryCount) {
        assert(queryPool != nullptr);
        // work864: vkCmdResetQueryPool is illegal inside a render pass.
        // Pass-merging keeps passes open across barrier batches that
        // used to end them, so a reset that was safely outside a pass
        // can now land inside one. Flush the stash and end the pass
        // first, in recorded order.
        if (activeRenderPass != VK_NULL_HANDLE) {
            Tw2DeferFlushIfOwner(this);
            endActiveRenderPass();
        }

        const VulkanQueryPool *interfaceQueryPool = static_cast<const VulkanQueryPool *>(queryPool);
        vkCmdResetQueryPool(vk, interfaceQueryPool->vk, queryFirstIndex, queryCount);
    }

    void VulkanCommandList::writeTimestamp(const RenderQueryPool *queryPool, uint32_t queryIndex) {
        assert(queryPool != nullptr);
        // work1009c: guest order barrier -> timestamp; defer would
        // record the timestamp inside the still-open pass, before the
        // barrier it was meant to time. Flush first (rare call).
        Tw2DeferFlushIfOwner(this);

        const VulkanQueryPool *interfaceQueryPool = static_cast<const VulkanQueryPool *>(queryPool);
        vkCmdWriteTimestamp(vk, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, interfaceQueryPool->vk, queryIndex);
    }

    void VulkanCommandList::checkActiveRenderPass() {
        assert(targetFramebuffer != nullptr);

        if (activeRenderPass == VK_NULL_HANDLE) {
            const uint32_t colorCount = uint32_t(targetFramebuffer->colorAttachments.size());
            const uint32_t allBits = tw2_loadstore733::AllAttachmentBits(
                colorCount, targetFramebuffer->depthAttachment != nullptr);
            // work733: discard intent recorded on the textures
            // themselves (creation-time discardTexture, unbound)
            // joins the bound declaration. Consumed here either way:
            // this begin is the next pass on those attachments, and
            // a stale intent must never reach a later one.
            uint32_t discardMask = pendingDiscardMask;
            for (uint32_t i = 0; i < colorCount; i++) {
                VulkanTexture *tex = const_cast<VulkanTexture *>(
                    targetFramebuffer->colorAttachments[i]);
                if (tex->discardPending) {
                    discardMask |= tw2_loadstore733::ColorBit(i);
                    tex->discardPending = false;
                }
            }
            if (targetFramebuffer->depthAttachment != nullptr) {
                VulkanTexture *tex =
                    const_cast<VulkanTexture *>(targetFramebuffer->depthAttachment);
                if (tex->discardPending) {
                    discardMask |= tw2_loadstore733::kDepthBit;
                    tex->discardPending = false;
                }
            }
            // tw2de clear-load + work689 + work733: resolve the four
            // masks (clear > none > discard, none > store-discard;
            // clear-only flush untouched -> none; no
            // VK_EXT_load_store_op_none -> none bits dropped to the
            // old LOAD+STORE, never DONT_CARE).
            const tw2_loadstore733::Masks masks = tw2_loadstore733::ResolveMasks(
                pendingClearMask, pendingNoneMask, discardMask, pendingStoreDiscardMask,
                clearOnlyFlush, allBits, queue->device->loadStoreOpNoneSupported,
                !Tw2DiscardLoadOff(), !Tw2StoreDiscardOff(), !Tw2ClearOnlyNoneOff());
            const uint32_t clearMask = masks.clear;
            const uint32_t depthClearAspects = pendingDepthClearAspects;  // work861
            const uint32_t noneMask = masks.none;
            discardMask = masks.discard;
            const uint32_t storeDiscardMask = masks.store_discard;
            // work733 renderArea: tighten to the scissor set since
            // this framebuffer was bound, unless a full clear rides
            // the begin. Load/store ops then apply only inside the
            // area; contents outside are preserved. setScissors /
            // clear guards end the pass before anything can write
            // outside the area (see those functions).
            const tw2_loadstore733::Rect scissorRect{
                boundScissorRect.offset.x, boundScissorRect.offset.y,
                boundScissorRect.offset.x + int32_t(boundScissorRect.extent.width),
                boundScissorRect.offset.y + int32_t(boundScissorRect.extent.height)};
            const tw2_loadstore733::Rect renderArea = tw2_loadstore733::RenderAreaFor(
                !Tw2RenderAreaOff(), scissorValid, scissorRect, clearMask != 0,
                targetFramebuffer->width, targetFramebuffer->height);
            VkRenderPassBeginInfo beginInfo = {};
            beginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            beginInfo.renderPass = targetFramebuffer->renderPass;
            beginInfo.framebuffer = targetFramebuffer->vk;
            beginInfo.renderArea.offset.x = renderArea.left;
            beginInfo.renderArea.offset.y = renderArea.top;
            beginInfo.renderArea.extent.width = uint32_t(renderArea.right - renderArea.left);
            beginInfo.renderArea.extent.height = uint32_t(renderArea.bottom - renderArea.top);
            activeRenderArea = beginInfo.renderArea;
            activeRenderAreaTightened =
                renderArea.Area() <
                uint64_t(targetFramebuffer->width) * targetFramebuffer->height;
            // Pending full-framebuffer clears ride the begin as
            // loadOp CLEAR on the variant pass. If the variant could
            // not be created, fall back to the base pass and replay
            // the clears as clear-attachments ops; the discard/none/
            // store-discard bits are simply lost (LOAD+STORE) -- the
            // old picture either way.
            VkRenderPass variant = VK_NULL_HANDLE;
            if (clearMask != 0 || noneMask != 0 || discardMask != 0 ||
                storeDiscardMask != 0) {
                variant = targetFramebuffer->clearLoadRenderPass(
                    clearMask, noneMask, discardMask, storeDiscardMask,
                    depthClearAspects);  // work861
                if (variant != VK_NULL_HANDLE) {
                    beginInfo.renderPass = variant;
                    beginInfo.clearValueCount = uint32_t(targetFramebuffer->attachmentDescs.size());
                    beginInfo.pClearValues = pendingClearValues;
                }
            }
            const bool variantUsed = variant != VK_NULL_HANDLE;
            // work864 depth-resume census (log-only): effective depth
            // loadOp LOAD = resumed depth = no LRZ this pass on
            // pre-a650. CLEAR/DONT_CARE/NONE (variant only) and
            // read-only depth are not resumes.
            tw2LrzPassDepthResume = false;
            if (!Tw2LrzCensusOff() && targetFramebuffer->depthAttachment != nullptr &&
                !targetFramebuffer->depthAttachmentReadOnly) {
                g_tw2_lrz_depth_begins.fetch_add(1, std::memory_order_relaxed);
                const bool depthCleared = (clearMask & tw2_loadstore733::kDepthBit) != 0;
                const bool depthElided = variantUsed &&
                    ((discardMask | noneMask) & tw2_loadstore733::kDepthBit) != 0;
                tw2LrzPassDepthResume = !depthCleared && !depthElided;
                if (tw2LrzPassDepthResume)
                    g_tw2_lrz_depth_resumes.fetch_add(1, std::memory_order_relaxed);
            }
            vkCmdBeginRenderPass(vk, &beginInfo, VkSubpassContents::VK_SUBPASS_CONTENTS_INLINE);
            activeRenderPass = beginInfo.renderPass;
            // work774 census: arm per-pass access tracking. Effective
            // NONE mask only counts when the variant pass was created
            // (fallback base pass LOAD+STOREs everything); a read-only
            // depth attachment with NONE support is already NONE in
            // the base pass. Colour counts past 8 are overflow:
            // counted, never classified dead.
            census774Active = Census774On();
            if (census774Active) {
                const uint32_t colorCount = uint32_t(targetFramebuffer->colorAttachments.size());
                census774ColorCount = colorCount < 8 ? colorCount : 8;
                if (colorCount > 8)
                    g_census774_overflow_passes.fetch_add(1, std::memory_order_relaxed);
                census774HasDepth = targetFramebuffer->depthAttachment != nullptr;
                census774Area = uint64_t(targetFramebuffer->width) * targetFramebuffer->height;
                // work792: bytes scale with the render area begun.
                const uint64_t census774RenderArea =
                    uint64_t(beginInfo.renderArea.extent.width) *
                    beginInfo.renderArea.extent.height;
                for (uint32_t i = 0; i < census774ColorCount; i++) {
                    const VulkanTexture *tex = targetFramebuffer->colorAttachments[i];
                    census774ColorBytes[i] = census774RenderArea * RenderFormatSize(tex->desc.format) *
                                             uint32_t(tex->desc.multisampling.sampleCount);
                }
                census774DepthBytes = census774HasDepth
                                          ? census774RenderArea *
                                                RenderFormatSize(targetFramebuffer->depthAttachment->desc.format) *
                                                uint32_t(targetFramebuffer->depthAttachment->desc.multisampling.sampleCount)
                                          : 0;
                // work792: variant failed -> base pass LOAD+STOREs and
                // the clear replays as an access; only a created
                // variant makes clear/discard/store-discard effective.
                const bool census774Variant = variant != VK_NULL_HANDLE;
                census774ClearColorMask = 0;
                census774DiscardColorMask = 0;
                census774StoreDiscardColorMask = 0;
                for (uint32_t i = 0; i < census774ColorCount; i++) {
                    if (census774Variant && (clearMask & tw2_clear_load::ColorBit(i)))
                        census774ClearColorMask |= 1u << i;
                    if (census774Variant && (discardMask & tw2_clear_load::ColorBit(i)))
                        census774DiscardColorMask |= 1u << i;
                    if (census774Variant && (storeDiscardMask & tw2_clear_load::ColorBit(i)))
                        census774StoreDiscardColorMask |= 1u << i;
                }
                census774ClearDepth = census774Variant &&
                                      (clearMask & tw2_clear_load::kDepthBit) != 0;
                census774DiscardDepth = census774Variant &&
                                        (discardMask & tw2_clear_load::kDepthBit) != 0;
                census774StoreDiscardDepth =
                    census774Variant &&
                    (storeDiscardMask & tw2_clear_load::kDepthBit) != 0;
                const uint32_t effectiveNone = variant != VK_NULL_HANDLE ? noneMask : 0;
                census774NoneColorMask = 0;
                for (uint32_t i = 0; i < census774ColorCount; i++)
                    if (effectiveNone & tw2_clear_load::ColorBit(i))
                        census774NoneColorMask |= 1u << i;
                census774NoneDepth = (effectiveNone & tw2_clear_load::kDepthBit) != 0 ||
                                     (targetFramebuffer->depthAttachmentReadOnly &&
                                      queue->device->loadStoreOpNoneSupported);
                census774WrittenColorMask = 0;
                if (!census774Variant)
                    for (uint32_t i = 0; i < census774ColorCount; i++)
                        if (clearMask & tw2_clear_load::ColorBit(i))
                            census774WrittenColorMask |= 1u << i;
                census774DepthAccessed =
                    !census774Variant && (clearMask & tw2_clear_load::kDepthBit) != 0;
                census774Draws = 0;
                census774SubsetChanges = 0;
                census774LastAccessValid = false;
            }
            // work768 census arm: stencil-bearing depth attachment?
            // A deferred depth clear rides as stencilLoadOp CLEAR, so
            // it is a stencil use even with no stencil draw.
            census768PassDepthStencil =
                targetFramebuffer->depthAttachment != nullptr &&
                RenderFormatIsStencil(targetFramebuffer->depthAttachment->desc.format) &&
                !targetFramebuffer->depthAttachmentReadOnly &&
                // work792: NONE only elides when the variant was created.
                !(variant != VK_NULL_HANDLE &&
                  (noneMask & tw2_clear_load::kDepthBit));
            // work792: dead bytes = render area x paid stencil sides
            // (discard/store-discard elide their side, variant only).
            census768PassArea =
                uint64_t(beginInfo.renderArea.extent.width) *
                beginInfo.renderArea.extent.height *
                uint64_t((variant != VK_NULL_HANDLE &&
                          (discardMask & tw2_clear_load::kDepthBit))
                             ? 0
                             : 1) +
                uint64_t(beginInfo.renderArea.extent.width) *
                    beginInfo.renderArea.extent.height *
                    uint64_t((variant != VK_NULL_HANDLE &&
                              (storeDiscardMask & tw2_clear_load::kDepthBit))
                                 ? 0
                                 : 1);
            census768PassDraws = 0;
            census768PassStencilDraws = 0;
            census768PassStencilClear =
                census768StencilClearPending ||
                ((clearMask & tw2_clear_load::kDepthBit) != 0 &&
                 (depthClearAspects & 2u) != 0);  // work861
            census768StencilClearPending = false;
            Tw2PassCensusBegin(
                this, targetFramebuffer, clearMask, noneMask, discardMask,
                storeDiscardMask,
                variant != VK_NULL_HANDLE ||
                    (clearMask == 0 && noneMask == 0 && discardMask == 0 &&
                     storeDiscardMask == 0),
                beginInfo.renderArea.extent.width,
                beginInfo.renderArea.extent.height);  // work733+792
            // mandate1231d + work733: price this pass break. Loads
            // are elided by clear/none/discard, stores by
            // none/store-discard, and both scale with the render
            // area actually begun.
            auto attachmentBytes = [&](const VulkanTexture *tex) {
                const uint64_t full =
                    uint64_t(targetFramebuffer->width) * targetFramebuffer->height *
                    RenderFormatSize(tex->desc.format) *
                    uint32_t(tex->desc.multisampling.sampleCount);
                return tw2_loadstore733::BytesInArea(full, renderArea,
                                                     targetFramebuffer->width,
                                                     targetFramebuffer->height);
            };
            tw2LrzPassDir = 0;
            tw2LrzPassFlipped = false;
            // work1009c: tw2LrzPassDepthResume was reset here, after
            // checkActiveRenderPass computed it at begin and before any
            // draw could read it -- draws-in-resume was identically 0
            // in every log since work864, so the LRZ gate's draws share
            // was never actually measured. It is reset at pass end now.
            if (!Tw2PassAccountingOptOut()) {
                uint64_t loadBytes = 0, storeBytes = 0;
                for (uint32_t i = 0; i < colorCount; i++) {
                    const uint64_t bytes =
                        attachmentBytes(targetFramebuffer->colorAttachments[i]);
                    if (!variantUsed ||
                        !(noneMask & tw2_loadstore733::ColorBit(i)) &&
                            !(storeDiscardMask & tw2_loadstore733::ColorBit(i)))
                        storeBytes += bytes;
                    if (!variantUsed ||
                        !(clearMask & tw2_loadstore733::ColorBit(i)) &&
                            !(noneMask & tw2_loadstore733::ColorBit(i)) &&
                            !(discardMask & tw2_loadstore733::ColorBit(i)))
                        loadBytes += bytes;
                }
                if (targetFramebuffer->depthAttachment != nullptr) {
                    const uint64_t bytes =
                        attachmentBytes(targetFramebuffer->depthAttachment);
                    if (!variantUsed || !(noneMask & tw2_loadstore733::kDepthBit) &&
                                            !(storeDiscardMask & tw2_loadstore733::kDepthBit))
                        storeBytes += bytes;
                    if (!variantUsed || !(clearMask & tw2_loadstore733::kDepthBit) &&
                                            !(noneMask & tw2_loadstore733::kDepthBit) &&
                                            !(discardMask & tw2_loadstore733::kDepthBit))
                        loadBytes += bytes;
                }
                Tw2PassNote(loadBytes, storeBytes);
            }
            pendingClearMask = 0;
            pendingDepthClearAspects = 0;  // work861
            pendingNoneMask = 0;
            pendingDiscardMask = 0;
            pendingStoreDiscardMask = 0;
            if (variantUsed && discardMask != 0) {
                uint64_t avoided = 0;
                for (uint32_t i = 0; i < colorCount; i++)
                    if (discardMask & tw2_loadstore733::ColorBit(i))
                        avoided += attachmentBytes(targetFramebuffer->colorAttachments[i]);
                if ((discardMask & tw2_loadstore733::kDepthBit) &&
                    targetFramebuffer->depthAttachment != nullptr)
                    avoided += attachmentBytes(targetFramebuffer->depthAttachment);
                Tw2LoadStore733Note(g_tw2_ls733_discard_passes,
                                    g_tw2_ls733_discard_bytes, avoided, "discard-load");
            }
            if (variantUsed && storeDiscardMask != 0) {
                uint64_t avoided = 0;
                for (uint32_t i = 0; i < colorCount; i++)
                    if (storeDiscardMask & tw2_loadstore733::ColorBit(i))
                        avoided += attachmentBytes(targetFramebuffer->colorAttachments[i]);
                if ((storeDiscardMask & tw2_loadstore733::kDepthBit) &&
                    targetFramebuffer->depthAttachment != nullptr)
                    avoided += attachmentBytes(targetFramebuffer->depthAttachment);
                Tw2LoadStore733Note(g_tw2_ls733_store_passes, g_tw2_ls733_store_bytes,
                                    avoided, "store-discard");
            }
            if (variantUsed && clearOnlyFlush && noneMask != 0) {
                uint64_t avoided = 0;
                for (uint32_t i = 0; i < colorCount; i++)
                    if (noneMask & tw2_loadstore733::ColorBit(i))
                        avoided += 2 * attachmentBytes(targetFramebuffer->colorAttachments[i]);
                if ((noneMask & tw2_loadstore733::kDepthBit) &&
                    targetFramebuffer->depthAttachment != nullptr)
                    avoided += 2 * attachmentBytes(targetFramebuffer->depthAttachment);
                Tw2LoadStore733Note(g_tw2_ls733_clearonly_passes,
                                    g_tw2_ls733_clearonly_bytes, avoided, "clearonly-none");
            }
            if (activeRenderAreaTightened) {
                uint64_t avoided = 0;
                const uint64_t fbArea = uint64_t(targetFramebuffer->width) *
                                        targetFramebuffer->height;
                for (uint32_t i = 0; i < colorCount; i++) {
                    const VulkanTexture *tex = targetFramebuffer->colorAttachments[i];
                    const uint64_t full = fbArea * RenderFormatSize(tex->desc.format) *
                                          uint32_t(tex->desc.multisampling.sampleCount);
                    avoided += 2 * (full - attachmentBytes(tex));
                }
                if (targetFramebuffer->depthAttachment != nullptr) {
                    const VulkanTexture *tex = targetFramebuffer->depthAttachment;
                    const uint64_t full = fbArea * RenderFormatSize(tex->desc.format) *
                                          uint32_t(tex->desc.multisampling.sampleCount);
                    avoided += 2 * (full - attachmentBytes(tex));
                }
                Tw2LoadStore733Note(g_tw2_ls733_area_passes, g_tw2_ls733_area_bytes,
                                    avoided, "renderarea");
            }
            if (noneMask != 0 && variantUsed && !clearOnlyFlush) {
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
            if (clearMask != 0 && variantUsed) {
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
                    // work861: only the cleared aspects, and never
                    // STENCIL on a depth-only format.
                    attachment.aspectMask =
                        ((depthClearAspects & 1u) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                        (((depthClearAspects & 2u) &&
                          targetFramebuffer->depthAttachment != nullptr &&
                          RenderFormatIsStencil(targetFramebuffer->depthAttachment->desc.format))
                             ? VK_IMAGE_ASPECT_STENCIL_BIT
                             : 0);
                    if (attachment.aspectMask == 0)
                        attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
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
        // LOAD + clear-attachments + STORE minus the load. work733:
        // it provably contains no draw, so attachments the clear
        // does not touch go NONE (load+store elided, contents
        // preserved) instead of LOAD+STORE of the whole image.
        if (pendingClearMask != 0 && activeRenderPass == VK_NULL_HANDLE && targetFramebuffer != nullptr) {
            clearOnlyFlush = true;
            checkActiveRenderPass();
            clearOnlyFlush = false;
        }
        if (activeRenderPass != VK_NULL_HANDLE) {
            if (census768PassDepthStencil && !Tw2StencilCensusOptOut()) {
                Tw2StencilCensusNote(census768PassStencilDraws == 0 && !census768PassStencilClear,
                                     census768PassArea, census768PassStencilDraws);
            }
            census768PassDepthStencil = false;
            Tw2PassCensusEnd(this);  // work733 pass census (log-only)
            vkCmdEndRenderPass(vk);
            activeRenderPass = VK_NULL_HANDLE;
            if (census774Active) {  // work774 census, log-only
                census774Active = false;
                Census774Note(Census774Classify(census774ColorCount, census774ColorBytes, census774HasDepth,
                                                census774DepthBytes, census774ClearColorMask, census774ClearDepth,
                                                census774NoneColorMask, census774NoneDepth,
                                                census774WrittenColorMask, census774DepthAccessed,
                                                census774DiscardColorMask, census774DiscardDepth,
                                                census774StoreDiscardColorMask,
                                                census774StoreDiscardDepth),
                              census774Area >= 800000, census774Draws, census774SubsetChanges);
            }
            Tw2DrawCountFlush(this);  // work1024b: LRZ log reads exact totals
            if (!Tw2LrzCensusOff())
                Tw2LrzPassEnd(tw2LrzPassFlipped);
            tw2LrzPassDir = 0;
            tw2LrzPassFlipped = false;
            tw2LrzPassDepthResume = false;  // work1009c: reset at end, not begin
        }
        activeRenderAreaTightened = false;
        census768StencilClearPending = false;
        pendingNoneMask = 0;          // work689: never leak into a later pass
        pendingDiscardMask = 0;       // work733: likewise
        pendingStoreDiscardMask = 0;  // work733: likewise
    }

    void VulkanCommandList::setDescriptorSet(VkPipelineBindPoint bindPoint, const VulkanPipelineLayout *pipelineLayout, const RenderDescriptorSet *descriptorSet, uint32_t setIndex) {
        assert(pipelineLayout != nullptr);
        assert(descriptorSet != nullptr);
        assert(setIndex < pipelineLayout->descriptorSetLayouts.size());

        const VulkanDescriptorSet *interfaceSet = static_cast<const VulkanDescriptorSet *>(descriptorSet);
        if (Tw2PassMergeDeferOn() && bindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS)
            g_tw2_defer_bound_sets[this][setIndex] = interfaceSet;  // work738
        // work1026b: exact-repeat bind (no write since) records
        // nothing; a write bumps the generation and rebinds here.
        if (tw2DescBindCached(bindPoint, pipelineLayout, interfaceSet,
                              setIndex, nullptr, 0))
            return;
        vkCmdBindDescriptorSets(vk, bindPoint, pipelineLayout->vk, setIndex, 1, &interfaceSet->vk, 0, nullptr);
        tw2DescBindNote(bindPoint, pipelineLayout, interfaceSet, setIndex,
                        nullptr, 0);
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
        // work1016 census: semaphoreInfo.pNext is null and no
        // VkSemaphoreTypeCreateInfo is chained anywhere in the
        // overlay, so this is a binary semaphore by construction.
        tw2_timeline::OnSemaphoreCreate(false);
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

        // work1020b proven defect: pWaitDstStageMask is an array of
        // waitSemaphoreCount entries; the old code passed the address
        // of one scalar whatever the count, so a caller waiting on
        // >1 semaphore made the driver read past it (wrong wait
        // stage / OOB stack read). Identical for 0/1 waits, which is
        // every caller seen so far; correct for any count now.
        thread_local std::vector<VkPipelineStageFlags> waitStageVector;
        waitStageVector.assign(waitSemaphoreVector.size(),
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        if (!waitSemaphoreVector.empty()) {
            submitInfo.pWaitSemaphores = waitSemaphoreVector.data();
            submitInfo.waitSemaphoreCount = uint32_t(waitSemaphoreVector.size());
            submitInfo.pWaitDstStageMask = waitStageVector.data();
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

        // work1016 census: binary wait/signal traffic per window;
        // no VkTimelineSemaphoreSubmitInfo is chained (pNext null).
        tw2_timeline::OnSubmitSemaphores(waitSemaphoreCount, signalSemaphoreCount);
        Tw2BreadcrumbPush(commandListCount, waitSemaphoreCount, signalSemaphoreCount);  // 599
        VkResult res;
        {
            // work1001: submit span incl queue-mutex wait; cpu split
            // separates driver work from a blocked submit.
            const uint64_t tl_wall = tw2_timeline::NowWallNs();
            const uint64_t tl_cpu = tw2_timeline::NowCpuNs();
            const std::scoped_lock queueLock(*queue->mutex);
            Tw2PlumeStageEnter(1);
            res = vkQueueSubmit(queue->vk, 1, &submitInfo, submitFence);
            Tw2PlumeStageExit();
            tw2_timeline::AddSpan(tw2_timeline::Span::kSubmit,
                                  tw2_timeline::NowWallNs() - tl_wall,
                                  tw2_timeline::NowCpuNs() - tl_cpu);
        }
        if (res == VK_SUCCESS) {
            // work1001: attribute each list's GPU pair to this frame;
            // read late at its next begin(). A resubmit without an
            // intervening begin drops the earlier pair, counted.
            for (uint32_t i = 0; i < commandListCount; i++) {
                VulkanCommandList *list = const_cast<VulkanCommandList *>(
                    static_cast<const VulkanCommandList *>(commandLists[i]));
                if (list->tlState == 1) {
                    if (list->tlPending)
                        tw2_timeline::OnGpuSkip(false);
                    list->tlPending = true;
                    list->tlFrameId = tw2_timeline::CurrentId();
                }
            }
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
        // work1001: fence-wait span over the whole sliced wait (log-only).
        const uint64_t tl_wall = tw2_timeline::NowWallNs();
        auto tl_finish = [&] {
            tw2_timeline::AddSpan(tw2_timeline::Span::kFence,
                                  tw2_timeline::NowWallNs() - tl_wall, 0);
        };
        bool said_slow = false;
        for (;;) {
            Tw2PlumeStageEnter(4);
            VkResult res = vkWaitForFences(device->vk, 1, &interfaceFence->vk, VK_TRUE, 100000000ull);
            Tw2PlumeStageExit();
            if (res == VK_SUCCESS) {
                vkResetFences(device->vk, 1, &interfaceFence->vk);
                tl_finish();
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
                tl_finish();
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
                tl_finish();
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

        // work1013a queue-priority census (log-only, no behaviour
        // change; escape tw2-no-prio-census.txt): every queue is
        // created at priority 1.0f, so the relative-priority hint
        // separates nothing; whether that matters depends on how many
        // families/queues this device really exposes (Adreno/Turnip
        // is commonly one graphics+compute+transfer family, where
        // priority cannot separate render from copy/compute submits
        // at all) and whether VK_EXT_global_priority is even offered
        // -- above-medium global priority may be denied without
        // privilege, so it is named here, never requested. No queue
        // priority change is coded until this census shows >=2 used
        // families and timeline spans indict submit-side queueing.
        if (!TW2_FlagFilePresent ||
            !TW2_FlagFilePresent("tw2-no-prio-census.txt")) {
            int globalPriorityOffered = 0;
            for (uint32_t i = 0; i < extensionCount; i++)
                if (std::string(availableExtensions[i].extensionName) ==
                    "VK_EXT_global_priority")
                    globalPriorityOffered = 1;
            for (uint32_t i = 0; i < queueFamilyCount; i++) {
                char line[224];
                std::snprintf(line, sizeof(line),
                              "[prio-census] vk queue family %u flags 0x%X queues %u used %d "
                              "created %u priority 1.0 global_priority_ext %d",
                              i, queueFamilyProperties[i].queueFlags,
                              queueFamilyProperties[i].queueCount,
                              queueFamilyUsed[i] ? 1 : 0,
                              queueFamilyUsed[i]
                                  ? std::min(queueFamilyProperties[i].queueCount,
                                             MaxQueuesPerFamilyCount)
                                  : 0u,
                              globalPriorityOffered);
                TW2_PortLog(line);
            }
        }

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

        // work755 census (log-only, no behaviour change): device creation
        // enables every core feature as queried (pEnabledFeatures =
        // &deviceFeatures.features) and chains robustness2 as queried
        // whenever nullDescriptor is offered, so robustBufferAccess /
        // robustBufferAccess2 / robustImageAccess2 are on if the driver
        // offers them. The pipeline-robustness opt-out that was meant to
        // undo the per-fetch descriptor clamps is dead in three places:
        // VK_EXT_pipeline_robustness is not in OptionalDeviceExtensions
        // (never enabled), VulkanPipelineRobustnessOffRequested() has no
        // caller, and no VkPipelineRobustnessCreateInfoEXT is chained at
        // any pipeline creation. One line at device creation names what
        // is actually enabled and whether the extension is even offered
        // by the bundled Turnip, so a later A/B (device-level robustness
        // off, or wiring the extension) is priced on facts, not on the
        // tuning log's claim. Escape: tw2-no-robustness-census.txt
        // (register with the other tw2-no-*.txt escapes when folded;
        // do not hand to Yousef).
        if (TW2_FlagFilePresent == nullptr ||
            !TW2_FlagFilePresent("tw2-no-robustness-census.txt")) {
            bool pipelineRobustnessOffered = false;
            for (const VkExtensionProperties &extension : availableExtensions) {
                if (strcmp(extension.extensionName,
                                VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME) == 0) {
                    pipelineRobustnessOffered = true;
                    break;
                }
            }
            char line[320];
            std::snprintf(line, sizeof(line),
                          "[robustness755] coreRobustBufferAccess %d robustness2 offered %d "
                          "chained %d robustBufferAccess2 %d robustImageAccess2 %d "
                          "nullDescriptor %d pipelineRobustness offered %d enabled 0 "
                          "descriptorIndexing %d geometry %d tessellation %d sampleRateShading %d",
                          deviceFeatures.features.robustBufferAccess == VK_TRUE ? 1 : 0,
                          robustnessFound ? 1 : 0,
                          nullDescriptorSupported ? 1 : 0,
                          robustnessFeatures.robustBufferAccess2 == VK_TRUE ? 1 : 0,
                          robustnessFeatures.robustImageAccess2 == VK_TRUE ? 1 : 0,
                          robustnessFeatures.nullDescriptor == VK_TRUE ? 1 : 0,
                          pipelineRobustnessOffered ? 1 : 0,
                          descriptorIndexingSupported ? 1 : 0,
                          deviceFeatures.features.geometryShader == VK_TRUE ? 1 : 0,
                          deviceFeatures.features.tessellationShader == VK_TRUE ? 1 : 0,
                          deviceFeatures.features.sampleRateShading == VK_TRUE ? 1 : 0);
            TW2_PortLog(line);
        }

#if defined(__ANDROID__)
        // tw2de (2026-12-08): the driver's own numbers and the features that were enabled, printed before anything
        // is created. vkCreatePipelineLayout faults inside this driver, so the next log is read against these.
        {
            VkPhysicalDeviceDescriptorIndexingProperties idxProps = {};
            idxProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES;
            // work1016 census: driver identity (name/info carry the
            // Turnip Mesa version) into the exported log once; the
            // TW2Device fprintf below goes to stderr, discarded on
            // Android. Zero-filled if the driver does not fill it.
            VkPhysicalDeviceDriverProperties driverProps = {};
            driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
            idxProps.pNext = &driverProps;
            VkPhysicalDeviceProperties2 props2 = {};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &idxProps;
            vkGetPhysicalDeviceProperties2(physicalDevice, &props2);
            tw2_timeline::OnDriverIdentity(
                uint32_t(driverProps.driverID), driverProps.driverName,
                driverProps.driverInfo, props2.properties.apiVersion,
                props2.properties.driverVersion);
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
        // work766: D24S8 support is not guaranteed by Vulkan (only one of
        // D24S8/D32S8 need be an attachment format), so ask the driver
        // (Turnip on device) for the exact features depth targets use:
        // optimal tiling, depth/stencil attachment, sampled, transfer
        // src/dst (createTexture sets all four usages unconditionally).
        // work792: sampled must include linear filtering (HalfDepthFill
        // linear-samples the depth image), and the image-format query
        // prices the sample counts an MSAA depth target may be created
        // at (vkCreateImage at an unlisted count fails).
        {
            VkFormatProperties depth24Props = {};
            vkGetPhysicalDeviceFormatProperties(physicalDevice, VK_FORMAT_D24_UNORM_S8_UINT, &depth24Props);
            const VkFormatFeatureFlags depth24Need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                                     VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                                     VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                                     VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                                     VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            VkImageFormatProperties depth24ImageProps = {};
            const VkResult depth24ImageRes = vkGetPhysicalDeviceImageFormatProperties(
                physicalDevice, VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL,
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                0, &depth24ImageProps);
            capabilities.depth24SampleCounts =
                depth24ImageRes == VK_SUCCESS ? uint32_t(depth24ImageProps.sampleCounts) : 0;
            capabilities.depth24UnormS8 =
                (depth24Props.optimalTilingFeatures & depth24Need) == depth24Need &&
                (capabilities.depth24SampleCounts & VK_SAMPLE_COUNT_1_BIT) != 0;
        }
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
