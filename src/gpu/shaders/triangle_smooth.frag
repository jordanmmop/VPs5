#version 450
// Interpolated colour (linear: w = 1 for every vertex).
layout(location = 0) in vec4 vColor;
layout(location = 0) out vec4 outColor;

void main() { outColor = vColor; }
