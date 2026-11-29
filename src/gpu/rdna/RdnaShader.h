#pragma once

// Pixel shaders in RDNA 2 machine code (gfx1030 subset, RdnaIsa.h) (v0.10):
// loading, reference execution by waves of 32 lanes, translation to SPIR-V.
//
// Inputs (convention of the project, see RdnaIsa.h): s[8k..8k+7] = descriptor of
// texture slot k, whose contents are OUR convention (not the real T# layout of
// RDNA 2): word 0 = slot, word 1 = width, word 2 = height (0 x 0: no texture),
// words 3..7 = 0; s32..s39 = constants; v0..v7 = x, y, triangle, flat colour,
// interpolated colour R, G, B, A. image_load reads RGBA8 texels converted to
// floats c / 255, 0 outside the texture. Output: v0..v3 converted like OUTF of
// the PVS set (clamped, x 255, rounded to even), or v0 as a packed RGBA8 colour.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "gpu/ShaderIsa.h"
#include "gpu/rdna/RdnaIsa.h"

namespace ps5v::gpu {

inline constexpr uint32_t kRdnaPackedOutput = 1;       // flags bit 0: colour packed in v0
inline constexpr uint32_t kRdnaMaxWaveSteps = 1U << 22;  // executed instructions per wave, at most

struct RdnaProgram {
    std::vector<rdna::Instruction> code;
    std::vector<uint32_t> words;  // as loaded
    bool packedOutput = false;
    uint8_t floatMode = 0;        // MODE.FP_ROUND / FP_DENORM of the program (SPI_SHADER_PGM_RSRC1.FLOAT_MODE)
    bool usesFloat = false;       // float instructions, interpolated inputs or texture reads
    unsigned vgprs = 8;           // VGPRs used (inputs included)
    uint64_t hash = 0;
    [[nodiscard]] bool flushInputs() const { return ((floatMode >> 4) & 3) == 0 || ((floatMode >> 4) & 3) == 2; }
    [[nodiscard]] bool flushOutputs() const { return ((floatMode >> 4) & 3) == 0 || ((floatMode >> 4) & 3) == 1; }
    [[nodiscard]] std::size_t indexOf(uint32_t offset) const;  // instruction at a byte offset (code.size() if none)
};

// Decodes and checks a program for execution (branch targets, semantics implemented, float mode).
// Empty string on success, else the reason.
std::string buildRdnaProgram(std::span<const uint32_t> words, uint32_t flags, RdnaProgram& out);

// Executes one wave of 1..32 pixels (lane k = pixels[k], EXEC = all of them). Writes the packed
// colour of each lane. Empty string, or the reason the wave was stopped (budget exceeded).
std::string runRdnaWave(const RdnaProgram& p, std::span<const ShaderPixel> pixels, const ShaderTextures& textures,
                        std::span<uint32_t> colours);

// Translation to a SPIR-V fragment shader with the interface of translateToSpirv (SpirvShader.h).
// float64Fma: fused multiply-add computed exactly with doubles (Float64 capability, shaderFloat64);
// otherwise GLSL Fma, which Vulkan allows to round twice.
std::vector<uint32_t> translateRdnaToSpirv(const RdnaProgram& p, bool float64Fma = false);

}  // namespace ps5v::gpu
