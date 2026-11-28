#pragma once

// Translation of a PVS pixel shader (ShaderIsa.h) to a SPIR-V 1.0 fragment
// shader for Vulkan, written directly as SPIR-V words (no shader compiler at
// run time). Every register is an SSA value (the code is straight-line once
// unrolled); float arithmetic is decorated NoContraction (no fusion into fma);
// comparisons, min / max, float -> int, texel packing and the colour output
// follow the reference semantics instruction by instruction.
//
// Interface (matches src/gpu/shaders/program.vert and VulkanGpu):
//   location 0: flat uint, colour of the first vertex   location 1: vec4, interpolated colour
//   location 2: flat uint, triangle index                FragCoord: pixel centre
//   push constants: uint[16] = 8 constants, then width / height of texture slots 0..3
//   set 0, bindings 0..3: sampled images (RGBA8), read with texelFetch
//   output location 0: vec4 written to the RGBA8 surface

#include <cstdint>
#include <vector>

#include "gpu/ShaderIsa.h"

namespace ps5v::gpu {

std::vector<uint32_t> translateToSpirv(const ShaderProgram& program);

}  // namespace ps5v::gpu
