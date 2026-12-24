#version 450
#extension GL_EXT_samplerless_texture_functions : enable
// Clean picture path slice 2 (F29): host UI layer composite. present_ps
// forces alpha 1 (scan-out), so it cannot alpha-blend an overlay; this
// texelFetch PS returns the layer texel verbatim, alpha included, and
// the pipeline's AlphaBlend does src-over. Push scale/translate map
// gl_FragCoord to layer texels (present.cpp RecordCleanUiLocked), the
// resolve_exp_ps shape: no varying, no sampler, no guest state.
// Build: glslangValidator -V --target-env vulkan1.0 -S frag
//        clean_ui_ps.glsl -o clean_ui_ps.spv
// Then embed with harness/repro/embed_spirv.py as g_clean_ui_ps_spirv.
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
  ivec2 xy = ivec2(gl_FragCoord.xy * pc.scale + pc.translate);
  xy = clamp(xy, ivec2(0), ivec2(1279, 719));
  out_color = texelFetch(g_Tex[pc.textureIndex], xy, 0);
}
