#version 450
// Vertex stage of the PVS pixel shaders (v0.9, src/gpu/ShaderIsa.h): same exact
// position transform as triangle.vert; the colour is passed both packed (flat,
// r3) and as interpolated floats (r4..r7); the triangle index is flat (r2).
layout(location = 0) in vec2 inPos;
layout(location = 1) in uint inColor;
layout(location = 2) in uint inTriangle;
layout(location = 0) flat out uint vFlat;
layout(location = 1) out vec4 vSmooth;
layout(location = 2) flat out uint vTriangle;

void main() {
    vFlat = inColor;
    vSmooth = unpackUnorm4x8(inColor);
    vTriangle = inTriangle;
    gl_Position = vec4(inPos * (1.0 / 2048.0), 0.0, 1.0);
}
