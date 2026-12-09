// Decoder and disassembler of the RDNA 2 subset (gfx1030 encodings, AMD's
// public ISA documentation; text in the syntax of llvm-objdump).

#include <bit>
#include <format>
#include <map>
#include <string_view>

#include "gpu/rdna/RdnaIsa.h"

namespace ps5v::gpu::rdna {

namespace {

constexpr std::array<OpInfo, static_cast<std::size_t>(Op::Count)> kInfo = {{
#define PS5V_RDNA_OP(format, symbol, mnemonic, opcode, opcodeE64) \
    {Format::format, Op::symbol, mnemonic, opcode, static_cast<int16_t>(opcodeE64)},
#include "gpu/rdna/RdnaOpcodes.inc"
#undef PS5V_RDNA_OP
}};

std::string_view formatName(Format f) {
    switch (f) {
        case Format::SOP2: return "SOP2"; case Format::SOP1: return "SOP1"; case Format::SOPK: return "SOPK";
        case Format::SOPC: return "SOPC"; case Format::SOPP: return "SOPP"; case Format::VOP1: return "VOP1";
        case Format::VOP2: return "VOP2"; case Format::VOPC: return "VOPC"; case Format::VOP3: return "VOP3";
        case Format::MIMG: return "MIMG"; case Format::SMEM: return "SMEM"; case Format::MUBUF: return "MUBUF";
        case Format::DS: return "DS"; case Format::VINTRP: return "VINTRP"; case Format::EXP: return "EXP";
    }
    return "?";
}

// (format, opcode) -> instruction; VOP3 opcodes of _e64 forms point to their VOP1 / VOP2 / VOPC instruction.
struct Tables {
    std::map<std::pair<Format, uint16_t>, Op> byOpcode;
    Tables() {
        for (const OpInfo& i : kInfo) {
            byOpcode[{i.format, i.opcode}] = i.op;
            if (i.opcodeE64 >= 0) byOpcode[{Format::VOP3, static_cast<uint16_t>(i.opcodeE64)}] = i.op;
        }
    }
};
const Tables& tables() {
    static const Tables t;
    return t;
}

bool is(Op op, std::initializer_list<Op> set) {
    for (Op o : set) {
        if (o == op) return true;
    }
    return false;
}

bool isCarryIn(Op op) { return is(op, {Op::V_ADD_CO_CI_U32, Op::V_SUB_CO_CI_U32, Op::V_SUBREV_CO_CI_U32}); }
bool isVop3b(Op op) {
    return is(op, {Op::V_ADD_CO_U32, Op::V_SUB_CO_U32, Op::V_SUBREV_CO_U32, Op::V_MAD_U64_U32, Op::V_MAD_I64_I32}) ||
           isCarryIn(op);
}
bool isMad64(Op op) { return is(op, {Op::V_MAD_U64_U32, Op::V_MAD_I64_I32}); }

// Number of sources of an instruction in the VOP3 encoding.
unsigned vop3Sources(Op op) {
    const OpInfo& i = info(op);
    switch (i.format) {
        case Format::VOP1: return op == Op::V_NOP ? 0 : 1;
        case Format::VOP2: return op == Op::V_CNDMASK_B32 || isCarryIn(op) ? 3 : 2;
        case Format::VOPC: return 2;
        default: break;
    }
    if (is(op, {Op::V_ADD_CO_U32, Op::V_SUB_CO_U32, Op::V_SUBREV_CO_U32, Op::V_MUL_LO_U32, Op::V_MUL_HI_U32,
                Op::V_MUL_HI_I32, Op::V_BCNT_U32_B32, Op::V_READLANE_B32, Op::V_WRITELANE_B32, Op::V_MBCNT_LO_U32_B32,
                Op::V_MBCNT_HI_U32_B32})) {
        return 2;
    }
    return 3;
}

// Valid source operand of the subset.
bool sourceOk(uint16_t code) {
    return code <= reg::VccHi || (code >= reg::M0 && code <= reg::ExecHi) || (code >= 128 && code <= 208) ||
           (code >= 240 && code <= 248) || code == reg::Literal || code >= reg::Vgpr0;
}
bool destOk(uint16_t code) { return code <= reg::VccHi || (code >= reg::M0 && code <= reg::ExecHi); }

std::string regName(uint16_t code, unsigned count) {
    auto range = [count](char k, unsigned n) {
        return count == 1 ? std::format("{}{}", k, n) : std::format("{}[{}:{}]", k, n, n + count - 1);
    };
    if (code >= reg::Vgpr0) return range('v', code - reg::Vgpr0);
    if (code <= 105) return range('s', code);
    switch (code) {
        case reg::VccLo: return count == 2 ? "vcc" : "vcc_lo";
        case reg::VccHi: return "vcc_hi";
        case reg::M0: return "m0";
        case reg::Null: return "null";
        case reg::ExecLo: return count == 2 ? "exec" : "exec_lo";
        case reg::ExecHi: return "exec_hi";
        default: break;
    }
    if (code >= 128 && code <= 192) return std::to_string(code - 128);
    if (code >= 193 && code <= 208) return std::to_string(192 - static_cast<int>(code));
    static constexpr const char* kFloats[] = {"0.5", "-0.5", "1.0", "-1.0", "2.0", "-2.0", "4.0", "-4.0", "0.15915494"};
    if (code >= 240 && code <= 248) return kFloats[code - 240];
    return std::format("<operande {}>", code);
}

std::string operandText(const Instruction& in, const Operand& o) {
    std::string s = o.code == reg::Literal ? std::format("0x{:x}", in.literal) : regName(o.code, o.count);
    if (o.abs) s = "|" + s + "|";
    if (o.neg) s = "-" + s;
    return s;
}

bool isPermlane(Op op) { return op == Op::V_PERMLANE16_B32 || op == Op::V_PERMLANEX16_B32; }
// ds_swizzle_b32 offsets of the subset: bit-mask mode (< 0x8000) and quad permutation ((offset & 0xFF00) == 0x8000).
bool swizzleOk(uint32_t offset) { return offset < 0x8000 || (offset & 0xFF00) == 0x8000; }
// Text of a ds_swizzle_b32 offset, as llvm-objdump prints it (symbolic swizzle(...) forms).
std::string swizzleText(uint32_t imm) {
    if ((imm & 0xFF00) == 0x8000) {
        return std::format("swizzle(QUAD_PERM,{},{},{},{})", imm & 3, (imm >> 2) & 3, (imm >> 4) & 3, (imm >> 6) & 3);
    }
    if ((imm & 0x8000) == 0) {
        const unsigned andMask = imm & 0x1F, orMask = (imm >> 5) & 0x1F, xorMask = (imm >> 10) & 0x1F;
        if (andMask == 0x1F && orMask == 0 && std::popcount(xorMask) == 1) return std::format("swizzle(SWAP,{})", xorMask);
        if (andMask == 0x1F && orMask == 0 && xorMask > 0 && std::has_single_bit(xorMask + 1)) {
            return std::format("swizzle(REVERSE,{})", xorMask + 1);
        }
        const unsigned group = 0x1F - andMask + 1;
        if (group > 1 && std::has_single_bit(group) && orMask < group && xorMask == 0) {
            return std::format("swizzle(BROADCAST,{},{})", group, orMask);
        }
        const unsigned p0 = orMask ^ xorMask, p1 = ((0x1F & andMask) | orMask) ^ xorMask;
        std::string bits;
        for (unsigned m = 0x10; m; m >>= 1) {
            const bool a = p0 & m, b = p1 & m;
            bits += a && b ? '1' : !a && !b ? '0' : !a && b ? 'p' : 'i';
        }
        return "swizzle(BITMASK_PERM,\"" + bits + "\")";
    }
    return std::to_string(imm);
}
bool dppCtrlOk(uint16_t c) {
    return c <= 0xFF || (c >= 0x101 && c <= 0x10F) || (c >= 0x111 && c <= 0x11F) || (c >= 0x121 && c <= 0x12F) ||
           c == 0x140 || c == 0x141 || (c >= 0x150 && c <= 0x16F);
}
std::string dppText(const Instruction& in) {
    const uint16_t c = in.dppCtrl;
    std::string s;
    if (c <= 0xFF) s = std::format("quad_perm:[{},{},{},{}]", c & 3, (c >> 2) & 3, (c >> 4) & 3, (c >> 6) & 3);
    else if (c <= 0x10F) s = std::format("row_shl:{}", c & 0xF);
    else if (c <= 0x11F) s = std::format("row_shr:{}", c & 0xF);
    else if (c <= 0x12F) s = std::format("row_ror:{}", c & 0xF);
    else if (c == 0x140) s = "row_mirror";
    else if (c == 0x141) s = "row_half_mirror";
    else if (c <= 0x15F) s = std::format("row_share:{}", c & 0xF);
    else s = std::format("row_xmask:{}", c & 0xF);
    s += std::format(" row_mask:0x{:x} bank_mask:0x{:x}", in.rowMask, in.bankMask);
    if (in.boundCtrl) s += " bound_ctrl:1";
    if (in.fetchInactive) s += " fi:1";
    return s;
}
}  // namespace

const OpInfo& info(Op op) { return kInfo[static_cast<std::size_t>(op)]; }
const OpInfo& info(const Instruction& in) { return info(in.op); }

bool isFloatOp(Op op) { return std::string_view(info(op).name).ends_with("_f32"); }
bool isCompareX(Op op) { return std::string_view(info(op).name).starts_with("v_cmpx_"); }
bool writesCarryMask(const Instruction& in) {
    return (isVop3b(in.op) && (in.vop3 || info(in).format == Format::VOP3)) || (isCarryIn(in.op) && !in.vop3);
}
bool isBranch(Op op) {
    return is(op, {Op::S_BRANCH, Op::S_CBRANCH_SCC0, Op::S_CBRANCH_SCC1, Op::S_CBRANCH_VCCZ, Op::S_CBRANCH_VCCNZ,
                   Op::S_CBRANCH_EXECZ, Op::S_CBRANCH_EXECNZ});
}

bool isCrossLane(const Instruction& in) {
    return in.dpp || is(in.op, {Op::V_READLANE_B32, Op::V_WRITELANE_B32, Op::V_READFIRSTLANE_B32, Op::V_MBCNT_LO_U32_B32,
                                Op::V_MBCNT_HI_U32_B32, Op::V_PERMLANE16_B32, Op::V_PERMLANEX16_B32, Op::DS_BPERMUTE_B32,
                                Op::DS_SWIZZLE_B32});
}
bool isBufferAtomic(Op op) { return op >= Op::BUFFER_ATOMIC_ADD && op <= Op::BUFFER_ATOMIC_XOR; }
bool isLdsAtomic(Op op) { return op >= Op::DS_ADD_U32 && op <= Op::DS_XOR_RTN_B32; }
bool returnsValue(Op op) { return isLdsAtomic(op) && std::string_view(info(op).name).find("_rtn_") != std::string_view::npos; }
bool isMemoryStore(Op op) {
    return is(op, {Op::BUFFER_STORE_DWORD, Op::BUFFER_STORE_DWORDX2, Op::BUFFER_STORE_DWORDX3, Op::BUFFER_STORE_DWORDX4,
                   Op::DS_WRITE_B32, Op::DS_WRITE_B64, Op::DS_WRITE2_B32}) ||
           isBufferAtomic(op) || isLdsAtomic(op);
}
unsigned memoryDwords(Op op) {
    switch (op) {
        case Op::S_BUFFER_LOAD_DWORDX2: case Op::BUFFER_LOAD_DWORDX2: case Op::BUFFER_STORE_DWORDX2:
        case Op::DS_WRITE_B64: case Op::DS_READ_B64: case Op::DS_WRITE2_B32: case Op::DS_READ2_B32: return 2;
        case Op::BUFFER_LOAD_DWORDX3: case Op::BUFFER_STORE_DWORDX3: return 3;
        case Op::S_BUFFER_LOAD_DWORDX4: case Op::BUFFER_LOAD_DWORDX4: case Op::BUFFER_STORE_DWORDX4: return 4;
        case Op::S_BUFFER_LOAD_DWORDX8: return 8;
        case Op::S_BUFFER_LOAD_DWORDX16: return 16;
        case Op::BUFFER_GL0_INV: case Op::BUFFER_GL1_INV: return 0;
        default: return 1;
    }
}
int64_t branchTarget(const Instruction& in) {
    return static_cast<int64_t>(in.offset) + 4 + 4 * static_cast<int64_t>(static_cast<int16_t>(in.simm16));
}

std::string decode(std::span<const uint32_t> words, std::vector<Instruction>& out) {
    out.clear();
    const auto& byOpcode = tables().byOpcode;
    std::size_t at = 0;
    while (at < words.size()) {
        const uint32_t w = words[at];
        const uint32_t offset = static_cast<uint32_t>(at * 4);
        auto fail = [&](std::string why) { return std::format("octet 0x{:X} (0x{:08X}) : {}", offset, w, why); };
        Instruction in;
        in.offset = offset;
        Format format;
        uint16_t opcode = 0;
        if (w >> 26 == 0x35) {
            format = Format::VOP3, opcode = (w >> 16) & 0x3FF;
        } else if (w >> 26 == 0x3C) {
            format = Format::MIMG, opcode = (w >> 18) & 0x7F;
        } else if (w >> 23 == 0x17D) {
            format = Format::SOP1, opcode = (w >> 8) & 0xFF;
        } else if (w >> 23 == 0x17E) {
            format = Format::SOPC, opcode = (w >> 16) & 0x7F;
        } else if (w >> 23 == 0x17F) {
            format = Format::SOPP, opcode = (w >> 16) & 0x7F;
        } else if (w >> 28 == 0xB) {
            format = Format::SOPK, opcode = (w >> 23) & 0x1F;
        } else if (w >> 30 == 2) {
            format = Format::SOP2, opcode = (w >> 23) & 0x7F;
        } else if (w >> 25 == 0x3F) {
            format = Format::VOP1, opcode = (w >> 9) & 0xFF;
        } else if (w >> 25 == 0x3E) {
            format = Format::VOPC, opcode = (w >> 17) & 0xFF;
        } else if (w >> 31 == 0) {
            format = Format::VOP2, opcode = (w >> 25) & 0x3F;
        } else if (w >> 26 == 0x3D) {
            format = Format::SMEM, opcode = (w >> 18) & 0xFF;
        } else if (w >> 26 == 0x38) {
            format = Format::MUBUF, opcode = (w >> 18) & 0x7F;
        } else if (w >> 26 == 0x36) {
            format = Format::DS, opcode = (w >> 18) & 0xFF;
        } else if (w >> 26 == 0x32) {
            format = Format::VINTRP, opcode = (w >> 16) & 3;
        } else if (w >> 26 == 0x3E) {
            format = Format::EXP, opcode = 0;
        } else {
            static constexpr std::pair<uint32_t, const char*> kOthers[] = {
                {0x33, "VOP3P (operations 16 bits empaquetees)"}, {0x37, "FLAT / GLOBAL / SCRATCH (memoire par adresse)"},
                {0x3A, "MTBUF (tampons formates)"}};
            for (const auto& [prefix, name] : kOthers) {
                if (w >> 26 == prefix) return fail(std::format("format {} hors du sous-ensemble", name));
            }
            return fail("encodage inconnu");
        }
        const auto it = byOpcode.find({format, opcode});
        if (it == byOpcode.end()) {
            return fail(std::format("instruction {} d'opcode 0x{:X} hors du sous-ensemble", formatName(format), opcode));
        }
        in.op = it->second;
        const OpInfo& oi = info(in.op);
        in.vop3 = format == Format::VOP3 && oi.format != Format::VOP3;
        std::size_t size = 1;
        auto source = [&](uint16_t code) -> std::string {
            if (code == 249) return "SDWA (selection de sous-mots) hors du sous-ensemble";
            if (code == 233 || code == 234) return "DPP8 hors du sous-ensemble (seul DPP16 est pris en charge)";
            if (code == 250) return "DPP hors de VOP1 / VOP2";
            if (!sourceOk(code)) return std::format("operande source {} hors du sous-ensemble", code);
            return {};
        };
        auto addSource = [&](uint16_t code, uint8_t count = 1) -> std::string {
            if (std::string e = source(code); !e.empty()) return e;
            in.src[in.sources++] = Operand{code, count, false, false};
            return {};
        };
        // VOP1 / VOP2 source 0: a register, or DPP16 (0xFA): the source VGPR and the controls in a second word.
        uint8_t dppSrc1Mods = 0;
        auto vopSource0 = [&](uint16_t code) -> std::string {
            if (code != 250) return addSource(code);
            if (at + 1 >= words.size()) return "DPP tronque";
            const uint32_t d = words[at + 1];
            size = 2;
            in.dpp = true;
            in.dppCtrl = static_cast<uint16_t>((d >> 8) & 0x1FF);
            in.fetchInactive = (d >> 18) & 1;
            in.boundCtrl = (d >> 19) & 1;
            in.bankMask = static_cast<uint8_t>((d >> 24) & 0xF);
            in.rowMask = static_cast<uint8_t>(d >> 28);
            if ((d >> 17) & 1) return "DPP : bit reserve 17 non nul";
            if (!dppCtrlOk(in.dppCtrl)) return std::format("DPP : controle 0x{:X} hors du sous-ensemble (RDNA 2)", in.dppCtrl);
            Operand o{static_cast<uint16_t>((d & 0xFF) + reg::Vgpr0)};
            o.neg = (d >> 20) & 1;
            o.abs = (d >> 21) & 1;
            dppSrc1Mods = static_cast<uint8_t>((d >> 22) & 3);
            in.src[in.sources++] = o;
            return {};
        };
        auto dppChecks = [&]() -> std::string {
            if (!in.dpp) return {};
            if (in.op == Op::V_NOP || in.op == Op::V_READFIRSTLANE_B32 || in.op == Op::V_FMAMK_F32 || in.op == Op::V_FMAAK_F32) {
                return "DPP sur une instruction qui ne le permet pas";
            }
            if (dppSrc1Mods) {
                if (in.sources < 2) return "DPP : modificateur sur une source absente";
                in.src[1].neg = dppSrc1Mods & 1;
                in.src[1].abs = (dppSrc1Mods >> 1) & 1;
            }
            const bool modifiers = isFloatOp(in.op) || in.op == Op::V_CNDMASK_B32;
            for (unsigned k = 0; k < in.sources; ++k) {
                if (!modifiers && (in.src[k].neg || in.src[k].abs)) return "DPP : modificateurs neg / abs sur une instruction entiere";
            }
            return {};
        };
        std::string err;
        switch (format) {
            case Format::SOP2:
                in.dst = {static_cast<uint16_t>((w >> 16) & 0x7F)};
                if (!destOk(in.dst.code)) return fail("destination scalaire hors du sous-ensemble");
                if (!(err = addSource(w & 0xFF)).empty() || !(err = addSource((w >> 8) & 0xFF)).empty()) return fail(err);
                break;
            case Format::SOP1:
                in.dst = {static_cast<uint16_t>((w >> 16) & 0x7F)};
                if (!destOk(in.dst.code)) return fail("destination scalaire hors du sous-ensemble");
                if (!(err = addSource(w & 0xFF)).empty()) return fail(err);
                break;
            case Format::SOPC:
                if (!(err = addSource(w & 0xFF)).empty() || !(err = addSource((w >> 8) & 0xFF)).empty()) return fail(err);
                break;
            case Format::SOPK:
                in.dst = {static_cast<uint16_t>((w >> 16) & 0x7F)};
                if (!destOk(in.dst.code)) return fail("destination scalaire hors du sous-ensemble");
                in.simm16 = static_cast<uint16_t>(w);
                break;
            case Format::SOPP: in.simm16 = static_cast<uint16_t>(w); break;
            case Format::VOP1:
                in.dst = {static_cast<uint16_t>(((w >> 17) & 0xFF) + (in.op == Op::V_READFIRSTLANE_B32 ? 0 : reg::Vgpr0))};
                if (in.op == Op::V_READFIRSTLANE_B32 && !destOk(in.dst.code)) return fail("destination scalaire hors du sous-ensemble");
                if (in.op == Op::V_READFIRSTLANE_B32) {
                    if (w & 0x100) {
                        in.src[in.sources++] = Operand{static_cast<uint16_t>(w & 0x1FF), 1, false, false};
                    } else {
                        return fail("v_readfirstlane_b32 d'un registre scalaire");
                    }
                } else if (in.op != Op::V_NOP) {
                    if (!(err = vopSource0(w & 0x1FF)).empty()) return fail(err);
                }
                if (!(err = dppChecks()).empty()) return fail(err);
                break;
            case Format::VOP2:
                in.dst = {static_cast<uint16_t>(((w >> 17) & 0xFF) + reg::Vgpr0)};
                if (!(err = vopSource0(w & 0x1FF)).empty()) return fail(err);
                if (in.op == Op::V_FMAMK_F32) {
                    in.src[in.sources++] = Operand{reg::Literal};
                    in.src[in.sources++] = Operand{static_cast<uint16_t>(((w >> 9) & 0xFF) + reg::Vgpr0)};
                } else {
                    in.src[in.sources++] = Operand{static_cast<uint16_t>(((w >> 9) & 0xFF) + reg::Vgpr0)};
                    if (in.op == Op::V_FMAAK_F32) in.src[in.sources++] = Operand{reg::Literal};
                    if (in.op == Op::V_CNDMASK_B32 || isCarryIn(in.op)) in.src[in.sources++] = Operand{reg::VccLo};
                    if (isCarryIn(in.op)) in.sdst = Operand{reg::VccLo};
                }
                if (!(err = dppChecks()).empty()) return fail(err);
                break;
            case Format::VOPC:
                if (!isCompareX(in.op)) in.dst = Operand{reg::VccLo};
                if (!(err = addSource(w & 0x1FF)).empty()) return fail(err);
                in.src[in.sources++] = Operand{static_cast<uint16_t>(((w >> 9) & 0xFF) + reg::Vgpr0)};
                break;
            case Format::VOP3: {
                if (at + 1 >= words.size()) return fail("instruction VOP3 tronquee");
                const uint32_t w1 = words[at + 1];
                size = 2;
                const bool b = isVop3b(in.op);
                const uint16_t vdst = w & 0xFF;
                in.clamp = (w >> 15) & 1;
                in.omod = static_cast<uint8_t>((w1 >> 27) & 3);
                const unsigned abs = b ? 0 : (w >> 8) & 7, neg = w1 >> 29, opsel = b ? 0 : (w >> 11) & 0xF;
                if (isPermlane(in.op)) {
                    if (opsel & 0xC) return fail("v_permlane : op_sel hors des bits fi / bound_ctrl");
                    in.opsel = static_cast<uint8_t>(opsel);
                } else if (opsel) {
                    return fail("op_sel (moities 16 bits) hors du sous-ensemble");
                }
                const unsigned n = vop3Sources(in.op);
                const uint16_t codes[3] = {static_cast<uint16_t>(w1 & 0x1FF), static_cast<uint16_t>((w1 >> 9) & 0x1FF),
                                           static_cast<uint16_t>((w1 >> 18) & 0x1FF)};
                for (unsigned k = 0; k < n; ++k) {
                    const uint8_t count = isMad64(in.op) && k == 2 ? 2 : 1;
                    if (!(err = addSource(codes[k], count)).empty()) return fail(err);
                    in.src[k].abs = (abs >> k) & 1;
                    in.src[k].neg = (neg >> k) & 1;
                }
                const bool modifiers = isFloatOp(in.op) || in.op == Op::V_CNDMASK_B32;
                if (!modifiers && (abs || neg)) return fail("modificateurs neg / abs sur une instruction entiere");
                if (n < 3 && (neg >> n)) return fail("modificateur neg sur une source absente");
                if (oi.format == Format::VOPC) {
                    if (isCompareX(in.op)) {
                        if (vdst != reg::ExecLo) return fail("v_cmpx : destination autre que EXEC");
                    } else {
                        in.dst = Operand{vdst};
                        if (!destOk(vdst)) return fail("destination scalaire hors du sous-ensemble");
                    }
                } else if (in.op == Op::V_READLANE_B32) {
                    in.dst = Operand{vdst};
                    if (!destOk(vdst)) return fail("destination scalaire hors du sous-ensemble");
                } else {
                    in.dst = Operand{static_cast<uint16_t>(vdst + reg::Vgpr0), static_cast<uint8_t>(isMad64(in.op) ? 2 : 1)};
                }
                auto scalarOrConstant = [](uint16_t c) { return c < reg::Vgpr0; };
                if (in.op == Op::V_READLANE_B32 && (!in.src[0].isVgpr() || !scalarOrConstant(in.src[1].code))) {
                    return fail("v_readlane_b32 : source VGPR et voie scalaire attendues");
                }
                if (in.op == Op::V_WRITELANE_B32 && (!scalarOrConstant(in.src[0].code) || !scalarOrConstant(in.src[1].code))) {
                    return fail("v_writelane_b32 : valeur et voie scalaires attendues");
                }
                if (isPermlane(in.op) && (!in.src[0].isVgpr() || !scalarOrConstant(in.src[1].code) ||
                                          !scalarOrConstant(in.src[2].code))) {
                    return fail("v_permlane : source VGPR et selections scalaires attendues");
                }
                if (b) {
                    in.sdst = Operand{static_cast<uint16_t>((w >> 8) & 0x7F)};
                    if (!destOk(in.sdst.code)) return fail("destination scalaire hors du sous-ensemble");
                }
                if (in.op == Op::V_CNDMASK_B32 || isCarryIn(in.op)) {
                    const uint16_t mask = in.src[2].code;
                    if (!(mask <= 105 || mask == reg::VccLo || mask == reg::Null)) {
                        return fail("masque de voies ailleurs que dans un registre scalaire");
                    }
                }
                break;
            }
            case Format::MIMG: {
                if (at + 1 >= words.size()) return fail("instruction MIMG tronquee");
                const uint32_t w1 = words[at + 1];
                const std::string what = info(in.op).name;
                const bool sample = in.op != Op::IMAGE_LOAD;  // image_sample, _l, _lz (v0.15), _b (v0.16)
                const unsigned nsa = (w >> 1) & 3, dim = (w >> 3) & 7;
                // NSA (v0.15): the addresses after the first one in nsa more words, one byte each.
                size = 2 + nsa;
                if (at + 1 + nsa >= words.size()) return fail(what + " : instruction MIMG tronquee (adresses NSA)");
                const bool r128 = (w >> 15) & 1, tfe = (w >> 16) & 1, lwe = (w >> 17) & 1, a16 = (w1 >> 30) & 1,
                           d16 = (w1 >> 31) & 1;
                if (dim != 1) return fail(std::format("{} : dimension {} (seule SQ_RSRC_IMG_2D est prise en charge)", what, dim));
                if (r128 || tfe || lwe || a16 || d16) return fail(what + " : options r128 / tfe / lwe / a16 / d16 hors du sous-ensemble");
                in.dmask = static_cast<uint8_t>((w >> 8) & 0xF);
                in.unorm = (w >> 12) & 1;
                in.glc = (w >> 13) & 1;
                in.slc = (w >> 25) & 1;
                in.dlc = (w >> 7) & 1;
                if (in.dmask == 0) return fail(what + " : dmask nul");
                if (sample && in.unorm) return fail(what + " : coordonnees non normalisees (unorm) hors du sous-ensemble");
                in.dst = Operand{static_cast<uint16_t>(((w1 >> 8) & 0xFF) + reg::Vgpr0),
                                 static_cast<uint8_t>(std::popcount(static_cast<unsigned>(in.dmask)))};
                // Addresses, one VGPR each: x, y (image_load: integers), s, t (sampling: floats), then the LOD of
                // image_sample_l; image_sample_b: the LOD bias first, then s, t (v0.16); image_sample_d: ds/dx, dt/dx,
                // ds/dy, dt/dy, then s, t (v0.17); contiguous from VADDR, or (NSA) VADDR then the bytes of the next words.
                const unsigned addresses = in.op == Op::IMAGE_SAMPLE_D ? 6 : in.op == Op::IMAGE_SAMPLE_L || in.op == Op::IMAGE_SAMPLE_B ? 3 : 2;
                in.nsa = nsa != 0;
                if (in.nsa && addresses - 1 > 4 * nsa) return fail(what + " : adresses NSA manquantes");
                for (unsigned k = 0; k < addresses; ++k) {
                    const uint32_t vgpr = k == 0 || !in.nsa ? (w1 & 0xFF) + k : (words[at + 2 + (k - 1) / 4] >> (8 * ((k - 1) % 4))) & 0xFF;
                    if (vgpr > 255) return fail(what + " : adresses au-dela de v255");
                    in.src[k] = Operand{static_cast<uint16_t>(vgpr + reg::Vgpr0), 1};
                }
                in.sources = static_cast<uint8_t>(addresses);
                in.resource = static_cast<uint8_t>(((w1 >> 16) & 0x1F) * 4);
                if (in.resource + 8 > 106) return fail(what + " : descripteur hors des registres scalaires");
                if (sample) {
                    in.sampler = static_cast<uint8_t>(((w1 >> 21) & 0x1F) * 4);
                    if (in.sampler + 4 > 106) return fail(what + " : echantillonneur hors des registres scalaires");
                }
                break;
            }
            case Format::SMEM: {
                if (at + 1 >= words.size()) return fail("instruction SMEM tronquee");
                const uint32_t w1 = words[at + 1];
                size = 2;
                if ((w >> 13) & 1 || (w >> 15) & 1 || (w >> 17) & 1 || (w1 >> 21) & 0xF) return fail("SMEM : bits reserves non nuls");
                in.resource = static_cast<uint8_t>((w & 0x3F) * 2);
                in.dst = Operand{static_cast<uint16_t>((w >> 6) & 0x7F), static_cast<uint8_t>(memoryDwords(in.op))};
                in.dlc = (w >> 14) & 1;
                in.glc = (w >> 16) & 1;
                in.memOffset = w1 & 0x1FFFFF;
                in.soffset = static_cast<uint16_t>((w1 >> 25) & 0x7F);
                if (in.memOffset & 0x100000) return fail("s_buffer_load : decalage negatif");
                if (in.resource + 4 > 106 || in.dst.code + in.dst.count > 106) return fail("SMEM : registres scalaires hors limites");
                if (in.soffset != reg::Null && in.soffset > 105 && in.soffset != reg::M0) {
                    return fail("SMEM : soffset hors du sous-ensemble");
                }
                break;
            }
            case Format::MUBUF: {
                if (at + 1 >= words.size()) return fail("instruction MUBUF tronquee");
                const uint32_t w1 = words[at + 1];
                size = 2;
                in.memOffset = w & 0xFFF;
                in.offen = (w >> 12) & 1;
                const bool idxen = (w >> 13) & 1, lds = (w >> 16) & 1, tfe = (w1 >> 23) & 1;
                in.glc = (w >> 14) & 1;
                in.dlc = (w >> 15) & 1;
                in.slc = (w1 >> 22) & 1;
                if (in.op == Op::BUFFER_GL0_INV || in.op == Op::BUFFER_GL1_INV) {
                    if ((w & 0xFFFF) || w1) return fail("buffer_gl*_inv : champs non nuls");
                    break;
                }
                if (idxen) return fail("MUBUF : adressage par index (idxen) hors du sous-ensemble (tampons bruts)");
                if (lds || tfe || (w >> 17) & 1 || (w >> 25) & 1 || (w1 >> 21) & 1) {
                    return fail("MUBUF : options lds / tfe / bits reserves hors du sous-ensemble");
                }
                in.resource = static_cast<uint8_t>(((w1 >> 16) & 0x1F) * 4);
                if (in.resource + 4 > 106) return fail("MUBUF : descripteur hors des registres scalaires");
                in.soffset = static_cast<uint16_t>(w1 >> 24);
                if (!sourceOk(in.soffset) || in.soffset == reg::Literal || in.soffset >= reg::Vgpr0) {
                    return fail("MUBUF : soffset hors du sous-ensemble");
                }
                const Operand data{static_cast<uint16_t>(((w1 >> 8) & 0xFF) + reg::Vgpr0),
                                   static_cast<uint8_t>(memoryDwords(in.op))};
                if (isMemoryStore(in.op)) {
                    in.src[in.sources++] = data;
                    if (isBufferAtomic(in.op) && in.glc) in.dst = data;
                } else {
                    in.dst = data;
                }
                in.src[in.sources++] = Operand{static_cast<uint16_t>((w1 & 0xFF) + reg::Vgpr0)};  // vaddr (used with offen)
                break;
            }
            case Format::DS: {
                if (at + 1 >= words.size()) return fail("instruction DS tronquee");
                const uint32_t w1 = words[at + 1];
                size = 2;
                if ((w >> 17) & 1) return fail("DS : GDS (memoire globale partagee) hors du sous-ensemble");
                if ((w >> 16) & 1) return fail("DS : bit reserve 16 non nul");
                in.memOffset = w & 0xFFFF;
                in.offset1 = static_cast<uint8_t>((w >> 8) & 0xFF);
                const auto vgpr = [](uint32_t v, uint8_t n = 1) {
                    return Operand{static_cast<uint16_t>((v & 0xFF) + reg::Vgpr0), n};
                };
                const Operand addr = vgpr(w1), data0 = vgpr(w1 >> 8, in.op == Op::DS_WRITE_B64 ? 2 : 1), data1 = vgpr(w1 >> 16);
                const Operand vdst = vgpr(w1 >> 24, in.op == Op::DS_READ_B64 || in.op == Op::DS_READ2_B32 ? 2 : 1);
                in.src[in.sources++] = addr;
                switch (in.op) {
                    case Op::DS_WRITE_B32: case Op::DS_WRITE_B64: in.src[in.sources++] = data0; break;
                    case Op::DS_WRITE2_B32: in.src[in.sources++] = data0; in.src[in.sources++] = data1; break;
                    case Op::DS_READ_B32: case Op::DS_READ_B64: case Op::DS_READ2_B32: in.dst = vdst; break;
                    case Op::DS_BPERMUTE_B32: in.dst = vdst; in.src[in.sources++] = data0; break;
                    case Op::DS_SWIZZLE_B32:
                        in.dst = vdst;
                        if (!swizzleOk(in.memOffset)) return fail(std::format("ds_swizzle_b32 : mode 0x{:X} hors du sous-ensemble", in.memOffset));
                        break;
                    default:  // atomics
                        in.src[in.sources++] = data0;
                        if (returnsValue(in.op)) in.dst = vdst;
                        break;
                }
                break;
            }
            case Format::VINTRP: {
                in.dst = Operand{static_cast<uint16_t>(((w >> 18) & 0xFF) + reg::Vgpr0)};
                in.attr = static_cast<uint8_t>((w >> 10) & 0x3F);
                in.attrChan = static_cast<uint8_t>((w >> 8) & 3);
                if (in.attr > 32) return fail("v_interp : attribut au-dela de attr32");
                if (in.op == Op::V_INTERP_MOV_F32) {
                    in.interpSel = static_cast<uint8_t>(w & 0xFF);
                    if (in.interpSel > 2) return fail("v_interp_mov_f32 : source autre que p0, p10 ou p20");
                } else {
                    in.src[in.sources++] = Operand{static_cast<uint16_t>((w & 0xFF) + reg::Vgpr0)};
                }
                break;
            }
            case Format::EXP: {
                if (at + 1 >= words.size()) return fail("instruction EXP tronquee");
                const uint32_t w1 = words[at + 1];
                size = 2;
                in.expEn = static_cast<uint8_t>(w & 0xF);
                in.expTarget = static_cast<uint8_t>((w >> 4) & 0x3F);
                in.done = (w >> 11) & 1;
                in.vm = (w >> 12) & 1;
                if ((w >> 10) & 1) return fail("exp : export compresse (compr, demi-flottants) hors du sous-ensemble");
                if ((w >> 13) & 0x1FFF) return fail("exp : bits reserves non nuls");
                const uint8_t t = in.expTarget;
                if (!(t <= 9 || t == 12 || t >= 32)) {
                    return fail(std::format("exp : cible {} hors du sous-ensemble (mrt0 a mrt7, mrtz, null, pos0, param0 a param31)", t));
                }
                if (t == 8 && in.expEn != 1) {  // v0.14: the depth only (stencil, sample mask and alpha: no)
                    return fail("exp mrtz : seule la profondeur (canal x) est prise en charge");
                }
                for (unsigned k = 0; k < 4; ++k) {
                    in.src[in.sources++] = Operand{static_cast<uint16_t>(((w1 >> (8 * k)) & 0xFF) + reg::Vgpr0)};
                }
                break;
            }
        }
        // Literal constant: one 32-bit word after the instruction.
        bool literal = in.op == Op::V_FMAMK_F32 || in.op == Op::V_FMAAK_F32;
        for (unsigned k = 0; k < in.sources; ++k) literal = literal || in.src[k].code == reg::Literal;
        if (literal) {
            if (at + size >= words.size()) return fail("constante litterale manquante");
            in.literal = words[at + size];
            ++size;
        }
        in.words = static_cast<uint8_t>(size);
        out.push_back(in);
        at += size;
    }
    return {};
}

std::string disassemble(const Instruction& in) {
    const OpInfo& oi = info(in);
    std::string name = oi.name;
    const bool suffixed = (oi.format == Format::VOP1 || oi.format == Format::VOP2 || oi.format == Format::VOPC) &&
                          in.op != Op::V_NOP && in.op != Op::V_READFIRSTLANE_B32 && in.op != Op::V_FMAMK_F32 &&
                          in.op != Op::V_FMAAK_F32;
    if (suffixed) name += in.dpp ? "_dpp" : in.vop3 ? "_e64" : "_e32";
    std::vector<std::string> ops;
    auto add = [&](const Operand& o) { ops.push_back(operandText(in, o)); };
    switch (oi.format) {
        case Format::SOPP:
            switch (in.op) {
                case Op::S_ENDPGM:
                case Op::S_CODE_END:
                case Op::S_BARRIER: break;
                case Op::S_NOP: ops.push_back(std::to_string(in.simm16)); break;
                case Op::S_INST_PREFETCH:
                case Op::S_CLAUSE: ops.push_back(std::format("0x{:x}", in.simm16)); break;
                case Op::S_WAITCNT: {
                    const unsigned vm = (in.simm16 & 0xF) | ((in.simm16 >> 10) & 0x30), exp = (in.simm16 >> 4) & 7,
                                   lgkm = (in.simm16 >> 8) & 0x3F;
                    const bool all = vm == 63 && exp == 7 && lgkm == 63;
                    std::string s;
                    auto field = [&](const char* n, unsigned v, unsigned max) {
                        if (v != max || all) s += std::format("{}{}({})", s.empty() ? "" : " ", n, v);
                    };
                    field("vmcnt", vm, 63);
                    field("expcnt", exp, 7);
                    field("lgkmcnt", lgkm, 63);
                    ops.push_back(s);
                    break;
                }
                default: ops.push_back(std::to_string(in.simm16)); break;  // branches: unsigned offset in words
            }
            break;
        case Format::SOPK:
            add(in.dst);
            ops.push_back(std::format("0x{:x}", in.simm16));
            break;
        case Format::MIMG: {
            add(in.dst);
            if (in.nsa) {  // [va, vb, ...]
                std::string list = "[";
                for (unsigned k = 0; k < in.sources; ++k) list += (k ? ", " : "") + regName(in.src[k].code, 1);
                ops.push_back(list + "]");
            } else {
                ops.push_back(regName(in.src[0].code, in.sources));
            }
            ops.push_back(regName(in.resource, 8));
            if (in.op != Op::IMAGE_LOAD) ops[2] += ", " + regName(in.sampler, 4);
            std::string flags = std::format(" dmask:0x{:x} dim:SQ_RSRC_IMG_2D", in.dmask);
            if (in.unorm) flags += " unorm";
            if (in.glc) flags += " glc";
            if (in.slc) flags += " slc";
            if (in.dlc) flags += " dlc";
            std::string s = name + " " + ops[0] + ", " + ops[1] + ", " + ops[2] + flags;
            return s;
        }        case Format::SMEM: {
            std::string s = name + " " + regName(in.dst.code, in.dst.count) + ", " + regName(in.resource, 4) + ", ";
            if (in.soffset == reg::Null) {
                s += in.memOffset ? std::format("0x{:x}", in.memOffset) : "null";
            } else {
                s += regName(in.soffset, 1);
                if (in.memOffset) s += std::format(" offset:0x{:x}", in.memOffset);
            }
            if (in.glc) s += " glc";
            if (in.dlc) s += " dlc";
            return s;
        }
        case Format::MUBUF: {
            if (in.op == Op::BUFFER_GL0_INV || in.op == Op::BUFFER_GL1_INV) return name;
            const Operand& data = isMemoryStore(in.op) ? in.src[0] : in.dst;
            const Operand& vaddr = in.src[in.sources - 1];
            std::string s = name + " " + regName(data.code, data.count) + ", " + (in.offen ? regName(vaddr.code, 1) : "off") +
                            ", " + regName(in.resource, 4) + ", " + operandText(in, Operand{in.soffset});
            if (in.offen) s += " offen";
            if (in.memOffset) s += std::format(" offset:{}", in.memOffset);
            if (in.glc) s += " glc";
            if (in.slc) s += " slc";
            if (in.dlc) s += " dlc";
            return s;
        }
        case Format::VINTRP: {
            static constexpr const char* kSel[] = {"p10", "p20", "p0"};
            static constexpr char kChan[] = {'x', 'y', 'z', 'w'};
            return std::format("{}_e32 {}, {}, attr{}.{}", name, regName(in.dst.code, 1),
                               in.op == Op::V_INTERP_MOV_F32 ? std::string(kSel[in.interpSel]) : regName(in.src[0].code, 1),
                               in.attr, kChan[in.attrChan & 3]);
        }
        case Format::EXP: {
            const uint8_t t = in.expTarget;
            std::string target = t == 9    ? std::string("null")
                                 : t == 12 ? std::string("pos0")
                                 : t >= 32 ? std::format("param{}", t - 32)
                                 : t == 8  ? std::string("mrtz")
                                           : std::format("mrt{}", t);
            std::string s = "exp " + target;
            for (unsigned k = 0; k < 4; ++k) s += std::string(k ? ", " : " ") + (((in.expEn >> k) & 1) ? regName(in.src[k].code, 1) : "off");
            if (in.done) s += " done";
            if (in.vm) s += " vm";
            return s;
        }
        case Format::DS: {
            std::string s = name;
            std::vector<std::string> parts;
            if (in.dst.code) parts.push_back(regName(in.dst.code, in.dst.count));
            for (unsigned k = 0; k < in.sources; ++k) parts.push_back(regName(in.src[k].code, in.src[k].count));
            for (std::size_t k = 0; k < parts.size(); ++k) s += (k ? ", " : " ") + parts[k];
            if (in.op == Op::DS_WRITE2_B32 || in.op == Op::DS_READ2_B32) {
                if (in.memOffset & 0xFF) s += std::format(" offset0:{}", in.memOffset & 0xFF);
                if (in.offset1) s += std::format(" offset1:{}", in.offset1);
            } else if (in.op == Op::DS_SWIZZLE_B32) {
                if (in.memOffset) s += " offset:" + swizzleText(in.memOffset);
            } else if (in.memOffset) {
                s += std::format(" offset:{}", in.memOffset);
            }
            return s;
        }

        default:
            if (oi.format == Format::VOPC) {
                if (!isCompareX(in.op)) add(in.dst);
            } else if (in.op != Op::V_NOP && !(oi.format == Format::SOPC)) {
                add(in.dst);
            }
            if (writesCarryMask(in)) add(in.sdst);
            for (unsigned k = 0; k < in.sources; ++k) {
                if (in.src[k].code == reg::Literal && (in.op == Op::V_FMAMK_F32 || in.op == Op::V_FMAAK_F32)) {
                    ops.push_back(std::format("0x{:x}", in.literal));
                } else {
                    add(in.src[k]);
                }
            }
            break;
    }
    std::string s = name;
    for (std::size_t k = 0; k < ops.size(); ++k) s += (k ? ", " : " ") + ops[k];
    if (in.opsel) s += std::format(" op_sel:[{},{}]", in.opsel & 1, (in.opsel >> 1) & 1);
    if (in.clamp) s += " clamp";
    static constexpr const char* kOmod[] = {"", " mul:2", " mul:4", " div:2"};
    s += kOmod[in.omod & 3];
    if (in.dpp) s += " " + dppText(in);
    return s;
}

}  // namespace ps5v::gpu::rdna
