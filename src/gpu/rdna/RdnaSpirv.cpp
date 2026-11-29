// Translation of RDNA 2 code (gfx1030 subset) to a SPIR-V fragment shader.
//
// One invocation = one pixel = the wave of RdnaInterpreter.cpp in which only
// lane 0 is active: lane masks (EXEC, VCC, compare results, carries) are kept as
// 32-bit values whose bit 0 is this lane, scalar registers as 32-bit values,
// vector registers as this lane's value. Code compiled correctly for any EXEC
// mask, without cross-lane operations (refused by the decoder), gives each lane
// the same result as in a full wave; the tests check it (waves of 1 and 32
// lanes, Vulkan against the interpreter).
//
// Control flow: the program's basic blocks become the cases of an OpSwitch on a
// block number, inside one loop (OpLoopMerge): structured SPIR-V whatever the
// branches of the machine code. Float semantics follow the interpreter
// (FLOAT_MODE denormal flushing written explicitly, min / max / conversions of
// the ISA); FMA, reciprocal and square root are left to the GPU's precision.

#include <algorithm>
#include <cmath>
#include <set>

#include "gpu/SpirvModule.h"
#include "gpu/rdna/RdnaShader.h"

namespace ps5v::gpu {

namespace {

using namespace spirv;
using RdnaOp = rdna::Op;
using rdna::reg::ExecHi;
using rdna::reg::ExecLo;
using rdna::reg::Null;
using rdna::reg::VccLo;
using rdna::reg::Vgpr0;

std::string_view conditionOf(RdnaOp op) {
    const std::string_view n = rdna::info(op).name;
    const std::size_t first = n.find('_', 2), last = n.rfind('_');
    return n.substr(first + 1, last - first - 1);
}

uint32_t inlineConstant(uint16_t code, uint32_t literal) {
    if (code >= 128 && code <= 192) return code - 128U;
    if (code >= 193 && code <= 208) return static_cast<uint32_t>(192 - static_cast<int>(code));
    static constexpr float kFloats[] = {0.5F, -0.5F, 1.0F, -1.0F, 2.0F, -2.0F, 4.0F, -4.0F};
    if (code >= 240 && code <= 247) return std::bit_cast<uint32_t>(kFloats[code - 240]);
    if (code == 248) return 0x3E22F983U;
    return literal;
}

class RdnaTranslator : Interface {
public:
    RdnaTranslator(const RdnaProgram& p, bool float64Fma) : p_(p), float64_(float64Fma) {}

    std::vector<uint32_t> run() {
        declare();
        if (float64_) {
            // Float64, right after Shader: the capabilities come before everything else.
            m_.header.insert(m_.header.begin() + 2, {(2U << 16) | Op::Capability, 10U});
            tDouble_ = m_.id();
            Module::emit(m_.globals, Op::TypeFloat, {tDouble_, 64});
            tUvec2_ = m_.id();
            Module::emit(m_.globals, Op::TypeVector, {tUvec2_, tUint, 2});
        }
        tPair_ = m_.id();
        Module::emit(m_.globals, Op::TypeStruct, {tPair_, tUint, tUint});
        // c / 255 correctly rounded for c = 0..255 (UNORM8 -> float of image_load): the conversion of the
        // GPU's sampler is left to the implementation by Vulkan (llvmpipe: c x (1 / 255), 1 ulp off for 126 values).
        const uint32_t tTable = m_.id();
        Module::emit(m_.globals, Op::TypeArray, {tTable, tFloat, u32(256)});
        std::vector<uint32_t> composite = {tTable, m_.id()};
        for (uint32_t c = 0; c < 256; ++c) composite.push_back(f32(static_cast<float>(c) / 255.0F));
        const uint32_t table = composite[1];
        m_.globals.push_back((static_cast<uint32_t>(composite.size() + 1) << 16) | Op::ConstantComposite);
        m_.globals.insert(m_.globals.end(), composite.begin(), composite.end());
        const uint32_t tPtrTable = m_.id();
        Module::emit(m_.globals, Op::TypePointer, {tPtrTable, kPrivate, tTable});
        tPtrPrivateFloat_ = m_.id();
        Module::emit(m_.globals, Op::TypePointer, {tPtrPrivateFloat_, kPrivate, tFloat});
        unorm_ = m_.id();
        Module::emit(m_.globals, Op::Variable, {tPtrTable, unorm_, kPrivate, table});
        body();
        return m_.finish();
    }

private:
    const RdnaProgram& p_;
    uint32_t tPair_ = 0, tPtrPrivateFloat_ = 0, unorm_ = 0, tDouble_ = 0, tUvec2_ = 0;
    bool float64_ = false;
    std::array<uint32_t, 128> s_{};  // SGPR space (null not stored)
    std::vector<uint32_t> v_;        // VGPRs of this lane
    uint32_t scc_ = 0, pc_ = 0, steps_ = 0;
    std::set<uint16_t> writtenSgprs_;

    // --- registers -------------------------------------------------------------------------
    uint32_t ld(uint32_t var) { return op(Op::Load, tUint, {var}); }
    void st(uint32_t var, uint32_t value) { Module::emit(m_.code, Op::Store, {var, value}); }
    uint32_t sread(const rdna::Instruction& in, const rdna::Operand& o) {
        if (o.code < 128) return o.code == Null ? u32(0) : ld(s_[o.code]);
        return u32(inlineConstant(o.code, in.literal));
    }
    uint32_t vread(const rdna::Instruction& in, const rdna::Operand& o) {
        return o.isVgpr() ? ld(v_[o.code - Vgpr0]) : sread(in, o);
    }
    void swrite(uint16_t code, uint32_t value) {
        if (code < 128 && code != Null) st(s_[code], value);
    }
    uint32_t active() { return op(Op::INotEqual, tBool, {op(Op::BitwiseAnd, tUint, {ld(s_[ExecLo]), u32(1)}), u32(0)}); }
    void vwrite(unsigned r, uint32_t value, uint32_t isActive) {
        st(v_[r], op(Op::Select, tUint, {isActive, value, ld(v_[r])}));
    }
    uint32_t bit(uint32_t b) { return op(Op::Select, tUint, {b, u32(1), u32(0)}); }
    uint32_t isTrue(uint32_t v) { return op(Op::INotEqual, tBool, {v, u32(0)}); }
    uint32_t lowBit(uint32_t mask) { return isTrue(op(Op::BitwiseAnd, tUint, {mask, u32(1)})); }
    uint32_t sccBool() { return isTrue(ld(scc_)); }
    void setScc(uint32_t b) { st(scc_, bit(b)); }
    uint32_t pairPart(uint32_t pair, uint32_t k) { return op(Op::CompositeExtract, tUint, {pair, k}); }

