#version 450
#extension GL_EXT_samplerless_texture_functions : enable
// Resolve exponent-bias conversion (render/draw.cpp DrawResolveExpCopy):
// texelFetch the source target, scale by 2^(store_bias + resolve_bias)
// (param0; the host stored the shader output unscaled, the console stored
// it x2^store_bias and resolved x2^resolve_bias), clamp to the destination
// guest format's range (param1 = low bound, -1 signed / 0 unsigned; high
// bound 1 for the fixed-point destinations this path serves).
// Build: glslangValidator -V --target-env vulkan1.0 -S frag
//        resolve_exp_ps.glsl -o resolve_exp_ps.spv
// Then embed with harness/repro/embed_spirv.py as g_resolve_exp_ps_spirv.
layout(set = 0, binding = 0) uniform texture2D g_Tex[8192];
layout(push_constant) uniform Push {
  vec2 scale;
  vec2 translate;
  uint textureIndex;
  uint samplerIndex;
  float param0;
  float param1;
} pc;
layout(location = 0) out vec4 out_color;
void main() {
  vec4 c = texelFetch(g_Tex[pc.textureIndex],
                      ivec2(gl_FragCoord.xy) + ivec2(pc.translate), 0);
  out_color = clamp(c * pc.param0, vec4(pc.param1), vec4(1.0));
}
