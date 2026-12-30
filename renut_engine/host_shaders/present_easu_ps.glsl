#version 460
// tw2de (2026-12-30, present-fsr1): FSR 1's EASU (edge-adaptive spatial
// upsampling) as the Vulkan scan-out filter, opt-in with
// tw2-present-fsr1.txt (escape tw2-no-present-fsr1.txt). EASU only: FSR 1's
// second pass, RCAS sharpening, needs an intermediate target this single
// scan-out draw does not have, and RCAS rings on HUD text the game was not
// authored for (see present.cpp's Lanczos note). The algorithm (12-tap
// kernel, gradient direction/length analysis on the inner 2x2 quad,
// elliptical Lanczos-2-approximation weights, dering clamp to the inner
// quad's min/max) is AMD FidelityFX FSR 1.0's, MIT-licensed
// (Copyright (c) 2021 Advanced Micro Devices, Inc.); this is a fresh
// implementation against the present path's interface, the same one
// present_lanczos_ps.glsl uses: textures set 0 binding 0 (8192), samplers
// set 1 binding 0 (256), UtilityPush as push constants, uv at location 0
// (already scaled/translated by present_vs into texture space), colour out
// at location 0. Regenerate the SPIR-V header with:
//   glslangValidator -V --target-env vulkan1.1 -S frag present_easu_ps.glsl -o present_easu_ps.spv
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

// present_ps's gamma (param0 the power, param1 a ramp texture's slot as raw
// bits or 0) and opaque alpha; identical to present_lanczos_ps.glsl so the
// colour path does not change when the filter does.
vec4 PresentGamma(vec4 c)
{
    vec3 g = pow(clamp(c.xyz, vec3(0.0), vec3(1.0)), vec3(g_Push.param0));
    int ramp = floatBitsToInt(g_Push.param1);
    if (ramp != 0) {
        ivec3 i = ivec3(roundEven(clamp(g, vec3(0.0), vec3(1.0)) * 255.0));
        g = vec3(texelFetch(sampler2D(g_Tex[ramp], g_Samp[1]), ivec2(i.x, 0), 0).x,
                 texelFetch(sampler2D(g_Tex[ramp], g_Samp[1]), ivec2(i.y, 0), 0).y,
                 texelFetch(sampler2D(g_Tex[ramp], g_Samp[1]), ivec2(i.z, 0), 0).z);
    }
    return vec4(g, 1.0);
}

float EasuLuma(vec3 c) { return 0.5 * c.r + c.g + 0.5 * c.b; }

// One corner's '+' gradient analysis, weighted by its bilinear share.
void EasuSet(inout vec2 dir, inout float len, float w,
             float lA, float lB, float lC, float lD, float lE)
{
    //    a
    //  b c d
    //    e
    float lenX = max(abs(lD - lC), abs(lC - lB));
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) / (lenX + 1.0 / 32768.0), 0.0, 1.0);
    len += lenX * lenX * w;

    float lenY = max(abs(lE - lC), abs(lC - lA));
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) / (lenY + 1.0 / 32768.0), 0.0, 1.0);
    len += lenY * lenY * w;
}

// One tap's elliptical Lanczos-2-approximation weight into the average.
void EasuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len,
             float lob, float clp, vec3 c)
{
    vec2 v = vec2(off.x * dir.x + off.y * dir.y,
                  off.x * -dir.y + off.y * dir.x) * len;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4 * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB = 1.5625 * wB * wB - 0.5625;
    float w = wB * wA * wA;
    aC += c * w;
    aW += w;
}

