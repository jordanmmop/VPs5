// Reference execution of the RDNA 2 subset: waves of up to 32 lanes, EXEC
// mask, VCC, SCC, M0, written from AMD's public ISA documentation. Semantics
// not verified on a real RDNA 2 GPU: see docs/gpu-rdna.md for what is checked.

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>

#include "gpu/rdna/RdnaShader.h"

namespace ps5v::gpu {

using namespace rdna;

namespace {

inline float f(uint32_t v) { return std::bit_cast<float>(v); }
inline uint32_t u(float v) { return std::bit_cast<uint32_t>(v); }
inline uint32_t flushDenorm(uint32_t bits) { return (bits & 0x7F800000U) == 0 ? bits & 0x80000000U : bits; }
inline int32_t s32(uint32_t v) { return static_cast<int32_t>(v); }

bool nameIs(Op op, std::string_view prefix) { return std::string_view(info(op).name).starts_with(prefix); }

// Float result (OMOD, clamp and output denormal flushing apply).
bool floatResult(Op op) {
    const std::string_view n = info(op).name;
    if (n.starts_with("v_cmp") || op == Op::V_CVT_I32_F32 || op == Op::V_CVT_U32_F32) return false;
    return n.ends_with("_f32") || n.starts_with("v_cvt_f32_");
}

uint32_t inlineValue(uint16_t code, uint32_t literal) {
    if (code >= 128 && code <= 192) return code - 128U;
    if (code >= 193 && code <= 208) return static_cast<uint32_t>(192 - static_cast<int>(code));
    static constexpr float kFloats[] = {0.5F, -0.5F, 1.0F, -1.0F, 2.0F, -2.0F, 4.0F, -4.0F, 0.15915494F};
    if (code >= 240 && code <= 248) return code == 248 ? 0x3E22F983U : u(kFloats[code - 240]);
    return literal;  // 255
}

// Integer conversions of the ISA: truncation, NaN -> 0, saturation.
uint32_t cvtI32(float x) {
    if (std::isnan(x)) return 0;
    if (x <= -2147483648.0F) return 0x80000000U;
    if (x >= 2147483648.0F) return 0x7FFFFFFFU;
    return static_cast<uint32_t>(static_cast<int32_t>(x));
}
uint32_t cvtU32(float x) {
    if (std::isnan(x) || x <= 0.0F) return 0;
    if (x >= 4294967296.0F) return 0xFFFFFFFFU;
    return static_cast<uint32_t>(x);
}

// min / max of the ISA (IEEE mode off): a NaN operand gives the other one; -0 < +0.
float fmin(float a, float b) {
    if (std::isnan(a)) return b;
    if (std::isnan(b)) return a;
    if (a == b) return std::signbit(a) ? a : b;
    return a < b ? a : b;
}
float fmax(float a, float b) {
    if (std::isnan(a)) return b;
    if (std::isnan(b)) return a;
    if (a == b) return std::signbit(a) ? b : a;
    return a > b ? a : b;
}

// Condition of a comparison ("lt", "nge"... from v_cmp_lt_f32, s_cmpk_eq_u32...), computed once per opcode.
std::string_view condition(Op op) {
    static const auto table = [] {
        std::array<std::string_view, static_cast<std::size_t>(Op::Count)> t{};
        for (std::size_t i = 0; i < t.size(); ++i) {
            const std::string_view n = info(static_cast<Op>(i)).name;
            if (!n.starts_with("v_cmp") && !n.starts_with("s_cmp")) continue;
            const std::size_t first = n.find('_', 2), last = n.rfind('_');
            t[i] = n.substr(first + 1, last - first - 1);
        }
        return t;
    }();
    return table[static_cast<std::size_t>(op)];
}

bool fcompare(Op op, float a, float b) {
    const bool lt = a < b, eq = a == b, gt = a > b, unordered = std::isnan(a) || std::isnan(b);
    const std::string_view c = condition(op);
    if (c == "f") return false;
    if (c == "lt") return lt;
    if (c == "eq") return eq;
    if (c == "le") return lt || eq;
    if (c == "gt") return gt;
    if (c == "lg") return lt || gt;
    if (c == "ge") return gt || eq;
    if (c == "o") return !unordered;
    if (c == "u") return unordered;
    if (c == "nge") return !(gt || eq);
    if (c == "nlg") return !(lt || gt);
    if (c == "ngt") return !gt;
    if (c == "nle") return !(lt || eq);
    if (c == "neq") return !eq;
    if (c == "nlt") return !lt;
    return true;  // tru
}
template <typename T>
bool icompare(Op op, T a, T b) {
    const std::string_view c = condition(op);
    if (c == "f") return false;
    if (c == "lt") return a < b;
    if (c == "eq") return a == b;
    if (c == "le") return a <= b;
    if (c == "gt") return a > b;
    if (c == "ne") return a != b;
    if (c == "ge") return a >= b;
    return true;  // t
}

// v_cmp_class_f32: bit of the class of a in the mask (raw bits, no flushing).
bool floatClass(uint32_t a, uint32_t mask) {
    const bool neg = a >> 31;
    const uint32_t exp = (a >> 23) & 0xFF, man = a & 0x7FFFFF;
    unsigned bit;
    if (exp == 0xFF) {
        bit = man == 0 ? (neg ? 2 : 9) : ((man >> 22) & 1 ? 1 : 0);
    } else if (exp == 0) {
        bit = man == 0 ? (neg ? 5 : 6) : (neg ? 4 : 7);
    } else {
        bit = neg ? 3 : 8;
    }
    return (mask >> bit) & 1;
}

bool writesCarry(Op op) {
    return op == Op::V_ADD_CO_U32 || op == Op::V_SUB_CO_U32 || op == Op::V_SUBREV_CO_U32 || op == Op::V_MAD_U64_U32 ||
           op == Op::V_MAD_I64_I32 || op == Op::V_ADD_CO_CI_U32 || op == Op::V_SUB_CO_CI_U32 ||
           op == Op::V_SUBREV_CO_CI_U32;
}

// Bit field extract: (v >> offset) & ((1 << width) - 1), sign-extended for _i32. The width is masked by
// the caller (5 bits for v_bfe, 7 for s_bfe). When the field reaches bit 31 (offset + width >= 32) the
// result is the shift alone, arithmetic for _i32 - the reading of LLVM's constant folding of ubfe / sbfe.
uint32_t bfe(uint32_t v, uint32_t offset, uint32_t width, bool sign) {
    offset &= 31;
    if (width == 0) return 0;
    if (offset + width >= 32) return sign ? static_cast<uint32_t>(s32(v) >> offset) : v >> offset;
    uint32_t r = (v >> offset) & ((1U << width) - 1);
    if (sign && ((r >> (width - 1)) & 1)) r |= ~((1U << width) - 1);
    return r;
}

// Read-modify-write of buffer and LDS atomics.
uint32_t atomicResult(Op op, uint32_t old, uint32_t v) {
    switch (op) {
        case Op::BUFFER_ATOMIC_ADD: case Op::DS_ADD_U32: case Op::DS_ADD_RTN_U32: return old + v;
        case Op::BUFFER_ATOMIC_SUB: case Op::DS_SUB_U32: case Op::DS_SUB_RTN_U32: return old - v;
        case Op::BUFFER_ATOMIC_SMIN: case Op::DS_MIN_I32: case Op::DS_MIN_RTN_I32: return static_cast<uint32_t>(std::min(s32(old), s32(v)));
        case Op::BUFFER_ATOMIC_SMAX: case Op::DS_MAX_I32: case Op::DS_MAX_RTN_I32: return static_cast<uint32_t>(std::max(s32(old), s32(v)));
        case Op::BUFFER_ATOMIC_UMIN: case Op::DS_MIN_U32: case Op::DS_MIN_RTN_U32: return std::min(old, v);
        case Op::BUFFER_ATOMIC_UMAX: case Op::DS_MAX_U32: case Op::DS_MAX_RTN_U32: return std::max(old, v);
        case Op::BUFFER_ATOMIC_AND: case Op::DS_AND_B32: case Op::DS_AND_RTN_B32: return old & v;
        case Op::BUFFER_ATOMIC_OR: case Op::DS_OR_B32: case Op::DS_OR_RTN_B32: return old | v;
        default: return old ^ v;  // xor
    }
}

// DPP16 source lane of lane l (-1: outside the row), RDNA 2 controls (rows of 16 lanes).
int dppSource(uint16_t c, unsigned l) {
    const unsigned row = l & ~15U, i = l & 15U, n = c & 0xFU;
    if (c <= 0xFF) return static_cast<int>((l & ~3U) + ((c >> (2 * (l & 3))) & 3));  // quad_perm
    if (c <= 0x10F) return i + n <= 15 ? static_cast<int>(l + n) : -1;                // row_shl: reads lane + n
    if (c <= 0x11F) return i >= n ? static_cast<int>(l - n) : -1;                     // row_shr: reads lane - n
    if (c <= 0x12F) return static_cast<int>(row + ((i - n) & 15U));                   // row_ror
    if (c == 0x140) return static_cast<int>(row + 15 - i);                            // row_mirror
    if (c == 0x141) return static_cast<int>((l & ~7U) + 7 - (l & 7U));                // row_half_mirror
    if (c <= 0x15F) return static_cast<int>(row + n);                                 // row_share
    return static_cast<int>(row + (i ^ n));                                           // row_xmask
}

struct Wave {
    std::array<uint32_t, 128> s{};  // SGPR space (106 vcc_lo, 107 vcc_hi, 124 m0, 125 null, 126 exec_lo, 127 exec_hi)
    bool scc = false;
    std::vector<uint32_t> v;        // VGPR r of lane l: v[r * 32 + l]
    uint32_t& vr(unsigned r, unsigned l) { return v[r * 32 + l]; }
};

// v0.16: kinds of the pre-decoded instructions (RdnaFastOp::kind; 0 = generic path).
enum FastKind : uint16_t {
    kFastGeneric = 0,
    kFastMov, kFastCndmask,
    kFastAddF, kFastSubF, kFastSubrevF, kFastMulF, kFastMinF, kFastMaxF,  // f32, 2 sources
    kFastFmaF, kFastFmacF, kFastFmamkF, kFastFmaakF,
    kFastCvtF32I32, kFastCvtF32U32, kFastCvtI32F32, kFastCvtU32F32,
    kFastAddU, kFastSubU, kFastSubrevU, kFastAnd, kFastOr, kFastXor, kFastLshlrev, kFastLshrrev, kFastAshrrev,
    kFastMulLo,
    kFastCmpF, kFastCmpI, kFastCmpU,  // VOPC without v_cmp(x)_class
    kFastInterpP1, kFastInterpP2, kFastInterpMov,
};
// Conditions of the comparisons (from the mnemonic, as condition() above).
enum FastCond : uint8_t { kCF, kCLt, kCEq, kCLe, kCGt, kCLg, kCGe, kCO, kCU, kCNge, kCNlg, kCNgt, kCNle, kCNeq, kCNlt, kCTru, kCNe, kCT };

uint8_t fastCondition(Op op) {
    static constexpr std::pair<std::string_view, FastCond> kNames[] = {
        {"f", kCF}, {"lt", kCLt}, {"eq", kCEq}, {"le", kCLe}, {"gt", kCGt}, {"lg", kCLg}, {"ge", kCGe}, {"o", kCO}, {"u", kCU},
        {"nge", kCNge}, {"nlg", kCNlg}, {"ngt", kCNgt}, {"nle", kCNle}, {"neq", kCNeq}, {"nlt", kCNlt}, {"tru", kCTru},
        {"ne", kCNe}, {"t", kCT}};
    for (const auto& [name, c] : kNames) {
        if (condition(op) == name) return c;
    }
    return 0xFF;
}

RdnaFastSource fastSource(const rdna::Instruction& in, const Operand& o) {
    RdnaFastSource s;
    s.abs = o.abs;
    s.neg = o.neg;
    if (o.isVgpr()) {
        s.kind = 1;
        s.reg = static_cast<uint16_t>(o.code - reg::Vgpr0);
    } else if (o.code < 128 && o.code != reg::Null) {
        s.kind = 2;
        s.reg = o.code;
    } else {
        s.value = o.code == reg::Null ? 0 : inlineValue(o.code, in.literal);  // read as sread() does
    }
    return s;
}

// The pre-decoded form of an instruction, kind 0 when the generic path runs it.
RdnaFastOp predecode(const rdna::Instruction& in) {
    RdnaFastOp f;
    const Format format = info(in).format;
    if (in.dpp || in.op == Op::V_NOP) return f;
    if (format != Format::VOP1 && format != Format::VOP2 && format != Format::VOP3 && format != Format::VOPC &&
        format != Format::VINTRP) {
        return f;
    }
    uint16_t kind = kFastGeneric;
    unsigned sources = 2;
    switch (in.op) {
        case Op::V_MOV_B32: kind = kFastMov, sources = 1; break;
        case Op::V_CNDMASK_B32: kind = kFastCndmask, sources = 3; break;
        case Op::V_ADD_F32: kind = kFastAddF; break;
        case Op::V_SUB_F32: kind = kFastSubF; break;
        case Op::V_SUBREV_F32: kind = kFastSubrevF; break;
        case Op::V_MUL_F32: kind = kFastMulF; break;
        case Op::V_MIN_F32: kind = kFastMinF; break;
        case Op::V_MAX_F32: kind = kFastMaxF; break;
        case Op::V_FMA_F32: kind = kFastFmaF, sources = 3; break;
        case Op::V_FMAC_F32: kind = kFastFmacF; break;
        case Op::V_FMAMK_F32: kind = kFastFmamkF, sources = 3; break;  // sources (a, K, b): K read from the literal
        case Op::V_FMAAK_F32: kind = kFastFmaakF, sources = 3; break;  // sources (a, b, K)
        case Op::V_CVT_F32_I32: kind = kFastCvtF32I32, sources = 1; break;
        case Op::V_CVT_F32_U32: kind = kFastCvtF32U32, sources = 1; break;
        case Op::V_CVT_I32_F32: kind = kFastCvtI32F32, sources = 1; break;
        case Op::V_CVT_U32_F32: kind = kFastCvtU32F32, sources = 1; break;
        case Op::V_ADD_NC_U32: kind = kFastAddU; break;
        case Op::V_SUB_NC_U32: kind = kFastSubU; break;
        case Op::V_SUBREV_NC_U32: kind = kFastSubrevU; break;
        case Op::V_AND_B32: kind = kFastAnd; break;
        case Op::V_OR_B32: kind = kFastOr; break;
        case Op::V_XOR_B32: kind = kFastXor; break;
        case Op::V_LSHLREV_B32: kind = kFastLshlrev; break;
        case Op::V_LSHRREV_B32: kind = kFastLshrrev; break;
        case Op::V_ASHRREV_I32: kind = kFastAshrrev; break;
        case Op::V_MUL_LO_U32: kind = kFastMulLo; break;
        case Op::V_INTERP_P1_F32: kind = kFastInterpP1, sources = 1; break;
        case Op::V_INTERP_P2_F32: kind = kFastInterpP2, sources = 1; break;
        case Op::V_INTERP_MOV_F32: kind = kFastInterpMov, sources = 0; break;
        case Op::V_CMP_CLASS_F32:
        case Op::V_CMPX_CLASS_F32: return f;
        default:
            if (format == Format::VOPC) {
                const uint8_t c = fastCondition(in.op);
                if (c == 0xFF) return f;
                kind = isFloatOp(in.op) ? kFastCmpF : std::string_view(info(in).name).ends_with("i32") ? kFastCmpI : kFastCmpU;
                f.cond = c;
                f.cmpx = isCompareX(in.op);
                f.vd = in.dst.code;
                break;
            }
            return f;
    }
    if (in.sources != sources) return f;  // not the form expected here: generic path
    if (format != Format::VOPC) {
        if (!in.dst.isVgpr() || in.dst.count != 1) return f;
        f.vd = static_cast<uint16_t>(in.dst.code - reg::Vgpr0);
    }
    for (unsigned k = 0; k < sources; ++k) {
        if (in.src[k].count != 1) return f;
        f.src[k] = fastSource(in, in.src[k]);
    }
    if (kind == kFastCndmask && f.src[2].kind == 1) return f;  // the mask is a scalar (the decoder sees to it)
    f.omod = in.omod;
    f.clamp = in.clamp;
    f.literal = in.literal;
    if (format == Format::VINTRP) f.literal = in.attr | uint32_t{in.attrChan} << 8 | uint32_t{in.interpSel} << 16;
    f.kind = kind;
    return f;
}

}  // namespace

std::size_t RdnaProgram::indexOf(uint32_t offset) const {
    auto it = std::lower_bound(code.begin(), code.end(), offset,
                               [](const rdna::Instruction& in, uint32_t o) { return in.offset < o; });
    return it != code.end() && it->offset == offset ? static_cast<std::size_t>(it - code.begin()) : code.size();
}

std::string buildRdnaProgram(std::span<const uint32_t> words, uint32_t flags, RdnaProgram& out) {
    out = RdnaProgram{};
    if (words.empty()) return "programme RDNA 2 vide";
    if (words.size() > 65536) return std::format("programme RDNA 2 de {} mots (au plus 65536)", words.size());
    if (std::string e = decode(words, out.code); !e.empty()) return "decodage RDNA 2 : " + e;
    out.words.assign(words.begin(), words.end());
    out.packedOutput = flags & kRdnaPackedOutput;
    out.floatMode = static_cast<uint8_t>(flags >> 8);
    out.compute = flags & kRdnaCompute;
    out.vertex = flags & kRdnaVertex;
    out.pixelExport = flags & kRdnaPixelExport;
    if (int{out.compute} + int{out.vertex} + int{out.pixelExport} > 1) return "programme RDNA 2 de plusieurs etages a la fois";
    if (out.pixelExport) {  // bits 31..16: SPI_PS_INPUT_ADDR
        out.psInputs = flags >> 16;
        if (out.psInputs & ~kRdnaPsInputs) {
            return std::format("entrees de shader de pixels 0x{:X} non prises en charge (PERSP_CENTER, LINEAR_CENTER, "
                               "POS_X_FLOAT, POS_Y_FLOAT seulement)", out.psInputs);
        }
        flags &= 0xFFFFU;
        if (out.packedOutput) return "sortie empaquetee demandee pour un shader de pixels a export";
    }
    if (out.vertex && (flags >> 16)) return std::format("drapeaux de shader de sommets inconnus (0x{:08X})", flags);
    if (out.vertex && out.packedOutput) return "sortie empaquetee demandee pour un shader de sommets";
    out.ldsBytes = ((flags >> 16) & 0xFF) * 512;
    if (flags >> 24) return std::format("drapeaux de programme RDNA 2 inconnus (0x{:08X})", flags);
    if (!out.compute && out.ldsBytes) return "LDS demandee pour un shader de pixels";
    if (out.compute && out.packedOutput) return "sortie empaquetee demandee pour un shader de calcul";
    if (out.ldsBytes > kRdnaMaxLdsBytes) {
        return std::format("LDS de {} octets (au plus {} dans ce projet)", out.ldsBytes, kRdnaMaxLdsBytes);
    }
    if (out.floatMode & 0x3) return std::format("mode d'arrondi f32 {} non pris en charge (seul l'arrondi au plus proche)", out.floatMode & 3);
    const uint32_t end = static_cast<uint32_t>(words.size() * 4);
    unsigned vmax = 8;
    for (const rdna::Instruction& in : out.code) {
        const std::string where = std::format("octet 0x{:X} ({})", in.offset, disassemble(in));
        if (isBranch(in.op)) {
            const int64_t t = branchTarget(in);
            if (t < 0 || t > end || (t < end && out.indexOf(static_cast<uint32_t>(t)) == out.code.size())) {
                return where + " : branchement hors du programme ou au milieu d'une instruction";
            }
        }
        if ((in.clamp || in.omod) && !floatResult(in.op)) {
            return where + " : clamp / omod sur une instruction non flottante, non pris en charge par l'interprete";
        }
        if (in.op == Op::V_MAD_I64_I32 && in.sdst.code != reg::Null) {
            return where + " : retenue de v_mad_i64_i32 non prise en charge";
        }
        const Format f = info(in).format;
        const bool crossDs = in.op == Op::DS_BPERMUTE_B32 || in.op == Op::DS_SWIZZLE_B32;
        const bool memory = f == Format::SMEM || f == Format::MUBUF || (f == Format::DS && !crossDs);
        const bool vertexLoad = out.vertex && (f == Format::SMEM || (f == Format::MUBUF && !isMemoryStore(in.op)));
        // v0.17: a pixel shader exchanges values inside its 2 x 2 quads (the derivatives): DPP quad_perm on every row
        // and bank (the position of a quad in its wave is not fixed: Vulkan does not know it), ds_swizzle_b32 in
        // quad mode (offset bit 15). The other exchanges cross the quads: refused.
        const bool quadDpp = in.dpp && in.dppCtrl <= 0xFF;
        const bool quadSwizzle = in.op == Op::DS_SWIZZLE_B32 && (in.memOffset & 0x8000);
        if (out.pixelExport && (quadDpp || quadSwizzle)) {
            if (quadDpp && (in.rowMask != 0xF || in.bankMask != 0xF)) {
                return where + " : DPP d'un shader de pixels avec row_mask ou bank_mask partiel (la place d'un quad dans "
                               "sa vague n'est pas fixee)";
            }
            out.quadExchange = true;
        } else if (out.pixelExport && isCrossLane(in) && in.op != Op::V_READFIRSTLANE_B32) {
            return where + " : un shader de pixels n'echange des valeurs qu'entre les voies d'un quad (DPP quad_perm, "
                           "ds_swizzle_b32 en mode quad)";
        }
        if (!out.compute && !vertexLoad && !(out.pixelExport && (quadDpp || quadSwizzle)) &&
            (memory || in.op == Op::S_BARRIER || (isCrossLane(in) && in.op != Op::V_READFIRSTLANE_B32))) {
            return where + (out.vertex ? " : un shader de sommets lit les tampons ; LDS, ecritures, barrieres et operations "
                                         "entre voies reservees aux shaders de calcul"
                                       : " : memoire, barriere et operations entre voies reservees aux shaders de calcul");
        }
        if ((out.compute || out.vertex) && in.op == Op::IMAGE_LOAD) return where + " : image_load reserve aux shaders de pixels";
        const bool sampling = f == Format::MIMG && in.op != Op::IMAGE_LOAD;
        if ((sampling || in.op == Op::S_WQM_B32) && !out.pixelExport) {
            return where + " : echantillonnage et mode quad entier reserves aux shaders de pixels a export (v0.15)";
        }
        if (sampling && (in.resource % 8 != 0 || in.resource >= 8 * kTextureSlots)) {
            return where + " : descripteur de texture ailleurs que dans s[8k:8k+7] (k = 0 a 3)";
        }
        if (sampling && (in.sampler % 8 != 4 || in.sampler >= 8 * kTextureSlots)) {
            return where + " : echantillonneur ailleurs que dans les mots 4 a 7 d'un descripteur de texture (s[8k+4:8k+7])";
        }
        if (f == Format::VINTRP) {
            if (!out.pixelExport) return where + " : interpolation reservee aux shaders de pixels a export (v0.12)";
            if (in.attr >= kRdnaMaxParams) return where + std::format(" : attribut au-dela de attr{}", kRdnaMaxParams - 1);
            out.params = std::max(out.params, unsigned{in.attr} + 1);
        }
        if (f == Format::EXP) {
            const uint8_t t = in.expTarget;
            if (out.vertex) {
                if (t != 12 && !(t >= 32 && t < 32 + kRdnaMaxParams)) {
                    return where + std::format(" : un shader de sommets exporte pos0 et param0 a param{}", kRdnaMaxParams - 1);
                }
                if (t >= 32) out.params = std::max(out.params, unsigned{t} - 31);
            } else if (out.pixelExport) {
                if (t > 9) return where + " : un shader de pixels exporte mrt0 a mrt7, mrtz (ou null)";
                if (t < kRdnaMaxTargets) out.exportMask = static_cast<uint8_t>(out.exportMask | (1U << t));
                if (t == 8) out.exportsDepth = true;
            } else {
                return where + " : export reserve au pipeline graphique (v0.12)";
            }
        }
        if (f == Format::DS && !crossDs && out.ldsBytes == 0) return where + " : acces a la LDS sans LDS allouee";
        out.crossLane = out.crossLane || isCrossLane(in);
        out.quadLanes = out.quadLanes || in.op == Op::S_WQM_B32 || in.op == Op::IMAGE_SAMPLE || in.op == Op::IMAGE_SAMPLE_B ||
                        isCrossLane(in);
        out.barrier = out.barrier || in.op == Op::S_BARRIER;
        auto see = [&](const Operand& o) {
            if (o.isVgpr()) vmax = std::max(vmax, static_cast<unsigned>(o.code - reg::Vgpr0 + o.count));
        };
        see(in.dst);
        for (unsigned k = 0; k < in.sources; ++k) see(in.src[k]);
        if (f == Format::MIMG || isFloatOp(in.op) || nameIs(in.op, "v_cvt_f32_")) out.usesFloat = true;
        for (unsigned k = 0; k < in.sources; ++k) {
            const uint16_t c = in.src[k].code;
            if (c >= reg::Vgpr0 + 4 && c < reg::Vgpr0 + 8) out.usesFloat = true;
        }
    }
    // v0.17: the quad exchanges read the other invocations of the quad in the SPIR-V translation, one invocation per
    // lane: the four lanes must go through the same instructions, so no branch in such a pixel shader.
    if (out.quadExchange) {
        for (const rdna::Instruction& in : out.code) {
            if (isBranch(in.op)) {
                return std::format("octet 0x{:X} ({}) : branchement dans un shader de pixels qui echange des valeurs entre les "
                                   "voies d'un quad (les quatre voies doivent passer par les memes instructions)",
                                   in.offset, disassemble(in));
            }
        }
    }
    // v0.15: the descriptors and samplers of image_sample* are registers the program never writes (Vulkan's sampler
    // is fixed when the pipeline is created, docs/gpu-rdna.md section 13).
    std::array<bool, 128> written{};
    for (const rdna::Instruction& in : out.code) {
        const Format f = info(in).format;
        const bool sdst = f == Format::SOP1 || f == Format::SOP2 || f == Format::SOPK || f == Format::SMEM ||
                          in.op == Op::V_READFIRSTLANE_B32 || in.op == Op::V_READLANE_B32 || (f == Format::VOPC && !isCompareX(in.op));
        if (sdst && in.dst.code < 128) {
            for (unsigned k = 0; k < std::max<unsigned>(in.dst.count, 1) && in.dst.code + k < 128; ++k) written[in.dst.code + k] = true;
        }
        if (writesCarryMask(in) && in.sdst.code < 128) written[in.sdst.code] = true;
    }
    for (const rdna::Instruction& in : out.code) {
        if (info(in).format != Format::MIMG || in.op == Op::IMAGE_LOAD) continue;
        std::vector<unsigned> read;
        for (unsigned r = 0; r < 8; ++r) read.push_back(in.resource + r);
        for (unsigned r = 0; r < 4; ++r) read.push_back(in.sampler + r);
        for (const unsigned r : read) {
            if (written[r]) {
                return std::format("octet 0x{:X} ({}) : descripteur ou echantillonneur ecrit par le programme (s{}), non pris en charge",
                                   in.offset, disassemble(in), r);
            }
        }
    }
    if (vmax > 256) return "registres vectoriels au-dela de v255";
    out.vgprs = vmax;
    out.fast.reserve(out.code.size());
    for (const rdna::Instruction& in : out.code) out.fast.push_back(predecode(in));
    uint64_t h = 0xcbf29ce484222325ULL ^ flags;
    for (uint32_t w : words) {
        for (int k = 0; k < 4; ++k) h = (h ^ ((w >> (8 * k)) & 0xFF)) * 0x100000001b3ULL;
    }
    out.hash = h;
    return {};
}

namespace {

// What the instructions reach outside the registers.
struct Env {
    const ShaderTextures* textures = nullptr;  // pixel shaders
    std::span<const RdnaBuffer> buffers;        // compute shaders, vertex shaders
    std::vector<uint32_t>* lds = nullptr;       // LDS of the group
    std::span<RdnaExports> exports;             // graphics pipeline: exports of each lane
    std::span<const RdnaFragment> fragments;    // pixel shader with export: each lane's triangle and coordinates
};

struct WaveRun {
    Wave w;
    std::size_t pc = 0;
    uint64_t steps = 0;
    bool done = false;
};

// v0.16: a pre-decoded instruction (predecode above) run over the 32 lanes at once: each source is read for every
// lane (a VGPR row, or one value for all of them), the operation computed for every lane, the result written to
// the active lanes only. Per lane, the operations and their order are those of the generic path (runUntilBarrier):
// the same results, bit for bit.
void runFast(const RdnaFastOp& op, Wave& w, const Env& env, bool flushIn, bool flushOut) {
    using Bits = std::array<uint32_t, 32>;
    using Floats = std::array<float, 32>;
    const uint32_t exec = w.s[reg::ExecLo];
    // Bits of a source (integer operations, v_mov, v_cndmask before its modifiers).
    auto raw = [&](const RdnaFastSource& s, Bits& out) {
        if (s.kind == 1) {
            std::memcpy(out.data(), &w.v[std::size_t{s.reg} * 32], sizeof out);
        } else {
            out.fill(s.kind == 2 ? w.s[s.reg] : s.value);
        }
    };
    // Float source: abs, neg, then input denormal flushing (fsrc of the generic path).
    auto fl = [&](const RdnaFastSource& s, Floats& out) {
        Bits b;
        raw(s, b);
        const uint32_t keep = s.abs ? 0x7FFFFFFFU : 0xFFFFFFFFU, flip = s.neg ? 0x80000000U : 0U;
        for (unsigned l = 0; l < 32; ++l) {
            const uint32_t x = (b[l] & keep) ^ flip;
            out[l] = f(flushIn ? flushDenorm(x) : x);
        }
    };
    auto row = [&] { return &w.v[std::size_t{op.vd} * 32]; };
    auto writeBits = [&](const Bits& r) {
        uint32_t* const d = row();
        for (unsigned l = 0; l < 32; ++l) {
            if ((exec >> l) & 1) d[l] = r[l];
        }
    };
    // Float result: OMOD, clamp, output denormal flushing (fres of the generic path).
    static constexpr float kOmod[] = {1.0F, 2.0F, 4.0F, 0.5F};
    auto fres = [&](float r) {
        if (op.omod) r *= kOmod[op.omod];
        if (op.clamp) r = std::isnan(r) ? 0.0F : std::clamp(r, 0.0F, 1.0F);
        const uint32_t b = u(r);
        return flushOut ? flushDenorm(b) : b;
    };
    auto writeFloats = [&](const Floats& r) {
        Bits b;
        for (unsigned l = 0; l < 32; ++l) b[l] = fres(r[l]);
        writeBits(b);
    };
    auto float2 = [&](auto fn) {
        Floats a, b, r;
        fl(op.src[0], a);
        fl(op.src[1], b);
        for (unsigned l = 0; l < 32; ++l) r[l] = fn(a[l], b[l]);
        writeFloats(r);
    };
    auto int2 = [&](auto fn) {
        Bits a, b, r;
        raw(op.src[0], a);
        raw(op.src[1], b);
        for (unsigned l = 0; l < 32; ++l) r[l] = fn(a[l], b[l]);
        writeBits(r);
    };
    auto compareResult = [&](uint32_t mask) {
        mask &= exec;  // inactive lanes: 0
        if (op.cmpx) {
            w.s[reg::ExecLo] = mask;
        } else if (op.vd < 128 && op.vd != reg::Null) {
            w.s[op.vd] = mask;
        }
    };
    auto maskOf = [](auto pred) {
        uint32_t m = 0;
        for (unsigned l = 0; l < 32; ++l) m |= static_cast<uint32_t>(pred(l)) << l;
        return m;
    };
    auto intCompare = [&](auto cast) {
        Bits a, b;
        raw(op.src[0], a);
        raw(op.src[1], b);
        auto x = [&](unsigned l) { return cast(a[l]); };
        auto y = [&](unsigned l) { return cast(b[l]); };
        uint32_t m = 0;
        switch (op.cond) {
            case kCF: m = 0; break;
            case kCLt: m = maskOf([&](unsigned l) { return x(l) < y(l); }); break;
            case kCEq: m = maskOf([&](unsigned l) { return x(l) == y(l); }); break;
            case kCLe: m = maskOf([&](unsigned l) { return x(l) <= y(l); }); break;
            case kCGt: m = maskOf([&](unsigned l) { return x(l) > y(l); }); break;
            case kCNe: m = maskOf([&](unsigned l) { return x(l) != y(l); }); break;
            case kCGe: m = maskOf([&](unsigned l) { return x(l) >= y(l); }); break;
            default: m = 0xFFFFFFFFU; break;  // t
        }
        compareResult(m);
    };
    switch (op.kind) {
        case kFastMov: {
            Bits a;
            raw(op.src[0], a);
            writeBits(a);
            return;
        }
        case kFastCndmask: {  // plain bits; VOP3 abs / neg act on the sign bit
            Bits a, b, r;
            raw(op.src[0], a);
            raw(op.src[1], b);
            const uint32_t sel = op.src[2].kind == 2 ? w.s[op.src[2].reg] : op.src[2].value;
            auto mod = [](uint32_t v, const RdnaFastSource& s) {
                if (s.abs) v &= 0x7FFFFFFFU;
                if (s.neg) v ^= 0x80000000U;
                return v;
            };
            for (unsigned l = 0; l < 32; ++l) r[l] = ((sel >> l) & 1) ? mod(b[l], op.src[1]) : mod(a[l], op.src[0]);
            writeBits(r);
            return;
        }
        case kFastAddF: float2([](float x, float y) { return x + y; }); return;
        case kFastSubF: float2([](float x, float y) { return x - y; }); return;
        case kFastSubrevF: float2([](float x, float y) { return y - x; }); return;
        case kFastMulF: float2([](float x, float y) { return x * y; }); return;
        case kFastMinF: float2([](float x, float y) { return fmin(x, y); }); return;
        case kFastMaxF: float2([](float x, float y) { return fmax(x, y); }); return;
        case kFastFmaF:
        case kFastFmamkF:
        case kFastFmaakF: {
            Floats a, b, c, r;
            fl(op.src[0], a);
            if (op.kind == kFastFmamkF) {  // (a, K, b): K as read, without modifiers or flushing
                b.fill(f(op.literal));
            } else {
                fl(op.src[1], b);
            }
            if (op.kind == kFastFmaakF) {  // (a, b, K)
                c.fill(f(op.literal));
            } else {
                fl(op.src[2], c);
            }
            for (unsigned l = 0; l < 32; ++l) r[l] = std::fma(a[l], b[l], c[l]);
            writeFloats(r);
            return;
        }
        case kFastFmacF: {
            Floats a, b, r;
            fl(op.src[0], a);
            fl(op.src[1], b);
            const uint32_t* const acc = row();
            for (unsigned l = 0; l < 32; ++l) r[l] = std::fma(a[l], b[l], f(flushIn ? flushDenorm(acc[l]) : acc[l]));
            writeFloats(r);
            return;
        }
        case kFastCvtF32I32:
        case kFastCvtF32U32: {
            Bits a, r;
            raw(op.src[0], a);
            for (unsigned l = 0; l < 32; ++l) {
                r[l] = fres(op.kind == kFastCvtF32I32 ? static_cast<float>(s32(a[l])) : static_cast<float>(a[l]));
            }
            writeBits(r);
            return;
        }
        case kFastCvtI32F32:
        case kFastCvtU32F32: {
            Floats a;
            Bits r;
            fl(op.src[0], a);
            for (unsigned l = 0; l < 32; ++l) r[l] = op.kind == kFastCvtI32F32 ? cvtI32(a[l]) : cvtU32(a[l]);
            writeBits(r);
            return;
        }
        case kFastAddU: int2([](uint32_t x, uint32_t y) { return x + y; }); return;
        case kFastSubU: int2([](uint32_t x, uint32_t y) { return x - y; }); return;
        case kFastSubrevU: int2([](uint32_t x, uint32_t y) { return y - x; }); return;
        case kFastAnd: int2([](uint32_t x, uint32_t y) { return x & y; }); return;
        case kFastOr: int2([](uint32_t x, uint32_t y) { return x | y; }); return;
        case kFastXor: int2([](uint32_t x, uint32_t y) { return x ^ y; }); return;
        case kFastLshlrev: int2([](uint32_t x, uint32_t y) { return y << (x & 31); }); return;
        case kFastLshrrev: int2([](uint32_t x, uint32_t y) { return y >> (x & 31); }); return;
        case kFastAshrrev: int2([](uint32_t x, uint32_t y) { return static_cast<uint32_t>(s32(y) >> (x & 31)); }); return;
        case kFastMulLo: int2([](uint32_t x, uint32_t y) { return x * y; }); return;
        case kFastCmpF: {
            Floats a, b;
            fl(op.src[0], a);
            fl(op.src[1], b);
            auto lt = [&](unsigned l) { return a[l] < b[l]; };
            auto eq = [&](unsigned l) { return a[l] == b[l]; };
            auto gt = [&](unsigned l) { return a[l] > b[l]; };
            auto un = [&](unsigned l) { return std::isnan(a[l]) || std::isnan(b[l]); };
            uint32_t m = 0;
            switch (op.cond) {
                case kCF: m = 0; break;
                case kCLt: m = maskOf(lt); break;
                case kCEq: m = maskOf(eq); break;
                case kCLe: m = maskOf([&](unsigned l) { return lt(l) || eq(l); }); break;
                case kCGt: m = maskOf(gt); break;
                case kCLg: m = maskOf([&](unsigned l) { return lt(l) || gt(l); }); break;
                case kCGe: m = maskOf([&](unsigned l) { return gt(l) || eq(l); }); break;
                case kCO: m = maskOf([&](unsigned l) { return !un(l); }); break;
                case kCU: m = maskOf(un); break;
                case kCNge: m = maskOf([&](unsigned l) { return !(gt(l) || eq(l)); }); break;
                case kCNlg: m = maskOf([&](unsigned l) { return !(lt(l) || gt(l)); }); break;
                case kCNgt: m = maskOf([&](unsigned l) { return !gt(l); }); break;
                case kCNle: m = maskOf([&](unsigned l) { return !(lt(l) || eq(l)); }); break;
                case kCNeq: m = maskOf([&](unsigned l) { return !eq(l); }); break;
                case kCNlt: m = maskOf([&](unsigned l) { return !lt(l); }); break;
                default: m = 0xFFFFFFFFU; break;  // tru
            }
            compareResult(m);
            return;
        }
        case kFastCmpI: intCompare([](uint32_t v) { return s32(v); }); return;
        case kFastCmpU: intCompare([](uint32_t v) { return v; }); return;
        case kFastInterpP1:
        case kFastInterpP2:
        case kFastInterpMov: {  // P0 + P10 * i + P20 * j of each lane's triangle, computed once per triangle met
            const unsigned attr = op.literal & 0xFF, chan = (op.literal >> 8) & 0xFF, sel = op.literal >> 16;
            Floats ij{};
            if (op.kind != kFastInterpMov) fl(op.src[0], ij);
            uint32_t* const d = row();
            const std::array<RdnaExports, 3>* last = nullptr;
            float p0 = 0, d1 = 0, d2 = 0;
            const unsigned n = static_cast<unsigned>(std::min<std::size_t>(env.fragments.size(), 32));
            for (unsigned l = 0; l < n; ++l) {
                const std::array<RdnaExports, 3>* tri = env.fragments[l].vertices;
                if (!((exec >> l) & 1) || !tri) continue;
                if (tri != last) {
                    last = tri;
                    auto param = [&](unsigned k) {
                        const uint32_t b = (*tri)[k].params[attr][chan];
                        return f(flushIn ? flushDenorm(b) : b);
                    };
                    p0 = param(0);
                    auto delta = [&](unsigned k) {
                        const uint32_t b = u(param(k) - p0);
                        return f(flushOut ? flushDenorm(b) : b);
                    };
                    d1 = delta(1);
                    d2 = delta(2);
                }
                if (op.kind == kFastInterpP1) {
                    d[l] = fres(std::fma(d1, ij[l], p0));
                } else if (op.kind == kFastInterpP2) {
                    const uint32_t acc = d[l];
                    d[l] = fres(std::fma(d2, ij[l], f(flushIn ? flushDenorm(acc) : acc)));
                } else {
                    d[l] = sel == 2 ? u(p0) : u(sel == 0 ? d1 : d2);
                }
            }
            return;
        }
        default: return;
    }
}

// Runs a wave until its end (done) or an s_barrier (pc after it). Empty string, or why it stopped.
std::string runUntilBarrier(const RdnaProgram& p, WaveRun& run, const Env& env) {
    Wave& w = run.w;
    std::size_t& pc = run.pc;
    uint64_t& steps = run.steps;
    const bool flushIn = p.flushInputs(), flushOut = p.flushOutputs();
    // v0.16: pre-decoded instructions (none: every instruction takes the generic path).
    const RdnaFastOp* const fastOps = p.fast.size() == p.code.size() ? p.fast.data() : nullptr;

    auto sread = [&](const rdna::Instruction& in, const Operand& o) -> uint32_t {
        if (o.code < 128) return o.code == reg::Null ? 0 : w.s[o.code];
        return inlineValue(o.code, in.literal);
    };
    // DPP16: values of source 0 fetched from other lanes (set for one instruction).
    const std::array<uint32_t, 32>* dppValues = nullptr;
    auto vread = [&](const rdna::Instruction& in, const Operand& o, unsigned l) -> uint32_t {
        if (dppValues && &o == &in.src[0]) return (*dppValues)[l];
        return o.isVgpr() ? w.vr(o.code - reg::Vgpr0, l) : sread(in, o);
    };
    auto vread64 = [&](const rdna::Instruction& in, const Operand& o, unsigned l) -> uint64_t {
        if (o.isVgpr()) return uint64_t{w.vr(o.code - reg::Vgpr0, l)} | uint64_t{w.vr(o.code - reg::Vgpr0 + 1, l)} << 32;
        if (o.code < 106) return uint64_t{w.s[o.code]} | uint64_t{w.s[o.code + 1]} << 32;
        if (o.code == reg::VccLo || o.code == reg::ExecLo) return uint64_t{w.s[o.code]} | uint64_t{w.s[o.code + 1]} << 32;
        if (o.code == reg::Null) return 0;
        if (o.code >= 128 && o.code <= 208) return static_cast<uint64_t>(static_cast<int64_t>(s32(inlineValue(o.code, 0))));
        return inlineValue(o.code, in.literal);
    };
    auto swrite = [&](uint16_t code, uint32_t v) {
        if (code < 128 && code != reg::Null) w.s[code] = v;
    };
    // Float source k of lane l: modifiers, then input denormal flushing.
    auto fsrc = [&](const rdna::Instruction& in, unsigned k, unsigned l) -> uint32_t {
        uint32_t b = vread(in, in.src[k], l);
        if (in.src[k].abs) b &= 0x7FFFFFFFU;
        if (in.src[k].neg) b ^= 0x80000000U;
        return flushIn ? flushDenorm(b) : b;
    };
    auto fres = [&](const rdna::Instruction& in, float r) -> uint32_t {
        static constexpr float kOmod[] = {1.0F, 2.0F, 4.0F, 0.5F};
        if (in.omod) r *= kOmod[in.omod];
        if (in.clamp) r = std::isnan(r) ? 0.0F : std::clamp(r, 0.0F, 1.0F);
        const uint32_t b = u(r);
        return flushOut ? flushDenorm(b) : b;
    };
    auto texel = [&](uint32_t slot, uint32_t wd, uint32_t ht, uint32_t x, uint32_t y) -> uint32_t {
        // Outside the descriptor's size, or outside the real texture (descriptor rewritten by the program): 0.
        const ShaderTextures* t = env.textures;
        if (!t || slot >= kTextureSlots || x >= wd || y >= ht || x >= t->width[slot] || y >= t->height[slot]) return 0;
        return t->texel(slot, x, y);
    };
    // UNORM8 -> float: c / 255 correctly rounded.
    auto unorm = [](uint32_t t) {
        std::array<float, 4> c{};
        for (unsigned k = 0; k < 4; ++k) c[k] = static_cast<float>((t >> (8 * k)) & 0xFF) / 255.0F;
        return c;
    };
    // image_sample* (v0.15), sampler of the project (docs/gpu-rdna.md section 13): u = s x width, v = t x height
    // (float; NaN or infinite -> 0, then kept in +-2^30); nearest: texel (floor(u), floor(v)); bilinear: a = u - 0.5,
    // b = v - 0.5, texels i0 = floor(a), i0 + 1 and j0 = floor(b), j0 + 1 weighted by alpha = a - floor(a) and
    // beta = b - floor(b): (1 - alpha)(1 - beta) T00 + alpha (1 - beta) T10 + (1 - alpha) beta T01 + alpha beta T11,
    // in float, in this order (no fused multiply-add); each texel coordinate addressed (repeat, clamp to edge,
    // mirrored repeat: VkSamplerAddressMode) then read like image_load; size 0: 0. v0.16: on one level of the
    // texture, wd x ht texels from row y0 of the surface (section 15); `limit`: the height of the whole chain.
    auto sample = [&](uint32_t slot, uint32_t wd, uint32_t ht, uint32_t y0, uint64_t limit, uint32_t filter, uint32_t addressU,
                      uint32_t addressV, float s, float t) -> std::array<float, 4> {
        if (wd == 0 || ht == 0) return {};
        auto scaled = [](float c, uint32_t size) {
            const float x = c * static_cast<float>(size);
            return std::isfinite(x) ? std::clamp(x, -1073741824.0F, 1073741824.0F) : 0.0F;
        };
        auto address = [](int64_t i, uint32_t size, uint32_t mode) -> uint32_t {
            const int64_t n = size;
            if (mode == kAddressRepeat) return static_cast<uint32_t>(((i % n) + n) % n);
            if (mode == kAddressMirroredRepeat) {
                const int64_t m = ((i % (2 * n)) + 2 * n) % (2 * n) - n;  // (i mod 2n) - n
                return static_cast<uint32_t>((n - 1) - (m >= 0 ? m : -(1 + m)));
            }
            return static_cast<uint32_t>(std::clamp<int64_t>(i, 0, n - 1));  // clamp to edge
        };
        const ShaderTextures* tex = env.textures;
        auto at = [&](int64_t x, int64_t y) {
            const uint32_t xi = address(x, wd, addressU), yi = y0 + address(y, ht, addressV);
            if (!tex || slot >= kTextureSlots || xi >= tex->width[slot] || yi >= limit) return std::array<float, 4>{};
            return unorm(tex->texel(slot, xi, yi));
        };
        const float uu = scaled(s, wd), vv = scaled(t, ht);
        if (!filter) return at(static_cast<int64_t>(std::floor(uu)), static_cast<int64_t>(std::floor(vv)));
        const float a = uu - 0.5F, b = vv - 0.5F;
        const float fa = std::floor(a), fb = std::floor(b);
        const float alpha = a - fa, beta = b - fb;
        const int64_t i0 = static_cast<int64_t>(fa), j0 = static_cast<int64_t>(fb);
        const std::array<float, 4> t00 = at(i0, j0), t10 = at(i0 + 1, j0), t01 = at(i0, j0 + 1), t11 = at(i0 + 1, j0 + 1);
        const float w00 = (1.0F - alpha) * (1.0F - beta), w10 = alpha * (1.0F - beta), w01 = (1.0F - alpha) * beta, w11 = alpha * beta;
        std::array<float, 4> c{};
        for (unsigned k = 0; k < 4; ++k) {
            const float p00 = w00 * t00[k], p10 = w10 * t10[k], p01 = w01 * t01[k], p11 = w11 * t11[k];
            const float s1 = p00 + p10, s2 = s1 + p01;
            c[k] = s2 + p11;
        }
        return c;
    };
    // Level of detail of image_sample / image_sample_b (v0.16, docs/gpu-rdna.md section 15), per 2 x 2 quad (lanes
    // 4q..4q+3: top-left, top-right, bottom-left, bottom-right), from the addresses of its top-left, top-right and
    // bottom-left lanes whether active or not (helper lanes: s_wqm_b32), in double: dsdx = (s_TR - s_TL) W,
    // dtdx = (t_TR - t_TL) H, dsdy = (s_BL - s_TL) W, dtdy = (t_BL - t_TL) H (W x H: level 0),
    // lambda = 0.5 log2(max(dsdx^2 + dtdx^2, dsdy^2 + dtdy^2)).
    auto lodOf = [](double dsdx, double dtdx, double dsdy, double dtdy) -> double {
        const double x = dsdx * dsdx + dtdx * dtdx, y = dsdy * dsdy + dtdy * dtdy;
        if (std::isnan(x) || std::isnan(y)) return std::numeric_limits<double>::quiet_NaN();
        return 0.5 * std::log2(std::max(x, y));
    };
    auto quadLod = [&](unsigned vs, unsigned vt, unsigned l, uint32_t wd, uint32_t ht) -> double {
        const unsigned q = l & ~3U;
        const double s0 = f(w.vr(vs, q)), t0 = f(w.vr(vt, q));
        const double W = wd, H = ht;
        const double dsdx = (static_cast<double>(f(w.vr(vs, q + 1))) - s0) * W, dtdx = (static_cast<double>(f(w.vr(vt, q + 1))) - t0) * H;
        const double dsdy = (static_cast<double>(f(w.vr(vs, q + 2))) - s0) * W, dtdy = (static_cast<double>(f(w.vr(vt, q + 2))) - t0) * H;
        return lodOf(dsdx, dtdx, dsdy, dtdy);
    };
    // image_sample_d (v0.17): the same formula from the derivatives of the lane's own addresses (floats, in texture
    // coordinates: ds/dx, dt/dx, ds/dy, dt/dy), each multiplied by W or H in double.
    auto givenLod = [&](const rdna::Instruction& in, unsigned l, uint32_t wd, uint32_t ht) -> double {
        auto at = [&](unsigned k) { return static_cast<double>(f(w.vr(in.src[k].code - reg::Vgpr0, l))); };
        const double W = wd, H = ht;
        return lodOf(at(0) * W, at(1) * H, at(2) * W, at(3) * H);
    };
    // The levels of a texture of `levels` levels sampled at lambda (section 15): NaN -> 0, d = lambda clamped to
    // [0, q] (q = last level, also kept under the sampler's maximum LOD); nearest level: 0 when d <= 0.5, otherwise
    // ceil(d + 0.5) - 1; linear: floor(d) and min(floor(d) + 1, q) weighted 1 - delta and delta = d - floor(d)
    // (float), (1 - delta) T_hi + delta T_lo in float, in this order.
    auto sampleMip = [&](uint32_t slot, uint32_t wd, uint32_t ht, uint32_t levels, uint32_t mip, uint32_t filter, uint32_t addressU,
                         uint32_t addressV, float s, float t, double lambda) -> std::array<float, 4> {
        if (wd == 0 || ht == 0) return {};
        const uint32_t q = std::min(std::clamp<uint32_t>(levels, 1, kMaxMipLevels), ((mip >> 1) & 15) + 1) - 1;
        const uint64_t limit = mipChainHeight(ht, std::clamp<uint32_t>(levels, 1, kMaxMipLevels));
        if (std::isnan(lambda)) lambda = 0.0;
        const double d = std::clamp(lambda, 0.0, static_cast<double>(q));
        auto level = [&](uint32_t l) {
            return sample(slot, mipLevelSize(wd, l), mipLevelSize(ht, l), mipLevelY(ht, l), limit, filter, addressU, addressV, s, t);
        };
        if (!(mip & 1)) return level(d <= 0.5 ? 0U : static_cast<uint32_t>(std::ceil(d + 0.5)) - 1);
        const uint32_t hi = static_cast<uint32_t>(std::floor(d)), lo = std::min(hi + 1, q);
        const float delta = static_cast<float>(d - std::floor(d));
        const std::array<float, 4> a = level(hi);
        if (delta == 0.0F) return a;
        const std::array<float, 4> b = level(lo);
        const float keep = 1.0F - delta;
        std::array<float, 4> c{};
        for (unsigned k = 0; k < 4; ++k) {
            const float pa = keep * a[k], pb = delta * b[k];
            c[k] = pa + pb;
        }
        return c;
    };

    // Buffer word at byte address a of the buffer of the descriptor (slot, num_records), or null.
    auto bufferWord = [&](uint32_t slot, uint32_t records, uint64_t a) -> uint8_t* {
        if (slot >= env.buffers.size()) return nullptr;
        const std::span<uint8_t> b = env.buffers[slot].bytes;
        if (a + 4 > records || a + 4 > b.size()) return nullptr;
        return b.data() + a;
    };
    auto ldsWord = [&](uint64_t a) -> uint32_t* {
        if (!env.lds || a + 4 > env.lds->size() * 4) return nullptr;
        return &(*env.lds)[a / 4];
    };
    while (pc < p.code.size()) {
        if (++steps > kRdnaMaxWaveSteps) {
            return std::format("vague arretee apres {} instructions (boucle sans fin ?)", kRdnaMaxWaveSteps);
        }
        if (fastOps && fastOps[pc].kind != kFastGeneric) {
            runFast(fastOps[pc], w, env, flushIn, flushOut);
            ++pc;
            continue;
        }
        const rdna::Instruction& in = p.code[pc];
        ++pc;
        const uint32_t exec = w.s[reg::ExecLo];
        const OpInfo& oi = info(in);
        switch (oi.format) {
            case Format::SOPP: {
                bool take = false;
                switch (in.op) {
                    case Op::S_ENDPGM:
                    case Op::S_CODE_END: pc = p.code.size(); continue;
                    case Op::S_BARRIER: return {};  // the caller resumes the wave after the barrier
                    case Op::S_BRANCH: take = true; break;
                    case Op::S_CBRANCH_SCC0: take = !w.scc; break;
                    case Op::S_CBRANCH_SCC1: take = w.scc; break;
                    case Op::S_CBRANCH_VCCZ: take = w.s[reg::VccLo] == 0; break;
                    case Op::S_CBRANCH_VCCNZ: take = w.s[reg::VccLo] != 0; break;
                    case Op::S_CBRANCH_EXECZ: take = exec == 0; break;
                    case Op::S_CBRANCH_EXECNZ: take = exec != 0; break;
                    default: break;  // s_nop, s_waitcnt, s_inst_prefetch, s_clause: no effect here
                }
                if (take) pc = p.indexOf(static_cast<uint32_t>(branchTarget(in)));
                continue;
            }
            case Format::SOPK: {
                const uint32_t k = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(in.simm16)));
                const uint32_t ku = in.simm16;
                const uint32_t d = sread(in, in.dst);
                switch (in.op) {
                    case Op::S_MOVK_I32: swrite(in.dst.code, k); break;
                    case Op::S_CMOVK_I32: if (w.scc) swrite(in.dst.code, k); break;
                    case Op::S_ADDK_I32: {
                        const int64_t r = int64_t{s32(d)} + s32(k);
                        swrite(in.dst.code, static_cast<uint32_t>(r));
                        w.scc = r != static_cast<int32_t>(r);
                        break;
                    }
                    case Op::S_MULK_I32: swrite(in.dst.code, d * k); break;
                    case Op::S_WAITCNT_VSCNT:
                    case Op::S_WAITCNT_VMCNT:
                    case Op::S_WAITCNT_EXPCNT:
                    case Op::S_WAITCNT_LGKMCNT: break;  // memory completes in order here
                    default: {  // s_cmpk_*
                        const std::string_view c = condition(in.op);
                        const bool sign = std::string_view(oi.name).ends_with("i32");
                        auto cmp = [&](auto x, auto y) {
                            if (c == "eq") return x == y;
                            if (c == "lg") return x != y;
                            if (c == "gt") return x > y;
                            if (c == "ge") return x >= y;
                            if (c == "lt") return x < y;
                            return x <= y;
                        };
                        w.scc = sign ? cmp(s32(d), s32(k)) : cmp(d, ku);
                        break;
                    }
                }
                continue;
            }
            case Format::SOPC: {
                const uint32_t a = sread(in, in.src[0]), b = sread(in, in.src[1]);
                if (in.op == Op::S_BITCMP0_B32 || in.op == Op::S_BITCMP1_B32) {
                    const bool bit = (a >> (b & 31)) & 1;
                    w.scc = in.op == Op::S_BITCMP1_B32 ? bit : !bit;
                    continue;
                }
                const std::string_view c = condition(in.op);
                const bool sign = std::string_view(oi.name).ends_with("i32");
                auto cmp = [&](auto x, auto y) {
                    if (c == "eq") return x == y;
                    if (c == "lg") return x != y;
                    if (c == "gt") return x > y;
                    if (c == "ge") return x >= y;
                    if (c == "lt") return x < y;
                    return x <= y;
                };
                w.scc = sign ? cmp(s32(a), s32(b)) : cmp(a, b);
                continue;
            }
            case Format::SOP1: {
                const uint32_t a = sread(in, in.src[0]);
                uint32_t d = 0;
                bool sccFromD = false, write = true;
                auto saveexec = [&](uint32_t newExec, bool wrexec) {
                    d = wrexec ? newExec : exec;
                    w.s[reg::ExecLo] = newExec;
                    w.scc = newExec != 0;
                };
                switch (in.op) {
                    case Op::S_MOV_B32: d = a; break;
                    case Op::S_WQM_B32:  // whole quad mode (v0.15): each group of 4 lanes with a bit set gets all 4
                        for (unsigned q = 0; q < 32; q += 4) d |= ((a >> q) & 0xF) ? 0xFU << q : 0U;
                        sccFromD = true;
                        break;
                    case Op::S_CMOV_B32: write = w.scc; d = a; break;
                    case Op::S_NOT_B32: d = ~a; sccFromD = true; break;
                    case Op::S_BREV_B32:
                        for (unsigned i = 0; i < 32; ++i) d |= ((a >> i) & 1) << (31 - i);
                        break;
                    case Op::S_BCNT0_I32_B32: d = static_cast<uint32_t>(32 - std::popcount(a)); sccFromD = true; break;
                    case Op::S_BCNT1_I32_B32: d = static_cast<uint32_t>(std::popcount(a)); sccFromD = true; break;
                    case Op::S_FF0_I32_B32: d = ~a == 0 ? 0xFFFFFFFFU : static_cast<uint32_t>(std::countr_zero(~a)); break;
                    case Op::S_FF1_I32_B32: d = a == 0 ? 0xFFFFFFFFU : static_cast<uint32_t>(std::countr_zero(a)); break;
                    case Op::S_FLBIT_I32_B32: d = a == 0 ? 0xFFFFFFFFU : static_cast<uint32_t>(std::countl_zero(a)); break;
                    case Op::S_FLBIT_I32: {
                        const uint32_t x = s32(a) < 0 ? ~a : a;
                        d = x == 0 ? 0xFFFFFFFFU : static_cast<uint32_t>(std::countl_zero(x));
                        break;
                    }
                    case Op::S_SEXT_I32_I8: d = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(a))); break;
                    case Op::S_SEXT_I32_I16: d = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(a))); break;
                    case Op::S_BITSET0_B32: d = sread(in, in.dst) & ~(1U << (a & 31)); break;
                    case Op::S_BITSET1_B32: d = sread(in, in.dst) | (1U << (a & 31)); break;
                    case Op::S_ABS_I32: d = s32(a) < 0 ? 0U - a : a; sccFromD = true; break;
                    case Op::S_AND_SAVEEXEC_B32: saveexec(a & exec, false); break;
                    case Op::S_OR_SAVEEXEC_B32: saveexec(a | exec, false); break;
                    case Op::S_XOR_SAVEEXEC_B32: saveexec(a ^ exec, false); break;
                    case Op::S_ANDN2_SAVEEXEC_B32: saveexec(a & ~exec, false); break;
                    case Op::S_ORN2_SAVEEXEC_B32: saveexec(a | ~exec, false); break;
                    case Op::S_NAND_SAVEEXEC_B32: saveexec(~(a & exec), false); break;
                    case Op::S_NOR_SAVEEXEC_B32: saveexec(~(a | exec), false); break;
                    case Op::S_XNOR_SAVEEXEC_B32: saveexec(~(a ^ exec), false); break;
                    case Op::S_ANDN1_SAVEEXEC_B32: saveexec(~a & exec, false); break;
                    case Op::S_ORN1_SAVEEXEC_B32: saveexec(~a | exec, false); break;
                    case Op::S_ANDN1_WREXEC_B32: saveexec(~a & exec, true); break;
                    case Op::S_ANDN2_WREXEC_B32: saveexec(a & ~exec, true); break;
                    default: write = false; break;
                }
                if (write) swrite(in.dst.code, d);
                if (sccFromD) w.scc = d != 0;
                continue;
            }
            case Format::SOP2: {
                const uint32_t a = sread(in, in.src[0]), b = sread(in, in.src[1]);
                uint32_t d = 0;
                bool sccFromD = false, write = true;
                const uint64_t ua = a, ub = b;
                switch (in.op) {
                    case Op::S_ADD_U32: d = a + b; w.scc = ((ua + ub) >> 32) != 0; break;
                    case Op::S_SUB_U32: d = a - b; w.scc = b > a; break;
                    case Op::S_ADD_I32: {
                        const int64_t r = int64_t{s32(a)} + s32(b);
                        d = static_cast<uint32_t>(r);
                        w.scc = r != static_cast<int32_t>(r);
                        break;
                    }
                    case Op::S_SUB_I32: {
                        const int64_t r = int64_t{s32(a)} - s32(b);
                        d = static_cast<uint32_t>(r);
                        w.scc = r != static_cast<int32_t>(r);
                        break;
                    }
                    case Op::S_ADDC_U32: {
                        const uint64_t r = ua + ub + (w.scc ? 1 : 0);
                        d = static_cast<uint32_t>(r);
                        w.scc = (r >> 32) != 0;
                        break;
                    }
                    case Op::S_SUBB_U32: {
                        const uint64_t sub = ub + (w.scc ? 1 : 0);
                        d = static_cast<uint32_t>(ua - sub);
                        w.scc = sub > ua;
                        break;
                    }
                    case Op::S_MIN_I32: w.scc = s32(a) < s32(b); d = w.scc ? a : b; break;
                    case Op::S_MIN_U32: w.scc = a < b; d = w.scc ? a : b; break;
                    case Op::S_MAX_I32: w.scc = s32(a) > s32(b); d = w.scc ? a : b; break;
                    case Op::S_MAX_U32: w.scc = a > b; d = w.scc ? a : b; break;
                    case Op::S_CSELECT_B32: d = w.scc ? a : b; break;
                    case Op::S_AND_B32: d = a & b; sccFromD = true; break;
                    case Op::S_OR_B32: d = a | b; sccFromD = true; break;
                    case Op::S_XOR_B32: d = a ^ b; sccFromD = true; break;
                    case Op::S_ANDN2_B32: d = a & ~b; sccFromD = true; break;
                    case Op::S_ORN2_B32: d = a | ~b; sccFromD = true; break;
                    case Op::S_NAND_B32: d = ~(a & b); sccFromD = true; break;
                    case Op::S_NOR_B32: d = ~(a | b); sccFromD = true; break;
                    case Op::S_XNOR_B32: d = ~(a ^ b); sccFromD = true; break;
                    case Op::S_LSHL_B32: d = a << (b & 31); sccFromD = true; break;
                    case Op::S_LSHR_B32: d = a >> (b & 31); sccFromD = true; break;
                    case Op::S_ASHR_I32: d = static_cast<uint32_t>(s32(a) >> (b & 31)); sccFromD = true; break;
                    case Op::S_BFM_B32: d = (((a & 31) == 0 ? 0U : ((1U << (a & 31)) - 1))) << (b & 31); break;
                    case Op::S_MUL_I32: d = a * b; break;
                    case Op::S_BFE_U32: d = bfe(a, b & 31, (b >> 16) & 0x7F, false); sccFromD = true; break;
                    case Op::S_BFE_I32: d = bfe(a, b & 31, (b >> 16) & 0x7F, true); sccFromD = true; break;
                    case Op::S_MUL_HI_U32: d = static_cast<uint32_t>((ua * ub) >> 32); break;
                    case Op::S_MUL_HI_I32: d = static_cast<uint32_t>(static_cast<uint64_t>(int64_t{s32(a)} * s32(b)) >> 32); break;
                    case Op::S_ABSDIFF_I32: {
                        const int64_t r = int64_t{s32(a)} - s32(b);
                        d = static_cast<uint32_t>(r < 0 ? -r : r);
                        sccFromD = true;
                        break;
                    }
                    case Op::S_LSHL1_ADD_U32:
                    case Op::S_LSHL2_ADD_U32:
                    case Op::S_LSHL3_ADD_U32:
                    case Op::S_LSHL4_ADD_U32: {
                        const unsigned n = in.op == Op::S_LSHL1_ADD_U32 ? 1 : in.op == Op::S_LSHL2_ADD_U32 ? 2 : in.op == Op::S_LSHL3_ADD_U32 ? 3 : 4;
                        const uint64_t r = (ua << n) + ub;
                        d = static_cast<uint32_t>(r);
                        w.scc = (r >> 32) != 0;
                        break;
                    }
                    default: write = false; break;
                }
                if (write) swrite(in.dst.code, d);
                if (sccFromD) w.scc = d != 0;
                continue;
            }
            case Format::MIMG: {
                const unsigned rs = in.resource;
                const uint32_t slot = w.s[rs], wd = w.s[rs + 1], ht = w.s[rs + 2], levels = w.s[rs + 3];
                const bool sampling = in.op != Op::IMAGE_LOAD, bias = in.op == Op::IMAGE_SAMPLE_B;
                const unsigned first = bias ? 1 : in.op == Op::IMAGE_SAMPLE_D ? 4 : 0;  // _b: bias, s, t; _d: 4 derivatives, s, t
                const unsigned vx = in.src[first].code - reg::Vgpr0, vy = in.src[first + 1].code - reg::Vgpr0, vd = in.dst.code - reg::Vgpr0;
                const unsigned ss = in.sampler;
                // Every lane's level of detail first: the instruction may write the addresses of its quad.
                std::array<double, 32> lambda{};
                for (unsigned l = 0; l < 32 && sampling; ++l) {
                    if (!((exec >> l) & 1)) continue;
                    if (in.op == Op::IMAGE_SAMPLE_L) {
                        lambda[l] = static_cast<double>(f(w.vr(in.src[2].code - reg::Vgpr0, l)));
                    } else if (in.op == Op::IMAGE_SAMPLE_D) {
                        lambda[l] = givenLod(in, l, wd, ht);
                    } else if (in.op == Op::IMAGE_SAMPLE || bias) {
                        lambda[l] = quadLod(vx, vy, l, wd, ht);
                        // The bias (its first address), kept in [-16, 16] (maxSamplerLodBias of llvmpipe).
                        if (bias) lambda[l] += static_cast<double>(std::clamp(f(w.vr(in.src[0].code - reg::Vgpr0, l)), -16.0F, 16.0F));
                    }
                }
                std::array<std::array<float, 4>, 32> results{};
                for (unsigned l = 0; l < 32; ++l) {
                    if (!((exec >> l) & 1)) continue;
                    if (sampling) {
                        results[l] = sampleMip(slot, wd, ht, levels, w.s[ss + 3], w.s[ss], w.s[ss + 1], w.s[ss + 2], f(w.vr(vx, l)),
                                               f(w.vr(vy, l)), lambda[l]);
                    } else {
                        results[l] = unorm(texel(slot, wd, ht, w.vr(vx, l), w.vr(vy, l)));
                    }
                }
                for (unsigned l = 0; l < 32; ++l) {
                    if (!((exec >> l) & 1)) continue;
                    unsigned out = 0;
                    for (unsigned k = 0; k < 4; ++k) {
                        if ((in.dmask >> k) & 1) w.vr(vd + out++, l) = u(results[l][k]);
                    }
                }
                continue;
            }
            case Format::SMEM: {  // s_buffer_load_dword*: the address's 2 low bits are ignored
                // Sources read before any write: the destination may overlap the descriptor (s[0:15] from s[4:7]).
                const unsigned rs = in.resource;
                const uint32_t slot = w.s[rs], records = w.s[rs + 2];
                const uint32_t base = (in.soffset == reg::Null ? 0 : sread(in, Operand{in.soffset})) + in.memOffset;
                std::array<uint32_t, 16> values{};
                for (unsigned k = 0; k < in.dst.count; ++k) {
                    const uint8_t* m = bufferWord(slot, records, uint64_t{base & ~3U} + 4 * k);
                    if (m) std::memcpy(&values[k], m, 4);
                }
                for (unsigned k = 0; k < in.dst.count; ++k) swrite(static_cast<uint16_t>(in.dst.code + k), values[k]);
                continue;
            }
            case Format::MUBUF: {
                if (in.op == Op::BUFFER_GL0_INV || in.op == Op::BUFFER_GL1_INV) continue;  // caches: nothing here
                const unsigned rs = in.resource;
                const uint32_t slot = w.s[rs], records = w.s[rs + 2], so = sread(in, Operand{in.soffset});
                const bool store = isMemoryStore(in.op), atomic = isBufferAtomic(in.op);
                const unsigned n = memoryDwords(in.op);
                const unsigned data = (store ? in.src[0].code : in.dst.code) - reg::Vgpr0;
                const unsigned vaddr = in.src[in.sources - 1].code - reg::Vgpr0;
                for (unsigned l = 0; l < 32; ++l) {
                    if (!((exec >> l) & 1)) continue;
                    const uint64_t a = uint64_t{so} + in.memOffset + (in.offen ? w.vr(vaddr, l) : 0);
                    if (a & 3) {
                        return std::format("octet 0x{:X} : acces au tampon non aligne (adresse {}), non pris en charge",
                                           in.offset, a);
                    }
                    for (unsigned k = 0; k < n; ++k) {
                        uint8_t* m = bufferWord(slot, records, a + 4 * k);
                        if (atomic) {
                            uint32_t old = 0;
                            if (m) {
                                std::memcpy(&old, m, 4);
                                const uint32_t v = atomicResult(in.op, old, w.vr(data, l));
                                std::memcpy(m, &v, 4);
                            }
                            if (in.glc) w.vr(data, l) = old;  // glc: the value before the operation
                        } else if (store) {
                            if (m) std::memcpy(m, &w.vr(data + k, l), 4);
                        } else {
                            uint32_t v = 0;
                            if (m) std::memcpy(&v, m, 4);
                            w.vr(data + k, l) = v;
                        }
                    }
                }
                continue;
            }
            case Format::EXP: {  // the lanes active now export their enabled channels
                for (unsigned l = 0; l < 32; ++l) {
                    if (!((exec >> l) & 1) || l >= env.exports.size()) continue;
                    RdnaExports& ex = env.exports[l];
                    std::array<uint32_t, 4>* target = nullptr;
                    if (in.expTarget == 12) {
                        target = &ex.pos;
                        ex.position = true;
                    } else if (in.expTarget >= 32) {
                        target = &ex.params[in.expTarget - 32U];
                        ex.paramMask |= 1U << (in.expTarget - 32U);
                    } else if (in.expTarget < kRdnaMaxTargets) {
                        target = &ex.colours[in.expTarget];
                        if (!((ex.colourMask >> in.expTarget) & 1)) *target = {};  // v0.17: cleared at its first export
                        ex.colourMask |= 1U << in.expTarget;
                    } else if (in.expTarget == 8) {  // mrtz: x = depth (the decoder refuses the other channels)
                        ex.depth = w.vr(in.src[0].code - reg::Vgpr0, l);
                        ex.depthExported = true;
                        continue;
                    }
                    if (!target) continue;  // null
                    for (unsigned k = 0; k < 4; ++k) {
                        if ((in.expEn >> k) & 1) (*target)[k] = w.vr(in.src[k].code - reg::Vgpr0, l);
                    }
                }
                continue;
            }
            case Format::VINTRP: {  // the parameters of each lane's triangle: P0 + P10 * i + P20 * j
                const unsigned vd = in.dst.code - reg::Vgpr0;
                for (unsigned l = 0; l < 32; ++l) {
                    if (!((exec >> l) & 1) || l >= env.fragments.size() || !env.fragments[l].vertices) continue;
                    const std::array<RdnaExports, 3>& tri = *env.fragments[l].vertices;
                    auto param = [&](unsigned k) {
                        const uint32_t b = tri[k].params[in.attr][in.attrChan];
                        return f(flushIn ? flushDenorm(b) : b);
                    };
                    const float p0 = param(0);
                    auto delta = [&](unsigned k) {
                        const uint32_t b = u(param(k) - p0);
                        return f(flushOut ? flushDenorm(b) : b);
                    };
                    switch (in.op) {
                        case Op::V_INTERP_P1_F32: w.vr(vd, l) = fres(in, std::fma(delta(1), f(fsrc(in, 0, l)), p0)); break;
                        case Op::V_INTERP_P2_F32: {
                            const uint32_t acc = w.vr(vd, l);
                            w.vr(vd, l) = fres(in, std::fma(delta(2), f(fsrc(in, 0, l)), f(flushIn ? flushDenorm(acc) : acc)));
                            break;
                        }
                        default: w.vr(vd, l) = in.interpSel == 2 ? u(p0) : u(delta(in.interpSel == 0 ? 1 : 2)); break;
                    }
                }
                continue;
            }
            case Format::DS: {
                const unsigned vd = in.dst.code - reg::Vgpr0;
                if (in.op == Op::DS_BPERMUTE_B32 || in.op == Op::DS_SWIZZLE_B32) {
                    // Cross-lane through the LDS hardware: lane l reads lane j; an inactive lane j gives 0.
                    const bool bperm = in.op == Op::DS_BPERMUTE_B32;
                    const unsigned src = (bperm ? in.src[1] : in.src[0]).code - reg::Vgpr0, ra = in.src[0].code - reg::Vgpr0;
                    std::array<uint32_t, 32> vals{}, sel{};
                    for (unsigned l = 0; l < 32; ++l) {
                        vals[l] = w.vr(src, l);
                        if (bperm) {
                            sel[l] = ((w.vr(ra, l) + in.memOffset) >> 2) & 31;
                        } else if (in.memOffset & 0x8000) {  // quad permutation
                            sel[l] = (l & ~3U) + ((in.memOffset >> (2 * (l & 3))) & 3);
                        } else {  // bit masks: ((l & and) | or) ^ xor
                            const uint32_t m = in.memOffset;
                            sel[l] = (((l & m) & 0x1F) | ((m >> 5) & 0x1F)) ^ ((m >> 10) & 0x1F);
                        }
                    }
                    for (unsigned l = 0; l < 32; ++l) {
                        if ((exec >> l) & 1) w.vr(vd, l) = ((exec >> sel[l]) & 1) ? vals[sel[l]] : 0;
                    }
                    continue;
                }
                const unsigned ra = in.src[0].code - reg::Vgpr0;
                for (unsigned l = 0; l < 32; ++l) {
                    if (!((exec >> l) & 1)) continue;
                    const uint64_t base = w.vr(ra, l);
                    const bool two = in.op == Op::DS_WRITE2_B32 || in.op == Op::DS_READ2_B32;
                    const uint64_t a0 = two ? base + 4 * (in.memOffset & 0xFF) : base + in.memOffset;
                    const uint64_t a1 = two ? base + 4 * uint64_t{in.offset1} : a0 + 4;
                    if ((a0 | a1) & 3) {
                        return std::format("octet 0x{:X} : acces a la LDS non aligne (adresse {}), non pris en charge",
                                           in.offset, a0);
                    }
                    auto load = [&](uint64_t a) {
                        const uint32_t* m = ldsWord(a);
                        return m ? *m : 0U;
                    };
                    auto store = [&](uint64_t a, uint32_t v) {
                        if (uint32_t* m = ldsWord(a)) *m = v;
                    };
                    switch (in.op) {
                        case Op::DS_WRITE_B32: store(a0, w.vr(in.src[1].code - reg::Vgpr0, l)); break;
                        case Op::DS_WRITE_B64:
                        case Op::DS_WRITE2_B32: {
                            const uint32_t x = w.vr(in.src[1].code - reg::Vgpr0, l);
                            const uint32_t y = in.op == Op::DS_WRITE_B64 ? w.vr(in.src[1].code - reg::Vgpr0 + 1, l)
                                                                          : w.vr(in.src[2].code - reg::Vgpr0, l);
                            store(a0, x);
                            store(a1, y);
                            break;
                        }
                        case Op::DS_READ_B32: w.vr(vd, l) = load(a0); break;
                        case Op::DS_READ_B64:
                        case Op::DS_READ2_B32: {
                            const uint32_t x = load(a0), y = load(a1);
                            w.vr(vd, l) = x;
                            w.vr(vd + 1, l) = y;
                            break;
                        }
                        default: {  // atomics, in lane order
                            const uint32_t old = load(a0);
                            if (ldsWord(a0)) store(a0, atomicResult(in.op, old, w.vr(in.src[1].code - reg::Vgpr0, l)));
                            if (returnsValue(in.op)) w.vr(vd, l) = old;
                            break;
                        }
                    }
                }
                continue;
            }
            default: break;
        }
        // Vector instructions: per active lane.
        if (in.op == Op::V_NOP) continue;
        if (in.op == Op::V_READLANE_B32) {  // any lane, whatever EXEC
            swrite(in.dst.code, w.vr(in.src[0].code - reg::Vgpr0, sread(in, in.src[1]) & 31));
            continue;
        }
        if (in.op == Op::V_WRITELANE_B32) {
            w.vr(in.dst.code - reg::Vgpr0, sread(in, in.src[1]) & 31) = sread(in, in.src[0]);
            continue;
        }
        if (in.op == Op::V_PERMLANE16_B32 || in.op == Op::V_PERMLANEX16_B32) {
            // Lane i of a row reads lane sel[i] of its row (permlane16) or of the other row (permlanex16);
            // an inactive source lane without fi: 0 with bound_ctrl, else the lane keeps its value.
            const uint64_t sel = uint64_t{sread(in, in.src[1])} | uint64_t{sread(in, in.src[2])} << 32;
            const unsigned r0 = in.src[0].code - reg::Vgpr0, vd = in.dst.code - reg::Vgpr0;
            const bool fi = in.opsel & 1, bc = (in.opsel >> 1) & 1;
            std::array<uint32_t, 32> vals{};
            for (unsigned l = 0; l < 32; ++l) vals[l] = w.vr(r0, l);
            for (unsigned l = 0; l < 32; ++l) {
                if (!((exec >> l) & 1)) continue;
                const unsigned row = in.op == Op::V_PERMLANEX16_B32 ? (l & 16U) ^ 16U : l & 16U;
                const unsigned src = row + static_cast<unsigned>((sel >> (4 * (l & 15))) & 0xF);
                if (((exec >> src) & 1) || fi) {
                    w.vr(vd, l) = vals[src];
                } else if (bc) {
                    w.vr(vd, l) = 0;
                }
            }
            continue;
        }
        if (in.op == Op::V_READFIRSTLANE_B32) {
            const unsigned l = exec == 0 ? 0 : static_cast<unsigned>(std::countr_zero(exec));
            swrite(in.dst.code, w.vr(in.src[0].code - reg::Vgpr0, l));
            continue;
        }
        if (oi.format == Format::VOPC) {
            const bool fl = isFloatOp(in.op) && in.op != Op::V_CMP_CLASS_F32 && in.op != Op::V_CMPX_CLASS_F32;
            uint32_t mask = 0;
            for (unsigned l = 0; l < 32; ++l) {
                if (!((exec >> l) & 1)) continue;
                bool r;
                if (in.op == Op::V_CMP_CLASS_F32 || in.op == Op::V_CMPX_CLASS_F32) {
                    uint32_t a = vread(in, in.src[0], l);
                    if (in.src[0].abs) a &= 0x7FFFFFFFU;
                    if (in.src[0].neg) a ^= 0x80000000U;
                    r = floatClass(a, vread(in, in.src[1], l));
                } else if (fl) {
                    r = fcompare(in.op, f(fsrc(in, 0, l)), f(fsrc(in, 1, l)));
                } else if (std::string_view(oi.name).ends_with("i32")) {
                    r = icompare(in.op, s32(vread(in, in.src[0], l)), s32(vread(in, in.src[1], l)));
                } else {
                    r = icompare(in.op, vread(in, in.src[0], l), vread(in, in.src[1], l));
                }
                if (r) mask |= 1U << l;
            }
            if (isCompareX(in.op)) {
                w.s[reg::ExecLo] = mask;
            } else {
                swrite(in.dst.code, mask);
            }
            continue;
        }
        const unsigned vd = in.dst.code - reg::Vgpr0;
        uint32_t carry = 0;
        // DPP16: source 0 from another lane of the row; lanes disabled by the row / bank masks, or whose
        // source is invalid without bound_ctrl, do not execute.
        std::array<uint32_t, 32> dpp{};
        uint32_t dppOn = 0xFFFFFFFFU;
        if (in.dpp) {
            const unsigned r0 = in.src[0].code - reg::Vgpr0;
            for (unsigned l = 0; l < 32; ++l) {
                const int src = dppSource(in.dppCtrl, l);
                const bool valid = src >= 0 && (((exec >> src) & 1) || in.fetchInactive);
                const bool enabled = ((in.rowMask >> (l >> 4)) & 1) && ((in.bankMask >> ((l >> 2) & 3)) & 1);
                if (!enabled || (!valid && !in.boundCtrl)) dppOn &= ~(1U << l);
                dpp[l] = valid ? w.vr(r0, static_cast<unsigned>(src)) : 0;
            }
            dppValues = &dpp;
        }
        for (unsigned l = 0; l < 32; ++l) {
            if (!((exec >> l) & 1) || !((dppOn >> l) & 1)) continue;
            auto a = [&] { return vread(in, in.src[0], l); };
            auto b = [&] { return vread(in, in.src[1], l); };
            auto c = [&] { return vread(in, in.src[2], l); };
            auto fa = [&] { return f(fsrc(in, 0, l)); };
            auto fb = [&] { return f(fsrc(in, 1, l)); };
            auto fc = [&] { return f(fsrc(in, 2, l)); };
            uint32_t d = 0;
            switch (in.op) {
                case Op::V_MOV_B32: d = a(); break;
                case Op::V_CVT_I32_F32: d = cvtI32(fa()); break;
                case Op::V_CVT_U32_F32: d = cvtU32(fa()); break;
                case Op::V_CVT_F32_I32: d = fres(in, static_cast<float>(s32(a()))); break;
                case Op::V_CVT_F32_U32: d = fres(in, static_cast<float>(a())); break;
                case Op::V_CVT_F32_UBYTE0: d = fres(in, static_cast<float>(a() & 0xFF)); break;
                case Op::V_CVT_F32_UBYTE1: d = fres(in, static_cast<float>((a() >> 8) & 0xFF)); break;
                case Op::V_CVT_F32_UBYTE2: d = fres(in, static_cast<float>((a() >> 16) & 0xFF)); break;
                case Op::V_CVT_F32_UBYTE3: d = fres(in, static_cast<float>(a() >> 24)); break;
                case Op::V_TRUNC_F32: d = fres(in, std::trunc(fa())); break;
                case Op::V_CEIL_F32: d = fres(in, std::ceil(fa())); break;
                case Op::V_RNDNE_F32: d = fres(in, std::nearbyint(fa())); break;
                case Op::V_FLOOR_F32: d = fres(in, std::floor(fa())); break;
                case Op::V_RCP_F32:
                case Op::V_RCP_IFLAG_F32: d = fres(in, 1.0F / fa()); break;
                case Op::V_RSQ_F32: d = fres(in, static_cast<float>(1.0 / std::sqrt(static_cast<double>(fa())))); break;
                case Op::V_SQRT_F32: d = fres(in, std::sqrt(fa())); break;
                case Op::V_NOT_B32: d = ~a(); break;
                case Op::V_BFREV_B32: { const uint32_t x = a(); for (int i = 0; i < 32; ++i) d |= ((x >> i) & 1) << (31 - i); break; }
                case Op::V_FFBH_U32: d = a() == 0 ? 0xFFFFFFFFU : static_cast<uint32_t>(std::countl_zero(a())); break;
                case Op::V_FFBL_B32: d = a() == 0 ? 0xFFFFFFFFU : static_cast<uint32_t>(std::countr_zero(a())); break;
                case Op::V_FFBH_I32: {
                    const uint32_t x = s32(a()) < 0 ? ~a() : a();
                    d = x == 0 ? 0xFFFFFFFFU : static_cast<uint32_t>(std::countl_zero(x));
                    break;
                }
                case Op::V_CNDMASK_B32: {
                    // Sources are plain bits; VOP3 abs / neg act on the sign bit.
                    uint32_t x = a(), y = b();
                    if (in.src[0].abs) x &= 0x7FFFFFFFU;
                    if (in.src[0].neg) x ^= 0x80000000U;
                    if (in.src[1].abs) y &= 0x7FFFFFFFU;
                    if (in.src[1].neg) y ^= 0x80000000U;
                    d = ((sread(in, in.src[2]) >> l) & 1) ? y : x;
                    break;
                }
                case Op::V_ADD_F32: d = fres(in, fa() + fb()); break;
                case Op::V_SUB_F32: d = fres(in, fa() - fb()); break;
                case Op::V_SUBREV_F32: d = fres(in, fb() - fa()); break;
                case Op::V_MUL_F32: d = fres(in, fa() * fb()); break;
                case Op::V_MIN_F32: d = fres(in, fmin(fa(), fb())); break;
                case Op::V_MAX_F32: d = fres(in, fmax(fa(), fb())); break;
                case Op::V_MUL_I32_I24: d = static_cast<uint32_t>(int64_t{s32(a() << 8) >> 8} * (s32(b() << 8) >> 8)); break;
                case Op::V_MUL_HI_I32_I24: d = static_cast<uint32_t>(static_cast<uint64_t>(int64_t{s32(a() << 8) >> 8} * (s32(b() << 8) >> 8)) >> 32); break;
                case Op::V_MUL_U32_U24: d = (a() & 0xFFFFFF) * (b() & 0xFFFFFF); break;
                case Op::V_MUL_HI_U32_U24: d = static_cast<uint32_t>((uint64_t{a() & 0xFFFFFF} * (b() & 0xFFFFFF)) >> 32); break;
                case Op::V_MIN_I32: d = s32(a()) < s32(b()) ? a() : b(); break;
                case Op::V_MAX_I32: d = s32(a()) > s32(b()) ? a() : b(); break;
                case Op::V_MIN_U32: d = std::min(a(), b()); break;
                case Op::V_MAX_U32: d = std::max(a(), b()); break;
                case Op::V_LSHRREV_B32: d = b() >> (a() & 31); break;
                case Op::V_ASHRREV_I32: d = static_cast<uint32_t>(s32(b()) >> (a() & 31)); break;
                case Op::V_LSHLREV_B32: d = b() << (a() & 31); break;
                case Op::V_AND_B32: d = a() & b(); break;
                case Op::V_OR_B32: d = a() | b(); break;
                case Op::V_XOR_B32: d = a() ^ b(); break;
                case Op::V_XNOR_B32: d = ~(a() ^ b()); break;
                case Op::V_FMAC_F32: {
                    float acc = f(w.vr(vd, l));
                    if (flushIn) acc = f(flushDenorm(u(acc)));
                    d = fres(in, std::fma(fa(), fb(), acc));
                    break;
                }
                case Op::V_FMAMK_F32: d = fres(in, std::fma(fa(), f(in.literal), fc())); break;  // src = (a, K, b)
                case Op::V_FMAAK_F32: d = fres(in, std::fma(fa(), fb(), f(in.literal))); break;
                case Op::V_ADD_NC_U32: d = a() + b(); break;
                case Op::V_SUB_NC_U32: d = a() - b(); break;
                case Op::V_SUBREV_NC_U32: d = b() - a(); break;
                case Op::V_ADD_CO_CI_U32:
                case Op::V_SUB_CO_CI_U32:
                case Op::V_SUBREV_CO_CI_U32:
                case Op::V_ADD_CO_U32:
                case Op::V_SUB_CO_U32:
                case Op::V_SUBREV_CO_U32: {
                    const bool ci = in.op == Op::V_ADD_CO_CI_U32 || in.op == Op::V_SUB_CO_CI_U32 || in.op == Op::V_SUBREV_CO_CI_U32;
                    const uint64_t cin = ci ? (sread(in, in.src[2]) >> l) & 1 : 0;
                    uint64_t x = a(), y = b();
                    bool out;
                    if (in.op == Op::V_ADD_CO_CI_U32 || in.op == Op::V_ADD_CO_U32) {
                        const uint64_t r = x + y + cin;
                        d = static_cast<uint32_t>(r);
                        out = (r >> 32) != 0;
                    } else {
                        if (in.op == Op::V_SUBREV_CO_CI_U32 || in.op == Op::V_SUBREV_CO_U32) std::swap(x, y);
                        d = static_cast<uint32_t>(x - y - cin);
                        out = y + cin > x;
                    }
                    if (out) carry |= 1U << l;
                    break;
                }
                case Op::V_MAD_U64_U32:
                case Op::V_MAD_I64_I32: {
                    const uint64_t add = vread64(in, in.src[2], l);
                    // The 32 x 32 product fits in 64 bits: the carry is that of the 64-bit addition.
                    const uint64_t product = in.op == Op::V_MAD_U64_U32
                                                 ? uint64_t{a()} * b()
                                                 : static_cast<uint64_t>(int64_t{s32(a())} * s32(b()));
                    const uint64_t r = product + add;
                    w.vr(vd, l) = static_cast<uint32_t>(r);
                    w.vr(vd + 1, l) = static_cast<uint32_t>(r >> 32);
                    if (r < product) carry |= 1U << l;
                    continue;
                }
                case Op::V_MUL_LO_U32: d = a() * b(); break;
                case Op::V_MUL_HI_U32: d = static_cast<uint32_t>((uint64_t{a()} * b()) >> 32); break;
                case Op::V_MUL_HI_I32: d = static_cast<uint32_t>(static_cast<uint64_t>(int64_t{s32(a())} * s32(b())) >> 32); break;
                case Op::V_BCNT_U32_B32: d = static_cast<uint32_t>(std::popcount(a())) + b(); break;
                case Op::V_FMA_F32: d = fres(in, std::fma(fa(), fb(), fc())); break;
                case Op::V_MAD_U32_U24: d = (a() & 0xFFFFFF) * (b() & 0xFFFFFF) + c(); break;
                case Op::V_MAD_I32_I24: d = static_cast<uint32_t>(int64_t{s32(a() << 8) >> 8} * (s32(b() << 8) >> 8)) + c(); break;
                case Op::V_BFE_U32: d = bfe(a(), b(), c() & 31, false); break;
                case Op::V_BFE_I32: d = bfe(a(), b(), c() & 31, true); break;
                case Op::V_BFI_B32: d = (a() & b()) | (~a() & c()); break;
                case Op::V_ALIGNBIT_B32: d = static_cast<uint32_t>(((uint64_t{a()} << 32) | b()) >> (c() & 31)); break;
                case Op::V_MIN3_F32: d = fres(in, fmin(fmin(fa(), fb()), fc())); break;
                case Op::V_MAX3_F32: d = fres(in, fmax(fmax(fa(), fb()), fc())); break;
                case Op::V_MED3_F32: d = fres(in, fmax(fmin(fa(), fb()), fmin(fmax(fa(), fb()), fc()))); break;
                case Op::V_MIN3_I32: d = static_cast<uint32_t>(std::min({s32(a()), s32(b()), s32(c())})); break;
                case Op::V_MAX3_I32: d = static_cast<uint32_t>(std::max({s32(a()), s32(b()), s32(c())})); break;
                case Op::V_MED3_I32: d = static_cast<uint32_t>(std::max(std::min(s32(a()), s32(b())), std::min(std::max(s32(a()), s32(b())), s32(c())))); break;
                case Op::V_MIN3_U32: d = std::min({a(), b(), c()}); break;
                case Op::V_MAX3_U32: d = std::max({a(), b(), c()}); break;
                case Op::V_MED3_U32: d = std::max(std::min(a(), b()), std::min(std::max(a(), b()), c())); break;
                case Op::V_LSHL_ADD_U32: d = (a() << (b() & 31)) + c(); break;
                case Op::V_ADD_LSHL_U32: d = (a() + b()) << (c() & 31); break;
                case Op::V_ADD3_U32: d = a() + b() + c(); break;
                case Op::V_LSHL_OR_B32: d = (a() << (b() & 31)) | c(); break;
                case Op::V_AND_OR_B32: d = (a() & b()) | c(); break;
                case Op::V_OR3_B32: d = a() | b() | c(); break;
                case Op::V_XOR3_B32: d = a() ^ b() ^ c(); break;
                case Op::V_MBCNT_LO_U32_B32: d = static_cast<uint32_t>(std::popcount(a() & ((1U << l) - 1))) + b(); break;
                case Op::V_MBCNT_HI_U32_B32: d = b(); break;  // wave32: no lane above 31
                default: return std::format("octet 0x{:X} : {} non interprete", in.offset, oi.name);
            }
            w.vr(vd, l) = d;
        }
        dppValues = nullptr;
        if (writesCarry(in.op)) swrite(in.sdst.code, carry);  // bits of inactive lanes: 0
    }
    run.done = true;
    return {};
}

