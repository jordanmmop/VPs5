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
// (opcode numbers read from llvm-mc by scripts/rdna-opcodes.py), image_load
// (2D), image_sample / image_sample_l / image_sample_lz (2D, v0.15) and, since v0.11, the memory of compute shaders (s_buffer_load_*,
// buffer_load / store / atomic_* on raw buffers, LDS ds_*), DPP16 on VOP1 /
// VOP2 and the cross-lane operations v_readlane, v_writelane, v_readfirstlane,
// v_mbcnt_*, v_permlane(x)16, ds_bpermute_b32, ds_swizzle_b32, and since v0.12
// the graphics pipeline: v_interp_p1 / p2 / mov_f32 and exp (mrt0, null, pos0,
// param0..31). Everything else
// is refused explicitly when decoding: other memory (global / flat / scalar
// loads from an address, formatted buffers, GDS), DPP8, SDWA, s_wqm_b64,
// 16-bit / 64-bit / packed arithmetic, wave64 operations.
//
// Pixel shader convention of the project (not a real driver's): 4 texture
// descriptors in s[0:7], s[8:15], s[16:23], s[24:31] (contents: our own
// convention, see RdnaShader.h), the 8 constants in s32..s39; per lane v0 = x,
// v1 = y, v2 = triangle index, v3 = colour of the first vertex, v4..v7 =
// interpolated colour (float). The program ends at the end of its code (the
// driver's epilog would follow): colour in v0..v3 (floats) or packed in v0.
// Compute shader convention (v0.11, see RdnaShader.h): buffer descriptors in
// s[0:3], s[4:7], s[8:11], s[12:15], workgroup id in s16..s18, local id in
// v0..v2 (the shader declares them as arguments: LLVM 18 does not lower
// llvm.amdgcn.workitem.id.* for amdgpu_cs).

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ps5v::gpu::rdna {

enum class Format : uint8_t { SOP2, SOP1, SOPK, SOPC, SOPP, VOP1, VOP2, VOPC, VOP3, MIMG, SMEM, MUBUF, DS, VINTRP, EXP };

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
    std::array<Operand, 6> src{};  // 4: the sources of exp; 6: the addresses of image_sample_d (v0.17)
    uint8_t sources = 0;
    uint32_t literal = 0;
    uint16_t simm16 = 0;  // SOPK / SOPP
    bool clamp = false;
    uint8_t omod = 0;     // 0, 1 = mul:2, 2 = mul:4, 3 = div:2
    // image_load, image_sample* (v0.15)
    uint8_t dmask = 0;
    bool unorm = false, glc = false, slc = false, dlc = false;
    uint8_t resource = 0;  // first SGPR of the descriptor (image_load, image_sample*, s_buffer_load, buffer_*)
    uint8_t sampler = 0;   // image_sample*: first SGPR of the sampler descriptor (v0.15)
    bool nsa = false;      // MIMG: addresses in non-contiguous VGPRs (src[0..sources-1], v0.15)
    // memory (v0.11): byte offset of the instruction (SMEM 21 bits, MUBUF 12 bits, DS 16 bits or offset0
    // with offset1 for ds_read2 / ds_write2), soffset register (SMEM / MUBUF; reg::Null: none)
    uint32_t memOffset = 0;
    uint8_t offset1 = 0;
    uint16_t soffset = reg::Null;
    bool offen = false;
    // DPP16 (v0.11): dppCtrl as encoded (quad_perm 0x00..0xFF, row_shl 0x101.., row_shr 0x111.., row_ror
    // 0x121.., row_mirror 0x140, row_half_mirror 0x141, row_share 0x150.., row_xmask 0x160..)
    bool dpp = false, boundCtrl = false, fetchInactive = false;
    uint16_t dppCtrl = 0;
    uint8_t rowMask = 0xF, bankMask = 0xF;
    uint8_t opsel = 0;  // v_permlane(x)16: bit 0 = fetch inactive, bit 1 = bound_ctrl
    // graphics pipeline (v0.12): v_interp_* (attribute, channel x..w, v_interp_mov source 0 = p10, 1 = p20,
    // 2 = p0) and exp (target 0 = mrt0, 9 = null, 12 = pos0, 32 + k = param k; channels enabled; done, vm)
    uint8_t attr = 0, attrChan = 0, interpSel = 0;
    uint8_t expTarget = 0, expEn = 0;
    bool done = false, vm = false;
};

[[nodiscard]] const OpInfo& info(const Instruction& in);
[[nodiscard]] bool isFloatOp(Op op);        // takes float sources (modifiers, denormal flushing)
[[nodiscard]] bool isCompareX(Op op);       // v_cmpx_*: writes EXEC
[[nodiscard]] bool writesCarryMask(const Instruction& in);  // VOP3B carry / borrow, v_*_co_ci_u32: writes sdst
[[nodiscard]] bool isBranch(Op op);         // s_branch, s_cbranch_*
[[nodiscard]] bool isCrossLane(const Instruction& in);  // reads other lanes (DPP, readlane, permlane, mbcnt...)
[[nodiscard]] bool isMemoryStore(Op op);    // buffer_store_*, buffer_atomic_*, ds_write*, ds atomics
[[nodiscard]] unsigned memoryDwords(Op op); // dwords moved by a buffer / LDS / s_buffer_load instruction
[[nodiscard]] bool isBufferAtomic(Op op);
[[nodiscard]] bool isLdsAtomic(Op op);      // ds_add_u32 ... ds_xor_rtn_b32
[[nodiscard]] bool returnsValue(Op op);     // ds_*_rtn_*: writes the old value to vdst

// Decodes a whole program. Empty string on success, else the reason with the byte offset;
// `out` then holds the instructions before the refused one.
std::string decode(std::span<const uint32_t> words, std::vector<Instruction>& out);

// Text in the syntax of llvm-objdump (AMDGPU), e.g. "v_add_f32_e32 v0, s33, v0".
std::string disassemble(const Instruction& in);

// Branch target in bytes (s_branch / s_cbranch_*): offset + 4 + 4 * signed simm16.
[[nodiscard]] int64_t branchTarget(const Instruction& in);

}  // namespace ps5v::gpu::rdna
