# Clean picture path — design + slice 1 (F28)

2026-12-24. Experiment branch only; no ci/APK change. Build 569 was
black on device with the whole bundle engaged, so this is not another
guess-fix: it is the first slice of a picture path assembled only from
pieces already proven in this harness, composed the way a real frame
composes them, with the composition itself under test.

## Why a new slice

F1–F27 each clear, draw once (or one chain), present, and read back.
That proves the pieces in isolation: cull/frontFace (F24), descriptor
rebind-after-write (F21), movie gate + dedicated upload child
(F20/F27), BC3 decoder + AAAA (F26), staging upload landing
(F17/F20), prim-4 UI and prim-13 composite coverage (F24 leg 6).
What was never proven is one frame: composite + UI in a single
command list, no clear/present between, fresh texture first-bound
mid-frame, movie re-uploaded after a resolve overwrote its alias.
F28 is exactly that frame, and nothing else new.

## Correct-by-construction rules

1. **Winding/frontFace consistent.** Guest-clockwise (window y-down)
   geometry, cull-back `mode_control 0b110` on both draws, relying on
   the single compensation point already in `pipeline.cpp` (Vulkan
   frontFace swap for the positive-height viewport, F24 leg 6
   red→green). Deliberately no negative-height viewport: that would
   flip orientation and invalidate the proven present/scan-out shape
   for zero gain while the swap is exact.
2. **Descriptor write-before-bind / rebind-after-write.** The UI atlas
   is first bound mid-frame, after the composite draw has bound the
   heap. F28 asserts `descriptor_slot_writes` and
   `descriptor_rebinds` both advance during the frame (F21 mechanism),
   so the recorded stream re-emits descriptor state before the UI
   draw samples the new slot. No update-after-bind is assumed.
3. **Staging upload coherent + barriers.** Movie fill and atlas bytes
   go through the engine upload path (`FlushTextureFillsLocked` after
   each draw, as `draw_only` does) in the same command list as the
   sampling draws. Exact colour in that same frame is the landing
   proof; no flush is added (staging ring is HOST_COHERENT on the
   device, copy-landing verdict — a flush would be dead code).
4. **BC3 atlas AAAA via decoder verdict only.** F28 runs
   `DecodeBc3AtlasBlocks` on the exact guest bytes and asserts
   MaskByDesign (colour endpoints all zero ⇒ decoded RGB exactly 0,
   any alpha density — the 569 sparse-glyph correction) before the
   draw samples the AAAA view. Colour-present atlases keep identity
   (F26 leg b). No raw half-nonzero heuristic anywhere in the slice.
5. **UI prim-4 + composite prim-13, one frame.** Prim-13 fullscreen
   composite samples the movie dedicated child (F27: non-RT,
   single-level, R/B pinned) after a black resolve overwrote the
   alias and a new picture seq re-armed the gate (F20). Prim-4 UI
   quad (left half, textured, tinted) draws over it with no clear
   between. Force-opaque passthrough (F7/F10) means the expected
   picture needs no blend arithmetic.

## Expected picture (asserted, region-wise)

- Right quarter: movie (200,100,50) pinned R/B.
- Left quarter: AAAA grey 238 × tint (255,128,64) ≈ (238,119,60).
- Frame mean ≈ (219,109,55); left R exceeds right R by >20, so a
  culled UI leg, a black movie leg, or a culled composite each fail
  a different assert. Second identical frame holds colour (journal
  copy cycle + steady-state descriptors).

## What this does not prove

Lavapipe is not Turnip; guest `mode_control`/VS constants/PS bodies
on device remain unmeasured (569 falsified the bundle as sole root);
nothing here ships to ci or an APK. The slice is a regression floor:
any future clean-path change (viewport, descriptor, upload, atlas,
composite) must keep F28 green, and new slices (scene prim-4 into
HDR → resolve → composite; exposure 1×1; packed-position UI) compose
onto this frame instead of adding isolated fixtures.
