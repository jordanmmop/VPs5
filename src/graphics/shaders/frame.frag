#version 450
// mode 0: guest framebuffer texture (BGRA8 sampled as RGBA by the format).
// mode 1: procedural test scene (animated gradient + grid), used when no guest
//         frame is available - it validates the pipeline independently of the emulator.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 0) uniform sampler2D uFrame;
layout(push_constant) uniform Push {
    float time;
    int mode;
    float pad0;
    float pad1;
} pc;

void main() {
    if (pc.mode == 0) {
        outColor = vec4(texture(uFrame, vUv).rgb, 1.0);
        return;
    }
    vec3 base = 0.5 + 0.5 * cos(pc.time * 0.8 + vUv.xyx * 3.0 + vec3(0.0, 2.0, 4.0));
    vec2 cell = abs(fract(vUv * vec2(16.0, 9.0) + vec2(pc.time * 0.25, 0.0)) - 0.5);
    float line = smoothstep(0.46, 0.5, max(cell.x, cell.y));
    vec3 col = mix(base * vec3(0.18, 0.22, 0.45), vec3(0.55, 0.65, 1.0), line * 0.5);
    outColor = vec4(col, 1.0);
}
