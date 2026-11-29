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
        case Format::MIMG: return "MIMG";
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
                Op::V_MUL_HI_I32, Op::V_BCNT_U32_B32})) {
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

}  // namespace

const OpInfo& info(Op op) { return kInfo[static_cast<std::size_t>(op)]; }
const OpInfo& info(const Instruction& in) { return info(in.op); }

bool isFloatOp(Op op) { return std::string_view(info(op).name).ends_with("_f32"); }
bool isCompareX(Op op) { return std::string_view(info(op).name).starts_with("v_cmpx_"); }
bool isBranch(Op op) {
    return is(op, {Op::S_BRANCH, Op::S_CBRANCH_SCC0, Op::S_CBRANCH_SCC1, Op::S_CBRANCH_VCCZ, Op::S_CBRANCH_VCCNZ,
                   Op::S_CBRANCH_EXECZ, Op::S_CBRANCH_EXECNZ});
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
        } else {
            static constexpr std::pair<uint32_t, const char*> kOthers[] = {
                {0x33, "VOP3P (operations 16 bits empaquetees)"}, {0x32, "VINTRP (interpolation)"},
                {0x36, "DS (memoire partagee)"}, {0x37, "FLAT / GLOBAL / SCRATCH (memoire)"}, {0x38, "MUBUF (tampons)"},
                {0x3A, "MTBUF (tampons)"}, {0x3D, "SMEM (memoire scalaire)"}, {0x3E, "EXP (export)"}};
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
            if (code == 249 || code == 250 || code == 233 || code == 234) {
                return "DPP / SDWA : operation entre voies hors du sous-ensemble";
            }
            if (!sourceOk(code)) return std::format("operande source {} hors du sous-ensemble", code);
            return {};
        };
        auto addSource = [&](uint16_t code, uint8_t count = 1) -> std::string {
            if (std::string e = source(code); !e.empty()) return e;
            in.src[in.sources++] = Operand{code, count, false, false};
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
                    if (!(err = addSource(w & 0x1FF)).empty()) return fail(err);
                }
                break;
            case Format::VOP2:
                in.dst = {static_cast<uint16_t>(((w >> 17) & 0xFF) + reg::Vgpr0)};
                if (!(err = addSource(w & 0x1FF)).empty()) return fail(err);
                if (in.op == Op::V_FMAMK_F32) {
                    in.src[in.sources++] = Operand{reg::Literal};
                    in.src[in.sources++] = Operand{static_cast<uint16_t>(((w >> 9) & 0xFF) + reg::Vgpr0)};
                } else {
                    in.src[in.sources++] = Operand{static_cast<uint16_t>(((w >> 9) & 0xFF) + reg::Vgpr0)};
                    if (in.op == Op::V_FMAAK_F32) in.src[in.sources++] = Operand{reg::Literal};
                    if (in.op == Op::V_CNDMASK_B32 || isCarryIn(in.op)) in.src[in.sources++] = Operand{reg::VccLo};
                    if (isCarryIn(in.op)) in.sdst = Operand{reg::VccLo};
                }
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
                if (opsel) return fail("op_sel (moities 16 bits) hors du sous-ensemble");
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
                } else {
                    in.dst = Operand{static_cast<uint16_t>(vdst + reg::Vgpr0), static_cast<uint8_t>(isMad64(in.op) ? 2 : 1)};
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
                size = 2;
                const unsigned nsa = (w >> 1) & 3, dim = (w >> 3) & 7;
                const bool r128 = (w >> 15) & 1, tfe = (w >> 16) & 1, lwe = (w >> 17) & 1, a16 = (w1 >> 30) & 1,
                           d16 = (w1 >> 31) & 1;
                if (nsa) return fail("image_load : adresses non contigues (NSA) hors du sous-ensemble");
                if (dim != 1) return fail(std::format("image_load : dimension {} (seule SQ_RSRC_IMG_2D est prise en charge)", dim));
                if (r128 || tfe || lwe || a16 || d16) return fail("image_load : options r128 / tfe / lwe / a16 / d16 hors du sous-ensemble");
                in.dmask = static_cast<uint8_t>((w >> 8) & 0xF);
                in.unorm = (w >> 12) & 1;
                in.glc = (w >> 13) & 1;
                in.slc = (w >> 25) & 1;
                in.dlc = (w >> 7) & 1;
                if (in.dmask == 0) return fail("image_load : dmask nul");
                in.dst = Operand{static_cast<uint16_t>(((w1 >> 8) & 0xFF) + reg::Vgpr0),
                                 static_cast<uint8_t>(std::popcount(static_cast<unsigned>(in.dmask)))};
                in.src[0] = Operand{static_cast<uint16_t>((w1 & 0xFF) + reg::Vgpr0), 2};
                in.sources = 1;
                in.resource = static_cast<uint8_t>(((w1 >> 16) & 0x1F) * 4);
                if (in.resource + 8 > 106) return fail("image_load : descripteur hors des registres scalaires");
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
    if (suffixed) name += in.vop3 ? "_e64" : "_e32";
    std::vector<std::string> ops;
    auto add = [&](const Operand& o) { ops.push_back(operandText(in, o)); };
    switch (oi.format) {
        case Format::SOPP:
            switch (in.op) {
                case Op::S_ENDPGM:
                case Op::S_CODE_END: break;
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
            add(in.src[0]);
            ops.push_back(regName(in.resource, 8));
            std::string flags = std::format(" dmask:0x{:x} dim:SQ_RSRC_IMG_2D", in.dmask);
            if (in.unorm) flags += " unorm";
            if (in.glc) flags += " glc";
            if (in.slc) flags += " slc";
            if (in.dlc) flags += " dlc";
            std::string s = name + " " + ops[0] + ", " + ops[1] + ", " + ops[2] + flags;
            return s;
        }
        default:
            if (oi.format == Format::VOPC) {
                if (!isCompareX(in.op)) add(in.dst);
            } else if (in.op != Op::V_NOP && !(oi.format == Format::SOPC)) {
                add(in.dst);
            }
            if (isVop3b(in.op) && (in.vop3 || oi.format == Format::VOP3)) add(in.sdst);
            if (isCarryIn(in.op) && !in.vop3) add(in.sdst);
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
    if (in.clamp) s += " clamp";
    static constexpr const char* kOmod[] = {"", " mul:2", " mul:4", " div:2"};
    s += kOmod[in.omod & 3];
    return s;
}

}  // namespace ps5v::gpu::rdna
