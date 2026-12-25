// Perf round 2 (2026-12-25, after the flag TTL cache): pure decisions for
// (a) duplicate full-screen colour-resolve dedupe, (b) the swapchain
// extent cap, (c) the logging-diet throttle shape, (d) the swapchain
// image-count request (no ratchet). Kept header-only and
// dependency-free so the host harness (F36) proves the exact logic the
// device paths call: draw.cpp (dedupe), renut_window.cpp (cap),
// present.cpp (diet counters are audited against these periods).
#pragma once

#include <cstdint>

namespace tw2_perf_round2 {

// ---- (a) Resolve dedupe -------------------------------------------------
// Colour resolve-skip was hard-disabled (`if (false && ...)`, "radical:
// colour resolve never skipped") during the black-screen hunt. The
// signature (draw.cpp ResolveSignature) already mixes the source surface
// identity, generation, writes counter, format word, source rect, dest
// point/level/slice, sample-select + clear flags and scale, and it is
// stored only after the copy is queued; uploads and the early-upscale /
// FSR copies reset it. Round 2 re-enables skipping ONLY for the shape
// that is both provably identical and worth a full-screen copy:
//   * the resolve covers the whole source surface and the whole dest
//     texture at (0,0), level/slice/z 0 (no partial-rect state to go
//     stale, no mip/slice bookkeeping skipped);
//   * no resolve-and-clear flags: the first resolve's clear changes the
//     source content without necessarily moving `writes`, so a second
//     identical-signature resolve after a clear is NOT the same picture;
//   * signature nonzero and equal (same surface, generation and writes:
//     no draw/clear/upscale touched the source since the stored copy);
//   * dest content lives in its own texture (no colour hand-over / held
//     image aliasing a surface that may have moved on);
//   * no probe/opt-out flag files (resolve-magenta paints the source;
//     tw2-no-resolve-dedupe.txt is the same-APK A/B opt-out).
struct ResolveDedupeInput {
  bool fits = false;
  bool whole_source = false;   // src rect == whole surface
  bool whole_dest = false;     // dest point (0,0), rect == whole dest
  uint32_t dest_level = 0;
  uint32_t dest_slice = 0;
  uint32_t dest_z = 0;
  uint32_t flags = 0;          // resolve flags; 0x300 = resolve-and-clear
  uint64_t signature = 0;
  uint64_t stored_signature = 0;
  bool dest_handed_over = false;  // handed_from / held_current
  bool resolve_skip_on = false;   // tw2de_renut_resolve_skip cvar
  bool opt_out_flag = false;      // tw2-no-resolve-dedupe.txt
  bool probe_flag = false;        // tw2-resolve-magenta.txt
};

inline bool ShouldSkipColourResolve(const ResolveDedupeInput &in) {
  return in.fits && in.whole_source && in.whole_dest && in.dest_level == 0 &&
         in.dest_slice == 0 && in.dest_z == 0 && (in.flags & 0x300u) == 0 &&
         in.signature != 0 && in.signature == in.stored_signature &&
         !in.dest_handed_over && in.resolve_skip_on && !in.opt_out_flag &&
         !in.probe_flag;
}

// Bytes of GPU traffic one skipped resolve saves: read the source rect
// and write the dest rect, same texel count and (for the copy paths)
// same host format size. MSAA sources read `samples` texels per output.
inline uint64_t ResolveTrafficBytes(uint32_t width, uint32_t height,
                                    uint32_t bytes_per_texel,
                                    uint32_t samples) {
  const uint64_t texels = uint64_t(width) * uint64_t(height);
  return texels * uint64_t(bytes_per_texel) * uint64_t(samples + 1);
}

// ---- (b) Swapchain cap --------------------------------------------------
// The guest picture is 1280x720; presenting it into a 2400x1080 panel
// swapchain makes the scan-out quad, the letterbox clear and the
// compositor all work at panel size (2.59 Mpx) for a 0.92 Mpx picture.
// Cap the buffer extent to fit a 1280x720 box PRESERVING the window
// aspect: ANativeWindow_setBuffersGeometry + SurfaceFlinger scale the
// buffer to the window frame, so a 16:9 buffer on a 20:9 frame would be
// stretched; a same-aspect 1280x576 buffer scales uniformly and the
// present letterbox inside it stays correct. Never upscale a smaller
// window; even dimensions (some drivers dislike odd swapchain extents).
struct Extent {
  uint32_t width = 0;
  uint32_t height = 0;
};

inline Extent CapSwapchainExtent(uint32_t width, uint32_t height,
                                 uint32_t cap_width = 1280,
                                 uint32_t cap_height = 720) {
  if (width == 0 || height == 0 || cap_width == 0 || cap_height == 0)
    return {width, height};
  if (width <= cap_width && height <= cap_height)
    return {width, height};
  // scale = min(cap_w/width, cap_h/height), in fixed point to stay exact
  // for the common ratios (2400x1080 -> 1280x576, 1920x1080 -> 1280x720).
  const uint64_t scale_w = (uint64_t(cap_width) << 32) / width;
  const uint64_t scale_h = (uint64_t(cap_height) << 32) / height;
  const uint64_t scale = scale_w < scale_h ? scale_w : scale_h;
  uint32_t w = uint32_t(((uint64_t(width) * scale) + (1ull << 31)) >> 32);
  uint32_t h = uint32_t(((uint64_t(height) * scale) + (1ull << 31)) >> 32);
  if (w > cap_width) w = cap_width;
  if (h > cap_height) h = cap_height;
  w &= ~1u;
  h &= ~1u;
  if (w < 2) w = 2;
  if (h < 2) h = 2;
  return {w, h};
}

// ---- (c) Logging diet ---------------------------------------------------
// The diet shipped in 2d579f6/27d5403, as periods the harness pins so a
// later edit cannot silently re-flood the present path: the present 1 s
// line stays (the FPS proof), its five detail lines every 10th tally,
// draw/movie/resolve tallies every 5 s, the guest-thread dump every
// 60 s, descriptor null-slot lines 1-in-600 after the first 64, and the
// texture-periodic scans opt-in only (tw2-texture-periodic.txt).
inline bool DietDue(uint64_t count, uint64_t period) {
  return period != 0 && (count % period) == 0;
}
constexpr uint64_t kPresentDetailPeriod = 10;    // tallies (1 s each)
constexpr uint64_t kTallyPeriodMs = 5000;        // draw/movie/resolve
constexpr uint64_t kGuestDumpPeriodMs = 60000;   // guest-thread dump
constexpr uint64_t kDescriptorNullPeriod = 600;  // after first 64 lines

// ---- (d) Swapchain image count: requested vs retrieved --------------
// plume_vulkan resize() used desc.textureCount for both sides of
// vkCreateSwapchainKHR: minImageCount = desc.textureCount, then the
// retrieved count was stored back into desc.textureCount. A driver may
// return more images than the minimum requested, so every rebuild
// requested at least the previous actual count and could be handed
// more again -- build 572's log ratcheted 4 -> 6 -> 11 images across
// rotation/recording rebuilds. At FIFO ~5 fps that is memory and
// latency headroom, not black frames, but it never comes back down.
// Keep the two counts separate: `requested` is fixed at creation
// (clamped once, as before) and only re-clamped against the current
// surface's bounds at each resize; `actual` is whatever the driver
// handed back and is what getTextureCount()/textures[] describe.
// Recording a retrieved count must never move the request.
struct SwapchainImageCounts {
  uint32_t requested = 0;
  uint32_t actual = 0;

  // minImageCount for the next vkCreateSwapchainKHR. Surface bounds
  // still win (a new surface may floor/ceil differently); a
  // maxImageCount of 0 means no upper limit (Vulkan spec), and a
  // degenerate max below min is ignored in favour of the floor.
  uint32_t RequestForCreate(uint32_t surface_min,
                            uint32_t surface_max) const {
    uint32_t request = requested < surface_min ? surface_min : requested;
    if (surface_max != 0 && surface_max >= surface_min &&
        request > surface_max)
      request = surface_max;
    return request;
  }

  void RecordRetrieved(uint32_t retrieved) { actual = retrieved; }
};

}  // namespace tw2_perf_round2
