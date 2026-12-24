// Clean picture path, slice 1 (F28): one composed frame, correct by
// construction, reusing only pieces already proven in this harness.
//
// Contract (see CLEAN_PICTURE_PATH.md for the design and the proof
// each rule rests on):
//  1. Winding/frontFace consistent: guest-clockwise (window y-down)
//     triangles under cull-back mode_control 0b110, relying on the
//     pipeline.cpp Vulkan frontFace swap (F24 leg 6). No negative-
//     height viewport is introduced, so orientation/present stay as
//     proven; the swap is the single compensation point.
//  2. Descriptor write-before-bind, or rebind after write: a texture
//     first bound mid-frame gets its slot written and the heap
//     rebound before the draw that samples it (F21). F28 asserts the
//     slot-write and rebind counters move in the composed frame.
//  3. Staging upload coherent + barriers: guest bytes are uploaded
//     through the engine's Upload/FlushTextureFillsLocked path in
//     the same command list as the sampling draw; colour landing
//     exact in that frame is the proof (F17/F20/F27 shape).
//  4. BC3 atlas AAAA only via the decoder verdict: colour endpoints
//     all zero => decoded RGB exactly 0 => mask, AAAA view, whatever
//     the alpha density (F26 + 569 sparse-glyph correction). Colour-
//     present atlases keep identity. No raw half-nonzero heuristics.
//  5. UI is prim-4, composite is prim-13, in ONE frame with no
//     clear or present between them: prim-13 movie composite first
//     (dedicated child image, F27), prim-4 textured UI quad over it.
//     Every earlier fixture cleared+presented per draw; composition
//     itself is what this slice adds.
//
// Expected picture: right half = movie fill pinned R/B (200,100,50);
// left half = BC3 AAAA grey 238 x tint (255,128,64) = ~(238,119,60)
// (force-opaque passthrough, F7/F10, so no blend arithmetic).
#pragma once

namespace clean_picture {

struct Rgb {
  double r, g, b;
};

inline constexpr Rgb kMovie{200.0, 100.0, 50.0};   // F27 pinned R/B
inline constexpr Rgb kUiTinted{238.0, 119.0, 60.0};  // F4 tint x AAAA
inline constexpr Rgb kFrameMean{219.0, 109.0, 55.0};  // half + half
inline constexpr double kTolerance = 10.0;
// Slice 2 (F29) host composite/UI layer expectations.
inline constexpr Rgb kCleanUiOpaque{255.0, 128.0, 64.0};
inline constexpr Rgb kCleanUiHalfBlack{128.0, 128.0, 128.0};
// draw_const green lands at 127 through the final RT/scan-out (F29 red run 67).
inline constexpr Rgb kCleanUiHalfGreen{128.0, 191.0, 128.0};
inline constexpr Rgb kCleanBaseGreen{0.0, 127.0, 0.0};

inline bool NearRgb(double r, double g, double b, Rgb want) {
  auto near = [](double v, double w) { return v > w - kTolerance && v < w + kTolerance; };
  return near(r, want.r) && near(g, want.g) && near(b, want.b);
}

}  // namespace clean_picture
