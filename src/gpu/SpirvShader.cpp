#include "gpu/SpirvShader.h"

#include <array>
#include <bit>
#include <initializer_list>
#include <map>
#include <string_view>

namespace ps5v::gpu {

namespace {

// SPIR-V opcodes, enumerants and GLSL.std.450 instructions used here.
namespace Op {
constexpr uint32_t ExtInstImport = 11, ExtInst = 12, MemoryModel = 14, EntryPoint = 15, ExecutionMode = 16, Capability = 17,
                   TypeVoid = 19, TypeBool = 20, TypeInt = 21, TypeFloat = 22, TypeVector = 23, TypeImage = 25,
                   TypeArray = 28, TypeStruct = 30, TypePointer = 32, TypeFunction = 33, Constant = 43, Function = 54,
                   FunctionEnd = 56, Variable = 59, Load = 61, Store = 62, AccessChain = 65, Decorate = 71,
                   MemberDecorate = 72, CompositeConstruct = 80, CompositeExtract = 81, ImageFetch = 95,
                   ConvertFToU = 109, ConvertFToS = 110, ConvertSToF = 111, ConvertUToF = 112, Bitcast = 124, IAdd = 128,
                   FAdd = 129, ISub = 130, FSub = 131, IMul = 132, FMul = 133, UDiv = 134, FDiv = 136, UMod = 137,
                   IsNan = 156, LogicalOr = 166, Select = 169, IEqual = 170, INotEqual = 171, ULessThan = 176,
                   SLessThan = 177, FOrdEqual = 180, FOrdLessThan = 184, FOrdGreaterThan = 186,
                   ShiftRightLogical = 194, ShiftRightArithmetic = 195, ShiftLeftLogical = 196, BitwiseOr = 197,
                   BitwiseXor = 198, BitwiseAnd = 199, SelectionMerge = 247, Label = 248, Branch = 249,
                   BranchConditional = 250, Kill = 252, Return = 253;
}
constexpr uint32_t kDecBlock = 2, kDecArrayStride = 6, kDecBuiltIn = 11, kDecFlat = 14, kDecLocation = 30,
                   kDecBinding = 33, kDecDescriptorSet = 34, kDecOffset = 35, kDecNoContraction = 42;
constexpr uint32_t kBuiltInFragCoord = 15;
constexpr uint32_t kUniformConstant = 0, kInput = 1, kOutput = 3, kPushConstant = 9;
constexpr uint32_t kGlslRoundEven = 2, kGlslFloor = 8, kGlslSqrt = 31;

class Module {
public:
    uint32_t id() { return next_++; }

    // Instruction into a section.
    static void emit(std::vector<uint32_t>& s, uint32_t op, std::initializer_list<uint32_t> operands) {
        s.push_back((static_cast<uint32_t>(operands.size() + 1) << 16) | op);
        s.insert(s.end(), operands);
    }
    static void emitString(std::vector<uint32_t>& s, uint32_t op, std::initializer_list<uint32_t> before,
                           std::string_view text, std::initializer_list<uint32_t> after) {
        std::vector<uint32_t> words(before);
        const std::size_t n = text.size() / 4 + 1;  // nul-terminated, padded
        std::vector<uint32_t> str(n, 0);
        for (std::size_t i = 0; i < text.size(); ++i) str[i / 4] |= uint32_t{static_cast<uint8_t>(text[i])} << (8 * (i % 4));
        words.insert(words.end(), str.begin(), str.end());
        words.insert(words.end(), after);
        s.push_back((static_cast<uint32_t>(words.size() + 1) << 16) | op);
        s.insert(s.end(), words.begin(), words.end());
    }

    std::vector<uint32_t> header, decorations, globals, code;

    uint32_t constant(uint32_t type, uint32_t bits) {
        const auto key = (uint64_t{type} << 32) | bits;
        if (auto it = constants_.find(key); it != constants_.end()) return it->second;
        const uint32_t r = id();
        emit(globals, Op::Constant, {type, r, bits});
        constants_[key] = r;
        return r;
    }

