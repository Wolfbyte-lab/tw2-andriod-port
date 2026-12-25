// Perf beyond 576 (2026-12-25): pure decisions for the clear-load
// render-pass variant in plume_vulkan.cpp. Header-only and
// dependency-free so the host harness (F40) proves the exact logic the
// device path calls.
//
// The waste, by construction: every plume framebuffer render pass uses
// loadOp LOAD for every attachment, and a pass begins lazily at the
// first draw/clear after a target switch, barrier or copy. When that
// first op is a clear covering the whole framebuffer, the driver first
// loads the attachment (on the tile-based Adreno 640: system memory
// into tile/GMEM) and the clear then overwrites every texel of it --
// the loaded values are discarded unread. Deferring such a clear to
// vkCmdBeginRenderPass with loadOp CLEAR on a compatible variant pass
// produces the identical picture (same clear value, same full
// renderArea, storeOp/layouts/subpass unchanged; Vulkan render-pass
// compatibility does not require matching load/store ops) without the
// load. Uncleared attachments keep LOAD in the variant, so partial
// attachment coverage (colour cleared, depth preserved, MRT subset)
// is still exact.
#pragma once

#include <cstdint>

namespace tw2_clear_load {

// Attachment mask bit for colour attachment i; depth gets its own bit
// far above any colour count plume will defer (capped below).
inline constexpr uint32_t kDepthBit = 1u << 31;
inline constexpr uint32_t kMaxDeferredColors = 16;

inline uint32_t ColorBit(uint32_t index) { return 1u << index; }

// A clear rect (already in framebuffer pixels) covers the whole
// framebuffer. Overshoot counts: vkCmdClearAttachments clips to the
// render area, and the variant clears exactly the framebuffer, so the
// visible result is the same. Undershoot on any side does not: the
// uncovered texels must keep their loaded values.
inline bool RectCoversFramebuffer(int32_t left, int32_t top, int32_t right,
                                  int32_t bottom, uint32_t width,
                                  uint32_t height) {
  return width != 0 && height != 0 && left <= 0 && top <= 0 &&
         right >= int32_t(width) && bottom >= int32_t(height);
}

// Colour clear may be deferred into the pass begin only when no pass
// is active yet (a mid-pass clear must stay a clear-attachments op:
// the load already happened) and it covers every texel.
inline bool CanDeferColorClear(bool pass_active, bool covers_framebuffer,
                               uint32_t attachment_index,
                               uint32_t color_count, bool opt_out) {
  return !opt_out && !pass_active && covers_framebuffer &&
         color_count <= kMaxDeferredColors &&
         attachment_index < color_count;
}

// Depth/stencil: loadOp CLEAR clears both aspects with the one clear
// value, so deferral is exact only when both aspects are cleared, or
// the format has no stencil to preserve. A read-only depth attachment
// (load/store NONE variant) is never deferred: clearing it was not
// the shape that pass was built for.
inline bool CanDeferDepthClear(bool pass_active, bool covers_framebuffer,
                               bool clear_depth, bool clear_stencil,
                               bool format_has_stencil, bool depth_read_only,
                               bool has_depth, bool opt_out) {
  return !opt_out && !pass_active && covers_framebuffer && has_depth &&
         !depth_read_only && clear_depth &&
         (clear_stencil || !format_has_stencil);
}

// Attachment index of the depth clear value in the begin-info array:
// colour attachments first (in framebuffer order), depth last -- the
// order VulkanFramebuffer builds its attachment descriptions in.
inline uint32_t DepthClearValueIndex(uint32_t color_count) {
  return color_count;
}

// Bytes of attachment load one deferred clear avoids, before UBWC /
// tile compression: the whole attachment at its sample count. This is
// an upper bound on traffic, used only for the engagement counter.
inline uint64_t LoadBytesAvoided(uint32_t width, uint32_t height,
                                 uint32_t bytes_per_texel, uint32_t samples) {
  return uint64_t(width) * uint64_t(height) * uint64_t(bytes_per_texel) *
         uint64_t(samples == 0 ? 1 : samples);
}

}  // namespace tw2_clear_load
