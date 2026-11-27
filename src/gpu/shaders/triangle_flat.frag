#version 450
// Flat shading: colour of the provoking (first) vertex of the triangle.
layout(location = 1) flat in vec4 vFlat;
layout(location = 0) out vec4 outColor;

void main() { outColor = vFlat; }
