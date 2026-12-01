#pragma once

// Pixel shaders (v0.10) and compute shaders (v0.11) in RDNA 2 machine code
// (gfx1030 subset, RdnaIsa.h): loading, reference execution by waves of 32
// lanes, translation to SPIR-V.
//
// Inputs (convention of the project, see RdnaIsa.h): s[8k..8k+7] = descriptor of
// texture slot k, whose contents are OUR convention (not the real T# layout of
// RDNA 2): word 0 = slot, word 1 = width, word 2 = height (0 x 0: no texture),
// words 3..7 = 0; s32..s39 = constants; v0..v7 = x, y, triangle, flat colour,
// interpolated colour R, G, B, A. image_load reads RGBA8 texels converted to
// floats c / 255, 0 outside the texture. Output: v0..v3 converted like OUTF of
// the PVS set (clamped, x 255, rounded to even), or v0 as a packed RGBA8 colour.
//
// Compute shaders (v0.11), convention of the project: a dispatch binds up to 4
// buffers, each the bytes of a surface (rows packed, 32-bit words little
// endian). s[4k..4k+3] = descriptor of buffer slot k, again OUR convention:
// word 0 = slot, word 2 = size in bytes (num_records, as in a real raw buffer
// descriptor), words 1 and 3 = 0. s16..s18 = workgroup id x, y, z; per lane
// v0..v2 = local id x, y, z. Waves of 32 lanes take the threads of a group in
// order (x fastest); s_barrier waits for the waves of the group that have not
// ended. Buffers: dword accesses at soffset + offset + vaddr, 4-byte aligned
// (an unaligned access stops the dispatch), outside num_records or the surface:
// load 0, store / atomic ignored (atomic returns 0). s_buffer_load ignores the
// address's 2 low bits, as the hardware does. LDS: zero at the start of each
// group, out of range: load 0, store ignored. Atomics of the lanes of a wave
// execute in lane order (the order of their returned values is not fixed on a
// GPU).

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "gpu/ShaderIsa.h"
#include "gpu/rdna/RdnaIsa.h"

namespace ps5v::gpu {

inline constexpr uint32_t kRdnaPackedOutput = 1;       // flags bit 0: colour packed in v0
inline constexpr uint32_t kRdnaCompute = 2;            // flags bit 1: compute shader (v0.11); bits 23..16:
                                                       // LDS in 512-byte granules (COMPUTE_PGM_RSRC2.LDS_SIZE)
inline constexpr uint32_t kRdnaMaxWaveSteps = 1U << 22;  // executed instructions per wave, at most
inline constexpr unsigned kRdnaMaxLdsBytes = 32768;      // LDS of a group, at most (limit of the project)
inline constexpr unsigned kRdnaMaxGroupThreads = 1024;   // threads of a group, at most
inline constexpr unsigned kRdnaBufferSlots = 4;

struct RdnaProgram {
    std::vector<rdna::Instruction> code;
    std::vector<uint32_t> words;  // as loaded
    bool packedOutput = false;
    uint8_t floatMode = 0;        // MODE.FP_ROUND / FP_DENORM of the program (SPI_SHADER_PGM_RSRC1.FLOAT_MODE)
    bool usesFloat = false;       // float instructions, interpolated inputs or texture reads
    unsigned vgprs = 8;           // VGPRs used (inputs included)
    uint64_t hash = 0;
    bool compute = false;         // compute shader (v0.11)
    uint32_t ldsBytes = 0;        // LDS of a group
    bool crossLane = false;       // DPP, v_readlane, v_readfirstlane, v_permlane, v_mbcnt, ds_bpermute, ds_swizzle
    bool barrier = false;         // s_barrier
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

// A buffer slot of a dispatch: the bytes of a surface, or none (empty).
struct RdnaBuffer {
    std::span<uint8_t> bytes;
};

// Executes one workgroup of a compute program (groupSize threads, at most kRdnaMaxGroupThreads) on the
// buffers. Empty string, or the reason the dispatch was stopped.
std::string runRdnaGroup(const RdnaProgram& p, const std::array<uint32_t, 3>& groupId,
                         const std::array<uint32_t, 3>& groupSize, std::span<const RdnaBuffer> buffers);

// Translation to a SPIR-V fragment shader with the interface of translateToSpirv (SpirvShader.h).
// float64Fma: fused multiply-add computed exactly with doubles (Float64 capability, shaderFloat64);
// otherwise GLSL Fma, which Vulkan allows to round twice.
std::vector<uint32_t> translateRdnaToSpirv(const RdnaProgram& p, bool float64Fma = false);

// Translation of a compute program to a SPIR-V compute shader for groups of groupSize threads (v0.11):
// set 0 binding 0 = the 4 buffers as R32ui storage images (word i at (i % width, i / width)), push
// constants 0..3 = width of each buffer's surface, 4..7 = its size in bytes. Empty when the program
// cannot be translated: cross-lane operations need a group of at most 32 threads (one wave).
std::vector<uint32_t> translateRdnaComputeToSpirv(const RdnaProgram& p, const std::array<uint32_t, 3>& groupSize,
                                                  bool float64Fma = false);

}  // namespace ps5v::gpu