    std::vector<uint32_t> finish() const {
        std::vector<uint32_t> out = {0x07230203U, 0x00010000U, 0 /* generator: unregistered */, next_, 0};
        out.insert(out.end(), header.begin(), header.end());
        out.insert(out.end(), decorations.begin(), decorations.end());
        out.insert(out.end(), globals.begin(), globals.end());
        out.insert(out.end(), code.begin(), code.end());
        return out;
    }

private:
    uint32_t next_ = 1;
    std::map<uint64_t, uint32_t> constants_;
};

class Translator {
public:
    explicit Translator(const ShaderProgram& p) : p_(p) {}

    std::vector<uint32_t> run() {
        declare();
        body();
        return m_.finish();
    }

private:
    const ShaderProgram& p_;
    Module m_;
    // Types.
    uint32_t tVoid = 0, tFn = 0, tBool = 0, tUint = 0, tInt = 0, tFloat = 0, tV2Int = 0, tV4Float = 0, tImage = 0;
    uint32_t tPtrInV4 = 0, tPtrInUint = 0, tPtrOutV4 = 0, tPtrImage = 0, tPtrPcUint = 0;
    uint32_t glsl = 0;
    // Variables.
    uint32_t vFragCoord = 0, vFlat = 0, vSmooth = 0, vTriangle = 0, vOut = 0, vPush = 0;
    std::array<uint32_t, kTextureSlots> vTex{};
    std::array<uint32_t, kShaderRegisters> r_{};
    std::array<uint32_t, kTextureSlots> width_{}, height_{};

    uint32_t u32(uint32_t v) { return m_.constant(tUint, v); }
    uint32_t i32(int32_t v) { return m_.constant(tInt, static_cast<uint32_t>(v)); }
    uint32_t f32(float v) { return m_.constant(tFloat, std::bit_cast<uint32_t>(v)); }

    uint32_t op(uint32_t opcode, uint32_t type, std::initializer_list<uint32_t> args) {
        const uint32_t r = m_.id();
        std::vector<uint32_t> w = {type, r};
        w.insert(w.end(), args);
        m_.code.push_back((static_cast<uint32_t>(w.size() + 1) << 16) | opcode);
        m_.code.insert(m_.code.end(), w.begin(), w.end());
        return r;
    }
    // Float arithmetic: never fused with a neighbour (fma) - same rounding as the reference.
    uint32_t farith(uint32_t opcode, uint32_t a, uint32_t b) {
        const uint32_t r = op(opcode, tFloat, {a, b});
        Module::emit(m_.decorations, Op::Decorate, {r, kDecNoContraction});
        return r;
    }
    uint32_t ext(uint32_t inst, uint32_t type, std::initializer_list<uint32_t> args) {
        const uint32_t r = m_.id();
        std::vector<uint32_t> w = {type, r, glsl, inst};
        w.insert(w.end(), args);
        m_.code.push_back((static_cast<uint32_t>(w.size() + 1) << 16) | Op::ExtInst);
        m_.code.insert(m_.code.end(), w.begin(), w.end());
        return r;
    }
    uint32_t asFloat(uint32_t v) { return op(Op::Bitcast, tFloat, {v}); }
    uint32_t asUint(uint32_t v) { return op(Op::Bitcast, tUint, {v}); }
    uint32_t boolToUint(uint32_t b) { return op(Op::Select, tUint, {b, u32(1), u32(0)}); }
    uint32_t pushConstant(uint32_t index) {
        const uint32_t ptr = op(Op::AccessChain, tPtrPcUint, {vPush, i32(0), i32(static_cast<int32_t>(index))});
        return op(Op::Load, tUint, {ptr});
    }

