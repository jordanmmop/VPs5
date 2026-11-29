#include "gpu/SpirvShader.h"

#include "gpu/SpirvModule.h"

#include <array>
#include <bit>
#include <initializer_list>
#include <map>
#include <string_view>

namespace ps5v::gpu {

namespace {

using namespace spirv;

class Translator : Interface {
public:
    explicit Translator(const ShaderProgram& p) : p_(p) {}

    std::vector<uint32_t> run() {
        declare();
        body();
        return m_.finish();
    }

private:
    const ShaderProgram& p_;
    // Registers, colour, discard flag and loop counters live in function variables:
    // values written in a branch or a loop reach the code after it without phi nodes
    // (the driver's compiler promotes them to registers).
    std::array<uint32_t, kShaderRegisters> vReg_{};
    std::array<uint32_t, kMaxNesting> vCounter_{};
    uint32_t vColour_ = 0, vDiscard_ = 0;
    std::array<uint32_t, kTextureSlots> width_{}, height_{};

    uint32_t load(unsigned r) { return op(Op::Load, tUint, {vReg_[r]}); }
    void store(unsigned r, uint32_t v) { Module::emit(m_.code, Op::Store, {vReg_[r], v}); }

    // FTOI of the reference: NaN -> 0, clamp to [-2^31, 2147483520], truncate.
    uint32_t ftoi(uint32_t fv) {
        const uint32_t nan = op(Op::IsNan, tBool, {fv});
        uint32_t v = op(Op::Select, tFloat, {nan, f32(0.0F), fv});
        const uint32_t lo = f32(-2147483648.0F), hi = f32(2147483520.0F);
        v = op(Op::Select, tFloat, {op(Op::FOrdLessThan, tBool, {v, lo}), lo, v});
        v = op(Op::Select, tFloat, {op(Op::FOrdGreaterThan, tBool, {v, hi}), hi, v});
        return asUint(op(Op::ConvertFToS, tInt, {v}));
    }

    // Loaded once in the entry block (see body()): a value defined inside a branch would not
    // dominate its uses after the branch.
    uint32_t textureSize(unsigned slot, bool height) { return (height ? height_ : width_)[slot]; }

    // Texel (x mod width, y mod height) of a slot, packed; 0 without texture.
    uint32_t fetch(unsigned slot, uint32_t x, uint32_t y) {
        const uint32_t w = textureSize(slot, false), h = textureSize(slot, true);
        const uint32_t none = op(Op::LogicalOr, tBool, {op(Op::IEqual, tBool, {w, u32(0)}), op(Op::IEqual, tBool, {h, u32(0)})});
        const uint32_t ws = op(Op::Select, tUint, {none, u32(1), w}), hs = op(Op::Select, tUint, {none, u32(1), h});
        const uint32_t xi = op(Op::Bitcast, tInt, {op(Op::UMod, tUint, {x, ws})});
        const uint32_t yi = op(Op::Bitcast, tInt, {op(Op::UMod, tUint, {y, hs})});
        const uint32_t coord = op(Op::CompositeConstruct, tV2Int, {xi, yi});
        const uint32_t image = op(Op::Load, tImage, {vTex[slot]});
        const uint32_t texel = m_.id();
        Module::emit(m_.code, Op::ImageFetch, {tV4Float, texel, image, coord, 0x2 /* Lod */, i32(0)});
        std::array<uint32_t, 4> c{};
        for (uint32_t k = 0; k < 4; ++k) c[k] = op(Op::CompositeExtract, tFloat, {texel, k});
        return op(Op::Select, tUint, {none, u32(0), pack(c)});
    }

