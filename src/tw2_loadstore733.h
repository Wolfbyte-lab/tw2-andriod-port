// work733 (movement/GPU): pure load/store/liveness decisions for the
// plume Vulkan backend. Header-only and dependency-free so a host
// harness proves the exact logic the device path calls (the
// tw2_clear_load.h pattern).
//
// The contract this encodes (see plume_vulkan.cpp for the recording
// side and report.md for the safety argument per attachment class):
//   clear        -> loadOp CLEAR            (existing clear-load)
//   preserve     -> loadOp/storeOp NONE_EXT (existing work689)
//   discard      -> loadOp DONT_CARE        (caller: contents undefined)
//   storeDiscard -> storeOp DONT_CARE       (caller: dead after pass)
//   clear-only flush, untouched attachment -> NONE_EXT (contents
//                    survive; the flush pass provably contains no draw)
// Precedence is by strength of the caller's promise about contents:
// a clear defines them, preserve keeps them, discard drops them.
// NONE therefore wins over discard/storeDiscard (contents survive),
// and a clear wins over discard (the clear value is the content).
// Without VK_EXT_load_store_op_none the NONE bits are dropped and
// the attachment falls back to LOAD+STORE exactly -- never DONT_CARE,
// because preserve/clear-only promised the contents survive.
#pragma once

#include <cstdint>

namespace tw2_loadstore733 {

inline constexpr uint32_t kDepthBit = 1u << 31;
inline constexpr uint32_t ColorBit(uint32_t index) { return 1u << index; }

// Every attachment bit of a framebuffer with color_count colours
// (depth bit included only when has_depth). Colour counts above 31
// cannot be masked; plume framebuffers never approach that (the
// clear-load deferral already caps at 16), and callers mask-check.
inline uint32_t AllAttachmentBits(uint32_t color_count, bool has_depth) {
  uint32_t bits = 0;
  for (uint32_t i = 0; i < color_count && i < 31; i++)
    bits |= ColorBit(i);
  if (has_depth)
    bits |= kDepthBit;
  return bits;
}

struct Masks {
  uint32_t clear = 0;
  uint32_t none = 0;          // NONE_EXT load+store (preserve)
  uint32_t discard = 0;       // DONT_CARE load
  uint32_t store_discard = 0; // DONT_CARE store
};

// Resolve the four pending masks of one pass begin into the variant
// render pass's masks. clear_only_flush: this begin is the
// endActiveRenderPass flush of a deferred clear, so no draw will be
// recorded into the pass; every attachment the clear does not touch
// is untouched for the whole pass and may go NONE (load+store
// elided, contents preserved) instead of LOAD+STORE.
inline Masks ResolveMasks(uint32_t clear, uint32_t none, uint32_t discard,
                          uint32_t store_discard, bool clear_only_flush,
                          uint32_t all_bits, bool load_store_op_none_supported,
                          bool discard_load_enabled, bool store_discard_enabled,
                          bool clear_only_none_enabled) {
  Masks out;
  out.clear = clear & all_bits;
  out.none = none & all_bits & ~out.clear;
  if (clear_only_flush && clear_only_none_enabled)
    out.none |= all_bits & ~out.clear;
  // work788: suppression is decided by the none promise itself, not
  // by whether NONE_EXT can honour it. Dropping out.none first let
  // discard/store-discard resurrect as DONT_CARE on devices without
  // the extension, destroying contents preserve/clear-only promised
  // would survive (the contract at the top of this header).
  const uint32_t promised = out.none;
  if (!load_store_op_none_supported)
    out.none = 0;
  out.discard =
      discard_load_enabled ? (discard & all_bits & ~out.clear & ~promised) : 0;
  out.store_discard =
      store_discard_enabled ? (store_discard & all_bits & ~promised) : 0;
  return out;
}

struct Rect {
  int32_t left = 0, top = 0, right = 0, bottom = 0;
  bool Empty() const { return right <= left || bottom <= top; }
  uint64_t Area() const {
    return Empty() ? 0 : uint64_t(right - left) * uint64_t(bottom - top);
  }
};

// Clamp to the framebuffer extent. A scissor may overshoot or start
// negative; the render area must lie inside the framebuffer.
inline Rect ClampToFramebuffer(Rect r, uint32_t width, uint32_t height) {
  if (r.left < 0) r.left = 0;
  if (r.top < 0) r.top = 0;
  if (r.right > int32_t(width)) r.right = int32_t(width);
  if (r.bottom > int32_t(height)) r.bottom = int32_t(height);
  if (r.right < r.left) r.right = r.left;
  if (r.bottom < r.top) r.bottom = r.top;
  return r;
}

inline bool RectWithin(Rect inner, Rect outer) {
  return inner.left >= outer.left && inner.top >= outer.top &&
         inner.right <= outer.right && inner.bottom <= outer.bottom;
}

inline bool CoversFramebuffer(Rect r, uint32_t width, uint32_t height) {
  return r.left <= 0 && r.top <= 0 && r.right >= int32_t(width) &&
         r.bottom >= int32_t(height);
}

// The render area a pass may begin with. Tightening to the bound
// scissor is exact only when every write the pass can record is
// scissor-clipped to it: the caller (plume) guarantees that by
// ending the pass before any scissor expansion or clear rect
// outside the area, and by never tightening when a full-framebuffer
// clear rides the begin (the clear must cover every texel) or when
// no scissor was set since the framebuffer was bound (a stale
// scissor from another target must not clip this one). Returns the
// full framebuffer rect whenever tightening is not proven.
inline Rect RenderAreaFor(bool enabled, bool scissor_valid, Rect scissor,
                          bool full_clear_pending, uint32_t width,
                          uint32_t height) {
  const Rect full{0, 0, int32_t(width), int32_t(height)};
  if (!enabled || !scissor_valid || full_clear_pending || width == 0 ||
      height == 0)
    return full;
  const Rect clamped = ClampToFramebuffer(scissor, width, height);
  if (clamped.Empty())
    return full;
  return clamped;
}

// Pre-UBWC attachment bytes actually moved when load/store ops apply
// only inside render_area (the [gpu-passes] accounting estimate).
inline uint64_t BytesInArea(uint64_t full_bytes, Rect render_area,
                            uint32_t width, uint32_t height) {
  const uint64_t fb_area = uint64_t(width) * uint64_t(height);
  if (fb_area == 0)
    return full_bytes;
  const uint64_t area = render_area.Area();
  if (area >= fb_area)
    return full_bytes;
  return full_bytes * area / fb_area;
}

} // namespace tw2_loadstore733
