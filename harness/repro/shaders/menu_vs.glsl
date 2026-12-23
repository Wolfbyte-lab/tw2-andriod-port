#version 450
// Tier 1 synthetic menu vertex shader: POSITION / TEXCOORD / COLOR streams,
// mirroring the guest menu draw's interpolants (COLOR is its own stream so a
// zero/missing COLOR variant is a distinct control).
layout(location = 0) in vec2 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inColor;
layout(location = 0) out vec2 vUV;
layout(location = 1) out vec4 vColor;
void main() {
    vUV = inUV;
    vColor = inColor;
    gl_Position = vec4(inPos, 0.0, 1.0);
}
