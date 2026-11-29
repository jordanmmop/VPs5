#include "gpu/ShaderIsa.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <limits>

namespace ps5v::gpu {

namespace {

enum class Form : uint8_t {
    None,      // NOP, ENDREP
    Imm,       // d, imm (MOVI)
    Unary,     // d, a
    Binary,    // d, a, b (b may be the immediate)
    Select,    // d, a, b, c = imm
    Texture,   // d, a, b, slot = imm
    Unpack,    // d..d+3, a
    Out,       // a
    OutF,      // a..a+3
    Rep,       // count = imm
    Cond,      // a (IF, BREAK)
    Loop,      // count = imm
    Unknown,
};

Form formOf(uint8_t op) {
    using namespace sop;
    switch (op) {
        case Nop: case EndRep: case Else: case EndIf: case EndLoop: return Form::None;
        case If: case Break: return Form::Cond;
        case Loop: return Form::Loop;
        case Movi: return Form::Imm;
        case Mov: case Fsqrt: case Ffloor: case Fabs: case Itof: case Ftoi: return Form::Unary;
        case Iadd: case Isub: case Imul: case Iand: case Ior: case Ixor: case Shl: case Shr: case Sar: case Imin:
        case Imax: case Udiv: case Urem: case Ilt: case Ult: case Ieq: case Fadd: case Fsub: case Fmul: case Fdiv:
        case Fmin: case Fmax: case Flt: case Feq: return Form::Binary;
        case Sel: return Form::Select;
        case Tex: case Texf: return Form::Texture;
        case Unpf: return Form::Unpack;
        case Out: case Discard: return Form::Out;
        case Outf: return Form::OutF;
        case Rep: return Form::Rep;
        default: return Form::Unknown;
    }
}

bool isFloat(uint8_t op) {
    return (op >= sop::Fadd && op <= sop::Ftoi) || op == sop::Texf || op == sop::Unpf || op == sop::Outf;
}

inline float f(uint32_t v) { return std::bit_cast<float>(v); }
inline uint32_t u(float v) { return std::bit_cast<uint32_t>(v); }

// Float -> int32: NaN gives 0, out-of-range values are clamped, then truncated.
inline uint32_t ftoi(float x) {
    if (std::isnan(x)) return 0;
    if (x < -2147483648.0F) x = -2147483648.0F;
    if (x > 2147483520.0F) x = 2147483520.0F;  // largest float below 2^31
    return static_cast<uint32_t>(static_cast<int32_t>(x));
}

}  // namespace

std::string_view shaderOpcodeName(uint8_t op) {
    using namespace sop;
    switch (op) {
        case Nop: return "NOP"; case Movi: return "MOVI"; case Mov: return "MOV";
        case Iadd: return "IADD"; case Isub: return "ISUB"; case Imul: return "IMUL"; case Iand: return "IAND";
        case Ior: return "IOR"; case Ixor: return "IXOR"; case Shl: return "SHL"; case Shr: return "SHR";
        case Sar: return "SAR"; case Imin: return "IMIN"; case Imax: return "IMAX"; case Udiv: return "UDIV";
        case Urem: return "UREM"; case Ilt: return "ILT"; case Ult: return "ULT"; case Ieq: return "IEQ";
        case Sel: return "SEL"; case Fadd: return "FADD"; case Fsub: return "FSUB"; case Fmul: return "FMUL";
        case Fdiv: return "FDIV"; case Fmin: return "FMIN"; case Fmax: return "FMAX"; case Flt: return "FLT";
        case Feq: return "FEQ"; case Fsqrt: return "FSQRT"; case Ffloor: return "FFLOOR"; case Fabs: return "FABS";
        case Itof: return "ITOF"; case Ftoi: return "FTOI"; case Tex: return "TEX"; case Texf: return "TEXF";
        case Unpf: return "UNPF"; case Out: return "OUT"; case Outf: return "OUTF"; case Discard: return "DISCARD";
        case Rep: return "REP"; case EndRep: return "ENDREP"; case If: return "IF"; case Else: return "ELSE";
        case EndIf: return "ENDIF"; case Loop: return "LOOP"; case Break: return "BREAK"; case EndLoop: return "ENDLOOP";
        default: return "?";
    }
}

std::string buildShaderProgram(std::span<const uint32_t> words, ShaderProgram& out) {
    out = ShaderProgram{};
    if (words.size() % 2 != 0) return "programme : nombre de mots impair (2 mots par instruction)";
    const std::size_t count = words.size() / 2;
    if (count == 0) return "programme vide";
    if (count > kMaxProgramInstructions) {
        return std::format("programme de {} instructions (au plus {})", count, kMaxProgramInstructions);
    }
    std::vector<Instruction> body;  // inside the current REP
    uint32_t repCount = 0;
    std::size_t repAt = 0;
    bool inRep = false;
    // Nesting of IF / LOOP as written (REP bodies must be balanced on their own).
    struct Open {
        uint8_t op;      // If (Else once its ELSE is seen), Loop, Rep
        std::size_t at;  // instruction index as written
    };
    std::vector<Open> open;
    auto depth = [&open] {
        return std::count_if(open.begin(), open.end(), [](const Open& o) { return o.op != sop::Rep; });
    };
    auto append = [&](const Instruction& in) -> std::string {
        if (out.code.size() >= kMaxUnrolledInstructions) {
            return std::format("programme trop long une fois deroule (au plus {} instructions)", kMaxUnrolledInstructions);
        }
        out.code.push_back(in);
        return {};
    };
    for (std::size_t i = 0; i < count; ++i) {
        const uint32_t w = words[2 * i];
        Instruction in{static_cast<uint8_t>(w >> 24), static_cast<uint8_t>(w >> 16), static_cast<uint8_t>(w >> 8),
                       static_cast<uint8_t>(w), words[2 * i + 1]};
        const std::string where = std::format("instruction {} ({})", i, shaderOpcodeName(in.op));
        auto reg = [](uint8_t r) { return r < kShaderRegisters; };
        switch (formOf(in.op)) {
            case Form::Unknown: return std::format("instruction {} : opcode de shader 0x{:02X} inconnu", i, in.op);
            case Form::None: break;
            case Form::Imm:
                if (!reg(in.d)) return where + " : registre de destination hors de r0..r31";
                break;
            case Form::Unary:
                if (!reg(in.d) || !reg(in.a)) return where + " : registre hors de r0..r31";
                break;
            case Form::Binary:
                if (!reg(in.d) || !reg(in.a) || (!reg(in.b) && in.b != kImmediateOperand)) {
                    return where + " : registre hors de r0..r31";
                }
                break;
            case Form::Select:
                if (!reg(in.d) || !reg(in.a) || !reg(in.b) || in.imm >= kShaderRegisters) {
                    return where + " : registre hors de r0..r31";
                }
                break;
            case Form::Texture:
                if (!reg(in.d) || !reg(in.a) || !reg(in.b)) return where + " : registre hors de r0..r31";
                if (in.imm >= kTextureSlots) return std::format("{} : emplacement de texture {} (0 a 3)", where, in.imm);
                out.textureMask |= 1U << in.imm;
                break;
            case Form::Unpack:
                if (in.d > kShaderRegisters - 4 || !reg(in.a)) return where + " : registres hors de r0..r31";
                break;
            case Form::Out:
                if (!reg(in.a)) return where + " : registre hors de r0..r31";
                break;
            case Form::OutF:
                if (in.a > kShaderRegisters - 4) return where + " : registres hors de r0..r31";
                break;
            case Form::Rep:
                if (inRep) return where + " : REP imbrique (non pris en charge)";
                if (in.imm < 1 || in.imm > 64) return std::format("{} : {} repetitions (1 a 64)", where, in.imm);
                inRep = true;
                repCount = in.imm;
                repAt = i;
                body.clear();
                open.push_back({sop::Rep, i});
                continue;
            case Form::Cond:
                if (!reg(in.a)) return where + " : registre hors de r0..r31";
                if (in.op == sop::If) {
                    if (depth() >= static_cast<long>(kMaxNesting)) {
                        return std::format("{} : plus de {} niveaux de IF / LOOP imbriques", where, kMaxNesting);
                    }
                    open.push_back({sop::If, i});
                } else if (std::none_of(open.begin(), open.end(), [](const Open& o) { return o.op == sop::Loop; })) {
                    return std::format("instruction {} : BREAK hors de toute boucle", i);
                }
                break;
            case Form::Loop:
                if (in.imm < 1 || in.imm > kMaxLoopIterations) {
                    return std::format("{} : au plus {} iterations (1 a {})", where, in.imm, kMaxLoopIterations);
                }
                if (depth() >= static_cast<long>(kMaxNesting)) {
                    return std::format("{} : plus de {} niveaux de IF / LOOP imbriques", where, kMaxNesting);
                }
                open.push_back({sop::Loop, i});
                break;
        }
        if (in.op == sop::Else || in.op == sop::EndIf || in.op == sop::EndLoop) {
            const bool ok = !open.empty() && (in.op == sop::EndLoop ? open.back().op == sop::Loop
                                                                    : (open.back().op == sop::If ||
                                                                       (in.op == sop::EndIf && open.back().op == sop::Else)));
            if (!ok) {
                const char* expected = in.op == sop::EndLoop ? "LOOP" : "IF";
                if (!open.empty() && open.back().op == sop::Rep) {
                    return std::format("instruction {} : {} sans {} dans le bloc REP de l'instruction {}", i,
                                       shaderOpcodeName(in.op), expected, open.back().at);
                }
                return std::format("instruction {} : {} sans {}", i, shaderOpcodeName(in.op), expected);
            }
            if (in.op == sop::Else) {
                open.back().op = sop::Else;
            } else {
                open.pop_back();
            }
            out.controlFlow = true;
        }
        if (in.op == sop::EndRep) {
            if (!inRep) return std::format("instruction {} : ENDREP sans REP", i);
            if (open.back().op != sop::Rep) {
                return std::format("instruction {} : ENDREP alors que le {} de l'instruction {} n'est pas ferme", i,
                                   open.back().op == sop::Loop ? "LOOP" : "IF", open.back().at);
            }
            open.pop_back();
            for (uint32_t k = 0; k < repCount; ++k) {
                for (const Instruction& b : body) {
                    if (std::string e = append(b); !e.empty()) return e;
                }
            }
            inRep = false;
            continue;
        }
        if (in.op == sop::Nop) continue;
        if (isFloat(in.op)) out.usesFloat = true;
        if (in.op == sop::Discard) out.discards = true;
        if (inRep) {
            body.push_back(in);
        } else if (std::string e = append(in); !e.empty()) {
            return e;
        }
    }
    if (inRep) return std::format("REP de l'instruction {} sans ENDREP", repAt);
    if (!open.empty()) {
        return std::format("{} de l'instruction {} sans {}", open.back().op == sop::Loop ? "LOOP" : "IF", open.back().at,
                           open.back().op == sop::Loop ? "ENDLOOP" : "ENDIF");
    }
    // Jump targets on the unrolled code (balanced by the checks above) and worst case.
    out.target.assign(out.code.size(), 0);
    {
        std::vector<uint32_t> stack;        // indices of open IF / LOOP
        std::vector<uint64_t> multiplier = {1};
        std::vector<std::vector<uint32_t>> breaks;  // per open loop
        for (uint32_t k = 0; k < out.code.size(); ++k) {
            const Instruction& in = out.code[k];
            out.worstCase += multiplier.back();
            switch (in.op) {
                case sop::If: stack.push_back(k); break;
                case sop::Else:
                    out.target[stack.back()] = k + 1;
                    stack.back() = k;
                    break;
                case sop::EndIf:
                    out.target[stack.back()] = k;
                    stack.pop_back();
                    break;
                case sop::Loop:
                    stack.push_back(k);
                    breaks.emplace_back();
                    multiplier.push_back(std::min<uint64_t>(multiplier.back() * in.imm, kMaxDynamicInstructions + 1));
                    break;
                case sop::Break: breaks.back().push_back(k); break;
                case sop::EndLoop:
                    out.target[stack.back()] = k;
                    out.target[k] = stack.back();
                    for (uint32_t b : breaks.back()) out.target[b] = k;
                    breaks.pop_back();
                    stack.pop_back();
                    multiplier.pop_back();
                    break;
                default: break;
            }
            if (out.worstCase > kMaxDynamicInstructions) break;
        }
        if (out.worstCase > kMaxDynamicInstructions) {
            return std::format("programme trop couteux : plus de {} instructions executees par pixel dans le pire cas",
                               kMaxDynamicInstructions);
        }
    }
    // Float inputs r4..r9 read before being written make the program a float one.
    // Only writes outside IF / LOOP are certain to happen: conservative.
    std::array<bool, kShaderRegisters> written{};
    auto read = [&](uint8_t r) {
        if (r >= 4 && r <= 9 && !written[r]) out.usesFloat = true;
    };
    int level = 0;
    for (const Instruction& in : out.code) {
        if (in.op == sop::If || in.op == sop::Loop) ++level;
        if (in.op == sop::EndIf || in.op == sop::EndLoop) --level;
        switch (formOf(in.op)) {
            case Form::Cond: read(in.a); break;
            case Form::Unary: read(in.a); break;
            case Form::Binary:
                read(in.a);
                if (in.b != kImmediateOperand) read(in.b);
                break;
            case Form::Select:
                read(in.a);
                read(in.b);
                read(static_cast<uint8_t>(in.imm));
                break;
            case Form::Texture: read(in.a); read(in.b); break;
            case Form::Unpack: case Form::Out: read(in.a); break;
            case Form::OutF:
                for (uint8_t k = 0; k < 4; ++k) read(static_cast<uint8_t>(in.a + k));
                break;
            default: break;
        }
        if (level > 0) continue;
        if (in.op == sop::Unpf) {
            for (uint8_t k = 0; k < 4; ++k) written[in.d + k] = true;
        } else if (formOf(in.op) != Form::Out && formOf(in.op) != Form::OutF && formOf(in.op) != Form::None &&
                   formOf(in.op) != Form::Cond && formOf(in.op) != Form::Loop) {
            written[in.d] = true;
        }
    }
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const Instruction& in : out.code) {
        for (uint32_t v : {uint32_t{in.op} << 24 | uint32_t{in.d} << 16 | uint32_t{in.a} << 8 | in.b, in.imm}) {
            for (int k = 0; k < 4; ++k) h = (h ^ ((v >> (8 * k)) & 0xFF)) * 0x100000001b3ULL;
        }
    }
    out.hash = h;
    return {};
}