    void body() {
        beginMain();
        // Function variables: first instructions of the entry block.
        auto local = [&] {
            const uint32_t v = m_.id();
            Module::emit(m_.code, Op::Variable, {tPtrFnUint, v, kFunction});
            return v;
        };
        for (auto& v : vReg_) v = local();
        for (auto& v : vCounter_) v = local();
        vColour_ = local();
        vDiscard_ = local();

        // Inputs.
        const uint32_t frag = op(Op::Load, tV4Float, {vFragCoord});
        const uint32_t fx = op(Op::CompositeExtract, tFloat, {frag, 0}), fy = op(Op::CompositeExtract, tFloat, {frag, 1});
        for (uint32_t k = 0; k < kShaderRegisters; ++k) store(k, u32(0));
        store(0, op(Op::ConvertFToU, tUint, {fx}));
        store(1, op(Op::ConvertFToU, tUint, {fy}));
        store(2, op(Op::Load, tUint, {vTriangle}));
        const uint32_t flat = op(Op::Load, tUint, {vFlat});
        store(3, flat);
        const uint32_t smooth = op(Op::Load, tV4Float, {vSmooth});
        for (uint32_t k = 0; k < 4; ++k) store(4 + k, asUint(op(Op::CompositeExtract, tFloat, {smooth, k})));
        store(8, asUint(fx));
        store(9, asUint(fy));
        for (uint32_t k = 0; k < 8; ++k) store(10 + k, pushConstant(k));
        for (unsigned slot = 0; slot < kTextureSlots; ++slot) {
            if (p_.textureMask & (1U << slot)) {
                width_[slot] = pushConstant(8 + 2 * slot);
                height_[slot] = pushConstant(9 + 2 * slot);
            }
        }
        Module::emit(m_.code, Op::Store, {vColour_, flat});
        Module::emit(m_.code, Op::Store, {vDiscard_, u32(0)});

        // Open IF / LOOP constructs.
        struct Construct {
            bool loop = false;
            uint32_t merge = 0, otherwise = 0, header = 0, cont = 0, counter = 0, count = 0;
            bool hasElse = false;
        };
        std::vector<Construct> open;
        auto label = [&](uint32_t l) { Module::emit(m_.code, Op::Label, {l}); };
        auto branch = [&](uint32_t l) { Module::emit(m_.code, Op::Branch, {l}); };
        auto isTrue = [&](uint32_t v) { return op(Op::INotEqual, tBool, {v, u32(0)}); };

        for (std::size_t pc = 0; pc < p_.code.size(); ++pc) {
            const Instruction& in = p_.code[pc];
            switch (in.op) {
                case sop::If: {
                    Construct c;
                    c.merge = m_.id();
                    const uint32_t then = m_.id();
                    c.hasElse = p_.code[p_.target[pc] - 1].op == sop::Else;
                    c.otherwise = c.hasElse ? m_.id() : c.merge;
                    const uint32_t cond = isTrue(load(in.a));
                    Module::emit(m_.code, Op::SelectionMerge, {c.merge, 0});
                    Module::emit(m_.code, Op::BranchConditional, {cond, then, c.otherwise});
                    label(then);
                    open.push_back(c);
                    continue;
                }
                case sop::Else:
                    branch(open.back().merge);
                    label(open.back().otherwise);
                    continue;
                case sop::EndIf:
                    branch(open.back().merge);
                    label(open.back().merge);
                    open.pop_back();
                    continue;
                case sop::Loop: {
                    Construct c;
                    c.loop = true;
                    c.header = m_.id();
                    c.merge = m_.id();
                    c.cont = m_.id();
                    c.count = in.imm;
                    unsigned level = 0;
                    for (const Construct& o : open) level += o.loop ? 1 : 0;
                    c.counter = vCounter_[level];
                    Module::emit(m_.code, Op::Store, {c.counter, u32(0)});
                    branch(c.header);
                    label(c.header);  // header: OpLoopMerge, then the body (at least one iteration)
                    const uint32_t body = m_.id();
                    Module::emit(m_.code, Op::LoopMerge, {c.merge, c.cont, 0});
                    branch(body);
                    label(body);
                    open.push_back(c);
                    continue;
                }
                case sop::Break: {
                    uint32_t exit = 0;
                    for (auto it = open.rbegin(); it != open.rend(); ++it) {
                        if (it->loop) {
                            exit = it->merge;
                            break;
                        }
                    }
                    const uint32_t leave = m_.id(), next = m_.id();
                    const uint32_t cond = isTrue(load(in.a));
                    Module::emit(m_.code, Op::SelectionMerge, {next, 0});
                    Module::emit(m_.code, Op::BranchConditional, {cond, leave, next});
                    label(leave);
                    branch(exit);
                    label(next);
                    continue;
                }
                case sop::EndLoop: {
                    const Construct c = open.back();
                    open.pop_back();
                    branch(c.cont);
                    label(c.cont);  // continue target: count the iteration, back to the header if any is left
                    const uint32_t n = op(Op::IAdd, tUint, {op(Op::Load, tUint, {c.counter}), u32(1)});
                    Module::emit(m_.code, Op::Store, {c.counter, n});
                    Module::emit(m_.code, Op::BranchConditional, {op(Op::ULessThan, tBool, {n, u32(c.count)}), c.header, c.merge});
                    label(c.merge);
                    continue;
                }
                default: break;
            }
            const uint32_t a = load(in.a & 31);
            const uint32_t b = in.b == kImmediateOperand ? u32(in.imm) : load(in.b & 31);
            uint32_t d = 0;
            switch (in.op) {
                case sop::Movi: d = u32(in.imm); break;
                case sop::Mov: d = a; break;
                case sop::Iadd: d = op(Op::IAdd, tUint, {a, b}); break;
                case sop::Isub: d = op(Op::ISub, tUint, {a, b}); break;
                case sop::Imul: d = op(Op::IMul, tUint, {a, b}); break;
                case sop::Iand: d = op(Op::BitwiseAnd, tUint, {a, b}); break;
                case sop::Ior: d = op(Op::BitwiseOr, tUint, {a, b}); break;
                case sop::Ixor: d = op(Op::BitwiseXor, tUint, {a, b}); break;
                case sop::Shl: d = op(Op::ShiftLeftLogical, tUint, {a, op(Op::BitwiseAnd, tUint, {b, u32(31)})}); break;
                case sop::Shr: d = op(Op::ShiftRightLogical, tUint, {a, op(Op::BitwiseAnd, tUint, {b, u32(31)})}); break;
                case sop::Sar: d = op(Op::ShiftRightArithmetic, tUint, {a, op(Op::BitwiseAnd, tUint, {b, u32(31)})}); break;
                case sop::Imin: d = op(Op::Select, tUint, {op(Op::SLessThan, tBool, {b, a}), b, a}); break;
                case sop::Imax: d = op(Op::Select, tUint, {op(Op::SLessThan, tBool, {a, b}), b, a}); break;
                case sop::Udiv:
                case sop::Urem: {
                    const uint32_t zero = op(Op::IEqual, tBool, {b, u32(0)});
                    const uint32_t safe = op(Op::Select, tUint, {zero, u32(1), b});
                    const uint32_t q = op(in.op == sop::Udiv ? Op::UDiv : Op::UMod, tUint, {a, safe});
                    d = op(Op::Select, tUint, {zero, u32(0), q});
                    break;
                }
                case sop::Ilt: d = boolToUint(op(Op::SLessThan, tBool, {a, b})); break;
                case sop::Ult: d = boolToUint(op(Op::ULessThan, tBool, {a, b})); break;
                case sop::Ieq: d = boolToUint(op(Op::IEqual, tBool, {a, b})); break;
                case sop::Sel: d = op(Op::Select, tUint, {isTrue(a), load(in.b & 31), load(in.imm & 31)}); break;
                case sop::Fadd: d = asUint(farith(Op::FAdd, asFloat(a), asFloat(b))); break;
                case sop::Fsub: d = asUint(farith(Op::FSub, asFloat(a), asFloat(b))); break;
                case sop::Fmul: d = asUint(farith(Op::FMul, asFloat(a), asFloat(b))); break;
                case sop::Fdiv: d = asUint(farith(Op::FDiv, asFloat(a), asFloat(b))); break;
                case sop::Fmin: d = op(Op::Select, tUint, {op(Op::FOrdLessThan, tBool, {asFloat(b), asFloat(a)}), b, a}); break;
                case sop::Fmax: d = op(Op::Select, tUint, {op(Op::FOrdLessThan, tBool, {asFloat(a), asFloat(b)}), b, a}); break;
                case sop::Flt: d = boolToUint(op(Op::FOrdLessThan, tBool, {asFloat(a), asFloat(b)})); break;
                case sop::Feq: d = boolToUint(op(Op::FOrdEqual, tBool, {asFloat(a), asFloat(b)})); break;
                case sop::Fsqrt: d = asUint(ext(kGlslSqrt, tFloat, {asFloat(a)})); break;
                case sop::Ffloor: d = asUint(ext(kGlslFloor, tFloat, {asFloat(a)})); break;
                case sop::Fabs: d = op(Op::BitwiseAnd, tUint, {a, u32(0x7FFFFFFFU)}); break;
                case sop::Itof: d = asUint(op(Op::ConvertSToF, tFloat, {op(Op::Bitcast, tInt, {a})})); break;
                case sop::Ftoi: d = ftoi(asFloat(a)); break;
                case sop::Tex: d = fetch(in.imm, a, b); break;
                case sop::Texf: {
                    const unsigned slot = in.imm;
                    const uint32_t w = op(Op::ConvertUToF, tFloat, {textureSize(slot, false)});
                    const uint32_t h = op(Op::ConvertUToF, tFloat, {textureSize(slot, true)});
                    const uint32_t x = ftoi(ext(kGlslFloor, tFloat, {farith(Op::FMul, asFloat(a), w)}));
                    const uint32_t y = ftoi(ext(kGlslFloor, tFloat, {farith(Op::FMul, asFloat(b), h)}));
                    d = fetch(slot, x, y);
                    break;
                }
                case sop::Unpf: {
                    const uint32_t inv = f32(1.0F / 255.0F);
                    std::array<uint32_t, 4> c{};
                    for (uint32_t k = 0; k < 4; ++k) {
                        const uint32_t ch = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {a, u32(8 * k)}), u32(255)});
                        c[k] = asUint(farith(Op::FMul, op(Op::ConvertUToF, tFloat, {ch}), inv));
                    }
                    for (uint32_t k = 0; k < 4; ++k) store(in.d + k, c[k]);
                    continue;
                }
                case sop::Out: Module::emit(m_.code, Op::Store, {vColour_, a}); continue;
                case sop::Outf: {
                    std::array<uint32_t, 4> c{};
                    for (uint32_t k = 0; k < 4; ++k) {
                        uint32_t v = asFloat(load(in.a + k));
                        const uint32_t bad = op(Op::LogicalOr, tBool, {op(Op::IsNan, tBool, {v}), op(Op::FOrdLessThan, tBool, {v, f32(0.0F)})});
                        v = op(Op::Select, tFloat, {bad, f32(0.0F), v});
                        v = op(Op::Select, tFloat, {op(Op::FOrdGreaterThan, tBool, {v, f32(1.0F)}), f32(1.0F), v});
                        c[k] = v;
                    }
                    Module::emit(m_.code, Op::Store, {vColour_, pack(c)});
                    continue;
                }
                case sop::Discard: {
                    const uint32_t old = op(Op::Load, tUint, {vDiscard_});
                    Module::emit(m_.code, Op::Store, {vDiscard_, op(Op::Select, tUint, {isTrue(a), u32(1), old})});
                    continue;
                }
                default: continue;
            }
            store(in.d & 31, d);
        }
        const uint32_t colour = op(Op::Load, tUint, {vColour_});
        const uint32_t discard = op(Op::Load, tUint, {vDiscard_});

        endMain(colour, p_.discards ? discard : 0);
    }
};

}  // namespace

std::vector<uint32_t> translateToSpirv(const ShaderProgram& program) { return Translator(program).run(); }

}  // namespace ps5v::gpu
