// Perf beyond F43 (2026-12-25): pure decisions for GPU-untiling
// tiled texture levels on the Vulkan backend. Header-only and
// dependency-free so the host harness (F46) proves the exact logic
// the device path calls.
//
// The waste, by construction: Upload's GPU untile (stream_convert_cs
// untiles a level from a straight CPU copy of its tiled storage,
// about a quarter of the CPU untile's time -- textures.cpp, run
// 8b92fd2c: CPU untiling was 35-48 ms of each burst's 36-69 ms of
// uploads) was gated IsDeko3D() in both textures.cpp and draw.cpp
// (UntileFromGuestLocked), so the Android/Vulkan build CPU-untiled
// every large tiled level of every streaming burst on the render
// thread and its two helpers. Nothing in the path is deko3d-only:
// BuildStreamConvertPipeline builds the pipeline on every backend
// (video.cpp, SPIR-V blob included), the dest buffer is a plain
// storage buffer with TRANSFER_SRC|DST on Vulkan (plume_vulkan.cpp
// DEFAULT heap), buffer barriers stay maximal generic access with
// tracked src stages (F43 narrowed image barriers only), and the
// descriptor set is three plain storage buffers, recreated and the
// old one retired whenever a bound buffer changes
// (StreamConvertDestLocked). D3D12 stays on the CPU path: its
// barrier/copy semantics for this sequence are unproven here, and
// the phone is not D3D12.
//
// Level eligibility is the deko3d rule unchanged: at least 64 KiB
// of guest blocks (smaller levels cost less on the CPU than a
// dispatch) and a power-of-two block size the kernel's log2 field
// can name (4..16 bytes). The caller keeps its other conditions
// (tiled, copy conversion, no picture/defer/3D/stacked).
#pragma once

#include <cstdint>

namespace tw2_gpu_untile {

// Mirrors renut::gpu::Backend without depending on it.
enum class Backend { D3D12, Vulkan, Deko3D };

// GPU untile runs on the Vulkan-shaped backends (Vulkan and
// deko3d, which takes Vulkan's binding way); D3D12 and the
// tw2-no-gpu-untile.txt opt-out keep the CPU untile.
inline bool BackendOn(Backend backend, bool opt_out) {
  return !opt_out && backend != Backend::D3D12;
}

// Export-window untile (PlanExportUntile: a pending memexport level
// untiled straight from its window, skipping the draw's wait for the
// results to reach guest memory) was deko3d-only. The dispatch itself
// is not: UntileFromExportLocked has no backend gate and already runs
// on Vulkan for guest levels (source = the stream buffer), and
// ConvertExportedStreamsLocked / SeedFromPendingExportsLocked already
// read pending windows on Vulkan through the same descriptor set,
// shader source indexing and COMPUTE barrier. Two Vulkan conditions
// are load-bearing, though: the kernel's memexport stores must land
// in the window, which needs the real binding-6 SSBO (real_ssbo;
// without it binding 6 is the dummy and the window holds only its
// seed, so skipping the wait would sample pre-kernel bytes), and the
// window must lie inside binding 6's 128 MiB range cap
// (BindDrawStorageLocked; stores past it are lost, and the
// stream-convert set binds the whole buffer with no cap of its own).
// deko3d keeps its direct/zero-copy windows uncapped; D3D12 and the
// tw2-no-gpu-untile.txt opt-out keep the wait + guest upload.
inline bool ExportWindowOn(Backend backend, bool opt_out, bool real_ssbo) {
  if (opt_out || backend == Backend::D3D12)
    return false;
  return backend == Backend::Deko3D || real_ssbo;
}

inline constexpr uint64_t kExportWindowMaxBytes = 128ull << 20;

inline bool ExportWindowRangeOk(Backend backend, uint64_t offset, uint64_t size) {
  return backend != Backend::Vulkan ||
         (offset <= kExportWindowMaxBytes && size <= kExportWindowMaxBytes - offset);
}

inline constexpr uint64_t kMinLevelBytes = 64u << 10;

// One level's guest-block bytes and block size against the
// kernel's limits (log2 block bytes 2..4 in UntileFromExportLocked).
inline bool LevelEligible(uint64_t level_bytes, uint32_t block_bytes) {
  const bool pow2 = block_bytes != 0 && (block_bytes & (block_bytes - 1)) == 0;
  return level_bytes >= kMinLevelBytes && pow2 && block_bytes >= 4 &&
         block_bytes <= 16;
}

}  // namespace tw2_gpu_untile
