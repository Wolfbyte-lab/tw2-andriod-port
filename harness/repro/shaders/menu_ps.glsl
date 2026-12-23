#version 450
#extension GL_EXT_nonuniform_qualifier : require
// Tier 1 synthetic menu pixel shader, translated-guest shape: texture and
// sampler indices come from SharedConstants words (texture row 0 word 0,
// sampler row word 384, the translator's layout), sampled through the
// 8192-entry 2D heap (set 0 binding 0) and 256-entry sampler heap
// (set 0 binding 4) of the draw layout.
// ATLAS_A: alpha-mask atlas (AAAA view): oC0 = (COLOR.rgb * texel.a, texel.a)
// ATLAS_B: colour atlas:            oC0 = texel * COLOR
layout(set = 0, binding = 0) uniform texture2D g_Tex2DHeap[8192];
layout(set = 0, binding = 4) uniform sampler g_SmpHeap[256];
layout(set = 3, binding = 0) uniform SharedConstants {
    uvec4 words[128];
} g_Shared;
layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;
layout(location = 0) out vec4 oC0;
void main() {
    uint texIndex = g_Shared.words[0].x;
    uint smpIndex = g_Shared.words[96].x; // word 384
    vec4 texel = texture(sampler2D(g_Tex2DHeap[nonuniformEXT(texIndex)],
                                   g_SmpHeap[nonuniformEXT(smpIndex)]), vUV);
#if defined(ATLAS_A)
    oC0 = vec4(vColor.rgb * texel.a, texel.a);
#else
    oC0 = texel * vColor;
#endif
}
