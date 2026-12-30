#version 460
// tw2de (2026-12-30, present-rcas): FSR 1's full two passes fused into the
// one scan-out draw: EASU (edge-adaptive spatial upsampling, as in
// present_easu_ps.glsl) evaluated at this output pixel and its four cross
// neighbours, then RCAS (robust contrast-adaptive sharpening) over those
// five EASU results. Fusing is what makes RCAS possible here at all: the
// scan-out has no intermediate target at output resolution to run a second
// pass over, so the neighbour values RCAS needs are recomputed instead of
// fetched. The cost is five EASU evaluations (60 texelFetch, heavily
// overlapping footprints, so mostly ALU) per output pixel; a two-pass
// version with an offscreen target would be cheaper per frame but is a much
// larger present-path change. Opt-in with tw2-present-rcas.txt (escape
// tw2-no-present-rcas.txt, which falls back to plain EASU;
// tw2-no-present-fsr1.txt kills both). Movies never take it.
//
// Sharpness: UtilityPush has no free field (param0 is the gamma exponent,
// param1 the gamma-ramp descriptor slot as raw bits), so present.cpp packs
// the RCAS strength level into bits 16..17 of param1 when -- and only when
// -- this pipeline is selected; the slot itself is a bindless descriptor
// index (< 8192), so the low 16 bits are the slot exactly as before and
// PresentGamma below masks them back out. Levels (flag -> stops below
// maximum -> lobe multiplier exp2(-stops), AMD's FsrRcasCon convention):
//   1 = tw2-rcas-soft.txt   1.0 stops -> 0.5
//   2 = (default)           0.5 stops -> 0.7071
//   3 = tw2-rcas-sharp.txt  0.0 stops -> 1.0 (maximum)
//   0 = not packed (should not happen) -> treated as the default.
// The algorithm is AMD FidelityFX FSR 1.0's, MIT-licensed (Copyright (c)
// 2021 Advanced Micro Devices, Inc.); this is a fresh implementation
// against the present path's interface, the same one present_easu_ps.glsl
// uses: textures set 0 binding 0 (8192), samplers set 1 binding 0 (256),
// UtilityPush as push constants, uv at location 0 (already
// scaled/translated by present_vs into texture space), colour out at
// location 0. RCAS runs before PresentGamma, on EASU's dering-clamped
// output, i.e. in the same [0,1] LDR domain FSR 1 assumes (peak 1.0 in the
// limiter); the HUD is sharpened too, since scan-out cannot tell it apart
// from the world -- that ringing risk on text is why this is opt-in and
// why the default strength is half a stop down, not maximum. The optional
// FSR_RCAS_DENOISE term is on: it backs the lobe off where the cross
// neighbours look like noise rather than an edge, which is exactly the
// checkerboard-scale detail this port already suffers from. Regenerate the
// SPIR-V header with:
//   glslangValidator -V --target-env vulkan1.1 -S frag present_fsr1_rcas_ps.glsl -o present_fsr1_rcas_ps.spv
//   spirv-opt -O --target-env=vulkan1.1 present_fsr1_rcas_ps.spv -o present_fsr1_rcas_ps_opt.spv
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