// v0.16: the VGPRs of a pixel or vertex wave of a pre-decoded program reuse the array of the thread's previous
// wave (zeroed again), instead of a new allocation per wave; the generic path keeps its allocation (as up to v0.15).
thread_local std::vector<uint32_t> tSpareVgprs;
struct VgprLease {
    Wave& w;
    bool reuse;
    VgprLease(Wave& wave, const RdnaProgram& p) : w(wave), reuse(!p.fast.empty()) {
        if (reuse) w.v.swap(tSpareVgprs);
        w.v.assign(std::size_t{p.vgprs} * 32, 0);
    }
    ~VgprLease() {
        if (reuse) w.v.swap(tSpareVgprs);
    }
    VgprLease(const VgprLease&) = delete;
    VgprLease& operator=(const VgprLease&) = delete;
};

}  // namespace

std::string runRdnaWave(const RdnaProgram& p, std::span<const ShaderPixel> pixels, const ShaderTextures& textures,
                        std::span<uint32_t> colours) {
    const unsigned lanes = static_cast<unsigned>(std::min<std::size_t>(pixels.size(), 32));
    WaveRun run;
    Wave& w = run.w;
    w.v.assign(std::size_t{p.vgprs} * 32, 0);
    for (unsigned k = 0; k < kTextureSlots; ++k) {
        w.s[8 * k] = k;
        w.s[8 * k + 1] = textures.width[k];
        w.s[8 * k + 2] = textures.height[k];
    }
    for (unsigned k = 0; k < 8; ++k) w.s[32 + k] = pixels.empty() ? 0 : pixels[0].constants[k];
    w.s[reg::ExecLo] = lanes == 32 ? 0xFFFFFFFFU : (1U << lanes) - 1;
    for (unsigned l = 0; l < lanes; ++l) {
        const ShaderPixel& px = pixels[l];
        w.vr(0, l) = px.x;
        w.vr(1, l) = px.y;
        w.vr(2, l) = px.triangle;
        w.vr(3, l) = px.flat;
        for (unsigned k = 0; k < 4; ++k) w.vr(4 + k, l) = u(px.smooth[k]);
    }
    Env env;
    env.textures = &textures;
    if (std::string e = runUntilBarrier(p, run, env); !e.empty()) return e;
    if (!run.done) return "s_barrier dans un shader de pixels";
    // Epilog of the project: packed colour in v0, or v0..v3 converted like OUTF.
    for (unsigned l = 0; l < lanes; ++l) {
        if (p.packedOutput) {
            colours[l] = w.vr(0, l);
            continue;
        }
        uint32_t c = 0;
        for (unsigned k = 0; k < 4; ++k) {
            float v = f(w.vr(k, l));
            if (std::isnan(v) || v < 0.0F) v = 0.0F;
            if (v > 1.0F) v = 1.0F;
            c |= static_cast<uint32_t>(std::nearbyint(v * 255.0F)) << (8 * k);
        }
        colours[l] = c;
    }
    return {};
}