void main()
{
#define SRC sampler2D(g_Tex[g_Push.textureIndex], g_Samp[g_Push.samplerIndex])
    const vec2 size = vec2(textureSize(SRC, 0));
    // Visible source rect in texels (push scale/translate are in uv units);
    // taps clamp to it so a trimmed/sub-rect source never reads padding or
    // a neighbouring atlas region, which the sampler's clamp-to-edge of the
    // whole texture would not prevent.
    const vec2 lo = g_Push.translate * size + 0.5;
    const vec2 hi = (g_Push.translate + g_Push.scale) * size - 0.5;

    // Resolve position: pp is in texel units with integer = texel centre of
    // tap f, frac its sub-texel offset towards g/j/k.
    const vec2 pp = uv * size - 0.5;
    const vec2 fp = floor(pp);
    const vec2 frac = pp - fp;

    // 12 taps, centres relative to f:
    //    b c
    //  e f g h
    //  i j k l
    //    n o
    // texelFetch at exact centres: no bilinear bleed between taps (EASU's
    // analysis assumes texel values), and no derivative/LOD surprises.
    ivec2 base = ivec2(fp);
    ivec2 loI = ivec2(ceil(lo - 0.5));
    ivec2 hiI = ivec2(floor(hi - 0.5));
#define TAP(dx, dy) \
    texelFetch(SRC, clamp(base + ivec2(dx, dy), loI, hiI), 0).rgb
    vec3 cB = TAP(0, -1), cC = TAP(1, -1);
    vec3 cE = TAP(-1, 0), cF = TAP(0, 0), cG = TAP(1, 0), cH = TAP(2, 0);
    vec3 cI = TAP(-1, 1), cJ = TAP(0, 1), cK = TAP(1, 1), cL = TAP(2, 1);
    vec3 cN = TAP(0, 2), cO = TAP(1, 2);
#undef TAP

    vec2 dir = vec2(0.0);
    float len = 0.0;
    EasuSet(dir, len, (1.0 - frac.x) * (1.0 - frac.y),
            EasuLuma(cB), EasuLuma(cE), EasuLuma(cF), EasuLuma(cG), EasuLuma(cJ));
    EasuSet(dir, len, frac.x * (1.0 - frac.y),
            EasuLuma(cC), EasuLuma(cF), EasuLuma(cG), EasuLuma(cH), EasuLuma(cK));
    EasuSet(dir, len, (1.0 - frac.x) * frac.y,
            EasuLuma(cF), EasuLuma(cI), EasuLuma(cJ), EasuLuma(cK), EasuLuma(cN));
    EasuSet(dir, len, frac.x * frac.y,
            EasuLuma(cG), EasuLuma(cJ), EasuLuma(cK), EasuLuma(cL), EasuLuma(cO));

    float dirR = dot(dir, dir);
    bool isFlat = dirR < 1.0 / 32768.0;
    dir = isFlat ? vec2(1.0, 0.0) : dir * inversesqrt(dirR);
    len = len * 0.5;
    len *= len;

    float stretch = 1.0 / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + (0.21 - 0.5) * len;
    float clp = 1.0 / lob;

    vec3 aC = vec3(0.0);
    float aW = 0.0;
    EasuTap(aC, aW, vec2(0.0, -1.0) - frac, dir, len2, lob, clp, cB);
    EasuTap(aC, aW, vec2(1.0, -1.0) - frac, dir, len2, lob, clp, cC);
    EasuTap(aC, aW, vec2(-1.0, 0.0) - frac, dir, len2, lob, clp, cE);
    EasuTap(aC, aW, vec2(0.0, 0.0) - frac, dir, len2, lob, clp, cF);
    EasuTap(aC, aW, vec2(1.0, 0.0) - frac, dir, len2, lob, clp, cG);
    EasuTap(aC, aW, vec2(2.0, 0.0) - frac, dir, len2, lob, clp, cH);
    EasuTap(aC, aW, vec2(-1.0, 1.0) - frac, dir, len2, lob, clp, cI);
    EasuTap(aC, aW, vec2(0.0, 1.0) - frac, dir, len2, lob, clp, cJ);
    EasuTap(aC, aW, vec2(1.0, 1.0) - frac, dir, len2, lob, clp, cK);
    EasuTap(aC, aW, vec2(2.0, 1.0) - frac, dir, len2, lob, clp, cL);
    EasuTap(aC, aW, vec2(0.0, 2.0) - frac, dir, len2, lob, clp, cN);
    EasuTap(aC, aW, vec2(1.0, 2.0) - frac, dir, len2, lob, clp, cO);

    // Dering: clamp to the inner quad's range, as FSR 1 does.
    vec3 pix = clamp(aC / aW, min(min(cF, cG), min(cJ, cK)),
                     max(max(cF, cG), max(cJ, cK)));
    o = PresentGamma(vec4(pix, 1.0));
#undef SRC
}
