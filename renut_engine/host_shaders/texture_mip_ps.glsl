#version 460
// tw2de (2026-12-30, mandate 1231g checker/haze): the host mip box
// filter, regenerated from GLSL. The previous module was a checked-in
// SPIR-V blob compiled from reNut's HLSL (shaders/host/
// texture_mip_ps.hlsl, not in this tree) and hand-patched twice
// (push-constant storage class, 8192/256 descriptor array counts).
// Its disassembly is a plain arithmetic mean of the box*box texels
// at origin = FragCoord*box, coordinates clamped to the last texel,
// divided by box*box -- in stored (gamma-encoded) space, with no
// alpha weighting, and param1 unused. Averaging gamma-encoded
// texels darkens every generated level (a black/white checker means
// 0.5 stored instead of the 0.71 that preserves average light), so
// distant gen-mips diffuse reads darker/hazier than the level-0
// average the console showed, and transparent texels' RGB (often
// black) drags foliage fringes down with it.
//
// Interface identical to the blob it replaces: textures set 0
// binding 0 (8192), samplers set 1 binding 0 (256), UtilityPush push constants
// (param0 = box edge, 1 = exact copy, 2 = 2x2 box), FragCoord in
// (present_vs's uv output is not read, as before), colour out
// location 0. param1 selects the mean:
//   0 = legacy arithmetic mean, bit-for-bit the old shader's maths
//       (resolve host levels and the gen-mips level-0 copy keep it);
//   1 = linear-light, alpha-weighted mean for generated colour
//       chains: RGB decoded with a 2.2 power, weighted by alpha,
//       averaged, re-encoded; alpha itself is the plain mean, so
//       coverage is preserved exactly. With opaque alpha this is
//       the plain linear mean; with zero total alpha it falls back
//       to the plain linear mean of RGB.
// Regenerate the SPIR-V header with:
//   glslangValidator -V --target-env vulkan1.1 -S frag texture_mip_ps.glsl -o texture_mip_ps.spv
//   spirv-opt -O --target-env=vulkan1.1 texture_mip_ps.spv -o texture_mip_ps_opt.spv
//   spirv-val --target-env vulkan1.1 texture_mip_ps_opt.spv
layout(push_constant) uniform UtilityPush
{
    vec2 scale;
    vec2 translate;
    int textureIndex;
    int samplerIndex;
    float param0;
    float param1;
} g_Push;

layout(set = 0, binding = 0) uniform texture2D g_Tex[8192];
layout(set = 1, binding = 0) uniform sampler g_Samp[256];

layout(location = 0) out vec4 o;

void main()
{
    const int box = int(g_Push.param0);
#define SOURCE sampler2D(g_Tex[g_Push.textureIndex], g_Samp[g_Push.samplerIndex])
    const ivec2 size = textureSize(SOURCE, 0);
    const ivec2 origin = ivec2(gl_FragCoord.xy) * box;
    const ivec2 last = size - ivec2(1);
    vec4 sum = vec4(0.0);
    vec3 lin = vec3(0.0);
    vec3 lin_plain = vec3(0.0);
    float alpha_sum = 0.0;
    for (int y = 0; y < box; ++y) {
        for (int x = 0; x < box; ++x) {
            const ivec2 at = min(origin + ivec2(x, y), last);
            const vec4 texel = texelFetch(SOURCE, at, 0);
            sum += texel;
            const vec3 decoded = pow(clamp(texel.rgb, vec3(0.0), vec3(1.0)), vec3(2.2));
            lin += decoded * texel.a;
            lin_plain += decoded;
            alpha_sum += texel.a;
        }
    }
    const float count = float(box * box);
    if (g_Push.param1 > 0.5) {
        const vec3 mean = alpha_sum > 0.0 ? lin / alpha_sum : lin_plain / count;
        o = vec4(pow(clamp(mean, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2)), sum.a / count);
    } else {
        o = sum / count;
    }
}