std::string runRdnaVertexWave(const RdnaProgram& p, std::span<const uint32_t> vertexIds, std::span<const RdnaBuffer> buffers,
                              std::span<RdnaExports> out) {
    if (!p.vertex) return "programme RDNA 2 lance comme shader de sommets sans en etre un";
    const unsigned lanes = static_cast<unsigned>(std::min<std::size_t>(vertexIds.size(), 32));
    WaveRun run;
    Wave& w = run.w;
    const VgprLease vgprs(w, p);
    for (unsigned slot = 0; slot < kRdnaBufferSlots; ++slot) {
        w.s[4 * slot] = slot;
        w.s[4 * slot + 2] = slot < buffers.size() ? static_cast<uint32_t>(buffers[slot].bytes.size()) : 0;
    }
    w.s[reg::ExecLo] = lanes == 32 ? 0xFFFFFFFFU : (1U << lanes) - 1;
    for (unsigned l = 0; l < lanes; ++l) w.vr(0, l) = vertexIds[l];
    for (unsigned l = 0; l < lanes; ++l) out[l] = RdnaExports{};
    Env env;
    env.buffers = buffers;
    env.exports = out.subspan(0, lanes);
    if (std::string e = runUntilBarrier(p, run, env); !e.empty()) return e;
    return run.done ? std::string{} : "s_barrier dans un shader de sommets";
}

