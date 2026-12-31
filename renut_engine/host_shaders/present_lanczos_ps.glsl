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
    // work734 (present cost): param0 is the output gamma, 1.0 by default and on the
    // whole 694 gameplay path (image.gamma > 0 never takes this pipeline), so the
    // pow was three transcendentals per pixel computing the identity. The branch
    // is on a push constant -- one coherent decision for the whole draw -- and
    // pow(clamp(c), 1.0) == clamp(c) exactly, so the picture cannot change.
    vec3 g = clamp(c.xyz, vec3(0.0), vec3(1.0));
    if (g_Push.param0 != 1.0)
        g = pow(g, vec3(g_Push.param0));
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

// Lanczos-2 axis weights for f in [0, 1): the inner pair L(f), L(1-f) and the
// outer taps L(1+f), L(2-f), where L(x) = sinc(x) sinc(x/2)
// = 2 sin(pi x) sin(pi x/2) / (pi^2 x^2).
// work734 (present cost): the four weights share their trig. With
// u = sin(pi f/2), v = cos(pi f/2) (so sin(pi f) = 2uv), the shifted sines
// collapse -- sin(pi(1-f)) = sin(pi f), sin(pi(1+f)) = sin(pi(2-f)) = -sin(pi f),
// sin(pi(1-f)/2) = sin(pi(1+f)/2) = v, sin(pi(2-f)/2) = u -- giving
//   L(f)   = (4/pi^2) u^2 v / f^2        L(1-f) = (4/pi^2) u v^2 / (1-f)^2
//   L(1+f) = -(4/pi^2) u v^2 / (1+f)^2   L(2-f) = -(4/pi^2) u^2 v / (2-f)^2
// The 4/pi^2 factor is common to every weight and cancels in the inner-pair
// offset and in main's normalisation, so it is dropped. One sin and one cos
// per axis replace the eight sin() the four Lanczos2 calls used to make
// (sixteen per pixel over both axes); the weights, taps and picture are the
// same. f is clamped off the two texel centres the way the old max(|x|, 1e-4)
// clamped them, so f == 0 keeps its finite limit instead of 0/0.
vec4 LanczosAxis(float f)
{
    const float PI = 3.14159265;
    f = clamp(f, 1e-4, 1.0 - 1e-4);
    const float u = sin(0.5 * PI * f), v = cos(0.5 * PI * f);
    const float uuv = u * u * v, uvv = u * v * v;
    const float a = uuv / (f * f), b = uvv / ((1.0 - f) * (1.0 - f));
    return vec4(a + b, b / (a + b), -uvv / ((1.0 + f) * (1.0 + f)),
                -uuv / ((2.0 - f) * (2.0 - f)));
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
    // work734: one reciprocal and five multiplies instead of five divisions.
    const float inv_sum = 1.0 / sum;
    wedge *= inv_sum;
    const float centre = w12.x * w12.y * inv_sum;

    o = PresentGamma(texture(SRC, vec2(tc12.x, tc0.y)) * wedge.y +
                     texture(SRC, vec2(tc0.x, tc12.y)) * wedge.x +
                     texture(SRC, tc12) * centre +
                     texture(SRC, vec2(tc3.x, tc12.y)) * wedge.z +
                     texture(SRC, vec2(tc12.x, tc3.y)) * wedge.w);
}