    void declare() {
        std::vector<uint32_t>& h = m_.header;
        Module::emit(h, Op::Capability, {1});  // Shader
        glsl = m_.id();
        Module::emitString(h, Op::ExtInstImport, {glsl}, "GLSL.std.450", {});
        Module::emit(h, Op::MemoryModel, {0, 1});  // Logical, GLSL450

        std::vector<uint32_t>& g = m_.globals;
        tVoid = m_.id();
        Module::emit(g, Op::TypeVoid, {tVoid});
        tFn = m_.id();
        Module::emit(g, Op::TypeFunction, {tFn, tVoid});
        tBool = m_.id();
        Module::emit(g, Op::TypeBool, {tBool});
        tUint = m_.id();
        Module::emit(g, Op::TypeInt, {tUint, 32, 0});
        tInt = m_.id();
        Module::emit(g, Op::TypeInt, {tInt, 32, 1});
        tFloat = m_.id();
        Module::emit(g, Op::TypeFloat, {tFloat, 32});
        tV2Int = m_.id();
        Module::emit(g, Op::TypeVector, {tV2Int, tInt, 2});
        tV4Float = m_.id();
        Module::emit(g, Op::TypeVector, {tV4Float, tFloat, 4});
        tImage = m_.id();
        Module::emit(g, Op::TypeImage, {tImage, tFloat, 1 /* 2D */, 0, 0, 0, 1 /* sampled */, 0 /* unknown format */});
        tPtrInV4 = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrInV4, kInput, tV4Float});
        tPtrInUint = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrInUint, kInput, tUint});
        tPtrOutV4 = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrOutV4, kOutput, tV4Float});
        tPtrImage = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrImage, kUniformConstant, tImage});
        const uint32_t tArr = m_.id();
        Module::emit(g, Op::TypeArray, {tArr, tUint, u32(16)});
        Module::emit(m_.decorations, Op::Decorate, {tArr, kDecArrayStride, 4});
        const uint32_t tPc = m_.id();
        Module::emit(g, Op::TypeStruct, {tPc, tArr});
        Module::emit(m_.decorations, Op::Decorate, {tPc, kDecBlock});
        Module::emit(m_.decorations, Op::MemberDecorate, {tPc, 0, kDecOffset, 0});
        const uint32_t tPtrPc = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrPc, kPushConstant, tPc});
        tPtrPcUint = m_.id();
        Module::emit(g, Op::TypePointer, {tPtrPcUint, kPushConstant, tUint});

        auto variable = [&](uint32_t ptrType, uint32_t storage) {
            const uint32_t v = m_.id();
            Module::emit(g, Op::Variable, {ptrType, v, storage});
            return v;
        };
        vFragCoord = variable(tPtrInV4, kInput);
        Module::emit(m_.decorations, Op::Decorate, {vFragCoord, kDecBuiltIn, kBuiltInFragCoord});
        vFlat = variable(tPtrInUint, kInput);
        Module::emit(m_.decorations, Op::Decorate, {vFlat, kDecLocation, 0});
        Module::emit(m_.decorations, Op::Decorate, {vFlat, kDecFlat});
        vSmooth = variable(tPtrInV4, kInput);
        Module::emit(m_.decorations, Op::Decorate, {vSmooth, kDecLocation, 1});
        vTriangle = variable(tPtrInUint, kInput);
        Module::emit(m_.decorations, Op::Decorate, {vTriangle, kDecLocation, 2});
        Module::emit(m_.decorations, Op::Decorate, {vTriangle, kDecFlat});
        vOut = variable(tPtrOutV4, kOutput);
        Module::emit(m_.decorations, Op::Decorate, {vOut, kDecLocation, 0});
        vPush = variable(tPtrPc, kPushConstant);
        for (unsigned s = 0; s < kTextureSlots; ++s) {
            vTex[s] = variable(tPtrImage, kUniformConstant);
            Module::emit(m_.decorations, Op::Decorate, {vTex[s], kDecDescriptorSet, 0});
            Module::emit(m_.decorations, Op::Decorate, {vTex[s], kDecBinding, s});
        }
    }

    // FTOI of the reference: NaN -> 0, clamp to [-2^31, 2147483520], truncate.
    uint32_t ftoi(uint32_t fv) {
        const uint32_t nan = op(Op::IsNan, tBool, {fv});
        uint32_t v = op(Op::Select, tFloat, {nan, f32(0.0F), fv});
        const uint32_t lo = f32(-2147483648.0F), hi = f32(2147483520.0F);
        v = op(Op::Select, tFloat, {op(Op::FOrdLessThan, tBool, {v, lo}), lo, v});
        v = op(Op::Select, tFloat, {op(Op::FOrdGreaterThan, tBool, {v, hi}), hi, v});
        return asUint(op(Op::ConvertFToS, tInt, {v}));
    }

    // Packed RGBA8 of a float colour already in [0, 1]: round(c * 255), halves to even.
    uint32_t pack(std::array<uint32_t, 4> channels) {
        uint32_t packed = u32(0);
        for (uint32_t k = 0; k < 4; ++k) {
            const uint32_t scaled = farith(Op::FMul, channels[k], f32(255.0F));
            const uint32_t rounded = ext(kGlslRoundEven, tFloat, {scaled});
            const uint32_t c = op(Op::ConvertFToU, tUint, {rounded});
            packed = op(Op::BitwiseOr, tUint, {packed, op(Op::ShiftLeftLogical, tUint, {c, u32(8 * k)})});
        }
        return packed;
    }

    uint32_t textureSize(unsigned slot, bool height) {
        auto& cache = height ? height_ : width_;
        if (!cache[slot]) cache[slot] = pushConstant(8 + 2 * slot + (height ? 1 : 0));
        return cache[slot];
    }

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
        const uint32_t main = m_.id();
        std::vector<uint32_t> iface = {vFragCoord, vFlat, vSmooth, vTriangle, vOut};
        {
            std::vector<uint32_t> w = {4 /* Fragment */, main};
            const std::string_view name = "main";
            uint32_t word = 0;
            for (std::size_t i = 0; i < name.size(); ++i) word |= uint32_t{static_cast<uint8_t>(name[i])} << (8 * i);
            w.push_back(word);
            w.push_back(0);
            w.insert(w.end(), iface.begin(), iface.end());
            m_.header.push_back((static_cast<uint32_t>(w.size() + 1) << 16) | Op::EntryPoint);
            m_.header.insert(m_.header.end(), w.begin(), w.end());
            Module::emit(m_.header, Op::ExecutionMode, {main, 7 /* OriginUpperLeft */});
        }
        Module::emit(m_.code, Op::Function, {tVoid, main, 0, tFn});
        Module::emit(m_.code, Op::Label, {m_.id()});

        // Inputs.
        const uint32_t frag = op(Op::Load, tV4Float, {vFragCoord});
        const uint32_t fx = op(Op::CompositeExtract, tFloat, {frag, 0}), fy = op(Op::CompositeExtract, tFloat, {frag, 1});
        r_.fill(u32(0));
        r_[0] = op(Op::ConvertFToU, tUint, {fx});
        r_[1] = op(Op::ConvertFToU, tUint, {fy});
        r_[2] = op(Op::Load, tUint, {vTriangle});
        r_[3] = op(Op::Load, tUint, {vFlat});
        const uint32_t smooth = op(Op::Load, tV4Float, {vSmooth});
        for (uint32_t k = 0; k < 4; ++k) r_[4 + k] = asUint(op(Op::CompositeExtract, tFloat, {smooth, k}));
        r_[8] = asUint(fx);
        r_[9] = asUint(fy);
        for (uint32_t k = 0; k < 8; ++k) r_[10 + k] = pushConstant(k);
        uint32_t colour = r_[3];
        uint32_t discard = u32(0);

        for (const Instruction& in : p_.code) {
            const uint32_t a = r_[in.a & 31];
            const uint32_t b = in.b == kImmediateOperand ? u32(in.imm) : r_[in.b & 31];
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
                case sop::Sel:
                    d = op(Op::Select, tUint, {op(Op::INotEqual, tBool, {a, u32(0)}), r_[in.b & 31], r_[in.imm & 31]});
                    break;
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
                    const unsigned s = in.imm;
                    const uint32_t w = op(Op::ConvertUToF, tFloat, {textureSize(s, false)});
                    const uint32_t h = op(Op::ConvertUToF, tFloat, {textureSize(s, true)});
                    const uint32_t x = ftoi(ext(kGlslFloor, tFloat, {farith(Op::FMul, asFloat(a), w)}));
                    const uint32_t y = ftoi(ext(kGlslFloor, tFloat, {farith(Op::FMul, asFloat(b), h)}));
                    d = fetch(s, x, y);
                    break;
                }
                case sop::Unpf: {
                    const uint32_t inv = f32(1.0F / 255.0F);
                    std::array<uint32_t, 4> c{};
                    for (uint32_t k = 0; k < 4; ++k) {
                        const uint32_t ch = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {a, u32(8 * k)}), u32(255)});
                        c[k] = asUint(farith(Op::FMul, op(Op::ConvertUToF, tFloat, {ch}), inv));
                    }
                    for (uint32_t k = 0; k < 4; ++k) r_[in.d + k] = c[k];
                    continue;
                }
                case sop::Out: colour = a; continue;
                case sop::Outf: {
                    std::array<uint32_t, 4> c{};
                    for (uint32_t k = 0; k < 4; ++k) {
                        uint32_t v = asFloat(r_[in.a + k]);
                        const uint32_t bad = op(Op::LogicalOr, tBool, {op(Op::IsNan, tBool, {v}), op(Op::FOrdLessThan, tBool, {v, f32(0.0F)})});
                        v = op(Op::Select, tFloat, {bad, f32(0.0F), v});
                        v = op(Op::Select, tFloat, {op(Op::FOrdGreaterThan, tBool, {v, f32(1.0F)}), f32(1.0F), v});
                        c[k] = v;
                    }
                    colour = pack(c);
                    continue;
                }
                case sop::Discard:
                    discard = op(Op::Select, tUint, {op(Op::INotEqual, tBool, {a, u32(0)}), u32(1), discard});
                    continue;
                default: continue;
            }
            r_[in.d & 31] = d;
        }

        // Output: each channel k / 255 (the RGBA8 conversion gives k back exactly).
        std::array<uint32_t, 4> ch{};
        for (uint32_t k = 0; k < 4; ++k) {
            const uint32_t c = op(Op::BitwiseAnd, tUint, {op(Op::ShiftRightLogical, tUint, {colour, u32(8 * k)}), u32(255)});
            ch[k] = farith(Op::FMul, op(Op::ConvertUToF, tFloat, {c}), f32(1.0F / 255.0F));
        }
        const uint32_t out = op(Op::CompositeConstruct, tV4Float, {ch[0], ch[1], ch[2], ch[3]});
        if (p_.discards) {
            const uint32_t kill = m_.id(), store = m_.id(), merge = m_.id();
            const uint32_t cond = op(Op::INotEqual, tBool, {discard, u32(0)});
            Module::emit(m_.code, Op::SelectionMerge, {merge, 0});
            Module::emit(m_.code, Op::BranchConditional, {cond, kill, store});
            Module::emit(m_.code, Op::Label, {kill});
            Module::emit(m_.code, Op::Kill, {});
            Module::emit(m_.code, Op::Label, {store});
            Module::emit(m_.code, Op::Store, {vOut, out});
            Module::emit(m_.code, Op::Branch, {merge});
            Module::emit(m_.code, Op::Label, {merge});
        } else {
            Module::emit(m_.code, Op::Store, {vOut, out});
        }
        Module::emit(m_.code, Op::Return, {});
        Module::emit(m_.code, Op::FunctionEnd, {});
    }
};

}  // namespace

std::vector<uint32_t> translateToSpirv(const ShaderProgram& program) { return Translator(program).run(); }

}  // namespace ps5v::gpu