std::string runRdnaPixelWave(const RdnaProgram& p, std::span<const RdnaFragment> fragments, const ShaderTextures& textures,
                             const std::array<uint32_t, 8>& constants, std::span<RdnaExports> out) {
    if (!p.pixelExport) return "programme RDNA 2 lance comme shader de pixels a export sans en etre un";
    const unsigned lanes = static_cast<unsigned>(std::min<std::size_t>(fragments.size(), 32));
    WaveRun run;
    Wave& w = run.w;
    const VgprLease vgprs(w, p);
    for (unsigned k = 0; k < kTextureSlots; ++k) {
        w.s[8 * k] = k;
        w.s[8 * k + 1] = textures.width[k];
        w.s[8 * k + 2] = textures.height[k];
        // v0.15: words 4..7 = the slot's sampler (filter, addressing of u, of v, 0), read by image_sample*.
        // v0.16: word 3 = the texture's levels; word 7 = bit 0 linear between levels, bits 4..1 the sampler's
        // maximum LOD (the last level of the slot's texture).
        w.s[8 * k + 3] = textures.levels[k];
        w.s[8 * k + 4] = textures.sampler[k] & kSamplerBilinear;
        w.s[8 * k + 5] = samplerAddressU(textures.sampler[k]);
        w.s[8 * k + 6] = samplerAddressV(textures.sampler[k]);
        w.s[8 * k + 7] = ((textures.sampler[k] & kSamplerMipLinear) ? 1U : 0U) | (samplerLevels(textures.sampler[k]) - 1) << 1;
    }
    for (unsigned k = 0; k < 8; ++k) w.s[32 + k] = constants[k];
    uint32_t live = 0;  // v0.16: the helper lanes start inactive
    for (unsigned l = 0; l < lanes; ++l) live |= fragments[l].live ? 1U << l : 0U;
    w.s[reg::ExecLo] = live;
    for (unsigned l = 0; l < lanes; ++l) {  // inputs in the order of SPI_PS_INPUT_ADDR
        const RdnaFragment& fr = fragments[l];
        unsigned r = 0;
        if (p.psInputs & (1U << 1)) {
            w.vr(r++, l) = u(fr.i);
            w.vr(r++, l) = u(fr.j);
        }
        if (p.psInputs & (1U << 5)) {
            w.vr(r++, l) = u(fr.li);
            w.vr(r++, l) = u(fr.lj);
        }
        if (p.psInputs & (1U << 8)) w.vr(r++, l) = u(static_cast<float>(fr.x) + 0.5F);
        if (p.psInputs & (1U << 9)) w.vr(r++, l) = u(static_cast<float>(fr.y) + 0.5F);
        out[l].colourMask = 0;  // v0.17: the colours are cleared at their first export, the depth set with depthExported
        out[l].depthExported = false;
    }
    Env env;
    env.textures = &textures;
    env.fragments = fragments.subspan(0, lanes);
    env.exports = out.subspan(0, lanes);
    if (std::string e = runUntilBarrier(p, run, env); !e.empty()) return e;
    return run.done ? std::string{} : "s_barrier dans un shader de pixels";
}

