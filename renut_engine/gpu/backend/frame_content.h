// Frame-content measurement shared constants + CPU reduction.
// The GPU side is host_shaders/frame_content_cs.glsl; recording/harvest live
// in present.cpp, pipeline/buffers in video.cpp. Design: no new submit, no
// new wait - the dispatch rides the frame's own command list and harvests
// one present later at the ring's existing fence wait, so it cannot freeze
// the phone the way the old frame-readback probe did.
#pragma once

#include <cstdint>

namespace renut::gpu::frame_content {

constexpr uint32_t kTilesX = 16, kTilesY = 16, kTiles = kTilesX * kTilesY;  // 256
constexpr uint32_t kTileWords = 12;                       // sum4 max4 lit rgb_nz a_nz texels
constexpr uint32_t kBlockWords = 4 + kTiles * kTileWords; // 3076 (header + tiles)
constexpr uint32_t kTargets = 3, kVariants = 3, kBlocks = kTargets * kVariants;  // 9: primary, alt, resolve-source
constexpr uint32_t kBufferBytes = 128 * 1024;             // 9*3076*4 = 110,736 <= 131,072
constexpr uint32_t BlockOffsetWords(uint32_t target, uint32_t variant) {
  return (target * kVariants + variant) * kBlockWords;
}

// Matches layout(push_constant) in host_shaders/frame_content_cs.glsl.
struct Push {
  uint32_t tex_index, raw_index, sampler_index;
  uint32_t src_w, src_h;
  uint32_t out_offset;   // word offset of this block
  uint32_t seq;          // canary
  uint32_t variant;      // 0 sampled, 1 texelFetch, 2 raw texelFetch
  float scale_x, scale_y, trans_x, trans_y;  // RecordScanOut's transform
};
static_assert(sizeof(Push) == 48);

struct BlockStats {
  bool canary_ok = false;
  double mean[4] = {};
  uint32_t maxv[4] = {};
  uint64_t lit = 0, rgb_nz = 0, a_nz = 0, texels = 0;
  uint32_t tile_lit16[kTiles] = {};  // lit fraction in 16ths, for the map
};

// Pure CPU reduction of one block; used by harvest and by the lavapipe test.
// A canary mismatch means the dispatch did not run as recorded (or the host
// read was stale): the caller must not interpret the zeros.
inline BlockStats ReduceBlock(const uint32_t *words, uint32_t expect_seq, uint32_t expect_variant) {
  BlockStats st;
  if (!words || words[0] != expect_seq || words[1] != expect_variant || words[2] != kTiles)
    return st;
  st.canary_ok = true;
  uint64_t sum[4] = {};
  for (uint32_t tile = 0; tile < kTiles; ++tile) {
    const uint32_t *t = words + 4 + tile * kTileWords;
    for (int c = 0; c < 4; ++c) {
      sum[c] += t[c];
      if (t[4 + c] > st.maxv[c])
        st.maxv[c] = t[4 + c];
    }
    st.lit += t[8];
    st.rgb_nz += t[9];
    st.a_nz += t[10];
    st.texels += t[11];
    st.tile_lit16[tile] = t[11] ? uint32_t((uint64_t(t[8]) * 16) / t[11]) : 0;
    if (st.tile_lit16[tile] > 15)
      st.tile_lit16[tile] = 15;
  }
  if (st.texels)
    for (int c = 0; c < 4; ++c)
      st.mean[c] = double(sum[c]) / double(st.texels);
  return st;
}

}  // namespace renut::gpu::frame_content