// present_ps's gamma (param0 the power, param1's low 16 bits a ramp
// texture's slot as raw bits or 0, bits 16..17 the RCAS level) and opaque
// alpha; identical to present_easu_ps.glsl apart from the slot mask, so the
// colour path does not change when the filter does.
vec4 PresentGamma(vec4 c)
{
    vec3 g = pow(clamp(c.xyz, vec3(0.0), vec3(1.0)), vec3(g_Push.param0));
    int ramp = floatBitsToInt(g_Push.param1) & 0xFFFF;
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

// EASU at one output position p (texture-space uv), pre-gamma. Identical
// maths to present_easu_ps.glsl's main; loI/hiI clamp taps to the visible
// source rect so a trimmed/sub-rect source never reads padding or a
// neighbouring atlas region.
vec3 Easu(vec2 p, vec2 size, ivec2 loI, ivec2 hiI)
{
#define SRC sampler2D(g_Tex[g_Push.textureIndex], g_Samp[g_Push.samplerIndex])
    // Resolve position: pp is in texel units with integer = texel centre of
    // tap f, frac its sub-texel offset towards g/j/k.
    const vec2 pp = p * size - 0.5;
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
#define TAP(dx, dy) \
    texelFetch(SRC, clamp(base + ivec2(dx, dy), loI, hiI), 0).rgb
    vec3 cB = TAP(0, -1), cC = TAP(1, -1);
    vec3 cE = TAP(-1, 0), cF = TAP(0, 0), cG = TAP(1, 0), cH = TAP(2, 0);
    vec3 cI = TAP(-1, 1), cJ = TAP(0, 1), cK = TAP(1, 1), cL = TAP(2, 1);
    vec3 cN = TAP(0, 2), cO = TAP(1, 2);
#undef TAP
#undef SRC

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
    return clamp(aC / aW, min(min(cF, cG), min(cJ, cK)),
                 max(max(cF, cG), max(cJ, cK)));
}

// RCAS over the cross of EASU results (b/d/e/f/h = up/left/centre/right/
// down at output resolution). sharp is the lobe multiplier exp2(-stops).
vec3 Rcas(vec3 b, vec3 d, vec3 e, vec3 f, vec3 h, float sharp)
{
    // Min and max of the ring (centre excluded, as FSR 1.0.2 has it).
    vec3 mn4 = min(min(b, d), min(f, h));
    vec3 mx4 = max(max(b, d), max(f, h));

    // Limiters: the lobe that would just clip the result at 0 or at the
    // peak 1.0, per channel; the binding (largest, i.e. least negative)
    // one wins, capped at FSR_RCAS_LIMIT = 0.25 - 1/16 for stability.
    // The epsilon guards only bite where FSR 1's own form is 0/0 (a pure
    // black or pure white ring): there the lobe must come out 0, not NaN.
    vec3 hitMin = mn4 / max(4.0 * mx4, vec3(1.0 / 32768.0));
    vec3 hitMax = (1.0 - mx4) / min(4.0 * mn4 - 4.0, vec3(-1.0 / 32768.0));
    vec3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-0.1875,
                     min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0))
                 * sharp;

    // Denoise (FSR_RCAS_DENOISE): where the centre sits far from the ring
    // average relative to the ring's own contrast, it is noise, not an
    // edge -- back the lobe off by up to half. The denominator guard only
    // matters on a perfectly flat cross, where the numerator is 0 too.
    float bL = EasuLuma(b), dL = EasuLuma(d), eL = EasuLuma(e);
    float fL = EasuLuma(f), hL = EasuLuma(h);
    float nz = 0.25 * (bL + dL + fL + hL) - eL;
    float ring = max(max(bL, dL), max(fL, hL))
               - min(min(bL, dL), min(fL, hL));
    nz = clamp(abs(nz) / max(ring, 1.0 / 32768.0), 0.0, 1.0);
    lobe *= 1.0 - 0.5 * nz;

    // Resolve: (lobe * ring + centre) / (4 * lobe + 1). No extra clamp to
    // the ring range: the limiter already keeps the result in [0, 1], and
    // clamping to the neighbours would cancel the sharpening itself.
    return (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
}

void main()
{
#define SRC sampler2D(g_Tex[g_Push.textureIndex], g_Samp[g_Push.samplerIndex])
    const vec2 size = vec2(textureSize(SRC, 0));
#undef SRC
    // Visible source rect in texels (push scale/translate are in uv units).
    const vec2 lo = g_Push.translate * size + 0.5;
    const vec2 hi = (g_Push.translate + g_Push.scale) * size - 0.5;
    ivec2 loI = ivec2(ceil(lo - 0.5));
    ivec2 hiI = ivec2(floor(hi - 0.5));

    // One output pixel in uv units, from the interpolant's own derivatives:
    // correct at any scan-out scale and either viewport handedness (the
    // yflip's negative-height viewport just flips dy's sign, and the RCAS
    // cross is symmetric). Taken here, in uniform control flow.
    const vec2 dx = dFdx(uv);
    const vec2 dy = dFdy(uv);

    vec3 e = Easu(uv, size, loI, hiI);
    vec3 b = Easu(uv - dy, size, loI, hiI);
    vec3 d = Easu(uv - dx, size, loI, hiI);
    vec3 f = Easu(uv + dx, size, loI, hiI);
    vec3 h = Easu(uv + dy, size, loI, hiI);

    int level = (floatBitsToInt(g_Push.param1) >> 16) & 3;
    float sharp = level == 1 ? 0.5 : level == 3 ? 1.0 : 0.70710678;
    o = PresentGamma(vec4(Rcas(b, d, e, f, h, sharp), 1.0));
}