std::string runRdnaGroup(const RdnaProgram& p, const std::array<uint32_t, 3>& groupId,
                         const std::array<uint32_t, 3>& groupSize, std::span<const RdnaBuffer> buffers) {
    if (!p.compute) return "programme RDNA 2 de pixels lance comme programme de calcul";
    const uint64_t threads = uint64_t{groupSize[0]} * groupSize[1] * groupSize[2];
    if (threads == 0 || threads > kRdnaMaxGroupThreads) {
        return std::format("groupe de {} fils (1 a {})", threads, kRdnaMaxGroupThreads);
    }
    std::vector<uint32_t> lds(p.ldsBytes / 4, 0);
    Env env;
    env.buffers = buffers;
    env.lds = &lds;
    const unsigned waves = static_cast<unsigned>((threads + 31) / 32);
    std::vector<WaveRun> runs(waves);
    for (unsigned k = 0; k < waves; ++k) {
        Wave& w = runs[k].w;
        w.v.assign(std::size_t{p.vgprs} * 32, 0);
        for (unsigned slot = 0; slot < kRdnaBufferSlots; ++slot) {
            w.s[4 * slot] = slot;
            w.s[4 * slot + 2] = slot < buffers.size() ? static_cast<uint32_t>(buffers[slot].bytes.size()) : 0;
        }
        for (unsigned d = 0; d < 3; ++d) w.s[16 + d] = groupId[d];
        const unsigned lanes = static_cast<unsigned>(std::min<uint64_t>(32, threads - 32ULL * k));
        w.s[reg::ExecLo] = lanes == 32 ? 0xFFFFFFFFU : (1U << lanes) - 1;
        for (unsigned l = 0; l < lanes; ++l) {
            const uint32_t t = 32 * k + l;
            w.vr(0, l) = t % groupSize[0];
            w.vr(1, l) = (t / groupSize[0]) % groupSize[1];
            w.vr(2, l) = t / (groupSize[0] * groupSize[1]);
        }
    }
    // Waves run in turn up to their next s_barrier; a wave that has ended no longer holds the barrier.
    for (bool waiting = true; waiting;) {
        waiting = false;
        for (WaveRun& r : runs) {
            if (r.done) continue;
            if (std::string e = runUntilBarrier(p, r, env); !e.empty()) return e;
            waiting = waiting || !r.done;
        }
    }
    return {};
}

}  // namespace ps5v::gpu
