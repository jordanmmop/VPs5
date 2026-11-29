#pragma once

// Subset of the RDNA 2 instruction set (AMD gfx1030), from AMD's public
// documentation "RDNA 2 Instruction Set Architecture" (v0.10).
//
// It runs pixel shaders WRITTEN FOR THE PROJECT (tests/rdna/*.ll) and compiled
// by the open-source AMDGPU backend of LLVM. It is not the PS5 GPU, whose
// shader core is a variant not documented publicly, and no PS5 shader is used.
//
// Wave32 only. Supported: the scalar (SOP1, SOP2, SOPK, SOPC, SOPP) and vector
// (VOP1, VOP2, VOPC, VOP3 / VOP3B) instructions listed in RdnaOpcodes.inc
// (opcode numbers read from llvm-mc by scripts/rdna-opcodes.py) and
// image_load (2D). Everything else is refused explicitly when decoding:
// memory other than image_load, cross-lane operations (DPP, SDWA, v_mbcnt,
// s_wqm...), 16-bit / 64-bit / packed arithmetic, wave64 operations.
//
// Program convention of the project (not a real driver's): 4 texture
// descriptors in s[0:7], s[8:15], s[16:23], s[24:31] (contents: our own
// convention, see RdnaShader.h), the 8 constants in s32..s39; per lane v0 = x,
// v1 = y, v2 = triangle index, v3 = colour of the first vertex, v4..v7 =
// interpolated colour (float). The program ends at the end of its code (the
// driver's epilog would follow): colour in v0..v3 (floats) or packed in v0.

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ps5v::gpu::rdna {

enum class Format : uint8_t { SOP2, SOP1, SOPK, SOPC, SOPP, VOP1, VOP2, VOPC, VOP3, MIMG };

enum class Op : uint16_t {
#define PS5V_RDNA_OP(format, symbol, mnemonic, opcode, opcodeE64) symbol,
#include "gpu/rdna/RdnaOpcodes.inc"
#undef PS5V_RDNA_OP
    Count
};

struct OpInfo {
    Format format;
    Op op;
    const char* name;
    uint16_t opcode;
    int16_t opcodeE64;  // VOP3 opcode of the _e64 form of a VOP1 / VOP2 / VOPC instruction, or -1
};
const OpInfo& info(Op op);

// Operand codes (9 bits, as encoded).
namespace reg {
inline constexpr uint16_t VccLo = 106, VccHi = 107, M0 = 124, Null = 125, ExecLo = 126, ExecHi = 127,
                          InlineZero = 128, Literal = 255, Vgpr0 = 256;
}

struct Operand {
    uint16_t code = 0;  // 0..105 SGPR, specials, inline constants, 255 literal, 256..511 VGPR
    uint8_t count = 1;  // registers (2 for a 64-bit operand)
    bool abs = false, neg = false;
    [[nodiscard]] bool isVgpr() const { return code >= reg::Vgpr0; }
    [[nodiscard]] bool isSgpr() const { return code < reg::Vgpr0 && (code <= reg::VccHi || (code >= reg::M0 && code <= reg::ExecHi)); }
};

struct Instruction {
    uint32_t offset = 0;  // bytes from the start of the program
    uint8_t words = 1;    // encoded size in 32-bit words (literal included)
    Op op = Op::Count;
    bool vop3 = false;    // VOP1 / VOP2 / VOPC instruction in the VOP3 (_e64) encoding
    Operand dst;          // VGPR (code >= 256) or SGPR-space destination
    Operand sdst;         // VOP3B carry / borrow mask (VOPC _e64: in dst)
    std::array<Operand, 3> src{};
    uint8_t sources = 0;
    uint32_t literal = 0;
    uint16_t simm16 = 0;  // SOPK / SOPP
    bool clamp = false;
    uint8_t omod = 0;     // 0, 1 = mul:2, 2 = mul:4, 3 = div:2
    // image_load
    uint8_t dmask = 0;
    bool unorm = false, glc = false, slc = false, dlc = false;
    uint8_t resource = 0;  // first SGPR of the descriptor
};

[[nodiscard]] const OpInfo& info(const Instruction& in);
[[nodiscard]] bool isFloatOp(Op op);        // takes float sources (modifiers, denormal flushing)
[[nodiscard]] bool isCompareX(Op op);       // v_cmpx_*: writes EXEC
[[nodiscard]] bool isBranch(Op op);         // s_branch, s_cbranch_*

// Decodes a whole program. Empty string on success, else the reason with the byte offset;
// `out` then holds the instructions before the refused one.
std::string decode(std::span<const uint32_t> words, std::vector<Instruction>& out);

// Text in the syntax of llvm-objdump (AMDGPU), e.g. "v_add_f32_e32 v0, s33, v0".
std::string disassemble(const Instruction& in);

// Branch target in bytes (s_branch / s_cbranch_*): offset + 4 + 4 * signed simm16.
[[nodiscard]] int64_t branchTarget(const Instruction& in);

}  // namespace ps5v::gpu::rdna