    // --- floats ----------------------------------------------------------------------------
    uint32_t flushBits(uint32_t b) {
        const uint32_t denorm = op(Op::IEqual, tBool, {op(Op::BitwiseAnd, tUint, {b, u32(0x7F800000U)}), u32(0)});
        return op(Op::Select, tUint, {denorm, op(Op::BitwiseAnd, tUint, {b, u32(0x80000000U)}), b});
    }
    uint32_t modifiers(const rdna::Instruction& in, unsigned k, uint32_t b) {
        if (in.src[k].abs) b = op(Op::BitwiseAnd, tUint, {b, u32(0x7FFFFFFFU)});
        if (in.src[k].neg) b = op(Op::BitwiseXor, tUint, {b, u32(0x80000000U)});
        return b;
    }
    uint32_t fsrc(const rdna::Instruction& in, unsigned k) {  // float, after modifiers and input flushing
        uint32_t b = modifiers(in, k, vread(in, in.src[k]));
        if (p_.flushInputs()) b = flushBits(b);
        return asFloat(b);
    }
    uint32_t fres(const rdna::Instruction& in, uint32_t x) {  // float -> bits of the destination
        static constexpr float kOmod[] = {1.0F, 2.0F, 4.0F, 0.5F};
        if (in.omod) x = farith(Op::FMul, x, f32(kOmod[in.omod]));
        if (in.clamp) {
            x = op(Op::Select, tFloat, {op(Op::FOrdLessThan, tBool, {x, f32(0.0F)}), f32(0.0F), x});
            x = op(Op::Select, tFloat, {op(Op::FOrdGreaterThan, tBool, {x, f32(1.0F)}), f32(1.0F), x});
            x = op(Op::Select, tFloat, {op(Op::IsNan, tBool, {x}), f32(0.0F), x});
        }
        const uint32_t b = asUint(x);
        return p_.flushOutputs() ? flushBits(b) : b;
    }
    uint32_t isNan(uint32_t x) { return op(Op::IsNan, tBool, {x}); }
    uint32_t darith(uint32_t opcode, uint32_t a, uint32_t b) {
        const uint32_t r = op(opcode, tDouble_, {a, b});
        Module::emit(m_.decorations, Op::Decorate, {r, kDecNoContraction});
        return r;
    }
    // a * b + c rounded once, with doubles: the product is exact (24 + 24 bits <= 53); the sum is
    // rounded to odd (round to nearest, then the last bit set when the TwoSum error is not 0), and
    // rounding that to float gives the correctly rounded result (Boldo and Melquiond, 53 >= 24 + 2).
    uint32_t exactFma(uint32_t a, uint32_t b, uint32_t c) {
        const uint32_t da = op(Op::FConvert, tDouble_, {a}), db = op(Op::FConvert, tDouble_, {b}), dc = op(Op::FConvert, tDouble_, {c});
        const uint32_t p = darith(Op::FMul, da, db);
        const uint32_t s = darith(Op::FAdd, p, dc);
        const uint32_t bb = darith(Op::FSub, s, p);
        const uint32_t e = darith(Op::FAdd, darith(Op::FSub, p, darith(Op::FSub, s, bb)), darith(Op::FSub, dc, bb));
        const uint32_t words = op(Op::Bitcast, tUvec2_, {s});
        const uint32_t lo = op(Op::CompositeExtract, tUint, {words, 0}), hi = op(Op::CompositeExtract, tUint, {words, 1});
        const uint32_t zero = op(Op::FConvert, tDouble_, {f32(0.0F)});
        const uint32_t inexact = op(Op::FOrdNotEqual, tBool, {e, zero});  // false for NaN / infinities
        const uint32_t even = op(Op::IEqual, tBool, {op(Op::BitwiseAnd, tUint, {lo, u32(1)}), u32(0)});
        const uint32_t adjust = op(Op::LogicalAnd, tBool, {inexact, even});
        // Toward the error: magnitude + 1 when e has the sign of s, - 1 otherwise (64-bit on two words).
        const uint32_t up = op(Op::LogicalEqual, tBool, {op(Op::FOrdGreaterThan, tBool, {e, zero}), op(Op::FOrdGreaterThan, tBool, {s, zero})});
        const uint32_t loUp = op(Op::IAdd, tUint, {lo, u32(1)});
        const uint32_t hiUp = op(Op::IAdd, tUint, {hi, bit(op(Op::IEqual, tBool, {loUp, u32(0)}))});
        const uint32_t loDown = op(Op::ISub, tUint, {lo, u32(1)});
        const uint32_t hiDown = op(Op::ISub, tUint, {hi, bit(op(Op::IEqual, tBool, {lo, u32(0)}))});
        const uint32_t lo2 = op(Op::Select, tUint, {adjust, op(Op::Select, tUint, {up, loUp, loDown}), lo});
        const uint32_t hi2 = op(Op::Select, tUint, {adjust, op(Op::Select, tUint, {up, hiUp, hiDown}), hi});
        const uint32_t odd = op(Op::Bitcast, tDouble_, {op(Op::CompositeConstruct, tUvec2_, {lo2, hi2})});
        return op(Op::FConvert, tFloat, {odd});
    }
    uint32_t signBit(uint32_t x) { return isTrue(op(Op::ShiftRightLogical, tUint, {asUint(x), u32(31)})); }
    // min / max of the ISA: a NaN operand gives the other one; -0 < +0.
    uint32_t fmin(uint32_t a, uint32_t b) {
        uint32_t r = op(Op::Select, tFloat, {op(Op::FOrdLessThan, tBool, {a, b}), a, b});
        r = op(Op::Select, tFloat, {op(Op::FOrdEqual, tBool, {a, b}), op(Op::Select, tFloat, {signBit(a), a, b}), r});
        r = op(Op::Select, tFloat, {isNan(b), a, r});
        return op(Op::Select, tFloat, {isNan(a), b, r});
    }
    uint32_t fmax(uint32_t a, uint32_t b) {
        uint32_t r = op(Op::Select, tFloat, {op(Op::FOrdGreaterThan, tBool, {a, b}), a, b});
        r = op(Op::Select, tFloat, {op(Op::FOrdEqual, tBool, {a, b}), op(Op::Select, tFloat, {signBit(a), b, a}), r});
        r = op(Op::Select, tFloat, {isNan(b), a, r});
        return op(Op::Select, tFloat, {isNan(a), b, r});
    }
    uint32_t fcompare(RdnaOp o, uint32_t a, uint32_t b) {
        const std::string_view c = conditionOf(o);
        auto f = [&](uint32_t opcode) { return op(opcode, tBool, {a, b}); };
        auto no = [&](uint32_t v) { return op(Op::LogicalNot, tBool, {v}); };
        const uint32_t unordered = op(Op::LogicalOr, tBool, {isNan(a), isNan(b)});
        if (c == "f") return op(Op::IEqual, tBool, {u32(0), u32(1)});
        if (c == "lt") return f(Op::FOrdLessThan);
        if (c == "eq") return f(Op::FOrdEqual);
        if (c == "le") return f(Op::FOrdLessThanEqual);
        if (c == "gt") return f(Op::FOrdGreaterThan);
        if (c == "lg") return f(Op::FOrdNotEqual);
        if (c == "ge") return f(Op::FOrdGreaterThanEqual);
        if (c == "o") return no(unordered);
        if (c == "u") return unordered;
        if (c == "nge") return no(f(Op::FOrdGreaterThanEqual));
        if (c == "nlg") return no(f(Op::FOrdNotEqual));
        if (c == "ngt") return no(f(Op::FOrdGreaterThan));
        if (c == "nle") return no(f(Op::FOrdLessThanEqual));
        if (c == "neq") return no(f(Op::FOrdEqual));
        if (c == "nlt") return no(f(Op::FOrdLessThan));
        return op(Op::IEqual, tBool, {u32(0), u32(0)});  // tru
    }
    uint32_t icompare(std::string_view c, bool sign, uint32_t a, uint32_t b) {
        auto f = [&](uint32_t opcode) { return op(opcode, tBool, {a, b}); };
        if (c == "f") return op(Op::IEqual, tBool, {u32(0), u32(1)});
        if (c == "lt") return f(sign ? Op::SLessThan : Op::ULessThan);
        if (c == "eq") return f(Op::IEqual);
        if (c == "le") return f(sign ? Op::SLessThanEqual : Op::ULessThanEqual);
        if (c == "gt") return f(sign ? Op::SGreaterThan : Op::UGreaterThan);
        if (c == "ne" || c == "lg") return f(Op::INotEqual);
        if (c == "ge") return f(sign ? Op::SGreaterThanEqual : Op::UGreaterThanEqual);
        return op(Op::IEqual, tBool, {u32(0), u32(0)});  // t
    }
    uint32_t floatClass(uint32_t a, uint32_t mask) {  // raw bits
        const uint32_t neg = isTrue(op(Op::ShiftRightLogical, tUint, {a, u32(31)}));
        const uint32_t exp = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {a, u32(23)}), u32(0xFF)});
        const uint32_t man = op(Op::BitwiseAnd, tUint, {a, u32(0x7FFFFF)});
        const uint32_t manZero = op(Op::IEqual, tBool, {man, u32(0)});
        auto pick = [&](uint32_t c, uint32_t x, uint32_t y) { return op(Op::Select, tUint, {c, x, y}); };
        const uint32_t special = pick(manZero, pick(neg, u32(2), u32(9)),
                                      pick(isTrue(op(Op::BitwiseAnd, tUint, {man, u32(0x400000)})), u32(1), u32(0)));
        const uint32_t tiny = pick(manZero, pick(neg, u32(5), u32(6)), pick(neg, u32(4), u32(7)));
        const uint32_t normal = pick(neg, u32(3), u32(8));
        const uint32_t cls = pick(op(Op::IEqual, tBool, {exp, u32(0xFF)}), special,
                                  pick(op(Op::IEqual, tBool, {exp, u32(0)}), tiny, normal));
        return lowBit(op(Op::ShiftRightLogical, tUint, {mask, cls}));
    }
    // Integer conversions of the ISA: truncation, NaN -> 0, saturation.
    uint32_t cvtI32(uint32_t x) {
        const uint32_t lo = op(Op::FOrdLessThanEqual, tBool, {x, f32(-2147483648.0F)});
        const uint32_t hi = op(Op::FOrdGreaterThanEqual, tBool, {x, f32(2147483648.0F)});
        const uint32_t safe = op(Op::Select, tFloat, {op(Op::LogicalOr, tBool, {op(Op::LogicalOr, tBool, {lo, hi}), isNan(x)}), f32(0.0F), x});
        uint32_t r = asUint(op(Op::ConvertFToS, tInt, {safe}));
        r = op(Op::Select, tUint, {lo, u32(0x80000000U), r});
        return op(Op::Select, tUint, {hi, u32(0x7FFFFFFFU), r});
    }
    uint32_t cvtU32(uint32_t x) {
        const uint32_t low = op(Op::LogicalOr, tBool, {isNan(x), op(Op::FOrdLessThanEqual, tBool, {x, f32(0.0F)})});
        const uint32_t hi = op(Op::FOrdGreaterThanEqual, tBool, {x, f32(4294967296.0F)});
        const uint32_t safe = op(Op::Select, tFloat, {op(Op::LogicalOr, tBool, {low, hi}), f32(0.0F), x});
        const uint32_t r = op(Op::ConvertFToU, tUint, {safe});
        return op(Op::Select, tUint, {hi, u32(0xFFFFFFFFU), r});
    }
    // countl_zero, or 0xFFFFFFFF for 0.
    uint32_t leadingZeros(uint32_t x) {
        const uint32_t msb = ext(kGlslFindUMsb, tUint, {x});
        return op(Op::Select, tUint, {op(Op::IEqual, tBool, {x, u32(0)}), u32(0xFFFFFFFFU), op(Op::ISub, tUint, {u32(31), msb})});
    }
    uint32_t trailingZeros(uint32_t x) { return ext(kGlslFindILsb, tUint, {x}); }  // -1 for 0
    uint32_t shiftAmount(uint32_t b) { return op(Op::BitwiseAnd, tUint, {b, u32(31)}); }
    uint32_t sext(uint32_t x, uint32_t bitsKept) {
        return op(Op::ShiftRightArithmetic, tUint, {op(Op::ShiftLeftLogical, tUint, {x, u32(32 - bitsKept)}), u32(32 - bitsKept)});
    }
    // Bit field extract, as in the interpreter: width already masked by the caller (5 bits for v_bfe,
    // 7 for s_bfe); a field reaching bit 31 gives the shift alone (arithmetic for _i32).
    uint32_t bfe(uint32_t v, uint32_t offset, uint32_t width, bool sign) {
        offset = shiftAmount(offset);
        const uint32_t w = shiftAmount(width);  // valid shift amount; used only when width < 32
        const uint32_t shifted = op(Op::ShiftRightLogical, tUint, {v, offset});
        const uint32_t mask = op(Op::ISub, tUint, {op(Op::ShiftLeftLogical, tUint, {u32(1), w}), u32(1)});
        uint32_t r = op(Op::BitwiseAnd, tUint, {shifted, mask});
        if (sign) {
            const uint32_t up = op(Op::BitwiseAnd, tUint, {op(Op::ISub, tUint, {u32(32), w}), u32(31)});
            r = op(Op::ShiftRightArithmetic, tUint, {op(Op::ShiftLeftLogical, tUint, {r, up}), up});
        }
        const uint32_t whole = op(sign ? Op::ShiftRightArithmetic : Op::ShiftRightLogical, tUint, {v, offset});
        const uint32_t reaches = op(Op::UGreaterThanEqual, tBool, {op(Op::IAdd, tUint, {offset, width}), u32(32)});
        r = op(Op::Select, tUint, {reaches, whole, r});
        return op(Op::Select, tUint, {op(Op::IEqual, tBool, {width, u32(0)}), u32(0), r});
    }
    uint32_t mulHi(uint32_t a, uint32_t b, bool sign) {
        return pairPart(op(sign ? Op::SMulExtended : Op::UMulExtended, tPair_, {a, b}), 1);
    }
    uint32_t smin(uint32_t a, uint32_t b) { return op(Op::Select, tUint, {op(Op::SLessThan, tBool, {a, b}), a, b}); }
    uint32_t smax(uint32_t a, uint32_t b) { return op(Op::Select, tUint, {op(Op::SGreaterThan, tBool, {a, b}), a, b}); }
    uint32_t umin(uint32_t a, uint32_t b) { return op(Op::Select, tUint, {op(Op::ULessThan, tBool, {a, b}), a, b}); }
    uint32_t umax(uint32_t a, uint32_t b) { return op(Op::Select, tUint, {op(Op::UGreaterThan, tBool, {a, b}), a, b}); }
    uint32_t signedOverflow(uint32_t a, uint32_t b, uint32_t r, bool sub) {
        const uint32_t x = sub ? op(Op::BitwiseAnd, tUint, {op(Op::BitwiseXor, tUint, {a, b}), op(Op::BitwiseXor, tUint, {a, r})})
                               : op(Op::BitwiseAnd, tUint, {op(Op::BitwiseXor, tUint, {a, r}), op(Op::BitwiseXor, tUint, {b, r})});
        return isTrue(op(Op::ShiftRightLogical, tUint, {x, u32(31)}));
    }

    // Static texture slot of an image_load: the descriptor registers are inputs never written.
    int staticSlot(unsigned resource) const {
        if (resource % 8 != 0 || resource >= 32) return -1;
        for (unsigned r = resource; r < resource + 8; ++r) {
            if (writtenSgprs_.contains(static_cast<uint16_t>(r))) return -1;
        }
        return static_cast<int>(resource / 8);
    }

    void imageLoad(const rdna::Instruction& in) {
        const unsigned rs = in.resource;
        const uint32_t vx = in.src[0].code - Vgpr0, vd = in.dst.code - Vgpr0;
        const uint32_t x = ld(v_[vx]), y = ld(v_[vx + 1]);
        const uint32_t wd = ld(s_[rs + 1]), ht = ld(s_[rs + 2]);
        const uint32_t inDescriptor = op(Op::LogicalAnd, tBool, {op(Op::ULessThan, tBool, {x, wd}), op(Op::ULessThan, tBool, {y, ht})});
        const int fixed = staticSlot(rs);
        std::array<uint32_t, 4> channel{};
        for (uint32_t c = 0; c < 4; ++c) channel[c] = f32(0.0F);
        for (unsigned k = 0; k < kTextureSlots; ++k) {
            if (fixed >= 0 && static_cast<unsigned>(fixed) != k) continue;
            const uint32_t realW = pushConstant(8 + 2 * k), realH = pushConstant(9 + 2 * k);
            uint32_t ok = op(Op::LogicalAnd, tBool, {inDescriptor, op(Op::LogicalAnd, tBool, {op(Op::ULessThan, tBool, {x, realW}),
                                                                                               op(Op::ULessThan, tBool, {y, realH})})});
            if (fixed < 0) ok = op(Op::LogicalAnd, tBool, {ok, op(Op::IEqual, tBool, {ld(s_[rs]), u32(k)})});
            const uint32_t xi = op(Op::Bitcast, tInt, {op(Op::Select, tUint, {ok, x, u32(0)})});
            const uint32_t yi = op(Op::Bitcast, tInt, {op(Op::Select, tUint, {ok, y, u32(0)})});
            const uint32_t coord = op(Op::CompositeConstruct, tV2Int, {xi, yi});
            const uint32_t image = op(Op::Load, tImage, {vTex[k]});
            const uint32_t texel = m_.id();
            Module::emit(m_.code, Op::ImageFetch, {tV4Float, texel, image, coord, 0x2 /* Lod */, i32(0)});
            for (uint32_t c = 0; c < 4; ++c) {
                // The byte back from the GPU's conversion (exact: its error is far below 1 / 510), then c / 255.
                const uint32_t f = op(Op::CompositeExtract, tFloat, {texel, c});
                const uint32_t byte = op(Op::ConvertFToU, tUint, {ext(kGlslRoundEven, tFloat, {farith(Op::FMul, f, f32(255.0F))})});
                const uint32_t safe = umin(byte, u32(255));
                const uint32_t exact = op(Op::Load, tFloat, {op(Op::AccessChain, tPtrPrivateFloat_, {unorm_, safe})});
                channel[c] = op(Op::Select, tFloat, {ok, exact, channel[c]});
            }
        }
        const uint32_t on = active();
        unsigned out = 0;
        for (uint32_t c = 0; c < 4; ++c) {
            if ((in.dmask >> c) & 1) vwrite(vd + out++, asUint(channel[c]), on);
        }
    }

    // --- program ---------------------------------------------------------------------------
    void body() {
        // Writes to SGPRs (for the static texture slots).
        for (const rdna::Instruction& in : p_.code) {
            const rdna::OpInfo& oi = rdna::info(in);
            const bool sdst = oi.format == rdna::Format::SOP1 || oi.format == rdna::Format::SOP2 ||
                              oi.format == rdna::Format::SOPK || in.op == RdnaOp::V_READFIRSTLANE_B32 ||
                              (oi.format == rdna::Format::VOPC && !rdna::isCompareX(in.op));
            if (sdst) writtenSgprs_.insert(in.dst.code);
            if (in.sdst.code) writtenSgprs_.insert(in.sdst.code);
        }
        // Basic blocks: starts at 0, at branch targets, after branches and s_endpgm.
        std::set<std::size_t> starts = {0};
        for (std::size_t i = 0; i < p_.code.size(); ++i) {
            const rdna::Instruction& in = p_.code[i];
            if (rdna::isBranch(in.op)) starts.insert(p_.indexOf(static_cast<uint32_t>(rdna::branchTarget(in))));
            if (rdna::isBranch(in.op) || in.op == RdnaOp::S_ENDPGM || in.op == RdnaOp::S_CODE_END) starts.insert(i + 1);
        }
        starts.erase(p_.code.size());
        const std::vector<std::size_t> blocks(starts.begin(), starts.end());
        const uint32_t end = static_cast<uint32_t>(blocks.size());  // block number of "finished"
        auto blockOf = [&](std::size_t index) -> uint32_t {
            if (index >= p_.code.size()) return end;
            return static_cast<uint32_t>(std::lower_bound(blocks.begin(), blocks.end(), index) - blocks.begin());
        };

        beginMain();
        for (auto& s : s_) s = local();
        v_.resize(p_.vgprs);
        for (auto& v : v_) v = local();
        scc_ = local();
        pc_ = local();
        steps_ = local();
        // Inputs (convention of RdnaShader.h).
        for (unsigned c = 0; c < 128; ++c) st(s_[c], u32(0));
        for (unsigned k = 0; k < kTextureSlots; ++k) {
            st(s_[8 * k], u32(k));
            st(s_[8 * k + 1], pushConstant(8 + 2 * k));
            st(s_[8 * k + 2], pushConstant(9 + 2 * k));
        }
        for (unsigned k = 0; k < 8; ++k) st(s_[32 + k], pushConstant(k));
        st(s_[ExecLo], u32(1));  // this lane, alone
        const uint32_t frag = op(Op::Load, tV4Float, {vFragCoord});
        for (auto& v : v_) st(v, u32(0));
        st(v_[0], op(Op::ConvertFToU, tUint, {op(Op::CompositeExtract, tFloat, {frag, 0})}));
        st(v_[1], op(Op::ConvertFToU, tUint, {op(Op::CompositeExtract, tFloat, {frag, 1})}));
        st(v_[2], op(Op::Load, tUint, {vTriangle}));
        st(v_[3], op(Op::Load, tUint, {vFlat}));
        const uint32_t smooth = op(Op::Load, tV4Float, {vSmooth});
        for (uint32_t k = 0; k < 4; ++k) st(v_[4 + k], asUint(op(Op::CompositeExtract, tFloat, {smooth, k})));
        st(scc_, u32(0));
        st(pc_, u32(0));
        st(steps_, u32(0));

        // Dispatch loop.
        const uint32_t header = m_.id(), merge = m_.id(), cont = m_.id(), dispatch = m_.id(), switchEnd = m_.id(),
                       finished = m_.id();
        std::vector<uint32_t> labels(blocks.size());
        for (auto& l : labels) l = m_.id();
        branch(header);
        label(header);
        Module::emit(m_.code, Op::LoopMerge, {merge, cont, 0});
        branch(dispatch);
        label(dispatch);
        const uint32_t pc = ld(pc_);
        Module::emit(m_.code, Op::SelectionMerge, {switchEnd, 0});
        {
            std::vector<uint32_t> w = {pc, finished};
            for (std::size_t b = 0; b < blocks.size(); ++b) {
                w.push_back(static_cast<uint32_t>(b));
                w.push_back(labels[b]);
            }
            m_.code.push_back((static_cast<uint32_t>(w.size() + 1) << 16) | Op::Switch);
            m_.code.insert(m_.code.end(), w.begin(), w.end());
        }
        for (std::size_t b = 0; b < blocks.size(); ++b) {
            label(labels[b]);
            const std::size_t last = b + 1 < blocks.size() ? blocks[b + 1] : p_.code.size();
            uint32_t next = u32(blockOf(last));  // fall through
            for (std::size_t i = blocks[b]; i < last; ++i) {
                const rdna::Instruction& in = p_.code[i];
                if (in.op == RdnaOp::S_ENDPGM || in.op == RdnaOp::S_CODE_END) {
                    next = u32(end);
                    break;
                }
                if (rdna::isBranch(in.op)) {
                    const uint32_t target = u32(blockOf(p_.indexOf(static_cast<uint32_t>(rdna::branchTarget(in)))));
                    uint32_t take = 0;
                    switch (in.op) {
                        case RdnaOp::S_BRANCH: next = target; continue;
                        case RdnaOp::S_CBRANCH_SCC0: take = op(Op::LogicalNot, tBool, {sccBool()}); break;
                        case RdnaOp::S_CBRANCH_SCC1: take = sccBool(); break;
                        case RdnaOp::S_CBRANCH_VCCZ: take = op(Op::IEqual, tBool, {ld(s_[VccLo]), u32(0)}); break;
                        case RdnaOp::S_CBRANCH_VCCNZ: take = isTrue(ld(s_[VccLo])); break;
                        case RdnaOp::S_CBRANCH_EXECZ: take = op(Op::IEqual, tBool, {ld(s_[ExecLo]), u32(0)}); break;
                        default: take = isTrue(ld(s_[ExecLo])); break;  // execnz
                    }
                    next = op(Op::Select, tUint, {take, target, next});
                    continue;
                }
                instruction(in);
            }
            st(pc_, next);
            branch(switchEnd);
        }
        label(finished);
        branch(switchEnd);
        label(switchEnd);
        branch(cont);
        label(cont);  // continue: another block unless finished (or out of budget)
        const uint32_t steps = op(Op::IAdd, tUint, {ld(steps_), u32(1)});
        st(steps_, steps);
        const uint32_t more = op(Op::LogicalAnd, tBool, {op(Op::ULessThan, tBool, {ld(pc_), u32(end)}),
                                                        op(Op::ULessThan, tBool, {steps, u32(kRdnaMaxWaveSteps)})});
        Module::emit(m_.code, Op::BranchConditional, {more, header, merge});
        label(merge);
        uint32_t colour;
        if (p_.packedOutput) {
            colour = ld(v_[0]);
        } else {
            colour = packClamped({ld(v_[0]), ld(v_[1]), ld(v_[2]), ld(v_[3])});
        }
        endMain(colour);
    }

    void instruction(const rdna::Instruction& in) {
        const rdna::OpInfo& oi = rdna::info(in);
        switch (oi.format) {
            case rdna::Format::SOPP: return;  // s_nop, s_waitcnt...: no effect (branches handled by body())
            case rdna::Format::SOPK: {
                const uint32_t k = u32(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(in.simm16))));
                switch (in.op) {
                    case RdnaOp::S_MOVK_I32: swrite(in.dst.code, k); return;
                    case RdnaOp::S_CMOVK_I32: swrite(in.dst.code, op(Op::Select, tUint, {sccBool(), k, sread(in, in.dst)})); return;
                    case RdnaOp::S_ADDK_I32: {
                        const uint32_t d = sread(in, in.dst), r = op(Op::IAdd, tUint, {d, k});
                        swrite(in.dst.code, r);
                        setScc(signedOverflow(d, k, r, false));
                        return;
                    }
                    case RdnaOp::S_MULK_I32: swrite(in.dst.code, op(Op::IMul, tUint, {sread(in, in.dst), k})); return;
                    default: {
                        const bool sign = std::string_view(oi.name).ends_with("i32");
                        setScc(icompare(conditionOf(in.op), sign, sread(in, in.dst), sign ? k : u32(in.simm16)));
                        return;
                    }
                }
            }
            case rdna::Format::SOPC: {
                const uint32_t a = sread(in, in.src[0]), b = sread(in, in.src[1]);
                if (in.op == RdnaOp::S_BITCMP0_B32 || in.op == RdnaOp::S_BITCMP1_B32) {
                    const uint32_t set = lowBit(op(Op::ShiftRightLogical, tUint, {a, shiftAmount(b)}));
                    setScc(in.op == RdnaOp::S_BITCMP1_B32 ? set : op(Op::LogicalNot, tBool, {set}));
                    return;
                }
                setScc(icompare(conditionOf(in.op), std::string_view(oi.name).ends_with("i32"), a, b));
                return;
            }
            case rdna::Format::SOP1: sop1(in); return;
            case rdna::Format::SOP2: sop2(in); return;
            case rdna::Format::MIMG: imageLoad(in); return;
            default: break;
        }
        vector(in);
    }

    void sop1(const rdna::Instruction& in) {
        const uint32_t a = sread(in, in.src[0]);
        const uint32_t exec = ld(s_[ExecLo]);
        uint32_t d = 0;
        bool sccFromD = false;
        auto saveexec = [&](uint32_t newExec, bool wrexec) {
            st(s_[ExecLo], newExec);
            setScc(isTrue(newExec));
            d = wrexec ? newExec : exec;
        };
        auto bnot = [&](uint32_t x) { return op(Op::Not, tUint, {x}); };
        auto band = [&](uint32_t x, uint32_t y) { return op(Op::BitwiseAnd, tUint, {x, y}); };
        auto bor = [&](uint32_t x, uint32_t y) { return op(Op::BitwiseOr, tUint, {x, y}); };
        auto bxor = [&](uint32_t x, uint32_t y) { return op(Op::BitwiseXor, tUint, {x, y}); };
        switch (in.op) {
            case RdnaOp::S_MOV_B32: d = a; break;
            case RdnaOp::S_CMOV_B32: d = op(Op::Select, tUint, {sccBool(), a, sread(in, in.dst)}); break;
            case RdnaOp::S_NOT_B32: d = bnot(a); sccFromD = true; break;
            case RdnaOp::S_BREV_B32: d = op(Op::BitReverse, tUint, {a}); break;
            case RdnaOp::S_BCNT0_I32_B32: d = op(Op::ISub, tUint, {u32(32), op(Op::BitCount, tUint, {a})}); sccFromD = true; break;
            case RdnaOp::S_BCNT1_I32_B32: d = op(Op::BitCount, tUint, {a}); sccFromD = true; break;
            case RdnaOp::S_FF0_I32_B32: d = trailingZeros(bnot(a)); break;
            case RdnaOp::S_FF1_I32_B32: d = trailingZeros(a); break;
            case RdnaOp::S_FLBIT_I32_B32: d = leadingZeros(a); break;
            case RdnaOp::S_FLBIT_I32: d = leadingZeros(op(Op::Select, tUint, {op(Op::SLessThan, tBool, {a, u32(0)}), bnot(a), a})); break;
            case RdnaOp::S_SEXT_I32_I8: d = sext(a, 8); break;
            case RdnaOp::S_SEXT_I32_I16: d = sext(a, 16); break;
            case RdnaOp::S_BITSET0_B32: d = band(sread(in, in.dst), bnot(op(Op::ShiftLeftLogical, tUint, {u32(1), shiftAmount(a)}))); break;
            case RdnaOp::S_BITSET1_B32: d = bor(sread(in, in.dst), op(Op::ShiftLeftLogical, tUint, {u32(1), shiftAmount(a)})); break;
            case RdnaOp::S_ABS_I32:
                d = op(Op::Select, tUint, {op(Op::SLessThan, tBool, {a, u32(0)}), op(Op::ISub, tUint, {u32(0), a}), a});
                sccFromD = true;
                break;
            case RdnaOp::S_AND_SAVEEXEC_B32: saveexec(band(a, exec), false); break;
            case RdnaOp::S_OR_SAVEEXEC_B32: saveexec(bor(a, exec), false); break;
            case RdnaOp::S_XOR_SAVEEXEC_B32: saveexec(bxor(a, exec), false); break;
            case RdnaOp::S_ANDN2_SAVEEXEC_B32: saveexec(band(a, bnot(exec)), false); break;
            case RdnaOp::S_ORN2_SAVEEXEC_B32: saveexec(bor(a, bnot(exec)), false); break;
            case RdnaOp::S_NAND_SAVEEXEC_B32: saveexec(bnot(band(a, exec)), false); break;
            case RdnaOp::S_NOR_SAVEEXEC_B32: saveexec(bnot(bor(a, exec)), false); break;
            case RdnaOp::S_XNOR_SAVEEXEC_B32: saveexec(bnot(bxor(a, exec)), false); break;
            case RdnaOp::S_ANDN1_SAVEEXEC_B32: saveexec(band(bnot(a), exec), false); break;
            case RdnaOp::S_ORN1_SAVEEXEC_B32: saveexec(bor(bnot(a), exec), false); break;
            case RdnaOp::S_ANDN1_WREXEC_B32: saveexec(band(bnot(a), exec), true); break;
            case RdnaOp::S_ANDN2_WREXEC_B32: saveexec(band(a, bnot(exec)), true); break;
            default: return;
        }
        swrite(in.dst.code, d);
        if (sccFromD) setScc(isTrue(d));
    }

    void sop2(const rdna::Instruction& in) {
        const uint32_t a = sread(in, in.src[0]), b = sread(in, in.src[1]);
        uint32_t d = 0;
        bool sccFromD = false;
        auto two = [&](uint32_t opcode) { return op(opcode, tUint, {a, b}); };
        switch (in.op) {
            case RdnaOp::S_ADD_U32: {
                const uint32_t r = op(Op::IAddCarry, tPair_, {a, b});
                d = pairPart(r, 0);
                setScc(isTrue(pairPart(r, 1)));
                break;
            }
            case RdnaOp::S_SUB_U32: {
                const uint32_t r = op(Op::ISubBorrow, tPair_, {a, b});
                d = pairPart(r, 0);
                setScc(isTrue(pairPart(r, 1)));
                break;
            }
            case RdnaOp::S_ADD_I32: d = two(Op::IAdd); setScc(signedOverflow(a, b, d, false)); break;
            case RdnaOp::S_SUB_I32: d = two(Op::ISub); setScc(signedOverflow(a, b, d, true)); break;
            case RdnaOp::S_ADDC_U32: {
                const uint32_t r1 = op(Op::IAddCarry, tPair_, {a, b});
                const uint32_t r2 = op(Op::IAddCarry, tPair_, {pairPart(r1, 0), ld(scc_)});
                d = pairPart(r2, 0);
                setScc(isTrue(op(Op::BitwiseOr, tUint, {pairPart(r1, 1), pairPart(r2, 1)})));
                break;
            }
            case RdnaOp::S_SUBB_U32: {
                const uint32_t r1 = op(Op::ISubBorrow, tPair_, {a, b});
                const uint32_t r2 = op(Op::ISubBorrow, tPair_, {pairPart(r1, 0), ld(scc_)});
                d = pairPart(r2, 0);
                setScc(isTrue(op(Op::BitwiseOr, tUint, {pairPart(r1, 1), pairPart(r2, 1)})));
                break;
            }
            case RdnaOp::S_MIN_I32: { const uint32_t c = op(Op::SLessThan, tBool, {a, b}); d = op(Op::Select, tUint, {c, a, b}); setScc(c); break; }
            case RdnaOp::S_MIN_U32: { const uint32_t c = op(Op::ULessThan, tBool, {a, b}); d = op(Op::Select, tUint, {c, a, b}); setScc(c); break; }
            case RdnaOp::S_MAX_I32: { const uint32_t c = op(Op::SGreaterThan, tBool, {a, b}); d = op(Op::Select, tUint, {c, a, b}); setScc(c); break; }
            case RdnaOp::S_MAX_U32: { const uint32_t c = op(Op::UGreaterThan, tBool, {a, b}); d = op(Op::Select, tUint, {c, a, b}); setScc(c); break; }
            case RdnaOp::S_CSELECT_B32: d = op(Op::Select, tUint, {sccBool(), a, b}); break;
            case RdnaOp::S_AND_B32: d = two(Op::BitwiseAnd); sccFromD = true; break;
            case RdnaOp::S_OR_B32: d = two(Op::BitwiseOr); sccFromD = true; break;
            case RdnaOp::S_XOR_B32: d = two(Op::BitwiseXor); sccFromD = true; break;
            case RdnaOp::S_ANDN2_B32: d = op(Op::BitwiseAnd, tUint, {a, op(Op::Not, tUint, {b})}); sccFromD = true; break;
            case RdnaOp::S_ORN2_B32: d = op(Op::BitwiseOr, tUint, {a, op(Op::Not, tUint, {b})}); sccFromD = true; break;
            case RdnaOp::S_NAND_B32: d = op(Op::Not, tUint, {two(Op::BitwiseAnd)}); sccFromD = true; break;
            case RdnaOp::S_NOR_B32: d = op(Op::Not, tUint, {two(Op::BitwiseOr)}); sccFromD = true; break;
            case RdnaOp::S_XNOR_B32: d = op(Op::Not, tUint, {two(Op::BitwiseXor)}); sccFromD = true; break;
            case RdnaOp::S_LSHL_B32: d = op(Op::ShiftLeftLogical, tUint, {a, shiftAmount(b)}); sccFromD = true; break;
            case RdnaOp::S_LSHR_B32: d = op(Op::ShiftRightLogical, tUint, {a, shiftAmount(b)}); sccFromD = true; break;
            case RdnaOp::S_ASHR_I32: d = op(Op::ShiftRightArithmetic, tUint, {a, shiftAmount(b)}); sccFromD = true; break;
            case RdnaOp::S_BFM_B32: {
                const uint32_t mask = op(Op::ISub, tUint, {op(Op::ShiftLeftLogical, tUint, {u32(1), shiftAmount(a)}), u32(1)});
                d = op(Op::ShiftLeftLogical, tUint, {mask, shiftAmount(b)});
                break;
            }
            case RdnaOp::S_MUL_I32: d = two(Op::IMul); break;
            case RdnaOp::S_BFE_U32:
            case RdnaOp::S_BFE_I32: {
                const uint32_t width = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {b, u32(16)}), u32(0x7F)});
                d = bfe(a, b, width, in.op == RdnaOp::S_BFE_I32);
                sccFromD = true;
                break;
            }
            case RdnaOp::S_MUL_HI_U32: d = mulHi(a, b, false); break;
            case RdnaOp::S_MUL_HI_I32: d = mulHi(a, b, true); break;
            case RdnaOp::S_ABSDIFF_I32:
                d = op(Op::Select, tUint, {op(Op::SLessThan, tBool, {a, b}), op(Op::ISub, tUint, {b, a}), op(Op::ISub, tUint, {a, b})});
                sccFromD = true;
                break;
            case RdnaOp::S_LSHL1_ADD_U32:
            case RdnaOp::S_LSHL2_ADD_U32:
            case RdnaOp::S_LSHL3_ADD_U32:
            case RdnaOp::S_LSHL4_ADD_U32: {
                const uint32_t n = in.op == RdnaOp::S_LSHL1_ADD_U32 ? 1 : in.op == RdnaOp::S_LSHL2_ADD_U32 ? 2 : in.op == RdnaOp::S_LSHL3_ADD_U32 ? 3 : 4;
                const uint32_t out = op(Op::ShiftRightLogical, tUint, {a, u32(32 - n)});
                const uint32_t r = op(Op::IAddCarry, tPair_, {op(Op::ShiftLeftLogical, tUint, {a, u32(n)}), b});
                d = pairPart(r, 0);
                setScc(op(Op::LogicalOr, tBool, {isTrue(out), isTrue(pairPart(r, 1))}));
                break;
            }
            default: return;
        }
        swrite(in.dst.code, d);
        if (sccFromD) setScc(isTrue(d));
    }

    void vector(const rdna::Instruction& in) {
        const rdna::OpInfo& oi = rdna::info(in);
        if (in.op == RdnaOp::V_NOP) return;
        if (in.op == RdnaOp::V_READFIRSTLANE_B32) {
            swrite(in.dst.code, ld(v_[in.src[0].code - Vgpr0]));  // lane 0: the first active lane, or lane 0
            return;
        }
        const uint32_t on = active();
        if (oi.format == rdna::Format::VOPC) {
            uint32_t r;
            if (in.op == RdnaOp::V_CMP_CLASS_F32 || in.op == RdnaOp::V_CMPX_CLASS_F32) {
                r = floatClass(modifiers(in, 0, vread(in, in.src[0])), vread(in, in.src[1]));
            } else if (rdna::isFloatOp(in.op)) {
                r = fcompare(in.op, fsrc(in, 0), fsrc(in, 1));
            } else {
                r = icompare(conditionOf(in.op), std::string_view(oi.name).ends_with("i32"), vread(in, in.src[0]), vread(in, in.src[1]));
            }
            const uint32_t mask = bit(op(Op::LogicalAnd, tBool, {on, r}));  // inactive lanes: 0
            if (rdna::isCompareX(in.op)) {
                st(s_[ExecLo], mask);
            } else {
                swrite(in.dst.code, mask);
            }
            return;
        }
        const unsigned vd = in.dst.code - Vgpr0;
        auto a = [&] { return vread(in, in.src[0]); };
        auto b = [&] { return vread(in, in.src[1]); };
        auto c = [&] { return vread(in, in.src[2]); };
        auto fa = [&] { return fsrc(in, 0); };
        auto fb = [&] { return fsrc(in, 1); };
        auto fc = [&] { return fsrc(in, 2); };
        auto two = [&](uint32_t opcode) { return op(opcode, tUint, {a(), b()}); };
        auto fma = [&](uint32_t x, uint32_t y, uint32_t z) {
            return fres(in, float64_ ? exactFma(x, y, z) : ext(kGlslFma, tFloat, {x, y, z}));
        };
        auto carryOut = [&](uint32_t carry) {
            if (in.sdst.code != Null) swrite(in.sdst.code, bit(op(Op::LogicalAnd, tBool, {on, isTrue(carry)})));
        };
        uint32_t d = 0;
        switch (in.op) {
            case RdnaOp::V_MOV_B32: d = a(); break;
            case RdnaOp::V_CVT_I32_F32: d = cvtI32(fa()); break;
            case RdnaOp::V_CVT_U32_F32: d = cvtU32(fa()); break;
            case RdnaOp::V_CVT_F32_I32: d = fres(in, op(Op::ConvertSToF, tFloat, {op(Op::Bitcast, tInt, {a()})})); break;
            case RdnaOp::V_CVT_F32_U32: d = fres(in, op(Op::ConvertUToF, tFloat, {a()})); break;
            case RdnaOp::V_CVT_F32_UBYTE0:
            case RdnaOp::V_CVT_F32_UBYTE1:
            case RdnaOp::V_CVT_F32_UBYTE2:
            case RdnaOp::V_CVT_F32_UBYTE3: {
                const uint32_t shift = in.op == RdnaOp::V_CVT_F32_UBYTE0 ? 0 : in.op == RdnaOp::V_CVT_F32_UBYTE1 ? 8 : in.op == RdnaOp::V_CVT_F32_UBYTE2 ? 16 : 24;
                const uint32_t byte = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {a(), u32(shift)}), u32(0xFF)});
                d = fres(in, op(Op::ConvertUToF, tFloat, {byte}));
                break;
            }
            case RdnaOp::V_TRUNC_F32: d = fres(in, ext(kGlslTrunc, tFloat, {fa()})); break;
            case RdnaOp::V_CEIL_F32: d = fres(in, ext(kGlslCeil, tFloat, {fa()})); break;
            case RdnaOp::V_RNDNE_F32: d = fres(in, ext(kGlslRoundEven, tFloat, {fa()})); break;
            case RdnaOp::V_FLOOR_F32: d = fres(in, ext(kGlslFloor, tFloat, {fa()})); break;
            case RdnaOp::V_RCP_F32:
            case RdnaOp::V_RCP_IFLAG_F32: d = fres(in, farith(Op::FDiv, f32(1.0F), fa())); break;
            case RdnaOp::V_RSQ_F32: d = fres(in, ext(kGlslInverseSqrt, tFloat, {fa()})); break;
            case RdnaOp::V_SQRT_F32: d = fres(in, ext(kGlslSqrt, tFloat, {fa()})); break;
            case RdnaOp::V_NOT_B32: d = op(Op::Not, tUint, {a()}); break;
            case RdnaOp::V_BFREV_B32: d = op(Op::BitReverse, tUint, {a()}); break;
            case RdnaOp::V_FFBH_U32: d = leadingZeros(a()); break;
            case RdnaOp::V_FFBL_B32: d = trailingZeros(a()); break;
            case RdnaOp::V_FFBH_I32: {
                const uint32_t x = a();
                d = leadingZeros(op(Op::Select, tUint, {op(Op::SLessThan, tBool, {x, u32(0)}), op(Op::Not, tUint, {x}), x}));
                break;
            }
            case RdnaOp::V_CNDMASK_B32:
                d = op(Op::Select, tUint, {lowBit(sread(in, in.src[2])), modifiers(in, 1, b()), modifiers(in, 0, a())});
                break;
            case RdnaOp::V_ADD_F32: d = fres(in, farith(Op::FAdd, fa(), fb())); break;
            case RdnaOp::V_SUB_F32: d = fres(in, farith(Op::FSub, fa(), fb())); break;
            case RdnaOp::V_SUBREV_F32: d = fres(in, farith(Op::FSub, fb(), fa())); break;
            case RdnaOp::V_MUL_F32: d = fres(in, farith(Op::FMul, fa(), fb())); break;
            case RdnaOp::V_MIN_F32: d = fres(in, fmin(fa(), fb())); break;
            case RdnaOp::V_MAX_F32: d = fres(in, fmax(fa(), fb())); break;
            case RdnaOp::V_MUL_I32_I24: d = op(Op::IMul, tUint, {sext(a(), 24), sext(b(), 24)}); break;
            case RdnaOp::V_MUL_HI_I32_I24: d = mulHi(sext(a(), 24), sext(b(), 24), true); break;
            case RdnaOp::V_MUL_U32_U24:
                d = op(Op::IMul, tUint, {op(Op::BitwiseAnd, tUint, {a(), u32(0xFFFFFF)}), op(Op::BitwiseAnd, tUint, {b(), u32(0xFFFFFF)})});
                break;
            case RdnaOp::V_MUL_HI_U32_U24:
                d = mulHi(op(Op::BitwiseAnd, tUint, {a(), u32(0xFFFFFF)}), op(Op::BitwiseAnd, tUint, {b(), u32(0xFFFFFF)}), false);
                break;
            case RdnaOp::V_MIN_I32: d = smin(a(), b()); break;
            case RdnaOp::V_MAX_I32: d = smax(a(), b()); break;
            case RdnaOp::V_MIN_U32: d = umin(a(), b()); break;
            case RdnaOp::V_MAX_U32: d = umax(a(), b()); break;
            case RdnaOp::V_LSHRREV_B32: d = op(Op::ShiftRightLogical, tUint, {b(), shiftAmount(a())}); break;
            case RdnaOp::V_ASHRREV_I32: d = op(Op::ShiftRightArithmetic, tUint, {b(), shiftAmount(a())}); break;
            case RdnaOp::V_LSHLREV_B32: d = op(Op::ShiftLeftLogical, tUint, {b(), shiftAmount(a())}); break;
            case RdnaOp::V_AND_B32: d = two(Op::BitwiseAnd); break;
            case RdnaOp::V_OR_B32: d = two(Op::BitwiseOr); break;
            case RdnaOp::V_XOR_B32: d = two(Op::BitwiseXor); break;
            case RdnaOp::V_XNOR_B32: d = op(Op::Not, tUint, {two(Op::BitwiseXor)}); break;
            case RdnaOp::V_FMAC_F32: {
                uint32_t acc = ld(v_[vd]);
                if (p_.flushInputs()) acc = flushBits(acc);
                d = fma(fa(), fb(), asFloat(acc));
                break;
            }
            case RdnaOp::V_FMAMK_F32: d = fma(fa(), f32(std::bit_cast<float>(in.literal)), fc()); break;
            case RdnaOp::V_FMAAK_F32: d = fma(fa(), fb(), f32(std::bit_cast<float>(in.literal))); break;
            case RdnaOp::V_ADD_NC_U32: d = two(Op::IAdd); break;
            case RdnaOp::V_SUB_NC_U32: d = two(Op::ISub); break;
            case RdnaOp::V_SUBREV_NC_U32: d = op(Op::ISub, tUint, {b(), a()}); break;
            case RdnaOp::V_ADD_CO_U32: {
                const uint32_t r = op(Op::IAddCarry, tPair_, {a(), b()});
                d = pairPart(r, 0);
                carryOut(pairPart(r, 1));
                break;
            }
            case RdnaOp::V_SUB_CO_U32:
            case RdnaOp::V_SUBREV_CO_U32: {
                const bool rev = in.op == RdnaOp::V_SUBREV_CO_U32;
                const uint32_t r = op(Op::ISubBorrow, tPair_, {rev ? b() : a(), rev ? a() : b()});
                d = pairPart(r, 0);
                carryOut(pairPart(r, 1));
                break;
            }
            case RdnaOp::V_ADD_CO_CI_U32: {
                const uint32_t cin = bit(lowBit(sread(in, in.src[2])));
                const uint32_t r1 = op(Op::IAddCarry, tPair_, {a(), b()});
                const uint32_t r2 = op(Op::IAddCarry, tPair_, {pairPart(r1, 0), cin});
                d = pairPart(r2, 0);
                carryOut(op(Op::BitwiseOr, tUint, {pairPart(r1, 1), pairPart(r2, 1)}));
                break;
            }
            case RdnaOp::V_SUB_CO_CI_U32:
            case RdnaOp::V_SUBREV_CO_CI_U32: {
                const bool rev = in.op == RdnaOp::V_SUBREV_CO_CI_U32;
                const uint32_t cin = bit(lowBit(sread(in, in.src[2])));
                const uint32_t r1 = op(Op::ISubBorrow, tPair_, {rev ? b() : a(), rev ? a() : b()});
                const uint32_t r2 = op(Op::ISubBorrow, tPair_, {pairPart(r1, 0), cin});
                d = pairPart(r2, 0);
                carryOut(op(Op::BitwiseOr, tUint, {pairPart(r1, 1), pairPart(r2, 1)}));
                break;
            }
            case RdnaOp::V_MAD_U64_U32:
            case RdnaOp::V_MAD_I64_I32: {
                const bool sign = in.op == RdnaOp::V_MAD_I64_I32;
                const uint32_t prod = op(sign ? Op::SMulExtended : Op::UMulExtended, tPair_, {a(), b()});
                uint32_t addLo, addHi;
                const rdna::Operand& s2 = in.src[2];
                if (s2.isVgpr()) {
                    addLo = ld(v_[s2.code - Vgpr0]);
                    addHi = ld(v_[s2.code - Vgpr0 + 1]);
                } else if (s2.code < 128) {
                    addLo = sread(in, s2);
                    addHi = s2.code == Null ? u32(0) : ld(s_[s2.code + 1]);
                } else {
                    const uint32_t value = inlineConstant(s2.code, in.literal);
                    addLo = u32(value);
                    addHi = u32(s2.code >= 128 && s2.code <= 208 && static_cast<int32_t>(value) < 0 ? 0xFFFFFFFFU : 0);
                }
                const uint32_t lo = op(Op::IAddCarry, tPair_, {pairPart(prod, 0), addLo});
                const uint32_t hi1 = op(Op::IAddCarry, tPair_, {pairPart(prod, 1), addHi});
                const uint32_t hi2 = op(Op::IAddCarry, tPair_, {pairPart(hi1, 0), pairPart(lo, 1)});
                vwrite(vd, pairPart(lo, 0), on);
                vwrite(vd + 1, pairPart(hi2, 0), on);
                carryOut(op(Op::BitwiseOr, tUint, {pairPart(hi1, 1), pairPart(hi2, 1)}));
                return;
            }
            case RdnaOp::V_MUL_LO_U32: d = two(Op::IMul); break;
            case RdnaOp::V_MUL_HI_U32: d = mulHi(a(), b(), false); break;
            case RdnaOp::V_MUL_HI_I32: d = mulHi(a(), b(), true); break;
            case RdnaOp::V_BCNT_U32_B32: d = op(Op::IAdd, tUint, {op(Op::BitCount, tUint, {a()}), b()}); break;
            case RdnaOp::V_FMA_F32: d = fma(fa(), fb(), fc()); break;
            case RdnaOp::V_MAD_U32_U24:
                d = op(Op::IAdd, tUint, {op(Op::IMul, tUint, {op(Op::BitwiseAnd, tUint, {a(), u32(0xFFFFFF)}),
                                                              op(Op::BitwiseAnd, tUint, {b(), u32(0xFFFFFF)})}), c()});
                break;
            case RdnaOp::V_MAD_I32_I24: d = op(Op::IAdd, tUint, {op(Op::IMul, tUint, {sext(a(), 24), sext(b(), 24)}), c()}); break;
            case RdnaOp::V_BFE_U32: d = bfe(a(), b(), shiftAmount(c()), false); break;
            case RdnaOp::V_BFE_I32: d = bfe(a(), b(), shiftAmount(c()), true); break;
            case RdnaOp::V_BFI_B32: {
                const uint32_t m = a();
                d = op(Op::BitwiseOr, tUint, {op(Op::BitwiseAnd, tUint, {m, b()}), op(Op::BitwiseAnd, tUint, {op(Op::Not, tUint, {m}), c()})});
                break;
            }
            case RdnaOp::V_ALIGNBIT_B32: {
                const uint32_t sh = shiftAmount(c()), hi = a(), lo = b();
                const uint32_t mixed = op(Op::BitwiseOr, tUint, {op(Op::ShiftRightLogical, tUint, {lo, sh}),
                                                                 op(Op::ShiftLeftLogical, tUint, {hi, op(Op::ISub, tUint, {u32(32), sh})})});
                d = op(Op::Select, tUint, {op(Op::IEqual, tBool, {sh, u32(0)}), lo, mixed});
                break;
            }
            case RdnaOp::V_MIN3_F32: d = fres(in, fmin(fmin(fa(), fb()), fc())); break;
            case RdnaOp::V_MAX3_F32: d = fres(in, fmax(fmax(fa(), fb()), fc())); break;
            case RdnaOp::V_MED3_F32: {
                const uint32_t x = fa(), y = fb(), z = fc();
                d = fres(in, fmax(fmin(x, y), fmin(fmax(x, y), z)));
                break;
            }
            case RdnaOp::V_MIN3_I32: d = smin(smin(a(), b()), c()); break;
            case RdnaOp::V_MAX3_I32: d = smax(smax(a(), b()), c()); break;
            case RdnaOp::V_MED3_I32: { const uint32_t x = a(), y = b(); d = smax(smin(x, y), smin(smax(x, y), c())); break; }
            case RdnaOp::V_MIN3_U32: d = umin(umin(a(), b()), c()); break;
            case RdnaOp::V_MAX3_U32: d = umax(umax(a(), b()), c()); break;
            case RdnaOp::V_MED3_U32: { const uint32_t x = a(), y = b(); d = umax(umin(x, y), umin(umax(x, y), c())); break; }
            case RdnaOp::V_LSHL_ADD_U32: d = op(Op::IAdd, tUint, {op(Op::ShiftLeftLogical, tUint, {a(), shiftAmount(b())}), c()}); break;
            case RdnaOp::V_ADD_LSHL_U32: d = op(Op::ShiftLeftLogical, tUint, {op(Op::IAdd, tUint, {a(), b()}), shiftAmount(c())}); break;
            case RdnaOp::V_ADD3_U32: d = op(Op::IAdd, tUint, {op(Op::IAdd, tUint, {a(), b()}), c()}); break;
            case RdnaOp::V_LSHL_OR_B32: d = op(Op::BitwiseOr, tUint, {op(Op::ShiftLeftLogical, tUint, {a(), shiftAmount(b())}), c()}); break;
            case RdnaOp::V_AND_OR_B32: d = op(Op::BitwiseOr, tUint, {two(Op::BitwiseAnd), c()}); break;
            case RdnaOp::V_OR3_B32: d = op(Op::BitwiseOr, tUint, {two(Op::BitwiseOr), c()}); break;
            case RdnaOp::V_XOR3_B32: d = op(Op::BitwiseXor, tUint, {two(Op::BitwiseXor), c()}); break;
            default: return;
        }
        vwrite(vd, d, on);
    }
};

}  // namespace

std::vector<uint32_t> translateRdnaToSpirv(const RdnaProgram& p, bool float64Fma) { return RdnaTranslator(p, float64Fma).run(); }

}  // namespace ps5v::gpu
