#pragma once

// Experimental pixel shaders (v0.9): the "PVS" instruction set, INVENTED for
// the project's test programs. It is NOT a GPU instruction set of the PS5 (no
// AMD encoding, no AMD semantics). A program runs once per covered pixel of a
// DRAW_PROGRAM triangle; it is interpreted by the reference renderer and
// translated to SPIR-V for Vulkan (SpirvShader.h).
//
// Machine: 32 registers r0..r31 of 32 bits (integers or float32 bit patterns,
// the instruction decides), a colour output and a discard flag. REP n ... ENDREP
// blocks (1 <= n <= 64, not nested) are unrolled before execution (at most 4096
// instructions once unrolled). Structured control flow (v0.10), nested up to 8
// levels: IF a ... [ELSE ...] ENDIF (a != 0), LOOP n ... ENDLOOP (at most n
// iterations, 1 <= n <= 65536), BREAK a (leaves the innermost loop if a != 0).
// A program whose worst case exceeds 2^20 executed instructions per pixel is
// refused, so every pixel ends.
// Inputs at the start:
//   r0, r1  pixel x, y (integers)         r2  triangle index in the draw
//   r3      colour of the first vertex (packed RGBA8; also the initial output)
//   r4..r7  interpolated vertex colour R, G, B, A (float, 0..1)
//   r8, r9  pixel centre x + 0.5, y + 0.5 (float)
//   r10..r17 the 8 constants of the draw     r18..r31 0
// Encoding: 2 words per instruction: [opcode:8 | d:8 | a:8 | b:8] [immediate:32].
// For two-operand instructions b = 0xFF takes the immediate as second operand.
//
// Exactness: integer instructions, TEX and the colour output are exact on
// every executor by construction. Float add / sub / mul / compare / floor /
// conversions are correctly rounded IEEE single precision both on the CPU and
// in Vulkan (contraction to fma forbidden); FDIV and FSQRT are allowed an error
// by Vulkan (2.5 ulp...), and denormals may be flushed by a GPU: those
// differences are measured, not hidden.

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace ps5v::gpu {

namespace sop {
inline constexpr uint8_t Nop = 0x00, Movi = 0x01, Mov = 0x02,
    // integers (two's complement, wrapping)
    Iadd = 0x10, Isub = 0x11, Imul = 0x12, Iand = 0x13, Ior = 0x14, Ixor = 0x15, Shl = 0x16, Shr = 0x17, Sar = 0x18,
    Imin = 0x19, Imax = 0x1A, Udiv = 0x1B, Urem = 0x1C, Ilt = 0x1D, Ult = 0x1E, Ieq = 0x1F, Sel = 0x20,
    // float32
    Fadd = 0x30, Fsub = 0x31, Fmul = 0x32, Fdiv = 0x33, Fmin = 0x34, Fmax = 0x35, Flt = 0x36, Feq = 0x37, Fsqrt = 0x38,
    Ffloor = 0x39, Fabs = 0x3A, Itof = 0x3B, Ftoi = 0x3C,
    // textures (surfaces bound to slots 0..3)
    Tex = 0x40, Texf = 0x41, Unpf = 0x42,
    // output
    Out = 0x50, Outf = 0x51, Discard = 0x52,
    // bounded repetition
    Rep = 0x60, EndRep = 0x61,
    // structured control flow (v0.10)
    If = 0x62, Else = 0x63, EndIf = 0x64, Loop = 0x65, Break = 0x66, EndLoop = 0x67;
}  // namespace sop

inline constexpr unsigned kShaderRegisters = 32;
inline constexpr unsigned kMaxProgramInstructions = 256;   // as written
inline constexpr unsigned kMaxUnrolledInstructions = 4096; // after REP unrolling
inline constexpr unsigned kMaxPrograms = 16;
inline constexpr unsigned kTextureSlots = 4;
inline constexpr uint32_t kNoTexture = 0xFFFFFFFFU;
inline constexpr uint8_t kImmediateOperand = 0xFF;
inline constexpr unsigned kMaxNesting = 8;                  // IF and LOOP levels
inline constexpr uint32_t kMaxLoopIterations = 65536;
inline constexpr uint64_t kMaxDynamicInstructions = 1U << 20;  // worst case per pixel

struct Instruction {
    uint8_t op = 0, d = 0, a = 0, b = 0;
    uint32_t imm = 0;
};

struct ShaderProgram {
    std::vector<Instruction> code;  // unrolled, validated
    unsigned textureMask = 0;       // slots read by TEX / TEXF
    bool usesFloat = false;         // any float instruction or float input
    bool discards = false;
    uint64_t hash = 0;              // of the unrolled code (pipeline cache key)
    // Control flow (v0.10), per instruction of `code`: IF -> first instruction of
    // its ELSE part (or its ENDIF), ELSE -> its ENDIF, LOOP / BREAK -> its ENDLOOP,
    // ENDLOOP -> its LOOP; 0 elsewhere.
    std::vector<uint32_t> target;
    bool controlFlow = false;
    uint64_t worstCase = 0;  // instructions executed per pixel at most
};

// Validates and unrolls a program. Empty string on success, else why it is refused.
std::string buildShaderProgram(std::span<const uint32_t> words, ShaderProgram& out);

std::string_view shaderOpcodeName(uint8_t op);

// Inputs of one pixel (see the table above).
struct ShaderPixel {
    uint32_t x = 0, y = 0, triangle = 0, flat = 0;
    std::array<float, 4> smooth{};
    std::array<uint32_t, 8> constants{};
};

// Sampler of a texture slot (v0.15, image_sample* of the RDNA 2 pixel shaders with export): bit 0 bilinear filter
// (otherwise nearest), bits 2..1 addressing of u, bits 4..3 of v (kAddress*). Given by bits 12..8 of the texture
// words of DRAW_RDNA, DRAW_RDNA_3D and DRAW_RDNA_MRT (docs/gpu-rdna.md section 13).
inline constexpr uint32_t kSamplerBilinear = 1;
inline constexpr uint32_t kAddressRepeat = 0, kAddressClampToEdge = 1, kAddressMirroredRepeat = 2;
inline constexpr uint32_t kSamplerBits = 5;  // bits used
inline constexpr uint32_t samplerState(bool bilinear, uint32_t addressU, uint32_t addressV) {
    return (bilinear ? kSamplerBilinear : 0U) | (addressU << 1) | (addressV << 3);
}
inline constexpr uint32_t samplerAddressU(uint32_t sampler) { return (sampler >> 1) & 3; }
inline constexpr uint32_t samplerAddressV(uint32_t sampler) { return (sampler >> 3) & 3; }

// Texture access of the executor: size of a slot (0 x 0 = no texture), texel and sampler (v0.15).
struct ShaderTextures {
    std::array<uint32_t, kTextureSlots> width{}, height{};
    std::array<uint32_t, kTextureSlots> sampler{};
    std::function<uint32_t(unsigned slot, uint32_t x, uint32_t y)> texel;
};

struct ShaderResult {
    uint32_t colour = 0;  // packed RGBA8
    bool discarded = false;
};

// Reference semantics of the instruction set (the CPU executor).
ShaderResult runShader(const ShaderProgram& p, const ShaderPixel& in, const ShaderTextures& textures);

}  // namespace ps5v::gpu
