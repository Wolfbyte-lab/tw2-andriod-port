#version 460
// tw2de (2026-12-29, present-lanczos): the scan-out's upscale drawn with Lanczos-2 instead of the bilinear fetch.
// Why: on the phone the guest's picture is 1280x720 and the swapchain is the panel's 2400x1080, so the scan-out
// stretches it 1.875x across and 1.5x down in one bilinear fetch - the softness the user sees in the world, in the
// same frame where the interface reads sharp. This is the deko3d scan-out's Lanczos-2 (shaders/deko3d/
// present_lanczos_ps.glsl, build 2026-11-07) for the Vulkan back end: the same five bilinear taps and the same
// kernel, written against this back end's descriptor arrays (set 0 the textures, set 1 the samplers) and its
// UtilityPush block. Escape tw2-no-present-lanczos.txt keeps the bilinear scan-out.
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

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 o;

// present_ps's gamma (param0 the power, param1 a ramp texture's slot as raw bits or 0) and opaque alpha.
vec4 PresentGamma(vec4 c)
{
    vec3 g = pow(clamp(c.xyz, vec3(0.0), vec3(1.0)), vec3(g_Push.param0));
    int ramp = floatBitsToInt(g_Push.param1);
    if (ramp != 0) {
        ivec3 i = ivec3(roundEven(clamp(g, vec3(0.0), vec3(1.0)) * 255.0));
        // GLSL wants the sampler constructor at the point of use, not in a local.
        g = vec3(texelFetch(sampler2D(g_Tex[ramp], g_Samp[1]), ivec2(i.x, 0), 0).x,
                 texelFetch(sampler2D(g_Tex[ramp], g_Samp[1]), ivec2(i.y, 0), 0).y,
                 texelFetch(sampler2D(g_Tex[ramp], g_Samp[1]), ivec2(i.z, 0), 0).z);
    }
    return vec4(g, 1.0);
}

// Lanczos-2: sinc(x) sinc(x / 2).
float Lanczos2(float x)
{
    const float PI = 3.14159265;
    x = max(abs(x), 1e-4);
    return 2.0 * sin(PI * x) * sin(0.5 * PI * x) / (PI * PI * x * x);
}

vec4 LanczosAxis(float f)
{
    const float a = Lanczos2(f), b = Lanczos2(1.0 - f);
    return vec4(a + b, b / (a + b), Lanczos2(1.0 + f), Lanczos2(2.0 - f));
}

void main()
{
    // The picture with Renut's linear clamp sampler (slot 0): the middle fetch relies on bilinear filtering.
    // A macro, not a local: GLSL allows a sampler constructor only at the point of use.
#define SRC sampler2D(g_Tex[g_Push.textureIndex], g_Samp[g_Push.samplerIndex])
    const vec2 size = vec2(textureSize(SRC, 0));
    const vec2 inv = 1.0 / size;

    // Source position in texels, and the texel centre below-left of it.
    const vec2 src_pos = uv * size;
    const vec2 src_centre = floor(src_pos - 0.5) + 0.5;
    const vec2 f = src_pos - src_centre;
    // Per axis: x = the inner pair's weight, y = the middle fetch's offset from the centre, z = the outer tap before
    // the pair, w = the one after it.
    const vec4 px = LanczosAxis(f.x);
    const vec4 py = LanczosAxis(f.y);

    const vec2 w12 = vec2(px.x, py.x);
    vec4 wedge = vec4(px.z * w12.y, py.z * w12.x, px.w * w12.y, py.w * w12.x);

    const vec2 tc12 = inv * (src_centre + vec2(px.y, py.y));
    const vec2 tc0 = inv * (src_centre - 1.0);
    const vec2 tc3 = inv * (src_centre + 2.0);

    const float sum = wedge.x + wedge.y + wedge.z + wedge.w + w12.x * w12.y;
    wedge /= sum;
    const float centre = w12.x * w12.y / sum;

    o = PresentGamma(texture(SRC, vec2(tc12.x, tc0.y)) * wedge.y +
                     texture(SRC, vec2(tc0.x, tc12.y)) * wedge.x +
                     texture(SRC, tc12) * centre +
                     texture(SRC, vec2(tc3.x, tc12.y)) * wedge.z +
                     texture(SRC, vec2(tc12.x, tc3.y)) * wedge.w);
}
