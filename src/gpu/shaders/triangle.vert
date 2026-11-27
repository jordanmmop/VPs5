#version 450
// PVG triangles (src/gpu/GpuCommands.h). Positions are in pixels (28.4 fixed
// point converted exactly to float on the host). The viewport is
// (-2048, -2048, 4096, 4096): framebuffer x = 2048 * ndc.x, so ndc = pos / 2048
// is exact (power of two) and every vertex keeps its exact 1/16 pixel position.
layout(location = 0) in vec2 inPos;
layout(location = 1) in vec4 inColor;
layout(location = 0) out vec4 vColor;
layout(location = 1) flat out vec4 vFlat;

void main() {
    vColor = inColor;
    vFlat = inColor;
    gl_Position = vec4(inPos * (1.0 / 2048.0), 0.0, 1.0);
}
