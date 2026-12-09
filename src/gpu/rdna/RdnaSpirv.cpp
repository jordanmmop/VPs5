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
    RdnaTranslator(const RdnaProgram& p, bool float64Fma, const std::array<uint32_t, 3>* group = nullptr)
        : p_(p), float64_(float64Fma) {
        vertex_ = p.vertex;
        pixelExport_ = p.pixelExport;
        quad_ = p.pixelExport && p.quadExchange;
        if (vertex_) {
            pcBase_ = 16;
            pushWords = 28;  // + index buffer (v0.13): 24 = index size (0: none, 2, 4), 25 = offset, 26 = width
        }
        if (group) {  // compute shader (v0.11)
            compute_ = true;
            group_ = *group;
            const uint32_t threads = group_[0] * group_[1] * group_[2];
            wave_ = threads <= 32;
            existing_ = threads >= 32 ? 0xFFFFFFFFU : (1U << threads) - 1;
            phases_ = !wave_ && p.barrier;
            ldsWords_ = p.ldsBytes / 4;
        }
    }

    std::vector<uint32_t> run() {
        if (compute_) {
            declareCommon();
            // StorageImageArrayDynamicIndexing: the buffer slot comes from the descriptor (an SGPR).
            m_.header.insert(m_.header.begin() + 2, {(2U << 16) | Op::Capability, 31U});
            declareCompute();
        } else if (vertex_ || pixelExport_) {
            declareCommon();
            if (vertex_) m_.header.insert(m_.header.begin() + 2, {(2U << 16) | Op::Capability, 31U});
            if (quad_) {  // v0.17: GroupNonUniform, GroupNonUniformQuad (SPIR-V 1.3)
                m_.header.insert(m_.header.begin() + 2, {(2U << 16) | Op::Capability, 61U, (2U << 16) | Op::Capability, 68U});
                m_.version = 0x00010300U;
            }
            declareGraphics();
        } else {
            declare();
        }
        lane_ = u32(0);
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
        if (dppSrc0_ && &o == &in.src[0]) return dppSrc0_;  // DPP: source 0 from another lane
        return o.isVgpr() ? ld(v_[o.code - Vgpr0]) : sread(in, o);
    }
    void swrite(uint16_t code, uint32_t value) {
        if (code < 128 && code != Null) st(s_[code], value);
    }
    uint32_t active() {
        const uint32_t a = wave_ ? laneBitOf(ld(s_[ExecLo]), lane_)
                                 : op(Op::INotEqual, tBool, {op(Op::BitwiseAnd, tUint, {ld(s_[ExecLo]), u32(1)}), u32(0)});
        return dppOn_ ? op(Op::LogicalAnd, tBool, {a, dppOn_}) : a;
    }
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
        const uint32_t vd = in.dst.code - Vgpr0;
        const uint32_t x = ld(v_[in.src[0].code - Vgpr0]), y = ld(v_[in.src[1].code - Vgpr0]);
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

    // image_sample* (v0.15): Vulkan's sampler (VkSampler of the slot's state, set 0 binding 4 + slot). v0.16: the
    // texture's levels (an image of several levels when the slot has them), the LOD of image_sample computed by
    // Vulkan from the quad (ImplicitLod: its helper invocations), image_sample_b adds its first address as the Bias
    // operand (Vulkan keeps it in +-maxSamplerLodBias), image_sample_l gives its third one (Lod), image_sample_lz
    // 0 (v0.17: image_sample_d its four derivatives, Grad); the sampler keeps the LOD in [0, the slot's last level].
    // The descriptor and the sampler are those of fixed
    // slots (buildRdnaProgram); no texture (size 0): 0, as the reference.
    void imageSample(const rdna::Instruction& in) {
        const unsigned k = in.resource / 8, j = in.sampler / 8;
        const uint32_t vd = in.dst.code - Vgpr0;
        const bool bias = in.op == RdnaOp::IMAGE_SAMPLE_B, grad = in.op == RdnaOp::IMAGE_SAMPLE_D;
        const unsigned first = bias ? 1 : grad ? 4 : 0;
        const uint32_t coord = op(Op::CompositeConstruct, tV2Float_,
                                  {asFloat(ld(v_[in.src[first].code - Vgpr0])), asFloat(ld(v_[in.src[first + 1].code - Vgpr0]))});
        const uint32_t sampled = op(Op::SampledImage, tSampledImage_, {op(Op::Load, tImage, {vTex[k]}), op(Op::Load, tSampler_, {vSamplers_[j]})});
        const uint32_t texel = m_.id();
        if (in.op == RdnaOp::IMAGE_SAMPLE) {
            Module::emit(m_.code, Op::ImageSampleImplicitLod, {tV4Float, texel, sampled, coord});
        } else if (bias) {
            const uint32_t b = asFloat(ld(v_[in.src[0].code - Vgpr0]));
            Module::emit(m_.code, Op::ImageSampleImplicitLod, {tV4Float, texel, sampled, coord, 0x1 /* Bias */, b});
        } else if (grad) {  // v0.17: image_sample_d, the derivatives given (Grad: dx = (ds/dx, dt/dx), dy = (ds/dy, dt/dy))
            auto a = [&](unsigned n) { return asFloat(ld(v_[in.src[n].code - Vgpr0])); };
            const uint32_t dx = op(Op::CompositeConstruct, tV2Float_, {a(0), a(1)});
            const uint32_t dy = op(Op::CompositeConstruct, tV2Float_, {a(2), a(3)});
            Module::emit(m_.code, Op::ImageSampleExplicitLod, {tV4Float, texel, sampled, coord, 0x4 /* Grad */, dx, dy});
        } else {
            const uint32_t lod = in.op == RdnaOp::IMAGE_SAMPLE_L ? asFloat(ld(v_[in.src[2].code - Vgpr0])) : f32(0.0F);
            Module::emit(m_.code, Op::ImageSampleExplicitLod, {tV4Float, texel, sampled, coord, 0x2 /* Lod */, lod});
        }
        const uint32_t present = op(Op::LogicalAnd, tBool, {op(Op::INotEqual, tBool, {pushConstant(8 + 2 * k), u32(0)}),
                                                            op(Op::INotEqual, tBool, {pushConstant(9 + 2 * k), u32(0)})});
        const uint32_t on = active();
        unsigned out = 0;
        for (uint32_t c = 0; c < 4; ++c) {
            if (!((in.dmask >> c) & 1)) continue;
            const uint32_t v = op(Op::Select, tFloat, {present, op(Op::CompositeExtract, tFloat, {texel, c}), f32(0.0F)});
            vwrite(vd + out++, asUint(v), on);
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
        // Basic blocks: starts at 0, at branch targets, after branches and s_endpgm (and after s_barrier in the
        // phases of the lane model: the dispatch loop stops there).
        std::set<std::size_t> starts = {0};
        for (std::size_t i = 0; i < p_.code.size(); ++i) {
            const rdna::Instruction& in = p_.code[i];
            if (rdna::isBranch(in.op)) starts.insert(p_.indexOf(static_cast<uint32_t>(rdna::branchTarget(in))));
            if (rdna::isBranch(in.op) || in.op == RdnaOp::S_ENDPGM || in.op == RdnaOp::S_CODE_END) starts.insert(i + 1);
            if (phases_ && in.op == RdnaOp::S_BARRIER) starts.insert(i + 1);
        }
        starts.erase(p_.code.size());
        blocks_.assign(starts.begin(), starts.end());
        if (compute_) {
            computeBody();
            return;
        }
        if (vertex_) {
            vertexBody();
            return;
        }
        if (pixelExport_) {
            pixelExportBody();
            return;
        }

        beginMain();
        declareLocals();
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
        dispatchLoop();
        uint32_t colour;
        if (p_.packedOutput) {
            colour = ld(v_[0]);
        } else {
            colour = packClamped({ld(v_[0]), ld(v_[1]), ld(v_[2]), ld(v_[3])});
        }
        endMain(colour);
    }

    void declareLocals() {
        for (auto& s : s_) s = local();
        v_.resize(p_.vgprs);
        for (auto& v : v_) v = local();
        scc_ = local();
        pc_ = local();
        steps_ = local();
        if (compute_) {
            for (uint32_t* var : {&stop_, &done_, &phase_, &xchBuf_, &tmp_, &ldsI_}) *var = local();
        }
    }
    uint32_t blockOf(std::size_t index) const {
        if (index >= p_.code.size()) return static_cast<uint32_t>(blocks_.size());
        return static_cast<uint32_t>(std::lower_bound(blocks_.begin(), blocks_.end(), index) - blocks_.begin());
    }

    // The program's basic blocks, cases of an OpSwitch in a loop, until the end (or out of budget, or at an
    // s_barrier in the phases of the lane model).
    void dispatchLoop() {
        const std::vector<std::size_t>& blocks = blocks_;
        const uint32_t end = static_cast<uint32_t>(blocks.size());  // block number of "finished"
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
                if (in.op == RdnaOp::S_BARRIER) {  // last of its block in the phases (lane model)
                    if (phases_) {
                        st(stop_, u32(1));
                    } else if (wave_) {
                        barrier();
                    }
                    continue;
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
        uint32_t more = op(Op::LogicalAnd, tBool, {op(Op::ULessThan, tBool, {ld(pc_), u32(end)}),
                                                  op(Op::ULessThan, tBool, {steps, u32(kRdnaMaxWaveSteps)})});
        if (phases_) more = op(Op::LogicalAnd, tBool, {more, op(Op::IEqual, tBool, {ld(stop_), u32(0)})});
        Module::emit(m_.code, Op::BranchConditional, {more, header, merge});
        label(merge);
    }
    // --- compute shaders (v0.11) -----------------------------------------------------------
    // Lane model (groups of more than 32 threads, no cross-lane operation): one invocation = a wave of one
    // lane, as for the pixels; s_barrier splits the execution into phases, separated by a barrier of the
    // whole workgroup in uniform control flow. Wave model (a group of at most 32 threads = one wave): lane =
    // LocalInvocationIndex; lane masks (compares, carries) and cross-lane reads go through the workgroup's
    // shared memory, one barrier per exchange; the control flow then only depends on scalar registers,
    // the same in every lane, so these barriers are in uniform control flow. Every memory instruction is
    // followed by a barrier, as the lanes of a wave execute it together.
    bool compute_ = false, wave_ = false, phases_ = false;
    std::array<uint32_t, 3> group_{1, 1, 1};
    uint32_t existing_ = 1;      // lanes of the wave (wave model)
    uint32_t ldsWords_ = 0;
    uint32_t lane_ = 0;          // id: this lane's index (constant 0 in the lane model)
    uint32_t dppSrc0_ = 0, dppOn_ = 0;  // DPP of the current instruction: source 0 and lane enabled
    uint32_t tV3Uint_ = 0, tV4Uint_ = 0, tUImage_ = 0, tPtrUImage_ = 0, tPtrImgUint_ = 0, tPtrWgUint_ = 0;
    uint32_t vIndices_ = 0;  // vertex shader: the index buffer (set 1, binding 1; v0.13)
    uint32_t vBufs_ = 0, vGroupId_ = 0, vLocalId_ = 0, vLocalIndex_ = 0, lds_ = 0, xch_ = 0, flags_ = 0;
    uint32_t stop_ = 0, done_ = 0, phase_ = 0, xchBuf_ = 0, tmp_ = 0, ldsI_ = 0;
    std::vector<std::size_t> blocks_;

    uint32_t boolTrue() { return op(Op::IEqual, tBool, {u32(0), u32(0)}); }
    uint32_t laneBitOf(uint32_t mask, uint32_t lane) {
        return isTrue(op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {mask, lane}), u32(1)}));
    }
    // Bit of this lane in a lane mask.
    uint32_t laneBit(uint32_t mask) { return wave_ ? laneBitOf(mask, lane_) : lowBit(mask); }
    template <typename F>
    void ifThen(uint32_t cond, F&& f) {
        const uint32_t then = m_.id(), merge = m_.id();
        Module::emit(m_.code, Op::SelectionMerge, {merge, 0});
        Module::emit(m_.code, Op::BranchConditional, {cond, then, merge});
        label(then);
        f();
        branch(merge);
        label(merge);
    }
    // Barrier of the workgroup: execution, shared memory and images.
    void barrier() { Module::emit(m_.code, Op::ControlBarrier, {u32(2), u32(2), u32(0x908)}); }
    uint32_t xchPtr(uint32_t index) { return op(Op::AccessChain, tPtrWgUint_, {xch_, index}); }
    // Every lane publishes a value (wave model); returns the base of the slots to read. Two areas used in
    // turn: one barrier per exchange is enough.
    uint32_t publish(uint32_t value) {
        const uint32_t base = ld(xchBuf_);
        st(xchPtr(op(Op::IAdd, tUint, {base, lane_})), value);
        barrier();
        st(xchBuf_, op(Op::BitwiseXor, tUint, {base, u32(32)}));
        return base;
    }
    uint32_t laneValue(uint32_t base, uint32_t lane) {
        return ld(xchPtr(op(Op::IAdd, tUint, {base, op(Op::BitwiseAnd, tUint, {lane, u32(31)})})));
    }
    // Lane mask of a condition: bit of this lane (lane model), or of every lane (wave model).
    uint32_t laneMask(uint32_t b) {
        if (!wave_) return bit(b);
        const uint32_t base = publish(bit(b));
        uint32_t mask = u32(0);
        for (uint32_t k = 0; k < 32; ++k) {
            mask = op(Op::BitwiseOr, tUint, {mask, op(Op::ShiftLeftLogical, tUint, {ld(xchPtr(op(Op::IAdd, tUint, {base, u32(k)}))), u32(k)})});
        }
        return op(Op::BitwiseAnd, tUint, {mask, u32(existing_)});
    }
    // DPP16 source lane of this lane, and whether it is inside the row.
    std::pair<uint32_t, uint32_t> dppLane(uint16_t c) {
        const uint32_t l = lane_, i = op(Op::BitwiseAnd, tUint, {l, u32(15)}), row = op(Op::BitwiseAnd, tUint, {l, u32(16)});
        const uint32_t n = u32(c & 0xFU);
        if (c <= 0xFF) {
            const uint32_t sh = op(Op::IMul, tUint, {op(Op::BitwiseAnd, tUint, {l, u32(3)}), u32(2)});
            const uint32_t sel = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {u32(c), sh}), u32(3)});
            return {op(Op::IAdd, tUint, {op(Op::BitwiseAnd, tUint, {l, u32(~3U)}), sel}), boolTrue()};
        }
        if (c <= 0x10F) {  // row_shl: lane + n
            const uint32_t in = op(Op::ULessThanEqual, tBool, {i, u32(15 - (c & 0xFU))});
            return {op(Op::Select, tUint, {in, op(Op::IAdd, tUint, {l, n}), l}), in};
        }
        if (c <= 0x11F) {  // row_shr: lane - n
            const uint32_t in = op(Op::UGreaterThanEqual, tBool, {i, n});
            return {op(Op::Select, tUint, {in, op(Op::ISub, tUint, {l, n}), l}), in};
        }
        if (c <= 0x12F) {
            const uint32_t r = op(Op::BitwiseAnd, tUint, {op(Op::ISub, tUint, {op(Op::IAdd, tUint, {i, u32(16)}), n}), u32(15)});
            return {op(Op::IAdd, tUint, {row, r}), boolTrue()};
        }
        if (c == 0x140) return {op(Op::IAdd, tUint, {row, op(Op::ISub, tUint, {u32(15), i})}), boolTrue()};
        if (c == 0x141) {
            const uint32_t h = op(Op::ISub, tUint, {u32(7), op(Op::BitwiseAnd, tUint, {l, u32(7)})});
            return {op(Op::IAdd, tUint, {op(Op::BitwiseAnd, tUint, {l, u32(~7U)}), h}), boolTrue()};
        }
        if (c <= 0x15F) return {op(Op::IAdd, tUint, {row, n}), boolTrue()};
        return {op(Op::IAdd, tUint, {row, op(Op::BitwiseXor, tUint, {i, n})}), boolTrue()};
    }

    // v0.17 (pixel shaders with quad exchanges): the value of quad lane k (OpGroupNonUniformQuadBroadcast; every
    // invocation of the quad executes it, the program having no branch), then the value of the lane chosen by the
    // 2-bit fields of `perm` (the field of this lane's place), and whether that lane is in EXEC.
    uint32_t quadLane(uint32_t value, uint32_t k) {
        return op(Op::GroupNonUniformQuadBroadcast, tUint, {u32(3) /* Subgroup */, value, u32(k)});
    }
    std::pair<uint32_t, uint32_t> quadPick(uint32_t value, uint32_t perm) {
        const uint32_t sel = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {u32(perm & 0xFFU), op(Op::IMul, tUint, {quadIndex_, u32(2)})}), u32(3)});
        const uint32_t exec = op(Op::BitwiseAnd, tUint, {ld(s_[ExecLo]), u32(1)});
        std::array<uint32_t, 4> v{}, e{};
        for (uint32_t k = 0; k < 4; ++k) {
            v[k] = quadLane(value, k);
            e[k] = quadLane(exec, k);
        }
        uint32_t pv = v[3], pe = e[3];
        for (uint32_t k = 3; k-- > 0;) {
            const uint32_t is = op(Op::IEqual, tBool, {sel, u32(k)});
            pv = op(Op::Select, tUint, {is, v[k], pv});
            pe = op(Op::Select, tUint, {is, e[k], pe});
        }
        return {pv, isTrue(pe)};
    }

    void declareCompute() {
        std::vector<uint32_t>& g = m_.globals;
        declareBuffers(0, false);
        const uint32_t tPtrInV3 = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrInV3, kInput, tV3Uint_});
        vGroupId_ = variable(tPtrInV3, kInput);
        Module::emit(m_.decorations, Op::Decorate, {vGroupId_, kDecBuiltIn, kBuiltInWorkgroupId});
        vLocalId_ = variable(tPtrInV3, kInput);
        Module::emit(m_.decorations, Op::Decorate, {vLocalId_, kDecBuiltIn, kBuiltInLocalInvocationId});
        vLocalIndex_ = variable(tPtrInUint, kInput);
        Module::emit(m_.decorations, Op::Decorate, {vLocalIndex_, kDecBuiltIn, kBuiltInLocalInvocationIndex});
        auto shared = [&](uint32_t words) {
            const uint32_t n = u32(words);
            const uint32_t t = m_.id();
            Module::emit(g, Op::TypeArray, {t, tUint, n});
            const uint32_t pt = m_.id();
            Module::emit(g, Op::TypePointer, {pt, kWorkgroup, t});
            return variable(pt, kWorkgroup);
        };
        if (ldsWords_) lds_ = shared(ldsWords_);
        if (wave_) xch_ = shared(64);
        if (phases_) flags_ = shared(3);
    }

    void beginCompute() {
        const uint32_t main = m_.id();
        std::vector<uint32_t> w = {5 /* GLCompute */, main, 0x6E69616DU /* "main" */, 0, vGroupId_, vLocalId_, vLocalIndex_};
        m_.header.push_back((static_cast<uint32_t>(w.size() + 1) << 16) | Op::EntryPoint);
        m_.header.insert(m_.header.end(), w.begin(), w.end());
        Module::emit(m_.header, Op::ExecutionMode, {main, 17 /* LocalSize */, group_[0], group_[1], group_[2]});
        Module::emit(m_.code, Op::Function, {tVoid, main, 0, tFn});
        Module::emit(m_.code, Op::Label, {m_.id()});
    }

    void computeBody() {
        beginCompute();
        declareLocals();
        const uint32_t localIndex = op(Op::Load, tUint, {vLocalIndex_});
        const uint32_t localId = op(Op::Load, tV3Uint_, {vLocalId_});
        const uint32_t groupId = op(Op::Load, tV3Uint_, {vGroupId_});
        lane_ = wave_ ? localIndex : u32(0);
        for (unsigned c = 0; c < 128; ++c) st(s_[c], u32(0));
        for (unsigned k = 0; k < kRdnaBufferSlots; ++k) {
            st(s_[4 * k], u32(k));
            st(s_[4 * k + 2], pushConstant(4 + k));
        }
        for (uint32_t d = 0; d < 3; ++d) st(s_[16 + d], op(Op::CompositeExtract, tUint, {groupId, d}));
        st(s_[ExecLo], u32(wave_ ? existing_ : 1U));
        for (auto& v : v_) st(v, u32(0));
        for (uint32_t d = 0; d < 3; ++d) st(v_[d], op(Op::CompositeExtract, tUint, {localId, d}));
        for (uint32_t var : {scc_, pc_, steps_, stop_, done_, phase_, xchBuf_, tmp_}) st(var, u32(0));
        // Shared memory: the LDS zeroed (as in the interpreter), the exchange area, the phase flags.
        const uint32_t threads = group_[0] * group_[1] * group_[2];
        if (ldsWords_) {
            st(ldsI_, localIndex);
            const uint32_t header = m_.id(), work = m_.id(), cont = m_.id(), merge = m_.id();
            branch(header);
            label(header);
            const uint32_t i = ld(ldsI_);
            const uint32_t more = op(Op::ULessThan, tBool, {i, u32(ldsWords_)});
            Module::emit(m_.code, Op::LoopMerge, {merge, cont, 0});
            Module::emit(m_.code, Op::BranchConditional, {more, work, merge});
            label(work);
            st(op(Op::AccessChain, tPtrWgUint_, {lds_, i}), u32(0));
            branch(cont);
            label(cont);
            st(ldsI_, op(Op::IAdd, tUint, {i, u32(threads)}));
            branch(header);
            label(merge);
        }
        if (wave_ || phases_) {
            ifThen(op(Op::IEqual, tBool, {localIndex, u32(0)}), [&] {
                if (wave_) {
                    for (uint32_t k = 0; k < 64; ++k) st(xchPtr(u32(k)), u32(0));
                }
                if (phases_) st(op(Op::AccessChain, tPtrWgUint_, {flags_, u32(0)}), u32(0));
            });
        }
        if (ldsWords_ || wave_ || phases_) barrier();
        if (!phases_) {
            dispatchLoop();
        } else {
            // Phases: each invocation runs up to its next s_barrier (or its end); then the barrier of the
            // group, executed by every invocation; again while one of them has not ended (flags in turn).
            const uint32_t end = static_cast<uint32_t>(blocks_.size());
            const uint32_t header = m_.id(), loopBody = m_.id(), cont = m_.id(), merge = m_.id();
            branch(header);
            label(header);
            Module::emit(m_.code, Op::LoopMerge, {merge, cont, 0});
            branch(loopBody);
            label(loopBody);
            ifThen(op(Op::IEqual, tBool, {ld(done_), u32(0)}), [&] {
                st(stop_, u32(0));
                dispatchLoop();
                const uint32_t ended = op(Op::LogicalOr, tBool, {op(Op::UGreaterThanEqual, tBool, {ld(pc_), u32(end)}),
                                                                op(Op::UGreaterThanEqual, tBool, {ld(steps_), u32(kRdnaMaxWaveSteps)})});
                st(done_, bit(ended));
            });
            const uint32_t phase = ld(phase_);
            const uint32_t cur = op(Op::UMod, tUint, {phase, u32(3)});
            const uint32_t nxt = op(Op::UMod, tUint, {op(Op::IAdd, tUint, {phase, u32(1)}), u32(3)});
            ifThen(op(Op::IEqual, tBool, {ld(done_), u32(0)}), [&] {
                op(Op::AtomicOr, tUint, {op(Op::AccessChain, tPtrWgUint_, {flags_, cur}), u32(2), u32(0), u32(1)});
            });
            ifThen(op(Op::IEqual, tBool, {localIndex, u32(0)}), [&] { st(op(Op::AccessChain, tPtrWgUint_, {flags_, nxt}), u32(0)); });
            barrier();
            const uint32_t again = isTrue(ld(op(Op::AccessChain, tPtrWgUint_, {flags_, cur})));
            st(phase_, op(Op::IAdd, tUint, {phase, u32(1)}));
            branch(cont);
            label(cont);
            Module::emit(m_.code, Op::BranchConditional, {again, header, merge});
            label(merge);
        }
        Module::emit(m_.code, Op::Return, {});
        Module::emit(m_.code, Op::FunctionEnd, {});
    }

    // --- graphics pipeline (v0.12) ---------------------------------------------------------
    // Vertex shader: each invocation evaluates the RDNA 2 vertex shader for the three vertices of its
    // triangle (non-indexed triangle list: vertices 3t, 3t + 1, 3t + 2), outputs its own position, the
    // parameters of the three vertices (flat, exact bits) and the barycentric coordinates of its corner
    // ((1, 0, 0), (0, 1, 0) or (0, 0, 1), interpolated with and without perspective by the rasterizer).
    // Pixel shader: i, j = the interpolated coordinates of the 2nd and 3rd vertices; v_interp_* computes
    // P0 + P10 i + P20 j from the flat parameters, as the interpreter does.
    bool vertex_ = false, pixelExport_ = false;
    // v0.17: a pixel shader with quad exchanges: the helper invocations start outside EXEC, the other lanes of the
    // quad are read with OpGroupNonUniformQuadBroadcast (quadIndex_: this lane's place, 0 TL, 1 TR, 2 BL, 3 BR).
    bool quad_ = false;
    uint32_t vHelper_ = 0, quadIndex_ = 0;
    uint32_t pcBase_ = 0;  // first push constant of the buffers (16 in a vertex shader)
    uint32_t tV3Float_ = 0, vVertexIndex_ = 0, vPosition_ = 0, vBary_ = 0, vBaryLinear_ = 0;
    std::vector<std::array<uint32_t, 3>> vParams_;           // [parameter][vertex]: uvec4
    std::array<std::array<uint32_t, 4>, 3> expPos_{};        // vertex shader: exports of the 3 evaluations
    std::array<std::vector<std::array<uint32_t, 4>>, 3> expParams_;
    unsigned copy_ = 0;
    // Pixel shader (v0.14): one output per exported target (location k = mrtk), FragDepth for mrtz.
    std::array<std::array<uint32_t, 4>, kRdnaMaxTargets> colours_{};
    std::array<uint32_t, kRdnaMaxTargets> vOuts_{};
    // image_sample* (v0.15): a sampler per slot, set 0 bindings 4 to 7.
    std::array<uint32_t, kTextureSlots> vSamplers_{};
    uint32_t tSampler_ = 0, tSampledImage_ = 0, tV2Float_ = 0;
    uint32_t exported_ = 0, depth_ = 0, vFragDepth_ = 0;

    void declareBuffers(uint32_t set, bool readOnly) {
        std::vector<uint32_t>& g = m_.globals;
        tV3Uint_ = m_.id();
        Module::emit(g, Op::TypeVector, {tV3Uint_, tUint, 3});
        tV4Uint_ = m_.id();
        Module::emit(g, Op::TypeVector, {tV4Uint_, tUint, 4});
        tUImage_ = m_.id();
        Module::emit(g, Op::TypeImage, {tUImage_, tUint, 1 /* 2D */, 0, 0, 0, 2 /* storage */, 33 /* R32ui */});
        const uint32_t four = u32(kRdnaBufferSlots);
        const uint32_t tArr = m_.id();
        Module::emit(g, Op::TypeArray, {tArr, tUImage_, four});
        const uint32_t tPtrArr = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrArr, kUniformConstant, tArr});
        tPtrUImage_ = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrUImage_, kUniformConstant, tUImage_});
        tPtrImgUint_ = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrImgUint_, kImageStorage, tUint});
        tPtrWgUint_ = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrWgUint_, kWorkgroup, tUint});
        vBufs_ = variable(tPtrArr, kUniformConstant);
        Module::emit(m_.decorations, Op::Decorate, {vBufs_, kDecDescriptorSet, set});
        Module::emit(m_.decorations, Op::Decorate, {vBufs_, kDecBinding, 0});
        if (readOnly) Module::emit(m_.decorations, Op::Decorate, {vBufs_, 24 /* NonWritable */});
    }

    void declareGraphics() {
        std::vector<uint32_t>& g = m_.globals;
        const uint32_t storage = vertex_ ? kOutput : kInput;
        if (vertex_) {
            declareBuffers(1, true);
            vIndices_ = variable(tPtrUImage_, kUniformConstant);
            Module::emit(m_.decorations, Op::Decorate, {vIndices_, kDecDescriptorSet, 1});
            Module::emit(m_.decorations, Op::Decorate, {vIndices_, kDecBinding, 1});
            Module::emit(m_.decorations, Op::Decorate, {vIndices_, 24 /* NonWritable */});
            vVertexIndex_ = variable(tPtrInUint, kInput);
            Module::emit(m_.decorations, Op::Decorate, {vVertexIndex_, kDecBuiltIn, 42 /* VertexIndex */});
            vPosition_ = variable(tPtrOutV4, kOutput);
            Module::emit(m_.decorations, Op::Decorate, {vPosition_, kDecBuiltIn, 0 /* Position */});
        } else {
            tV4Uint_ = m_.id();
            Module::emit(g, Op::TypeVector, {tV4Uint_, tUint, 4});
            vFragCoord = variable(tPtrInV4, kInput);
            Module::emit(m_.decorations, Op::Decorate, {vFragCoord, kDecBuiltIn, kBuiltInFragCoord});
            if (quad_) {
                const uint32_t tPtrInBool = m_.id();
                Module::emit(g, Op::TypePointer, {tPtrInBool, kInput, tBool});
                vHelper_ = variable(tPtrInBool, kInput);
                Module::emit(m_.decorations, Op::Decorate, {vHelper_, kDecBuiltIn, 23 /* HelperInvocation */});
            }
            for (unsigned t = 0; t < kRdnaMaxTargets; ++t) {
                if (!((p_.exportMask >> t) & 1)) continue;
                vOuts_[t] = variable(tPtrOutV4, kOutput);
                Module::emit(m_.decorations, Op::Decorate, {vOuts_[t], kDecLocation, t});
            }
            if (p_.exportsDepth) {
                const uint32_t tPtrOutFloat = m_.id();
                Module::emit(g, Op::TypePointer, {tPtrOutFloat, kOutput, tFloat});
                vFragDepth_ = variable(tPtrOutFloat, kOutput);
                Module::emit(m_.decorations, Op::Decorate, {vFragDepth_, kDecBuiltIn, 22 /* FragDepth */});
            }
            for (unsigned s = 0; s < kTextureSlots; ++s) {
                vTex[s] = variable(tPtrImage, kUniformConstant);
                Module::emit(m_.decorations, Op::Decorate, {vTex[s], kDecDescriptorSet, 0});
                Module::emit(m_.decorations, Op::Decorate, {vTex[s], kDecBinding, s});
            }
            const bool sampling = std::any_of(p_.code.begin(), p_.code.end(), [](const rdna::Instruction& in) {
                return rdna::info(in).format == rdna::Format::MIMG && in.op != RdnaOp::IMAGE_LOAD;
            });
            if (sampling) {
                tSampler_ = m_.id();
                Module::emit(g, Op::TypeSampler, {tSampler_});
                tSampledImage_ = m_.id();
                Module::emit(g, Op::TypeSampledImage, {tSampledImage_, tImage});
                tV2Float_ = m_.id();
                Module::emit(g, Op::TypeVector, {tV2Float_, tFloat, 2});
                const uint32_t tPtrSampler = m_.id();
                Module::emit(g, Op::TypePointer, {tPtrSampler, kUniformConstant, tSampler_});
                for (unsigned s = 0; s < kTextureSlots; ++s) {
                    vSamplers_[s] = variable(tPtrSampler, kUniformConstant);
                    Module::emit(m_.decorations, Op::Decorate, {vSamplers_[s], kDecDescriptorSet, 0});
                    Module::emit(m_.decorations, Op::Decorate, {vSamplers_[s], kDecBinding, kTextureSlots + s});
                }
            }
        }
        tV3Float_ = m_.id();
        Module::emit(g, Op::TypeVector, {tV3Float_, tFloat, 3});
        const uint32_t tPtrV3 = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrV3, storage, tV3Float_});
        const uint32_t tPtrUV4 = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrUV4, storage, tV4Uint_});
        vBary_ = variable(tPtrV3, storage);
        Module::emit(m_.decorations, Op::Decorate, {vBary_, kDecLocation, 0});
        vBaryLinear_ = variable(tPtrV3, storage);
        Module::emit(m_.decorations, Op::Decorate, {vBaryLinear_, kDecLocation, 1});
        Module::emit(m_.decorations, Op::Decorate, {vBaryLinear_, 13 /* NoPerspective */});
        vParams_.resize(p_.params);
        for (unsigned k = 0; k < p_.params; ++k) {
            for (unsigned c = 0; c < 3; ++c) {
                vParams_[k][c] = variable(tPtrUV4, storage);
                Module::emit(m_.decorations, Op::Decorate, {vParams_[k][c], kDecLocation, 2 + 3 * k + c});
                Module::emit(m_.decorations, Op::Decorate, {vParams_[k][c], kDecFlat});
            }
        }
    }

    void beginGraphics() {
        const uint32_t main = m_.id();
        std::vector<uint32_t> w = {vertex_ ? 0U /* Vertex */ : 4U /* Fragment */, main, 0x6E69616DU /* "main" */, 0};
        if (vertex_) {
            w.push_back(vVertexIndex_);
            w.push_back(vPosition_);
        } else {
            w.push_back(vFragCoord);
            if (vHelper_) w.push_back(vHelper_);
            for (uint32_t o : vOuts_) {
                if (o) w.push_back(o);
            }
            if (vFragDepth_) w.push_back(vFragDepth_);
        }
        w.push_back(vBary_);
        w.push_back(vBaryLinear_);
        for (const auto& pv : vParams_) w.insert(w.end(), pv.begin(), pv.end());
        m_.header.push_back((static_cast<uint32_t>(w.size() + 1) << 16) | Op::EntryPoint);
        m_.header.insert(m_.header.end(), w.begin(), w.end());
        if (!vertex_) Module::emit(m_.header, Op::ExecutionMode, {main, 7 /* OriginUpperLeft */});
        if (vFragDepth_) Module::emit(m_.header, Op::ExecutionMode, {main, 12 /* DepthReplacing */});
        Module::emit(m_.code, Op::Function, {tVoid, main, 0, tFn});
        Module::emit(m_.code, Op::Label, {m_.id()});
    }

    void vertexBody() {
        beginGraphics();
        struct Set {
            std::array<uint32_t, 128> s{};
            std::vector<uint32_t> v;
            uint32_t scc = 0, pc = 0, steps = 0;
        };
        std::array<Set, 3> sets;
        for (unsigned c = 0; c < 3; ++c) {
            declareLocals();
            sets[c] = {s_, v_, scc_, pc_, steps_};
            for (auto& e : expPos_[c]) e = local();
            expParams_[c].resize(p_.params);
            for (auto& pv : expParams_[c]) {
                for (auto& e : pv) e = local();
            }
        }
        const uint32_t index = op(Op::Load, tUint, {vVertexIndex_});
        const uint32_t corner = op(Op::UMod, tUint, {index, u32(3)});
        const uint32_t first = op(Op::ISub, tUint, {index, corner});
        std::array<uint32_t, 3> ids{};
        for (unsigned c = 0; c < 3; ++c) ids[c] = vertexId(op(Op::IAdd, tUint, {first, u32(c)}));
        for (unsigned c = 0; c < 3; ++c) {
            s_ = sets[c].s;
            v_ = sets[c].v;
            scc_ = sets[c].scc;
            pc_ = sets[c].pc;
            steps_ = sets[c].steps;
            copy_ = c;
            for (unsigned r = 0; r < 128; ++r) st(s_[r], u32(0));
            for (unsigned k = 0; k < kRdnaBufferSlots; ++k) {
                st(s_[4 * k], u32(k));
                st(s_[4 * k + 2], pushConstant(pcBase_ + 4 + k));
            }
            st(s_[ExecLo], u32(1));
            for (auto& v : v_) st(v, u32(0));
            st(v_[0], ids[c]);
            for (uint32_t var : {scc_, pc_, steps_}) st(var, u32(0));
            for (auto e : expPos_[c]) st(e, u32(0));
            for (auto& pv : expParams_[c]) {
                for (auto e : pv) st(e, u32(0));
            }
            dispatchLoop();
        }
        auto pick = [&](const std::array<uint32_t, 3>& vals) {
            return op(Op::Select, tUint, {op(Op::IEqual, tBool, {corner, u32(0)}), vals[0],
                                          op(Op::Select, tUint, {op(Op::IEqual, tBool, {corner, u32(1)}), vals[1], vals[2]})});
        };
        std::array<uint32_t, 4> pos{};
        for (unsigned k = 0; k < 4; ++k) pos[k] = asFloat(pick({ld(expPos_[0][k]), ld(expPos_[1][k]), ld(expPos_[2][k])}));
        st(vPosition_, op(Op::CompositeConstruct, tV4Float, {pos[0], pos[1], pos[2], pos[3]}));
        std::array<uint32_t, 3> e{};
        for (unsigned k = 0; k < 3; ++k) {
            e[k] = op(Op::Select, tFloat, {op(Op::IEqual, tBool, {corner, u32(k)}), f32(1.0F), f32(0.0F)});
        }
        const uint32_t bary = op(Op::CompositeConstruct, tV3Float_, {e[0], e[1], e[2]});
        st(vBary_, bary);
        st(vBaryLinear_, bary);
        for (unsigned k = 0; k < p_.params; ++k) {
            for (unsigned c = 0; c < 3; ++c) {
                const auto& x = expParams_[c][k];
                st(vParams_[k][c], op(Op::CompositeConstruct, tV4Uint_, {ld(x[0]), ld(x[1]), ld(x[2]), ld(x[3])}));
            }
        }
        Module::emit(m_.code, Op::Return, {});
        Module::emit(m_.code, Op::FunctionEnd, {});
    }

    // Vertex id of the n-th vertex of the draw (v0.13): n itself, or the n-th 16- or 32-bit little-endian index
    // read from the index buffer (offset in bytes; the processor checked that every index lies in the surface).
    uint32_t vertexId(uint32_t n) {
        const uint32_t size = pushConstant(24), offset = pushConstant(25), width = pushConstant(26);
        const uint32_t indexed = op(Op::INotEqual, tBool, {size, u32(0)});
        const uint32_t byte = op(Op::IAdd, tUint, {offset, op(Op::IMul, tUint, {n, size})});
        const uint32_t word = op(Op::Select, tUint, {indexed, op(Op::ShiftRightLogical, tUint, {byte, u32(2)}), u32(0)});
        const uint32_t wd = op(Op::Select, tUint, {op(Op::IEqual, tBool, {width, u32(0)}), u32(1), width});
        const uint32_t x = op(Op::UMod, tUint, {word, wd}), y = op(Op::UDiv, tUint, {word, wd});
        const uint32_t coord = op(Op::CompositeConstruct, tV2Int, {op(Op::Bitcast, tInt, {x}), op(Op::Bitcast, tInt, {y})});
        const uint32_t texel = op(Op::CompositeExtract, tUint, {op(Op::ImageRead, tV4Uint_, {op(Op::Load, tUImage_, {vIndices_}), coord}), 0});
        const uint32_t shift = op(Op::ShiftLeftLogical, tUint, {op(Op::BitwiseAnd, tUint, {byte, u32(2)}), u32(3)});
        const uint32_t half = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {texel, shift}), u32(0xFFFF)});
        const uint32_t value = op(Op::Select, tUint, {op(Op::IEqual, tBool, {size, u32(4)}), texel, half});
        return op(Op::Select, tUint, {indexed, value, n});
    }

    void pixelExportBody() {
        beginGraphics();
        declareLocals();
        for (unsigned t = 0; t < kRdnaMaxTargets; ++t) {
            if ((p_.exportMask >> t) & 1) {
                for (auto& c : colours_[t]) c = local();
            }
        }
        exported_ = local();
        depth_ = local();
        for (unsigned c = 0; c < 128; ++c) st(s_[c], u32(0));
        for (unsigned k = 0; k < kTextureSlots; ++k) {
            st(s_[8 * k], u32(k));
            st(s_[8 * k + 1], pushConstant(8 + 2 * k));
            st(s_[8 * k + 2], pushConstant(9 + 2 * k));
        }
        for (unsigned k = 0; k < 8; ++k) st(s_[32 + k], pushConstant(k));
        st(s_[ExecLo], u32(1));
        for (auto& v : v_) st(v, u32(0));
        if (quad_) {  // v0.17: as the reference, the helper lanes start inactive; this lane's place in its quad
            st(s_[ExecLo], op(Op::Select, tUint, {op(Op::Load, tBool, {vHelper_}), u32(0), u32(1)}));
            const uint32_t fc = op(Op::Load, tV4Float, {vFragCoord});
            const uint32_t x = op(Op::ConvertFToU, tUint, {op(Op::CompositeExtract, tFloat, {fc, 0})});
            const uint32_t y = op(Op::ConvertFToU, tUint, {op(Op::CompositeExtract, tFloat, {fc, 1})});
            quadIndex_ = op(Op::BitwiseOr, tUint, {op(Op::BitwiseAnd, tUint, {x, u32(1)}),
                                                   op(Op::ShiftLeftLogical, tUint, {op(Op::BitwiseAnd, tUint, {y, u32(1)}), u32(1)})});
        }
        const uint32_t bary = op(Op::Load, tV3Float_, {vBary_});
        const uint32_t linear = op(Op::Load, tV3Float_, {vBaryLinear_});
        const uint32_t frag = op(Op::Load, tV4Float, {vFragCoord});
        unsigned r = 0;  // inputs in the order of SPI_PS_INPUT_ADDR
        if (p_.psInputs & (1U << 1)) {
            st(v_[r++], asUint(op(Op::CompositeExtract, tFloat, {bary, 1})));
            st(v_[r++], asUint(op(Op::CompositeExtract, tFloat, {bary, 2})));
        }
        if (p_.psInputs & (1U << 5)) {
            st(v_[r++], asUint(op(Op::CompositeExtract, tFloat, {linear, 1})));
            st(v_[r++], asUint(op(Op::CompositeExtract, tFloat, {linear, 2})));
        }
        if (p_.psInputs & (1U << 8)) st(v_[r++], asUint(op(Op::CompositeExtract, tFloat, {frag, 0})));
        if (p_.psInputs & (1U << 9)) st(v_[r++], asUint(op(Op::CompositeExtract, tFloat, {frag, 1})));
        for (uint32_t var : {scc_, pc_, steps_, exported_}) st(var, u32(0));
        for (unsigned t = 0; t < kRdnaMaxTargets; ++t) {
            if ((p_.exportMask >> t) & 1) {
                for (auto c : colours_[t]) st(c, u32(0));
            }
        }
        st(depth_, asUint(op(Op::CompositeExtract, tFloat, {frag, 2})));  // no mrtz in this lane: its own depth
        dispatchLoop();
        // Each exported target: packed like OUTF, then k / 255 per channel (the RGBA8 attachment gets k back);
        // mrtz: NaN -> 0, clamped to [0, 1]. A lane that exported nothing is discarded (its pixel stays).
        std::array<uint32_t, kRdnaMaxTargets> outs{};
        for (unsigned t = 0; t < kRdnaMaxTargets; ++t) {
            if (!((p_.exportMask >> t) & 1)) continue;
            const uint32_t packed = packClamped({ld(colours_[t][0]), ld(colours_[t][1]), ld(colours_[t][2]), ld(colours_[t][3])});
            std::array<uint32_t, 4> ch{};
            for (uint32_t k = 0; k < 4; ++k) {
                const uint32_t c = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {packed, u32(8 * k)}), u32(255)});
                ch[k] = farith(Op::FMul, op(Op::ConvertUToF, tFloat, {c}), f32(1.0F / 255.0F));
            }
            outs[t] = op(Op::CompositeConstruct, tV4Float, {ch[0], ch[1], ch[2], ch[3]});
        }
        uint32_t depth = 0;
        if (vFragDepth_) depth = ext(81 /* NClamp */, tFloat, {asFloat(ld(depth_)), f32(0.0F), f32(1.0F)});
        const uint32_t nothing = op(Op::IEqual, tBool, {ld(exported_), u32(0)});
        const uint32_t kill = m_.id(), store = m_.id(), merge = m_.id();
        Module::emit(m_.code, Op::SelectionMerge, {merge, 0});
        Module::emit(m_.code, Op::BranchConditional, {nothing, kill, store});
        Module::emit(m_.code, Op::Label, {kill});
        Module::emit(m_.code, Op::Kill, {});
        Module::emit(m_.code, Op::Label, {store});
        for (unsigned t = 0; t < kRdnaMaxTargets; ++t) {
            if (vOuts_[t]) Module::emit(m_.code, Op::Store, {vOuts_[t], outs[t]});
        }
        if (vFragDepth_) Module::emit(m_.code, Op::Store, {vFragDepth_, depth});
        Module::emit(m_.code, Op::Branch, {merge});
        Module::emit(m_.code, Op::Label, {merge});
        Module::emit(m_.code, Op::Return, {});
        Module::emit(m_.code, Op::FunctionEnd, {});
    }

    // exp: the enabled channels of this lane, if active (pos0 / param k of the current evaluation; mrt0).
    void exportInstruction(const rdna::Instruction& in) {
        const uint32_t on = active();
        const uint8_t t = in.expTarget;
        const std::array<uint32_t, 4>* target = nullptr;
        if (vertex_ && t == 12) target = &expPos_[copy_];
        if (vertex_ && t >= 32) target = &expParams_[copy_][t - 32U];
        if (pixelExport_ && t <= 8) st(exported_, op(Op::Select, tUint, {on, u32(1), ld(exported_)}));
        if (pixelExport_ && t < kRdnaMaxTargets) target = &colours_[t];
        if (pixelExport_ && t == 8) {  // mrtz: the depth, x channel (the decoder refuses the others)
            st(depth_, op(Op::Select, tUint, {on, ld(v_[in.src[0].code - Vgpr0]), ld(depth_)}));
            return;
        }
        if (!target) return;  // null
        for (unsigned k = 0; k < 4; ++k) {
            if ((in.expEn >> k) & 1) {
                const uint32_t var = (*target)[k];
                st(var, op(Op::Select, tUint, {on, ld(v_[in.src[k].code - Vgpr0]), ld(var)}));
            }
        }
    }

    // v_interp_*: P0, P10 = P1 - P0, P20 = P2 - P0 of the triangle (flat parameters), as the interpreter.
    void interpolation(const rdna::Instruction& in) {
        const uint32_t on = active();
        const bool flushIn = p_.flushInputs(), flushOut = p_.flushOutputs();
        auto param = [&](unsigned c) {
            const uint32_t vec = op(Op::Load, tV4Uint_, {vParams_[in.attr][c]});
            const uint32_t bits = op(Op::CompositeExtract, tUint, {vec, in.attrChan});
            return asFloat(flushIn ? flushBits(bits) : bits);
        };
        const uint32_t p0 = param(0);
        auto delta = [&](unsigned c) {
            const uint32_t d = farith(Op::FSub, param(c), p0);
            return flushOut ? asFloat(flushBits(asUint(d))) : d;
        };
        auto fma = [&](uint32_t x, uint32_t y, uint32_t z) {
            return fres(in, float64_ ? exactFma(x, y, z) : ext(kGlslFma, tFloat, {x, y, z}));
        };
        const unsigned vd = in.dst.code - Vgpr0;
        uint32_t d;
        if (in.op == RdnaOp::V_INTERP_P1_F32) {
            d = fma(delta(1), fsrc(in, 0), p0);
        } else if (in.op == RdnaOp::V_INTERP_P2_F32) {
            const uint32_t acc = ld(v_[vd]);
            d = fma(delta(2), fsrc(in, 0), asFloat(flushIn ? flushBits(acc) : acc));
        } else {
            d = asUint(in.interpSel == 2 ? p0 : delta(in.interpSel == 0 ? 1 : 2));
        }
        vwrite(vd, d, on);
    }

    // --- memory of compute shaders ---------------------------------------------------------
    std::pair<uint32_t, uint32_t> addc(uint32_t a, uint32_t b) {
        const uint32_t r = op(Op::IAddCarry, tPair_, {a, b});
        return {pairPart(r, 0), isTrue(pairPart(r, 1))};
    }
    struct Word {
        uint32_t valid = 0, coord = 0, image = 0;
    };
    // Word of a buffer at a byte address: the descriptor's slot and num_records, the surface's size and
    // width (push constants 4..7 and 0..3). Invalid: wrapped address, unaligned, beyond either size.
    Word bufferWord(uint32_t slot, uint32_t records, uint32_t addr, uint32_t wrapped) {
        Word w;
        const uint32_t slotOk = op(Op::ULessThan, tBool, {slot, u32(kRdnaBufferSlots)});
        const uint32_t safe = op(Op::Select, tUint, {slotOk, slot, u32(0)});
        auto pc = [&](uint32_t index) {
            return op(Op::Load, tUint, {op(Op::AccessChain, tPtrPcUint, {vPush, i32(0), index})});
        };
        const uint32_t bytes = pc(op(Op::IAdd, tUint, {safe, u32(pcBase_ + 4)})), width = pc(op(Op::IAdd, tUint, {safe, u32(pcBase_)}));
        auto fits = [&](uint32_t limit) {
            return op(Op::LogicalAnd, tBool, {op(Op::UGreaterThanEqual, tBool, {limit, u32(4)}),
                                             op(Op::ULessThanEqual, tBool, {addr, op(Op::ISub, tUint, {limit, u32(4)})})});
        };
        const uint32_t aligned = op(Op::IEqual, tBool, {op(Op::BitwiseAnd, tUint, {addr, u32(3)}), u32(0)});
        w.valid = op(Op::LogicalAnd, tBool, {op(Op::LogicalAnd, tBool, {slotOk, op(Op::LogicalNot, tBool, {wrapped})}),
                                             op(Op::LogicalAnd, tBool, {aligned, op(Op::LogicalAnd, tBool, {fits(records), fits(bytes)})})});
        const uint32_t word = op(Op::ShiftRightLogical, tUint, {addr, u32(2)});
        const uint32_t wd = op(Op::Select, tUint, {op(Op::IEqual, tBool, {width, u32(0)}), u32(1), width});
        const uint32_t x = op(Op::Select, tUint, {w.valid, op(Op::UMod, tUint, {word, wd}), u32(0)});
        const uint32_t y = op(Op::Select, tUint, {w.valid, op(Op::UDiv, tUint, {word, wd}), u32(0)});
        w.coord = op(Op::CompositeConstruct, tV2Int, {op(Op::Bitcast, tInt, {x}), op(Op::Bitcast, tInt, {y})});
        w.image = op(Op::AccessChain, tPtrUImage_, {vBufs_, safe});
        return w;
    }
    uint32_t loadWord(const Word& w) {
        const uint32_t texel = op(Op::ImageRead, tV4Uint_, {op(Op::Load, tUImage_, {w.image}), w.coord});
        return op(Op::Select, tUint, {w.valid, op(Op::CompositeExtract, tUint, {texel, 0}), u32(0)});
    }
    void storeWord(const Word& w, uint32_t value, uint32_t on) {
        ifThen(op(Op::LogicalAnd, tBool, {on, w.valid}), [&] {
            const uint32_t texel = op(Op::CompositeConstruct, tV4Uint_, {value, u32(0), u32(0), u32(0)});
            Module::emit(m_.code, Op::ImageWrite, {op(Op::Load, tUImage_, {w.image}), w.coord, texel});
        });
    }
    static uint32_t atomicOpcode(RdnaOp o) {
        switch (o) {
            case RdnaOp::BUFFER_ATOMIC_ADD: case RdnaOp::DS_ADD_U32: case RdnaOp::DS_ADD_RTN_U32: return Op::AtomicIAdd;
            case RdnaOp::BUFFER_ATOMIC_SUB: case RdnaOp::DS_SUB_U32: case RdnaOp::DS_SUB_RTN_U32: return Op::AtomicISub;
            case RdnaOp::BUFFER_ATOMIC_SMIN: case RdnaOp::DS_MIN_I32: case RdnaOp::DS_MIN_RTN_I32: return Op::AtomicSMin;
            case RdnaOp::BUFFER_ATOMIC_UMIN: case RdnaOp::DS_MIN_U32: case RdnaOp::DS_MIN_RTN_U32: return Op::AtomicUMin;
            case RdnaOp::BUFFER_ATOMIC_SMAX: case RdnaOp::DS_MAX_I32: case RdnaOp::DS_MAX_RTN_I32: return Op::AtomicSMax;
            case RdnaOp::BUFFER_ATOMIC_UMAX: case RdnaOp::DS_MAX_U32: case RdnaOp::DS_MAX_RTN_U32: return Op::AtomicUMax;
            case RdnaOp::BUFFER_ATOMIC_AND: case RdnaOp::DS_AND_B32: case RdnaOp::DS_AND_RTN_B32: return Op::AtomicAnd;
            case RdnaOp::BUFFER_ATOMIC_OR: case RdnaOp::DS_OR_B32: case RdnaOp::DS_OR_RTN_B32: return Op::AtomicOr;
            default: return Op::AtomicXor;
        }
    }
    // LDS word: index and validity (aligned, inside the LDS, not wrapped).
    std::pair<uint32_t, uint32_t> ldsWord(uint32_t addr, uint32_t wrapped) {
        const uint32_t aligned = op(Op::IEqual, tBool, {op(Op::BitwiseAnd, tUint, {addr, u32(3)}), u32(0)});
        const uint32_t index = op(Op::ShiftRightLogical, tUint, {addr, u32(2)});
        const uint32_t valid = op(Op::LogicalAnd, tBool, {op(Op::LogicalAnd, tBool, {aligned, op(Op::LogicalNot, tBool, {wrapped})}),
                                                          op(Op::ULessThan, tBool, {index, u32(ldsWords_)})});
        return {op(Op::AccessChain, tPtrWgUint_, {lds_, op(Op::Select, tUint, {valid, index, u32(0)})}), valid};
    }

    void memory(const rdna::Instruction& in) {
        const rdna::OpInfo& oi = rdna::info(in);
        if (in.op == RdnaOp::BUFFER_GL0_INV || in.op == RdnaOp::BUFFER_GL1_INV) return;  // caches: nothing here
        if (oi.format == rdna::Format::SMEM) {  // uniform: the address's 2 low bits ignored
            const uint32_t slot = ld(s_[in.resource]), records = ld(s_[in.resource + 2]);
            const uint32_t so = in.soffset == Null ? u32(0) : sread(in, rdna::Operand{in.soffset});
            auto [sum, w1] = addc(so, u32(in.memOffset));
            const uint32_t base = op(Op::BitwiseAnd, tUint, {sum, u32(~3U)});
            std::vector<uint32_t> values;
            for (uint32_t k = 0; k < in.dst.count; ++k) {
                auto [a, w2] = addc(base, u32(4 * k));
                values.push_back(loadWord(bufferWord(slot, records, a, op(Op::LogicalOr, tBool, {w1, w2}))));
            }
            for (uint32_t k = 0; k < in.dst.count; ++k) swrite(static_cast<uint16_t>(in.dst.code + k), values[k]);
        } else if (oi.format == rdna::Format::MUBUF) {
            const uint32_t slot = ld(s_[in.resource]), records = ld(s_[in.resource + 2]);
            const uint32_t so = sread(in, rdna::Operand{in.soffset});
            const uint32_t vaddr = in.offen ? ld(v_[in.src[in.sources - 1].code - Vgpr0]) : u32(0);
            auto [a0, w1] = addc(so, u32(in.memOffset));
            auto [a1, w2] = addc(a0, vaddr);
            const uint32_t wrapped = op(Op::LogicalOr, tBool, {w1, w2});
            const uint32_t on = active();
            const bool store = rdna::isMemoryStore(in.op);
            const unsigned data = (store ? in.src[0].code : in.dst.code) - Vgpr0, n = rdna::memoryDwords(in.op);
            if (rdna::isBufferAtomic(in.op)) {
                const Word w = bufferWord(slot, records, a1, wrapped);
                st(tmp_, u32(0));
                const uint32_t value = ld(v_[data]);
                ifThen(op(Op::LogicalAnd, tBool, {on, w.valid}), [&] {
                    const uint32_t ptr = op(Op::ImageTexelPointer, tPtrImgUint_, {w.image, w.coord, u32(0)});
                    st(tmp_, op(atomicOpcode(in.op), tUint, {ptr, u32(1) /* Device */, u32(0), value}));
                });
                if (in.glc) vwrite(data, ld(tmp_), on);
            } else {
                std::vector<Word> words;
                for (uint32_t k = 0; k < n; ++k) {
                    auto [a, w3] = addc(a1, u32(4 * k));
                    words.push_back(bufferWord(slot, records, a, op(Op::LogicalOr, tBool, {wrapped, w3})));
                }
                if (store) {
                    for (uint32_t k = 0; k < n; ++k) storeWord(words[k], ld(v_[data + k]), on);
                } else {
                    std::vector<uint32_t> values;
                    for (const Word& w : words) values.push_back(loadWord(w));
                    for (uint32_t k = 0; k < n; ++k) vwrite(data + k, values[k], on);
                }
            }
        } else if (quad_ && in.op == RdnaOp::DS_SWIZZLE_B32) {  // v0.17: quad mode (offset bit 15), 0 from an inactive lane
            const uint32_t on = active();
            const auto [value, srcOn] = quadPick(ld(v_[in.src[0].code - Vgpr0]), in.memOffset);
            vwrite(in.dst.code - Vgpr0, op(Op::Select, tUint, {srcOn, value, u32(0)}), on);
        } else if (in.op == RdnaOp::DS_BPERMUTE_B32 || in.op == RdnaOp::DS_SWIZZLE_B32) {
            crossLaneDs(in);
        } else {  // LDS
            const uint32_t on = active();
            const uint32_t base = ld(v_[in.src[0].code - Vgpr0]);
            const bool two = in.op == RdnaOp::DS_WRITE2_B32 || in.op == RdnaOp::DS_READ2_B32;
            auto [a0, w0] = addc(base, u32(two ? 4 * (in.memOffset & 0xFF) : in.memOffset));
            auto [a1, w1] = two ? addc(base, u32(4U * in.offset1)) : addc(a0, u32(4));
            if (!two) w1 = op(Op::LogicalOr, tBool, {w0, w1});
            const unsigned vd = in.dst.code - Vgpr0;
            auto store = [&](uint32_t a, uint32_t w, uint32_t value) {
                auto [ptr, valid] = ldsWord(a, w);
                ifThen(op(Op::LogicalAnd, tBool, {on, valid}), [&] { st(ptr, value); });
            };
            auto load = [&](uint32_t a, uint32_t w) {
                auto [ptr, valid] = ldsWord(a, w);
                return op(Op::Select, tUint, {valid, ld(ptr), u32(0)});
            };
            const auto reg = [&](const rdna::Operand& o, unsigned k = 0) { return ld(v_[o.code - Vgpr0 + k]); };
            switch (in.op) {
                case RdnaOp::DS_WRITE_B32: store(a0, w0, reg(in.src[1])); break;
                case RdnaOp::DS_WRITE_B64: {
                    const uint32_t x = reg(in.src[1]), y = reg(in.src[1], 1);
                    store(a0, w0, x);
                    store(a1, w1, y);
                    break;
                }
                case RdnaOp::DS_WRITE2_B32: {
                    const uint32_t x = reg(in.src[1]), y = reg(in.src[2]);
                    store(a0, w0, x);
                    store(a1, w1, y);
                    break;
                }
                case RdnaOp::DS_READ_B32: vwrite(vd, load(a0, w0), on); break;
                case RdnaOp::DS_READ_B64:
                case RdnaOp::DS_READ2_B32: {
                    const uint32_t x = load(a0, w0), y = load(a1, w1);
                    vwrite(vd, x, on);
                    vwrite(vd + 1, y, on);
                    break;
                }
                default: {  // atomics
                    auto [ptr, valid] = ldsWord(a0, w0);
                    const uint32_t value = reg(in.src[1]);
                    st(tmp_, u32(0));
                    ifThen(op(Op::LogicalAnd, tBool, {on, valid}), [&] {
                        st(tmp_, op(atomicOpcode(in.op), tUint, {ptr, u32(2) /* Workgroup */, u32(0), value}));
                    });
                    if (rdna::returnsValue(in.op)) vwrite(vd, ld(tmp_), on);
                    break;
                }
            }
        }
        if (wave_) barrier();  // the lanes of a wave execute a memory instruction together
    }

    // ds_bpermute_b32 / ds_swizzle_b32 (wave model): lane j's value, 0 if lane j is inactive.
    void crossLaneDs(const rdna::Instruction& in) {
        const bool bperm = in.op == RdnaOp::DS_BPERMUTE_B32;
        const uint32_t on = active(), m = in.memOffset;
        uint32_t sel;
        if (bperm) {
            const uint32_t a = op(Op::IAdd, tUint, {ld(v_[in.src[0].code - Vgpr0]), u32(m)});
            sel = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {a, u32(2)}), u32(31)});
        } else if (m & 0x8000) {
            const uint32_t sh = op(Op::IMul, tUint, {op(Op::BitwiseAnd, tUint, {lane_, u32(3)}), u32(2)});
            sel = op(Op::IAdd, tUint, {op(Op::BitwiseAnd, tUint, {lane_, u32(~3U)}),
                                      op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {u32(m), sh}), u32(3)})});
        } else {
            sel = op(Op::BitwiseXor, tUint, {op(Op::BitwiseOr, tUint, {op(Op::BitwiseAnd, tUint, {lane_, u32(m & 0x1F)}), u32((m >> 5) & 0x1F)}),
                                            u32((m >> 10) & 0x1F)});
        }
        const unsigned src = (bperm ? in.src[1] : in.src[0]).code - Vgpr0;
        const uint32_t base = publish(ld(v_[src]));
        const uint32_t value = op(Op::Select, tUint, {laneBitOf(ld(s_[ExecLo]), sel), laneValue(base, sel), u32(0)});
        vwrite(in.dst.code - Vgpr0, value, on);
    }

    // v_readfirstlane / v_readlane / v_writelane / v_permlane(x)16 (wave model). True when translated.
    bool crossLaneVector(const rdna::Instruction& in) {
        switch (in.op) {
            case RdnaOp::V_READFIRSTLANE_B32: {
                const uint32_t exec = ld(s_[ExecLo]);
                const uint32_t base = publish(ld(v_[in.src[0].code - Vgpr0]));
                const uint32_t first = op(Op::Select, tUint, {op(Op::IEqual, tBool, {exec, u32(0)}), u32(0),
                                                             ext(kGlslFindILsb, tUint, {exec})});
                swrite(in.dst.code, laneValue(base, first));
                return true;
            }
            case RdnaOp::V_READLANE_B32: {
                const uint32_t lane = sread(in, in.src[1]);
                swrite(in.dst.code, laneValue(publish(ld(v_[in.src[0].code - Vgpr0])), lane));
                return true;
            }
            case RdnaOp::V_WRITELANE_B32: {
                const uint32_t lane = op(Op::BitwiseAnd, tUint, {sread(in, in.src[1]), u32(31)});
                const uint32_t value = sread(in, in.src[0]);
                const unsigned r = in.dst.code - Vgpr0;
                st(v_[r], op(Op::Select, tUint, {op(Op::IEqual, tBool, {lane_, lane}), value, ld(v_[r])}));
                return true;
            }
            case RdnaOp::V_PERMLANE16_B32:
            case RdnaOp::V_PERMLANEX16_B32: {
                const uint32_t on = active(), exec = ld(s_[ExecLo]);
                const uint32_t lo = sread(in, in.src[1]), hi = sread(in, in.src[2]);
                const uint32_t i = op(Op::BitwiseAnd, tUint, {lane_, u32(15)});
                const uint32_t word = op(Op::Select, tUint, {op(Op::ULessThan, tBool, {i, u32(8)}), lo, hi});
                const uint32_t n = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {word, op(Op::IMul, tUint, {op(Op::BitwiseAnd, tUint, {i, u32(7)}), u32(4)})}), u32(15)});
                uint32_t row = op(Op::BitwiseAnd, tUint, {lane_, u32(16)});
                if (in.op == RdnaOp::V_PERMLANEX16_B32) row = op(Op::BitwiseXor, tUint, {row, u32(16)});
                const uint32_t src = op(Op::IAdd, tUint, {row, n});
                const unsigned vd = in.dst.code - Vgpr0;
                const uint32_t base = publish(ld(v_[in.src[0].code - Vgpr0]));
                const uint32_t valid = (in.opsel & 1) ? boolTrue() : laneBitOf(exec, src);
                const uint32_t other = (in.opsel & 2) ? u32(0) : ld(v_[vd]);
                vwrite(vd, op(Op::Select, tUint, {valid, laneValue(base, src), other}), on);
                return true;
            }
            default: return false;
        }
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
                    case RdnaOp::S_WAITCNT_VSCNT:
                    case RdnaOp::S_WAITCNT_VMCNT:
                    case RdnaOp::S_WAITCNT_EXPCNT:
                    case RdnaOp::S_WAITCNT_LGKMCNT: return;  // memory completes in order here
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
            case rdna::Format::MIMG:
                if (in.op == RdnaOp::IMAGE_LOAD) {
                    imageLoad(in);
                } else {
                    imageSample(in);
                }
                return;
            case rdna::Format::SMEM:
            case rdna::Format::MUBUF:
            case rdna::Format::DS: memory(in); return;
            case rdna::Format::EXP: exportInstruction(in); return;
            case rdna::Format::VINTRP: interpolation(in); return;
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
            case RdnaOp::S_WQM_B32: {  // v0.15: nibbles with a bit set -> 0xF (lane model: this lane's quad alone,
                                       // Vulkan runs the helper invocations of the derivatives by itself)
                uint32_t x = bor(a, op(Op::ShiftRightLogical, tUint, {a, u32(1)}));
                x = bor(x, op(Op::ShiftRightLogical, tUint, {x, u32(2)}));
                d = op(Op::IMul, tUint, {band(x, u32(0x11111111U)), u32(0xF)});
                if (quad_) {  // v0.17: the whole quad (bit 0 of each of its lanes)
                    const uint32_t bit0 = band(a, u32(1));
                    uint32_t any = quadLane(bit0, 0);
                    for (uint32_t k = 1; k < 4; ++k) any = bor(any, quadLane(bit0, k));
                    d = op(Op::Select, tUint, {isTrue(any), bor(d, u32(0xF)), d});
                }
                sccFromD = true;
                break;
            }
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
        if (wave_ && crossLaneVector(in)) return;
        if (in.dpp && quad_) {  // v0.17: quad_perm in a pixel shader (every row and bank: checked by the validation)
            const auto [value, srcOn] = quadPick(ld(v_[in.src[0].code - Vgpr0]), in.dppCtrl);
            const uint32_t valid = in.fetchInactive ? boolTrue() : srcOn;
            dppSrc0_ = op(Op::Select, tUint, {valid, value, u32(0)});
            dppOn_ = in.boundCtrl ? boolTrue() : valid;
        } else if (in.dpp) {  // DPP16 (wave model): source 0 from the lane given by the control
            const uint32_t exec = ld(s_[ExecLo]);
            const auto [src, inRow] = dppLane(in.dppCtrl);
            const uint32_t base = publish(ld(v_[in.src[0].code - Vgpr0]));
            const uint32_t valid = in.fetchInactive ? inRow : op(Op::LogicalAnd, tBool, {inRow, laneBitOf(exec, src)});
            dppSrc0_ = op(Op::Select, tUint, {valid, laneValue(base, src), u32(0)});
            const uint32_t enabled = op(Op::LogicalAnd, tBool, {laneBitOf(u32(in.rowMask), op(Op::ShiftRightLogical, tUint, {lane_, u32(4)})),
                                                               laneBitOf(u32(in.bankMask), op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {lane_, u32(2)}), u32(3)}))});
            dppOn_ = in.boundCtrl ? enabled : op(Op::LogicalAnd, tBool, {enabled, valid});
        }
        vectorBody(in);
        dppSrc0_ = dppOn_ = 0;
    }

    void vectorBody(const rdna::Instruction& in) {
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
            const uint32_t mask = laneMask(op(Op::LogicalAnd, tBool, {on, r}));  // inactive lanes: 0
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
            if (in.sdst.code != Null) swrite(in.sdst.code, laneMask(op(Op::LogicalAnd, tBool, {on, isTrue(carry)})));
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
                d = op(Op::Select, tUint, {laneBit(sread(in, in.src[2])), modifiers(in, 1, b()), modifiers(in, 0, a())});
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
                const uint32_t cin = bit(laneBit(sread(in, in.src[2])));
                const uint32_t r1 = op(Op::IAddCarry, tPair_, {a(), b()});
                const uint32_t r2 = op(Op::IAddCarry, tPair_, {pairPart(r1, 0), cin});
                d = pairPart(r2, 0);
                carryOut(op(Op::BitwiseOr, tUint, {pairPart(r1, 1), pairPart(r2, 1)}));
                break;
            }
            case RdnaOp::V_SUB_CO_CI_U32:
            case RdnaOp::V_SUBREV_CO_CI_U32: {
                const bool rev = in.op == RdnaOp::V_SUBREV_CO_CI_U32;
                const uint32_t cin = bit(laneBit(sread(in, in.src[2])));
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
            case RdnaOp::V_MBCNT_LO_U32_B32: {  // wave model only (cross-lane)
                const uint32_t below = op(Op::ISub, tUint, {op(Op::ShiftLeftLogical, tUint, {u32(1), lane_}), u32(1)});
                d = op(Op::IAdd, tUint, {op(Op::BitCount, tUint, {op(Op::BitwiseAnd, tUint, {a(), below})}), b()});
                break;
            }
            case RdnaOp::V_MBCNT_HI_U32_B32: d = b(); break;  // wave32: no lane above 31
            default: return;
        }
        vwrite(vd, d, on);
    }
};

}  // namespace

std::vector<uint32_t> translateRdnaToSpirv(const RdnaProgram& p, bool float64Fma) { return RdnaTranslator(p, float64Fma).run(); }

std::vector<uint32_t> translateRdnaGraphicsToSpirv(const RdnaProgram& p, bool float64Fma) {
    if (!p.vertex && !p.pixelExport) return {};
    return RdnaTranslator(p, float64Fma).run();
}

std::vector<uint32_t> translateRdnaComputeToSpirv(const RdnaProgram& p, const std::array<uint32_t, 3>& groupSize,
                                                  bool float64Fma) {
    const uint64_t threads = uint64_t{groupSize[0]} * groupSize[1] * groupSize[2];
    if (!p.compute || threads == 0 || threads > kRdnaMaxGroupThreads || (p.crossLane && threads > 32)) return {};
    return RdnaTranslator(p, float64Fma, &groupSize).run();
}

}  // namespace ps5v::gpu
