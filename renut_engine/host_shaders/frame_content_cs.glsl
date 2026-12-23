#version 450
#extension GL_EXT_samplerless_texture_functions : enable
// Frame-content measurement (present.cpp FrameContentRecordLocked):
// 16x16 tiles over the source region, per-tile sum/max/lit counts into a
// host-visible storage buffer. Variant 0 samples exactly as scan-out does
// (same descriptor slot, linear-clamp sampler slot, scale/translate push),
// variant 1 texelFetch through the same slot, variant 2 texelFetch through
// a raw identity-view slot. No atomics, no subgroup ops, uniform control
// flow (variant/indices are push constants).
// Build: glslangValidator -V --target-env vulkan1.0 -S comp
//        frame_content_cs.glsl -o frame_content_cs.spv
//        (add -DTW2_FRAME_CONTENT_MS for the multisampled twin)
// Then embed with harness/repro/embed_spirv.py; do not hand-patch bytes.
layout(local_size_x = 64) in;
#if defined(TW2_FRAME_CONTENT_MS)
layout(set = 0, binding = 0) uniform texture2DMS g_Tex[8192];
#else
layout(set = 0, binding = 0) uniform texture2D g_Tex[8192];
layout(set = 1, binding = 0) uniform sampler g_Smp[256];
#endif
layout(set = 2, binding = 0, std430) buffer Out { uint words[]; } g_Out;
layout(push_constant) uniform Push {
  uint tex_index;
  uint raw_index;
  uint sampler_index;
  uint src_w;
  uint src_h;
  uint out_offset;
  uint seq;
  uint variant;
  float scale_x;
  float scale_y;
  float trans_x;
  float trans_y;
} pc;

vec4 fetch_texel(ivec2 p) {
#if defined(TW2_FRAME_CONTENT_MS)
  // No sampler for MS images: variants 0 and 1 are both sample 0.
  return texelFetch(g_Tex[pc.variant == 2u ? pc.raw_index : pc.tex_index], p, 0);
#else
  if (pc.variant == 0u) {
    vec2 uv = vec2((float(p.x) + 0.5) / float(pc.src_w),
                   (float(p.y) + 0.5) / float(pc.src_h));
    uv = uv * vec2(pc.scale_x, pc.scale_y) + vec2(pc.trans_x, pc.trans_y);
    return textureLod(sampler2D(g_Tex[pc.tex_index], g_Smp[pc.sampler_index]), uv, 0.0);
  }
  return texelFetch(g_Tex[pc.variant == 2u ? pc.raw_index : pc.tex_index], p, 0);
#endif
}

shared uvec4 s_sum[64];
shared uvec4 s_max[64];
shared uvec4 s_cnt[64];  // lit, rgb_nz, a_nz, texels

void main() {
  uint tx = gl_WorkGroupID.x;
  uint ty = gl_WorkGroupID.y;
  uint x0 = (tx * pc.src_w) / 16u;
  uint x1 = ((tx + 1u) * pc.src_w) / 16u;
  uint y0 = (ty * pc.src_h) / 16u;
  uint y1 = ((ty + 1u) * pc.src_h) / 16u;
  uint tw = x1 - x0;
  uint tile_texels = tw * (y1 - y0);

  uvec4 sum = uvec4(0);
  uvec4 mx = uvec4(0);
  uvec4 cnt = uvec4(0);
  for (uint i = gl_LocalInvocationID.x; i < tile_texels; i += 64u) {
    ivec2 p = ivec2(int(x0 + (i % tw)), int(y0 + (i / tw)));
    vec4 c = fetch_texel(p);
    c = mix(c, vec4(0.0), isnan(c));  // NaN must not poison the sums
    uvec4 q = uvec4(round(clamp(c, 0.0, 1.0) * 255.0));
    sum += q;
    mx = max(mx, q);
    cnt.x += (q.r > 8u || q.g > 8u || q.b > 8u) ? 1u : 0u;
    cnt.y += (q.r > 0u || q.g > 0u || q.b > 0u) ? 1u : 0u;
    cnt.z += (q.a > 0u) ? 1u : 0u;
    cnt.w += 1u;
  }
  uint tid = gl_LocalInvocationID.x;
  s_sum[tid] = sum; s_max[tid] = mx; s_cnt[tid] = cnt;
  barrier();
  for (uint stride = 32u; stride > 0u; stride >>= 1u) {
    if (tid < stride) {
      s_sum[tid] += s_sum[tid + stride];
      s_max[tid] = max(s_max[tid], s_max[tid + stride]);
      s_cnt[tid] += s_cnt[tid + stride];
    }
    barrier();
  }
  if (tid == 0u) {
    if (tx == 0u && ty == 0u) {
      g_Out.words[pc.out_offset + 0u] = pc.seq;
      g_Out.words[pc.out_offset + 1u] = pc.variant;
      g_Out.words[pc.out_offset + 2u] = 256u;
      g_Out.words[pc.out_offset + 3u] = 0u;
    }
    uint base = pc.out_offset + 4u + (ty * 16u + tx) * 12u;
    g_Out.words[base + 0u] = s_sum[0].r;
    g_Out.words[base + 1u] = s_sum[0].g;
    g_Out.words[base + 2u] = s_sum[0].b;
    g_Out.words[base + 3u] = s_sum[0].a;
    g_Out.words[base + 4u] = s_max[0].r;
    g_Out.words[base + 5u] = s_max[0].g;
    g_Out.words[base + 6u] = s_max[0].b;
    g_Out.words[base + 7u] = s_max[0].a;
    g_Out.words[base + 8u] = s_cnt[0].x;
    g_Out.words[base + 9u] = s_cnt[0].y;
    g_Out.words[base + 10u] = s_cnt[0].z;
    g_Out.words[base + 11u] = s_cnt[0].w;
  }
}