ShaderResult runShader(const ShaderProgram& p, const ShaderPixel& in, const ShaderTextures& textures) {
    std::array<uint32_t, kShaderRegisters> r{};
    r[0] = in.x;
    r[1] = in.y;
    r[2] = in.triangle;
    r[3] = in.flat;
    for (int k = 0; k < 4; ++k) r[4 + static_cast<std::size_t>(k)] = u(in.smooth[static_cast<std::size_t>(k)]);
    r[8] = u(static_cast<float>(in.x) + 0.5F);
    r[9] = u(static_cast<float>(in.y) + 0.5F);
    for (std::size_t k = 0; k < 8; ++k) r[10 + k] = in.constants[k];
    ShaderResult res{in.flat, false};
    auto fetch = [&](unsigned slot, uint32_t x, uint32_t y) -> uint32_t {
        const uint32_t w = textures.width[slot], h = textures.height[slot];
        if (w == 0 || h == 0) return 0;
        return textures.texel(slot, x % w, y % h);
    };
    std::array<uint32_t, kMaxNesting> counters{};  // iterations of the open loops
    unsigned loops = 0;
    for (std::size_t pc = 0; pc < p.code.size(); ++pc) {
        const Instruction& i = p.code[pc];
        switch (i.op) {  // control flow
            case sop::If:
                if (r[i.a] == 0) pc = p.target[pc] - 1;  // to the ELSE part or the ENDIF
                continue;
            case sop::Else: pc = p.target[pc] - 1; continue;  // end of the IF part
            case sop::EndIf: continue;
            case sop::Loop:
                counters[loops++] = 0;
                if (i.imm == 0) pc = p.target[pc];
                continue;
            case sop::Break:
                if (r[i.a] != 0) {
                    --loops;
                    pc = p.target[pc];  // past the ENDLOOP (loop's own increment skipped)
                }
                continue;
            case sop::EndLoop:
                if (++counters[loops - 1] < p.code[p.target[pc]].imm) {
                    pc = p.target[pc];  // next iteration: the body follows the LOOP
                } else {
                    --loops;
                }
                continue;
            default: break;
        }
        const uint32_t a = r[i.a];
        const uint32_t b = i.b == kImmediateOperand ? i.imm : r[i.b & 31];
        uint32_t& d = r[i.d & 31];
        switch (i.op) {
            case sop::Movi: d = i.imm; break;
            case sop::Mov: d = a; break;
            case sop::Iadd: d = a + b; break;
            case sop::Isub: d = a - b; break;
            case sop::Imul: d = a * b; break;
            case sop::Iand: d = a & b; break;
            case sop::Ior: d = a | b; break;
            case sop::Ixor: d = a ^ b; break;
            case sop::Shl: d = a << (b & 31); break;
            case sop::Shr: d = a >> (b & 31); break;
            case sop::Sar: d = static_cast<uint32_t>(static_cast<int32_t>(a) >> (b & 31)); break;
            case sop::Imin: d = static_cast<int32_t>(b) < static_cast<int32_t>(a) ? b : a; break;
            case sop::Imax: d = static_cast<int32_t>(a) < static_cast<int32_t>(b) ? b : a; break;
            case sop::Udiv: d = b == 0 ? 0 : a / b; break;
            case sop::Urem: d = b == 0 ? 0 : a % b; break;
            case sop::Ilt: d = static_cast<int32_t>(a) < static_cast<int32_t>(b) ? 1 : 0; break;
            case sop::Ult: d = a < b ? 1 : 0; break;
            case sop::Ieq: d = a == b ? 1 : 0; break;
            case sop::Sel: d = a != 0 ? r[i.b & 31] : r[i.imm & 31]; break;
            case sop::Fadd: d = u(f(a) + f(b)); break;
            case sop::Fsub: d = u(f(a) - f(b)); break;
            case sop::Fmul: d = u(f(a) * f(b)); break;
            case sop::Fdiv: d = u(f(a) / f(b)); break;
            case sop::Fmin: d = f(b) < f(a) ? b : a; break;
            case sop::Fmax: d = f(a) < f(b) ? b : a; break;
            case sop::Flt: d = f(a) < f(b) ? 1 : 0; break;
            case sop::Feq: d = f(a) == f(b) ? 1 : 0; break;
            case sop::Fsqrt: d = u(std::sqrt(f(a))); break;
            case sop::Ffloor: d = u(std::floor(f(a))); break;
            case sop::Fabs: d = a & 0x7FFFFFFFU; break;
            case sop::Itof: d = u(static_cast<float>(static_cast<int32_t>(a))); break;
            case sop::Ftoi: d = ftoi(f(a)); break;
            case sop::Tex: d = fetch(i.imm, a, b); break;
            case sop::Texf: {
                const unsigned s = i.imm;
                const uint32_t x = ftoi(std::floor(f(a) * static_cast<float>(textures.width[s])));
                const uint32_t y = ftoi(std::floor(f(b) * static_cast<float>(textures.height[s])));
                d = fetch(s, x, y);
                break;
            }
            case sop::Unpf: {
                const float inv = 1.0F / 255.0F;  // constant, then a correctly rounded product
                for (unsigned k = 0; k < 4; ++k) r[i.d + k] = u(static_cast<float>((a >> (8 * k)) & 0xFF) * inv);
                break;
            }
            case sop::Out: res.colour = a; break;
            case sop::Outf: {
                uint32_t c = 0;
                for (unsigned k = 0; k < 4; ++k) {
                    float v = f(r[i.a + k]);
                    if (std::isnan(v) || v < 0.0F) v = 0.0F;
                    if (v > 1.0F) v = 1.0F;
                    c |= static_cast<uint32_t>(std::nearbyint(v * 255.0F)) << (8 * k);  // halves to even
                }
                res.colour = c;
                break;
            }
            case sop::Discard:
                if (a != 0) res.discarded = true;
                break;
            default: break;
        }
    }
    return res;
}

}  // namespace ps5v::gpu
