#version 450
#extension GL_EXT_nonuniform_qualifier : require
// Tier 1 atlas debug: sample the heap slot named by SharedConstants and
// write the texel unchanged (Copy blend). Separates "atlas sampled black"
// from composition.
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
    uint smpIndex = g_Shared.words[96].x;
    oC0 = texture(sampler2D(g_Tex2DHeap[nonuniformEXT(texIndex)],
                            g_SmpHeap[nonuniformEXT(smpIndex)]), vUV);
}
