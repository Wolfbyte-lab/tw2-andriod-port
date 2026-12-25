// Perf beyond 578 (2026-12-25): pure decisions for lean Vulkan
// barriers in plume_vulkan.cpp. Header-only and dependency-free so
// the host harness (F43) proves the exact logic the device path
// calls.
//
// The waste, by construction (perf-next575-verdict item 2): every
// plume barriers() call records src/dst access MEMORY_READ|WRITE and
// dst stage BOTTOM_OF_PIPE|declared, whatever the layouts. A
// read-only -> read-only transition (SHADER_READ <-> COPY_SOURCE in
// the resolve/present chains, several per menu frame) therefore
// claims writes may be outstanding on both sides: the driver must
// flush/invalidate as if a write happened, and BOTTOM in the dst
// mask serialises every following stage behind it. Two reads need
// no flush, no invalidation and no ordering beyond the layout
// transition itself -- the same fact the deko3d barrier-lean path
// already relies on (textures.cpp/surfaces.cpp ReadOnlyLayout).
//
// The narrowing is direction-only, deliberately: access masks stay
// generic (MEMORY_READ for a read-only side, MEMORY_READ|WRITE
// otherwise, 0 from UNKNOWN/UNDEFINED whose contents the transition
// discards anyway), because generic access is valid in every stage
// while specific access (COLOR_ATTACHMENT_WRITE etc.) is not --
// callers declare stages for the next use, not always the stage the
// previous write ran in (COMPUTE-declared COLOR_WRITE exists), and
// maximal generic masks were masking exactly that. Layouts that can
// be written (COLOR/DEPTH_WRITE, COPY/RESOLVE_DEST, GENERAL,
// PRESENT) keep the maximal mask on both sides, so every real
// write->read flush/invalidate is unchanged. Buffer barriers keep
// maximal access (no layout to derive direction from).
//
// dst stage: BOTTOM_OF_PIPE is dropped when the caller declared
// stages for the next use (every caller does: GRAPHICS/COPY/
// COMPUTE; COPY includes HOST). It is kept when no stage was
// declared and when any target layout is PRESENT, whose reader is
// the present engine, not a pipeline stage -- the present
// transition stays byte-identical to before.
#pragma once

namespace tw2_lean_barrier {

// What access mask one side of an image barrier records.
enum class Access {
  Maximal,   // MEMORY_READ | MEMORY_WRITE (the old mask)
  ReadOnly,  // MEMORY_READ only: this side cannot have written
  None,      // 0: contents discarded (old layout UNKNOWN)
};

// src side: the layout the image is leaving. Read-only layouts
// (SHADER_READ, DEPTH_READ, COPY_SOURCE, RESOLVE_SOURCE -- the
// caller classifies, mirroring ReadOnlyLayout) hold no writes to
// flush. UNKNOWN leaves UNDEFINED: nothing to make available.
inline Access SrcAccess(bool old_read_only, bool old_unknown, bool opt_out) {
  if (opt_out)
    return Access::Maximal;
  if (old_unknown)
    return Access::None;
  return old_read_only ? Access::ReadOnly : Access::Maximal;
}

// dst side: the layout the image is entering. Entering a read-only
// layout, only reads must see the writes the src side flushed;
// claiming a following write forces a needless invalidation.
inline Access DstAccess(bool new_read_only, bool opt_out) {
  if (opt_out)
    return Access::Maximal;
  return new_read_only ? Access::ReadOnly : Access::Maximal;
}

// Drop BOTTOM_OF_PIPE from the dst stage mask only when the
// declared stages name the next use and no target is PRESENT.
inline bool DropDstBottom(bool stages_declared, bool any_present,
                          bool opt_out) {
  return !opt_out && stages_declared && !any_present;
}

}  // namespace tw2_lean_barrier
