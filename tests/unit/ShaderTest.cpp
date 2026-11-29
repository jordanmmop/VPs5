// Experimental pixel shaders (v0.9): the invented PVS instruction set, its
// reference interpreter, its translation to SPIR-V and the Vulkan execution
// compared pixel by pixel with the reference.

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "gpu/ShaderIsa.h"
#include "gpu/SoftwareGpu.h"
#include "gpu/SpirvShader.h"
#include "gpu/VulkanGpu.h"
#include "GpuTestSupport.h"

using namespace ps5v;
using namespace ps5v::gpu;
using namespace ps5v::gpu::test;

namespace {

uint32_t bits(float v) { return std::bit_cast<uint32_t>(v); }

struct Asm {
    std::vector<uint32_t> w;
    Asm& op(uint8_t o, uint8_t d = 0, uint8_t a = 0, uint8_t b = 0, uint32_t imm = 0) {
        w.push_back(uint32_t{o} << 24 | uint32_t{d} << 16 | uint32_t{a} << 8 | b);
        w.push_back(imm);
        return *this;
    }
    Asm& movi(uint8_t d, uint32_t v) { return op(sop::Movi, d, 0, 0, v); }
    Asm& ri(uint8_t o, uint8_t d, uint8_t a, uint32_t imm) { return op(o, d, a, kImmediateOperand, imm); }
};

ShaderProgram build(const Asm& a) {
    ShaderProgram p;
    const std::string why = buildShaderProgram(a.w, p);
    EXPECT_EQ(why, "");
    return p;
}

// Value of register `reg` at the end of the program (OUT appended).
uint32_t value(Asm a, uint8_t reg, const ShaderPixel& in = {}, const ShaderTextures& t = {}) {
    a.op(sop::Out, 0, reg);
    return runShader(build(a), in, t).colour;
}

// A 3 x 2 texture whose texel (x, y) is 0xAA0000xy.
ShaderTextures smallTexture() {
    ShaderTextures t;
    t.width[1] = 3;
    t.height[1] = 2;
    t.texel = [](unsigned, uint32_t x, uint32_t y) { return 0xAA000000U | (x << 4) | y; };
    return t;
}

// spirv-val, if present (PS5V_SPIRV_VAL overrides the name).
std::string spirvValidator() {
    const char* env = std::getenv("PS5V_SPIRV_VAL");
    const std::string tool = env ? env : "spirv-val";
#if defined(_WIN32)
    const std::string probe = "\"" + tool + "\" --version >NUL 2>&1";
#else
    const std::string probe = "\"" + tool + "\" --version >/dev/null 2>&1";
#endif
    return std::system(probe.c_str()) == 0 ? tool : std::string{};
}

int programCount(int fallback) {
    const char* env = std::getenv("PS5V_SHADER_PROGRAMS");
    return env ? std::max(1, std::atoi(env)) : fallback;
}

// ---------------------------------------------------------------------------
// Random programs.
//   Integer: integer instructions, TEX, SEL, DISCARD, OUT; never reads r4..r9
//   (interpolated and float inputs), so every executor must give the same bits.
//   Float: registers are typed (integer or float) so that float bit patterns
//   only reach integers through the instructions that define it (FTOI, FLT,
//   FEQ, OUTF): a NaN's payload, which IEEE leaves free, never shows, nor
//   (in the fold) the sign of a zero, which Vulkan does not keep. "hard"
//   adds FDIV, FSQRT and the interpolated inputs r4..r7, whose precision
//   Vulkan does not fix.
// ---------------------------------------------------------------------------
struct ProgramGenerator {
    ProgramGenerator(Rng& r, bool withFloats, bool withHard, unsigned mask, bool withFold, bool withControl = false)
        : rng(r), floats(withFloats), hard(withHard), textureMask(mask), fold(withFold), control(withControl) {}
    Rng& rng;
    bool floats = false;
    bool hard = false;
    unsigned textureMask = 0b0111;  // slots with a texture bound
    bool fold = false;              // fold every register into the output colour
    bool control = false;           // IF / ELSE / LOOP / BREAK (v0.10)

    std::vector<uint32_t> words;
    // 'i' or 'f'; 'x' once a register may hold either (after a branch or a loop): never read.
    std::array<char, kShaderRegisters> kind{};
    // Open constructs. Inside a loop or a REP block a write must keep the register's type (or
    // go to an 'x' register), so that a later iteration reads the type the generator assumed.
    struct Frame {
        bool loop = false, hasElse = false;
        std::array<char, kShaderRegisters> before{}, thenKinds{};
    };
    std::vector<Frame> frames;
    bool inRep = false;
    bool repeating() const {
        return inRep || std::any_of(frames.begin(), frames.end(), [](const Frame& f) { return f.loop; });
    }
    bool fits(uint8_t d, char k) const { return !repeating() || kind[d] == k || kind[d] == 'x'; }
    // A destination for a result of type k: d itself when it fits, else another one (0xFF: none).
    uint8_t fitting(uint8_t d, char k) {
        for (int tries = 0; tries < 64 && !fits(d, k); ++tries) d = dest();
        return fits(d, k) ? d : 0xFF;
    }
    static void merge(std::array<char, kShaderRegisters>& into, const std::array<char, kShaderRegisters>& other) {
        for (std::size_t r = 0; r < into.size(); ++r) {
            if (into[r] != other[r]) into[r] = 'x';
        }
    }

    uint32_t immediate() {
        switch (rng() % 6) {
            case 0: return rng() % 8;
            case 1: return rng() % 64;
            case 2: {
                constexpr uint32_t special[] = {0, 1, 31, 32, 33, 255, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFF00FF00};
                return special[rng() % std::size(special)];
            }
            default: return rng();
        }
    }
    bool readable(uint8_t r, char k) const {
        if (kind[r] != k) return false;
        if (!floats && r >= 4 && r <= 9) return false;  // integer programs never read the float inputs
        return !(floats && !hard && r >= 4 && r <= 7);
    }
    uint8_t pick(char k) {
        for (int tries = 0; tries < 64; ++tries) {
            const uint8_t r = static_cast<uint8_t>(rng() % kShaderRegisters);
            if (readable(r, k)) return r;
        }
        for (uint8_t r = 0; r < kShaderRegisters; ++r) {
            if (readable(r, k)) return r;
        }
        return k == 'i' ? 0 : 8;  // r0 is an integer, r8 a float
    }
    uint8_t dest() {
        const uint8_t r = rng() % 4 ? static_cast<uint8_t>(18 + rng() % 14) : static_cast<uint8_t>(rng() % kShaderRegisters);
        return (r >= 4 && r <= 9) ? static_cast<uint8_t>(20 + r) : r;
    }
    void emit(uint8_t o, uint8_t d, uint8_t a, uint8_t b, uint32_t imm) {
        words.push_back(uint32_t{o} << 24 | uint32_t{d} << 16 | uint32_t{a} << 8 | b);
        words.push_back(imm);
    }
    void integerInstruction() {
        static constexpr uint8_t ops[] = {sop::Iadd, sop::Isub, sop::Imul, sop::Iand, sop::Ior, sop::Ixor, sop::Shl, sop::Shr,
                                          sop::Sar, sop::Imin, sop::Imax, sop::Udiv, sop::Urem, sop::Ilt, sop::Ult, sop::Ieq};
        uint8_t d = dest();
        const unsigned which = rng() % 10;
        const char k = which == 2 && floats && rng() % 2 ? 'f' : 'i';
        if ((d = fitting(d, k)) == 0xFF) return;
        switch (which) {
            case 0: emit(sop::Movi, d, 0, 0, immediate()); break;
            case 1: emit(sop::Mov, d, pick('i'), 0, 0); break;
            case 2: {
                emit(sop::Sel, d, pick('i'), pick(k), pick(k));
                kind[d] = k;
                return;
            }
            case 3:
                if (textureMask) {
                    unsigned slot = rng() % kTextureSlots;
                    emit(sop::Tex, d, pick('i'), pick('i'), slot);
                    break;
                }
                [[fallthrough]];
            default: {
                const uint8_t o = ops[rng() % std::size(ops)];
                if (rng() % 3 == 0) {
                    emit(o, d, pick('i'), kImmediateOperand, immediate());
                } else {
                    emit(o, d, pick('i'), pick('i'), 0);
                }
            }
        }
        kind[d] = 'i';
    }
    void floatInstruction() {
        static constexpr uint8_t soft[] = {sop::Fadd, sop::Fsub, sop::Fmul, sop::Fmin, sop::Fmax};
        uint8_t d = dest();
        const unsigned which = rng() % 9;
        const char k = which == 3 || which == 6 || which == 8 ? 'i' : 'f';
        if (which != 7 && (d = fitting(d, k)) == 0xFF) return;
        switch (which) {
            case 0: case 1: case 2: {
                const uint8_t o = hard && rng() % 4 == 0 ? sop::Fdiv : soft[rng() % std::size(soft)];
                emit(o, d, pick('f'), pick('f'), 0);
                kind[d] = 'f';
                break;
            }
            case 3:
                emit(rng() % 2 ? sop::Flt : sop::Feq, d, pick('f'), pick('f'), 0);
                kind[d] = 'i';
                break;
            case 4: {
                const uint8_t o = hard && rng() % 3 == 0 ? sop::Fsqrt : (rng() % 2 ? sop::Ffloor : sop::Fabs);
                emit(o, d, pick('f'), 0, 0);
                kind[d] = 'f';
                break;
            }
            case 5:
                emit(sop::Itof, d, pick('i'), 0, 0);
                kind[d] = 'f';
                break;
            case 6:
                emit(sop::Ftoi, d, pick('f'), 0, 0);
                kind[d] = 'i';
                break;
            case 7: {
                const uint8_t base = static_cast<uint8_t>(18 + rng() % 11);  // r18..r28 -> up to r31
                for (uint8_t j = 0; j < 4; ++j) {
                    if (!fits(static_cast<uint8_t>(base + j), 'f')) return;
                }
                emit(sop::Unpf, base, pick('i'), 0, 0);
                for (uint8_t j = 0; j < 4; ++j) kind[base + j] = 'f';
                break;
            }
            default:
                emit(sop::Texf, d, pick('f'), pick('f'), rng() % kTextureSlots);
                kind[d] = 'i';
                break;
        }
    }
    void open(bool loop) {
        Frame f;
        f.loop = loop;
        f.before = kind;
        frames.push_back(f);
        if (loop) {
            emit(sop::Loop, 0, 0, 0, 1 + rng() % 6);
        } else {
            emit(sop::If, 0, pick('i'), 0, 0);
        }
    }
    void close() {
        Frame f = frames.back();
        frames.pop_back();
        if (f.loop) {
            emit(sop::EndLoop, 0, 0, 0, 0);
            merge(kind, f.before);
        } else {
            emit(sop::EndIf, 0, 0, 0, 0);
            merge(kind, f.hasElse ? f.thenKinds : f.before);
        }
    }
    // One structural step: open, ELSE, BREAK or close (only constructs opened in the current REP block).
    void structure(std::size_t base) {
        const bool inLoop = std::any_of(frames.begin(), frames.end(), [](const Frame& f) { return f.loop; });
        switch (rng() % 5) {
            case 0:
            case 1:
                if (frames.size() < 4) open(rng() % 2 == 0);
                break;
            case 2:
                if (frames.size() > base && !frames.back().loop && !frames.back().hasElse) {
                    frames.back().hasElse = true;
                    frames.back().thenKinds = kind;
                    kind = frames.back().before;
                    emit(sop::Else, 0, 0, 0, 0);
                }
                break;
            case 3:
                if (inLoop) emit(sop::Break, 0, pick('i'), 0, 0);
                break;
            default:
                if (frames.size() > base) close();
                break;
        }
    }
    std::vector<uint32_t> generate() {
        words.clear();
        frames.clear();
        inRep = false;
        kind.fill('i');
        for (uint8_t r = 4; r <= 9; ++r) kind[r] = 'f';
        if (floats) {
            for (uint8_t r = 14; r <= 17; ++r) kind[r] = 'f';  // constants c4..c7 are floats in these tests
        }
        const unsigned count = 1 + rng() % 40;
        const unsigned repAt = rng() % 3 == 0 ? rng() % count : count;
        unsigned repEnd = count;
        std::size_t repBase = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (i == repAt) {
                emit(sop::Rep, 0, 0, 0, 1 + rng() % 8);
                repEnd = std::min(count, i + 1 + rng() % 6);
                inRep = true;
                repBase = frames.size();
            }
            if (control && rng() % 4 == 0) structure(inRep ? repBase : 0);
            if (rng() % 16 == 0) {
                emit(sop::Discard, 0, pick('i'), 0, 0);  // condition is often 0: pixels mostly kept
            } else if (floats && rng() % 2) {
                floatInstruction();
            } else {
                integerInstruction();
            }
            if (i + 1 == repEnd && repAt < count) {
                while (frames.size() > repBase) close();
                emit(sop::EndRep, 0, 0, 0, 0);
                inRep = false;
            }
        }
        while (!frames.empty()) close();
        if (fold) {  // every register reaches the colour: acc = acc * 0x9E3779B1 + r
            const uint8_t acc = 19, t = 18;  // overwritten only now
            emit(sop::Movi, acc, 0, 0, 0x12345678);
            for (uint8_t r = 0; r < kShaderRegisters; ++r) {
                if (r == acc || r == t || (r >= 4 && r <= 9 && (!floats || (!hard && r <= 7)))) continue;
                uint8_t src = r;
                if (kind[r] != 'i') {
                    // The exact bits, except NaN (free payload) and -0 (Vulkan does not keep the
                    // sign of zero without SignedZeroInfNanPreserve), both replaced by 0. Integer
                    // test, exact everywhere: u = bits << 1 drops the sign; u - 1 < 0xFF000000
                    // (unsigned, wrapping) excludes u = 0 (+-0) and u > 0xFF000000 (NaN).
                    emit(sop::Shl, t, r, kImmediateOperand, 1);
                    emit(sop::Isub, t, t, kImmediateOperand, 1);
                    emit(sop::Ult, t, t, kImmediateOperand, 0xFF000000);  // 1: neither zero nor NaN
                    emit(sop::Sel, t, t, r, t);                            // r, or r[t] = t = 0
                    src = t;
                }
                emit(sop::Imul, acc, acc, kImmediateOperand, 0x9E3779B1);
                emit(sop::Iadd, acc, acc, src, 0);
            }
            emit(sop::Out, 0, acc, 0, 0);
            return words;
        }
        // Output: OUTF of four float registers when possible, else OUT of an integer one.
        if (floats && rng() % 2) {
            for (unsigned a = 0; a + 3 < kShaderRegisters; ++a) {
                const uint8_t at = static_cast<uint8_t>((a + rng()) % (kShaderRegisters - 3));
                if (kind[at] == 'f' && kind[at + 1] == 'f' && kind[at + 2] == 'f' && kind[at + 3] == 'f' &&
                    (hard || at + 3 < 4 || at > 7)) {
                    emit(sop::Outf, 0, at, 0, 0);
                    return words;
                }
            }
        }
        if (rng() % 8) emit(sop::Out, 0, pick('i'), 0, 0);
        return words;
    }
};

std::array<uint32_t, 8> constantsFor(Rng& rng, bool floats) {
    std::array<uint32_t, 8> c{};
    for (std::size_t k = 0; k < 8; ++k) c[k] = rng();
    if (floats) {
        for (std::size_t k = 4; k < 8; ++k) c[k] = bits(static_cast<float>(static_cast<int>(rng() % 2001) - 1000) / 250.0F);
    }
    return c;
}

// Both executors with the same surfaces: 0 = destination, 1..3 = textures.
struct Executors {
    SoftwareGpu reference;
    std::unique_ptr<VulkanGpu> vulkan;
    static constexpr uint32_t kW = 96, kH = 64;

    explicit Executors(Rng& rng) : vulkan(VulkanGpu::create().value()) {
        const uint32_t sizes[4][2] = {{kW, kH}, {7, 5}, {64, 32}, {1, 1}};
        for (unsigned id = 0; id < 4; ++id) {
            each([&](Backend& b) { b.createSurface(id, sizes[id][0], sizes[id][1]); });
            if (id == 0) continue;
            std::vector<uint8_t> px(std::size_t{sizes[id][0]} * sizes[id][1] * 4);
            for (auto& v : px) v = static_cast<uint8_t>(rng());
            each([&](Backend& b) { b.upload(id, {0, 0, sizes[id][0], sizes[id][1]}, px); });
        }
    }
    template <typename F>
    void each(F&& f) {
        f(static_cast<Backend&>(reference));
        f(static_cast<Backend&>(*vulkan));
    }
    struct Outcome {
        uint64_t differing = 0;
        unsigned maxDifference = 0;
    };
    static constexpr int32_t kW16 = kW * 16, kH16 = kH * 16;
    // Draws with the program, returns the destination of both executors.
    std::pair<std::vector<uint8_t>, std::vector<uint8_t>> render(unsigned id, const ShaderProgram& program, const ProgramDraw& d,
                                                                 const std::vector<Vertex>& v, uint32_t background) {
        each([&](Backend& b) { b.loadProgram(id, program); });
        each([&](Backend& b) { b.clear(0, {0, 0, kW, kH}, background); });
        each([&](Backend& b) { b.drawProgram(d, v); });
        each([](Backend& b) { b.finish(); });
        return {reference.image(0), vulkan->image(0)};
    }
    // Draws the program over the whole destination plus a few random triangles, compares.
    Outcome run(unsigned id, const ShaderProgram& program, Rng& rng, bool floats) {
        ProgramDraw d;
        d.surface = 0;
        d.program = id;
        d.textures = {1, 2, 3, kNoTexture};
        std::shuffle(d.textures.begin(), d.textures.end(), rng.engine);
        d.constants = constantsFor(rng, floats);
        constexpr int32_t W = kW16, H = kH16;
        std::vector<Vertex> v = {{0, 0, rng()}, {W, 0, rng()}, {0, H, rng()}, {W, 0, rng()}, {W, H, rng()}, {0, H, rng()}};
        for (int t = 0; t < 9; ++t) {
            v.push_back({static_cast<int32_t>(rng() % (W + 320)) - 160, static_cast<int32_t>(rng() % (H + 320)) - 160, rng()});
        }
        const auto [a, b] = render(id, program, d, v, rng());
        Outcome o;
        for (std::size_t i = 0; i < a.size(); i += 4) {
            unsigned diff = 0;
            for (std::size_t k = 0; k < 4; ++k) diff = std::max(diff, static_cast<unsigned>(std::abs(int{a[i + k]} - int{b[i + k]})));
            if (diff) {
                ++o.differing;
                o.maxDifference = std::max(o.maxDifference, diff);
            }
        }
        return o;
    }
};

std::string vulkanUnavailable() {
    auto v = VulkanGpu::create();
    return v ? std::string{} : v.error();
}

std::string disassemble(const std::vector<uint32_t>& w) {
    std::string s;
    for (std::size_t i = 0; i + 1 < w.size(); i += 2) {
        s += std::format("  {} d={} a={} b={} imm=0x{:X}\n", shaderOpcodeName(static_cast<uint8_t>(w[i] >> 24)), (w[i] >> 16) & 0xFF,
                         (w[i] >> 8) & 0xFF, w[i] & 0xFF, w[i + 1]);
    }
    return s;
}

}  // namespace

// ---------------------------------------------------------------------------
// Validation: every malformed program is refused with the reason.
// ---------------------------------------------------------------------------
TEST(ShaderIsaTest, MalformedProgramsAreRefusedWithAReason) {
    struct Case {
        std::string name;
        std::vector<uint32_t> words;
        std::string expected;
    };
    std::vector<Case> cases;
    cases.push_back({"vide", {}, "programme vide"});
    cases.push_back({"mots impairs", {0x01000000}, "impair"});
    cases.push_back({"opcode inconnu", Asm{}.op(0x7E).w, "opcode de shader 0x7E inconnu"});
    cases.push_back({"registre 32", Asm{}.movi(32, 1).w, "hors de r0..r31"});
    cases.push_back({"source 40", Asm{}.op(sop::Iadd, 1, 40, 2).w, "hors de r0..r31"});
    cases.push_back({"SEL troisieme registre", Asm{}.op(sop::Sel, 1, 2, 3, 32).w, "hors de r0..r31"});
    cases.push_back({"texture 4", Asm{}.op(sop::Tex, 1, 0, 1, 4).w, "emplacement de texture 4"});
    cases.push_back({"UNPF r29", Asm{}.op(sop::Unpf, 29, 0).w, "hors de r0..r31"});
    cases.push_back({"OUTF r30", Asm{}.op(sop::Outf, 0, 30).w, "hors de r0..r31"});
    cases.push_back({"REP 0", Asm{}.op(sop::Rep, 0, 0, 0, 0).op(sop::EndRep).w, "0 repetitions"});
    cases.push_back({"REP 65", Asm{}.op(sop::Rep, 0, 0, 0, 65).op(sop::EndRep).w, "65 repetitions"});
    cases.push_back({"REP imbrique", Asm{}.op(sop::Rep, 0, 0, 0, 2).op(sop::Rep, 0, 0, 0, 2).w, "imbrique"});
    cases.push_back({"ENDREP seul", Asm{}.op(sop::EndRep).w, "ENDREP sans REP"});
    cases.push_back({"REP sans fin", Asm{}.op(sop::Rep, 0, 0, 0, 2).op(sop::Nop).w, "sans ENDREP"});
    Asm tooMany;
    for (int i = 0; i < 257; ++i) tooMany.op(sop::Nop);
    cases.push_back({"257 instructions", tooMany.w, "257 instructions"});
    Asm unrolled;
    unrolled.op(sop::Rep, 0, 0, 0, 64);
    for (int i = 0; i < 65; ++i) unrolled.ri(sop::Iadd, 20, 20, 1);
    unrolled.op(sop::EndRep);
    cases.push_back({"trop long deroule", unrolled.w, "deroule"});
    // Control flow (v0.10).
    cases.push_back({"ELSE seul", Asm{}.op(sop::Else).w, "instruction 0 : ELSE sans IF"});
    cases.push_back({"ENDIF seul", Asm{}.op(sop::Nop).op(sop::EndIf).w, "instruction 1 : ENDIF sans IF"});
    cases.push_back({"ENDLOOP seul", Asm{}.op(sop::EndLoop).w, "ENDLOOP sans LOOP"});
    cases.push_back({"ENDLOOP ferme un IF", Asm{}.op(sop::If, 0, 1).op(sop::EndLoop).w, "ENDLOOP sans LOOP"});
    cases.push_back({"deux ELSE", Asm{}.op(sop::If, 0, 1).op(sop::Else).op(sop::Else).op(sop::EndIf).w, "ELSE sans IF"});
    cases.push_back({"BREAK hors boucle", Asm{}.op(sop::If, 0, 1).op(sop::Break, 0, 2).op(sop::EndIf).w,
                     "instruction 1 : BREAK hors de toute boucle"});
    cases.push_back({"IF sans fin", Asm{}.op(sop::If, 0, 1).op(sop::Nop).w, "IF de l'instruction 0 sans ENDIF"});
    cases.push_back({"LOOP sans fin", Asm{}.op(sop::Loop, 0, 0, 0, 3).w, "LOOP de l'instruction 0 sans ENDLOOP"});
    cases.push_back({"LOOP 0", Asm{}.op(sop::Loop, 0, 0, 0, 0).op(sop::EndLoop).w, "au plus 0 iterations"});
    cases.push_back({"LOOP 65537", Asm{}.op(sop::Loop, 0, 0, 0, 65537).op(sop::EndLoop).w, "au plus 65537 iterations"});
    cases.push_back({"IF registre 32", Asm{}.op(sop::If, 0, 32).op(sop::EndIf).w, "hors de r0..r31"});
    Asm deep;
    for (int k = 0; k < 9; ++k) deep.op(sop::If, 0, 1);
    for (int k = 0; k < 9; ++k) deep.op(sop::EndIf);
    cases.push_back({"9 niveaux", deep.w, "instruction 8 (IF) : plus de 8 niveaux"});
    cases.push_back({"IF ouvert dans un REP", Asm{}.op(sop::Rep, 0, 0, 0, 2).op(sop::If, 0, 1).op(sop::EndRep).op(sop::EndIf).w,
                     "instruction 2 : ENDREP alors que le IF de l'instruction 1 n'est pas ferme"});
    cases.push_back({"ENDIF d'un IF exterieur au REP", Asm{}.op(sop::If, 0, 1).op(sop::Rep, 0, 0, 0, 2).op(sop::EndIf).op(sop::EndRep).w,
                     "instruction 2 : ENDIF sans IF dans le bloc REP de l'instruction 1"});
    Asm costly;  // 65536 x 65536 iterations
    costly.op(sop::Loop, 0, 0, 0, 65536).op(sop::Loop, 0, 0, 0, 65536).ri(sop::Iadd, 20, 20, 1).op(sop::EndLoop).op(sop::EndLoop);
    cases.push_back({"trop couteux", costly.w, "programme trop couteux : plus de 1048576 instructions"});
    Asm unrolledCost;  // the worst case counts the unrolled code: 64 x 9 x 2000 > 2^20
    unrolledCost.op(sop::Loop, 0, 0, 0, 2000).op(sop::Rep, 0, 0, 0, 64);
    for (int k = 0; k < 9; ++k) unrolledCost.ri(sop::Iadd, 20, 20, 1);
    unrolledCost.op(sop::EndRep).op(sop::EndLoop);
    cases.push_back({"trop couteux une fois deroule", unrolledCost.w, "programme trop couteux"});
    for (const Case& c : cases) {
        ShaderProgram p;
        const std::string why = buildShaderProgram(c.words, p);
        EXPECT_NE(why.find(c.expected), std::string::npos) << c.name << " : " << why;
    }
    // Limits accepted: 8 levels, 65536 iterations, exactly 2^20 instructions in the worst case.
    Asm eight;
    for (int k = 0; k < 7; ++k) eight.op(sop::If, 0, 1);
    eight.op(sop::Loop, 0, 0, 0, 65536);
    for (int k = 0; k < 13; ++k) eight.ri(sop::Iadd, 20, 20, 1);
    eight.op(sop::Break, 0, 20).op(sop::EndLoop);  // LOOP + 15 x 65536 + ... checked below
    for (int k = 0; k < 7; ++k) eight.op(sop::EndIf);
    ShaderProgram p;
    EXPECT_EQ(buildShaderProgram(eight.w, p), "");
    EXPECT_EQ(p.worstCase, 7 + 1 + 15ULL * 65536 + 7);
    EXPECT_TRUE(p.controlFlow);
}

// ---------------------------------------------------------------------------
// Reference semantics, instruction by instruction (expected values computed
// by hand or with numpy float32, not with the interpreter itself).
// ---------------------------------------------------------------------------
TEST(ShaderIsaTest, IntegerInstructionsFollowTheDefinition) {
    EXPECT_EQ(value(Asm{}.movi(20, 7).ri(sop::Udiv, 21, 20, 0), 21), 0U);
    EXPECT_EQ(value(Asm{}.movi(20, 7).ri(sop::Urem, 21, 20, 0), 21), 0U);
    EXPECT_EQ(value(Asm{}.movi(20, 0xFFFFFFFF).ri(sop::Udiv, 21, 20, 2), 21), 0x7FFFFFFFU);
    EXPECT_EQ(value(Asm{}.movi(20, 1).ri(sop::Shl, 21, 20, 33), 21), 2U);  // shift count masked to 5 bits
    EXPECT_EQ(value(Asm{}.movi(20, 0x80000000).ri(sop::Shr, 21, 20, 63), 21), 1U);
    EXPECT_EQ(value(Asm{}.movi(20, 0x80000000).ri(sop::Sar, 21, 20, 31), 21), 0xFFFFFFFFU);
    EXPECT_EQ(value(Asm{}.movi(20, 0xFFFFFFFF).ri(sop::Imin, 21, 20, 1), 21), 0xFFFFFFFFU);
    EXPECT_EQ(value(Asm{}.movi(20, 0xFFFFFFFF).ri(sop::Imax, 21, 20, 1), 21), 1U);
    EXPECT_EQ(value(Asm{}.movi(20, 0xFFFFFFFF).ri(sop::Ult, 21, 20, 1), 21), 0U);
    EXPECT_EQ(value(Asm{}.movi(20, 0xFFFFFFFF).ri(sop::Ilt, 21, 20, 1), 21), 1U);
    EXPECT_EQ(value(Asm{}.movi(20, 0x10000).op(sop::Imul, 21, 20, 20), 21), 0U);  // wraps
    EXPECT_EQ(value(Asm{}.movi(20, 5).ri(sop::Ieq, 21, 20, 5), 21), 1U);
    // SEL d, cond, if-true, if-false (register number in the immediate).
    EXPECT_EQ(value(Asm{}.movi(20, 1).movi(21, 111).movi(22, 222).op(sop::Sel, 23, 20, 21, 22), 23), 111U);
    EXPECT_EQ(value(Asm{}.movi(20, 0).movi(21, 111).movi(22, 222).op(sop::Sel, 23, 20, 21, 22), 23), 222U);
    // REP unrolls its body.
    EXPECT_EQ(value(Asm{}.op(sop::Rep, 0, 0, 0, 3).ri(sop::Iadd, 20, 20, 5).op(sop::EndRep), 20), 15U);
    // Inputs.
    ShaderPixel in;
    in.x = 12;
    in.y = 34;
    in.triangle = 5;
    in.flat = 0x11223344;
    in.constants = {100, 101, 102, 103, 104, 105, 106, 107};
    EXPECT_EQ(value(Asm{}, 0, in), 12U);
    EXPECT_EQ(value(Asm{}, 1, in), 34U);
    EXPECT_EQ(value(Asm{}, 2, in), 5U);
    EXPECT_EQ(value(Asm{}, 3, in), 0x11223344U);
    EXPECT_EQ(value(Asm{}, 17, in), 107U);
    EXPECT_EQ(value(Asm{}, 8, in), bits(12.5F));
    EXPECT_EQ(value(Asm{}, 31, in), 0U);
    EXPECT_EQ(runShader(build(Asm{}.op(sop::Nop)), in, {}).colour, 0x11223344U);  // initial output: flat colour
}

TEST(ShaderIsaTest, FloatInstructionsFollowTheDefinition) {
    const float nan = std::bit_cast<float>(0x7FC00000U);
    auto f2 = [](uint8_t o, float a, float b) {
        return value(Asm{}.movi(20, bits(a)).movi(21, bits(b)).op(o, 22, 20, 21), 22);
    };
    auto f1 = [](uint8_t o, float a) { return value(Asm{}.movi(20, bits(a)).op(o, 22, 20), 22); };
    EXPECT_EQ(f2(sop::Fadd, 0.1F, 0.2F), 0x3E99999AU);
    EXPECT_EQ(f2(sop::Fmul, 3.0F, -0.5F), bits(-1.5F));
    EXPECT_EQ(f2(sop::Fsub, 1.0F, 1.0F), 0U);
    // FMIN / FMAX: compare then select, the first operand when unordered.
    EXPECT_EQ(f2(sop::Fmin, nan, 1.0F), 0x7FC00000U);
    EXPECT_EQ(f2(sop::Fmin, 1.0F, nan), bits(1.0F));
    EXPECT_EQ(f2(sop::Fmax, -0.0F, 0.0F), bits(-0.0F));  // -0 < 0 is false
    EXPECT_EQ(f2(sop::Flt, 1.0F, nan), 0U);
    EXPECT_EQ(f2(sop::Feq, -0.0F, 0.0F), 1U);
    EXPECT_EQ(f1(sop::Ffloor, -0.5F), bits(-1.0F));
    EXPECT_EQ(f1(sop::Fabs, -0.0F), 0U);
    EXPECT_EQ(f1(sop::Fsqrt, 16.0F), bits(4.0F));
    // FTOI: truncation, NaN -> 0, clamped to the int32 range.
    EXPECT_EQ(f1(sop::Ftoi, -1.75F), 0xFFFFFFFFU);
    EXPECT_EQ(f1(sop::Ftoi, nan), 0U);
    EXPECT_EQ(f1(sop::Ftoi, 1e10F), 0x7FFFFF80U);
    EXPECT_EQ(f1(sop::Ftoi, -1e10F), 0x80000000U);
    EXPECT_EQ(value(Asm{}.movi(20, 16777217).op(sop::Itof, 22, 20), 22), 0x4B800000U);  // round to nearest even
    EXPECT_EQ(value(Asm{}.movi(20, 0x80000000).op(sop::Itof, 22, 20), 22), bits(-2147483648.0F));
    // UNPF: channel x float(1/255).
    Asm u;
    u.movi(20, 0x80FF0001).op(sop::Unpf, 24, 20);
    EXPECT_EQ(value(u, 24), 0x3B808081U);  // R = 0x01
    EXPECT_EQ(value(u, 25), 0U);           // G = 0x00
    EXPECT_EQ(value(u, 26), bits(1.0F));   // B = 0xFF
    EXPECT_EQ(value(u, 27), 0x3F008081U);  // A = 0x80
    // OUTF: NaN and negatives -> 0, above 1 -> 255, x 255 rounded to nearest.
    Asm o;
    o.movi(20, bits(0.5F)).movi(21, bits(1.5F)).movi(22, bits(-1.0F)).movi(23, 0x7FC00000).op(sop::Outf, 0, 20);
    EXPECT_EQ(runShader(build(o), {}, {}).colour, 0x0000FF80U);
}

TEST(ShaderIsaTest, ControlFlowFollowsTheDefinition) {
    ShaderPixel in;
    in.x = 5;
    // IF / ELSE on r0 (5 != 0) and on r31 (0).
    EXPECT_EQ(value(Asm{}.op(sop::If, 0, 0).movi(20, 1).op(sop::Else).movi(20, 2).op(sop::EndIf), 20, in), 1U);
    EXPECT_EQ(value(Asm{}.op(sop::If, 0, 31).movi(20, 1).op(sop::Else).movi(20, 2).op(sop::EndIf), 20, in), 2U);
    EXPECT_EQ(value(Asm{}.movi(20, 7).op(sop::If, 0, 31).movi(20, 1).op(sop::EndIf), 20, in), 7U);
    // LOOP n: n iterations without BREAK.
    EXPECT_EQ(value(Asm{}.op(sop::Loop, 0, 0, 0, 10).ri(sop::Iadd, 20, 20, 3).op(sop::EndLoop), 20), 30U);
    // BREAK when r20 reaches 4: the instructions after the BREAK are skipped in that iteration.
    Asm b;
    b.op(sop::Loop, 0, 0, 0, 100).ri(sop::Iadd, 20, 20, 1).ri(sop::Ieq, 21, 20, 4).op(sop::Break, 0, 21);
    b.ri(sop::Iadd, 22, 22, 10).op(sop::EndLoop);
    EXPECT_EQ(value(b, 20), 4U);
    EXPECT_EQ(value(b, 22), 30U);
    // Nested loops: the inner counter restarts at each outer iteration; BREAK leaves the inner loop only.
    Asm n;
    n.op(sop::Loop, 0, 0, 0, 3).op(sop::Loop, 0, 0, 0, 5).ri(sop::Iadd, 20, 20, 1).ri(sop::Ieq, 21, 20, 2);
    n.ri(sop::Iand, 21, 21, 1).op(sop::Break, 0, 21).op(sop::EndLoop).ri(sop::Iadd, 22, 22, 1).op(sop::EndLoop);
    EXPECT_EQ(value(n, 20), 2U + 5 + 5);  // first outer iteration breaks at 2
    EXPECT_EQ(value(n, 22), 3U);
    // BREAK inside an IF inside the loop; DISCARD inside a branch.
    Asm k;
    k.op(sop::Loop, 0, 0, 0, 50).ri(sop::Iadd, 20, 20, 1).ri(sop::Ult, 21, 0, 100).op(sop::If, 0, 21);
    k.ri(sop::Ieq, 23, 20, 7).op(sop::Break, 0, 23).op(sop::EndIf).op(sop::EndLoop);
    EXPECT_EQ(value(k, 20, in), 7U);
    EXPECT_TRUE(runShader(build(Asm{}.op(sop::If, 0, 0).op(sop::Discard, 0, 0).op(sop::EndIf)), in, {}).discarded);
    EXPECT_FALSE(runShader(build(Asm{}.op(sop::If, 0, 31).op(sop::Discard, 0, 0).op(sop::EndIf)), in, {}).discarded);
    // REP around control flow is unrolled with it.
    Asm r;
    r.op(sop::Rep, 0, 0, 0, 3).op(sop::Loop, 0, 0, 0, 2).ri(sop::Iadd, 20, 20, 1).op(sop::EndLoop).op(sop::EndRep);
    EXPECT_EQ(value(r, 20), 6U);
    // A register written only in a branch does not make a float input "written".
    EXPECT_TRUE(build(Asm{}.op(sop::If, 0, 0).movi(4, 1).op(sop::EndIf).op(sop::Out, 0, 4)).usesFloat);
}

TEST(ShaderIsaTest, TexturesWrapAndDiscardDropsThePixel) {
    const ShaderTextures t = smallTexture();
    EXPECT_EQ(value(Asm{}.movi(20, 4).movi(21, 5).op(sop::Tex, 22, 20, 21, 1), 22, {}, t), 0xAA000011U);
    EXPECT_EQ(value(Asm{}.movi(20, 0xFFFFFFFF).movi(21, 0).op(sop::Tex, 22, 20, 21, 1), 22, {}, t), 0xAA000000U);
    EXPECT_EQ(value(Asm{}.movi(20, 1).op(sop::Tex, 22, 20, 20, 0), 22, {}, t), 0U);  // empty slot reads 0
    EXPECT_EQ(value(Asm{}.movi(20, bits(0.999F)).movi(21, bits(0.5F)).op(sop::Texf, 22, 20, 21, 1), 22, {}, t),
              0xAA000021U);
    // TEXF: floor(-0.3) = -1 -> 0xFFFFFFFF, then unsigned modulo: 0xFFFFFFFF % 3 = 0.
    EXPECT_EQ(value(Asm{}.movi(20, bits(-0.1F)).movi(21, 0).op(sop::Texf, 22, 20, 21, 1), 22, {}, t), 0xAA000000U);
    EXPECT_FALSE(runShader(build(Asm{}.op(sop::Discard, 0, 25)), {}, {}).discarded);
    EXPECT_TRUE(runShader(build(Asm{}.movi(25, 2).op(sop::Discard, 0, 25)), {}, {}).discarded);
    ShaderProgram p = build(Asm{}.op(sop::Discard, 0, 25).op(sop::Tex, 1, 0, 0, 2).op(sop::Fadd, 1, 1, 1));
    EXPECT_TRUE(p.discards);
    EXPECT_EQ(p.textureMask, 0b100U);
    EXPECT_TRUE(p.usesFloat);
    EXPECT_FALSE(build(Asm{}.ri(sop::Iadd, 4, 0, 1).op(sop::Out, 0, 4)).usesFloat);  // r4 written before read
    EXPECT_TRUE(build(Asm{}.op(sop::Out, 0, 9)).usesFloat);                          // float input read
}

// ---------------------------------------------------------------------------
// SPIR-V: the translation of every opcode and of random programs is a valid
// Vulkan module for spirv-val (skipped if the validator is absent).
// ---------------------------------------------------------------------------
TEST(ShaderSpirvTest, TranslatedProgramsAreValidModules) {
    const std::string validator = spirvValidator();
    if (validator.empty()) GTEST_SKIP() << "spirv-val introuvable (PS5V_SPIRV_VAL pour l'indiquer)";
    Rng rng(909);
    std::vector<std::vector<uint32_t>> programs;
    Asm every;  // every opcode at least once
    every.movi(20, 3).op(sop::Mov, 21, 20).op(sop::Rep, 0, 0, 0, 2);
    for (uint8_t o = sop::Iadd; o <= sop::Ieq; ++o) every.op(o, 22, 20, 21).ri(o, 23, 22, 7);
    every.op(sop::EndRep).op(sop::Sel, 24, 22, 20, 21);
    for (uint8_t o = sop::Fadd; o <= sop::Feq; ++o) every.op(o, 25, 8, 9);
    for (uint8_t o = sop::Fsqrt; o <= sop::Ftoi; ++o) every.op(o, 26, 25);
    every.op(sop::Tex, 27, 0, 1, 0).op(sop::Texf, 27, 4, 5, 3).op(sop::Unpf, 28, 27).op(sop::Discard, 0, 24);
    every.op(sop::Out, 0, 27).op(sop::Outf, 0, 28);
    // ... and every control-flow construct, nested.
    every.op(sop::Loop, 0, 0, 0, 4).op(sop::If, 0, 0).op(sop::Loop, 0, 0, 0, 3).op(sop::Break, 0, 1).op(sop::EndLoop);
    every.op(sop::Else).op(sop::Break, 0, 2).op(sop::EndIf).op(sop::EndLoop);
    programs.push_back(every.w);
    // A texture read first inside an IF, then after it (dominance of the texture size).
    programs.push_back(Asm{}.ri(sop::Iand, 20, 0, 1).op(sop::If, 0, 20).op(sop::Tex, 21, 0, 1, 2).op(sop::EndIf)
                           .op(sop::Tex, 22, 1, 0, 2).op(sop::Out, 0, 22).w);
    const int n = programCount(48);
    for (int i = 0; i < n; ++i) {
        ProgramGenerator g(rng, i % 2 == 1, i % 4 == 3, 0b0111, i % 3 != 0, i % 5 < 3);
        programs.push_back(g.generate());
    }
    const auto dir = std::filesystem::temp_directory_path() / std::format("ps5v-spirv-{}", rng());
    std::filesystem::create_directories(dir);
    int invalid = 0;
    for (std::size_t i = 0; i < programs.size(); ++i) {
        ShaderProgram p;
        ASSERT_EQ(buildShaderProgram(programs[i], p), "") << disassemble(programs[i]);
        const std::vector<uint32_t> spirv = translateToSpirv(p);
        const auto file = dir / std::format("p{}.spv", i);
        std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(spirv.data()),
                                                    static_cast<std::streamsize>(spirv.size() * 4));
        const std::string cmd = std::format("\"{}\" --target-env vulkan1.0 \"{}\"", validator, file.string());
        if (std::system(cmd.c_str()) != 0) {
            ++invalid;
            ADD_FAILURE() << "module SPIR-V invalide pour le programme " << i << " :\n" << disassemble(programs[i]);
        }
    }
    std::filesystem::remove_all(dir);
    std::cout << std::format("[ shaders ] {} programmes traduits en SPIR-V, {} refuses par spirv-val\n", programs.size(), invalid);
}

// ---------------------------------------------------------------------------
// Vulkan against the reference interpreter, pixel by pixel.
// ---------------------------------------------------------------------------
TEST(ShaderVulkanTest, IntegerProgramsGiveIdenticalPixels) {
    if (const std::string why = vulkanUnavailable(); !why.empty()) GTEST_SKIP() << why;
    Rng rng(4242);
    Executors e(rng);
    const int n = programCount(96);
    uint64_t compared = 0, differing = 0;
    for (int i = 0; i < n; ++i) {
        ProgramGenerator g(rng, false, false, 0b0111, i % 4 != 0);
        const std::vector<uint32_t> words = g.generate();
        ShaderProgram p;
        ASSERT_EQ(buildShaderProgram(words, p), "");
        ASSERT_FALSE(p.usesFloat) << disassemble(words);
        const auto o = e.run(static_cast<unsigned>(i) % kMaxPrograms, p, rng, false);
        compared += uint64_t{Executors::kW} * Executors::kH;
        differing += o.differing;
        EXPECT_EQ(o.differing, 0U) << "programme " << i << " (ecart max " << o.maxDifference << ") :\n" << disassemble(words);
    }
    std::cout << std::format("[ shaders ] {} programmes entiers aleatoires : {} pixels compares, {} differents\n", n, compared,
                             differing);
}

TEST(ShaderVulkanTest, FloatProgramsDifferenceIsMeasured) {
    if (const std::string why = vulkanUnavailable(); !why.empty()) GTEST_SKIP() << why;
    for (const bool hard : {false, true}) {
        Rng rng(hard ? 31337 : 1789);
        Executors e(rng);
        const int n = programCount(48);
        uint64_t compared = 0, differing = 0;
        unsigned worst = 0, programsDiffering = 0;
        for (int i = 0; i < n; ++i) {
            ProgramGenerator g(rng, true, hard, 0b0111, !hard && i % 4 != 0);
            const std::vector<uint32_t> words = g.generate();
            ShaderProgram p;
            ASSERT_EQ(buildShaderProgram(words, p), "");
            const auto o = e.run(static_cast<unsigned>(i) % kMaxPrograms, p, rng, true);
            compared += uint64_t{Executors::kW} * Executors::kH;
            differing += o.differing;
            worst = std::max(worst, o.maxDifference);
            programsDiffering += o.differing ? 1 : 0;
        }
        std::cout << std::format(
            "[ shaders ] {} programmes flottants aleatoires ({}) : {} pixels compares, {} differents ({:.4f} %), "
            "{} programmes concernes, ecart max {}\n",
            n, hard ? "avec FDIV, FSQRT et couleurs interpolees" : "add/sub/mul/min/max/floor/conversions", compared,
            differing, 100.0 * static_cast<double>(differing) / static_cast<double>(compared), programsDiffering, worst);
    }
}

// ---------------------------------------------------------------------------
// Control flow (v0.10): random programs with IF / ELSE / LOOP / BREAK nested up
// to 4 levels (integer ones must be identical), and hand-written programs whose
// number of iterations depends on the pixel.
// ---------------------------------------------------------------------------
TEST(ShaderVulkanTest, ControlFlowProgramsMatchTheReference) {
    if (const std::string why = vulkanUnavailable(); !why.empty()) GTEST_SKIP() << why;
    for (const int category : {0, 1, 2}) {  // integer, float without FDIV / FSQRT / interpolation, float with
        Rng rng(category == 0 ? 6060 : category == 1 ? 7070 : 8080);
        Executors e(rng);
        const int n = programCount(category == 0 ? 96 : 48);
        uint64_t compared = 0, differing = 0, constructs = 0, worst = 0;
        unsigned maxDifference = 0, programsDiffering = 0;
        for (int i = 0; i < n; ++i) {
            ProgramGenerator g(rng, category > 0, category == 2, 0b0111, category < 2 && i % 4 != 0, true);
            const std::vector<uint32_t> words = g.generate();
            ShaderProgram p;
            ASSERT_EQ(buildShaderProgram(words, p), "") << disassemble(words);
            for (const Instruction& in : p.code) constructs += in.op == sop::If || in.op == sop::Loop ? 1 : 0;
            worst = std::max(worst, p.worstCase);
            const auto o = e.run(static_cast<unsigned>(i) % kMaxPrograms, p, rng, category > 0);
            compared += uint64_t{Executors::kW} * Executors::kH;
            differing += o.differing;
            maxDifference = std::max(maxDifference, o.maxDifference);
            programsDiffering += o.differing ? 1 : 0;
            if (category == 0) {
                EXPECT_EQ(o.differing, 0U) << "programme " << i << " (ecart max " << o.maxDifference << ") :\n" << disassemble(words);
            }
        }
        std::cout << std::format("[ shaders ] {} programmes {} avec branches et boucles ({} IF / LOOP, pire cas {} "
                                 "instructions par pixel) : {} pixels compares, {} differents, {} programmes concernes, "
                                 "ecart max {}\n",
                                 n, category == 0 ? "entiers" : category == 1 ? "flottants (add/sub/mul...)" : "flottants (FDIV, FSQRT, interpolation)",
                                 constructs, worst, compared, differing, programsDiffering, maxDifference);
    }
}

TEST(ShaderVulkanTest, HandWrittenLoopsAndBranchesMatchTheReference) {
    if (const std::string why = vulkanUnavailable(); !why.empty()) GTEST_SKIP() << why;
    Rng rng(99);
    Executors e(rng);
    struct Case {
        std::string name;
        Asm program;
        bool exact;
    };
    std::vector<Case> cases;
    {
        Asm m;  // integer Mandelbrot (12 fractional bits) with a real loop: up to 64 iterations, early exit
        m.ri(sop::Imul, 29, 0, 160).ri(sop::Iadd, 29, 29, static_cast<uint32_t>(-9400));
        m.ri(sop::Imul, 30, 1, 128).ri(sop::Iadd, 30, 30, static_cast<uint32_t>(-4096));
        m.op(sop::Loop, 0, 0, 0, 64);
        m.op(sop::Imul, 24, 20, 20).ri(sop::Sar, 24, 24, 12).op(sop::Imul, 25, 21, 21).ri(sop::Sar, 25, 25, 12);
        m.op(sop::Iadd, 27, 24, 25).ri(sop::Ilt, 28, 27, 4 << 12).ri(sop::Ieq, 28, 28, 0).op(sop::Break, 0, 28);
        m.op(sop::Imul, 26, 20, 21).ri(sop::Sar, 26, 26, 11).op(sop::Iadd, 21, 26, 30);
        m.op(sop::Isub, 20, 24, 25).op(sop::Iadd, 20, 20, 29).ri(sop::Iadd, 22, 22, 1);
        m.op(sop::EndLoop).ri(sop::Imul, 22, 22, 0x00030507).ri(sop::Ior, 22, 22, 0xFF000000).op(sop::Out, 0, 22);
        cases.push_back({"Mandelbrot entier, LOOP 64 + BREAK", m, true});
        Asm f;  // the same in float
        f.op(sop::Itof, 29, 0).ri(sop::Fmul, 29, 29, bits(0.039F)).ri(sop::Fsub, 29, 29, bits(2.3F));
        f.op(sop::Itof, 30, 1).ri(sop::Fmul, 30, 30, bits(0.03125F)).ri(sop::Fsub, 30, 30, bits(1.0F));
        f.op(sop::Loop, 0, 0, 0, 64);
        f.op(sop::Fmul, 24, 20, 20).op(sop::Fmul, 25, 21, 21).op(sop::Fadd, 27, 24, 25).ri(sop::Flt, 28, 27, bits(4.0F));
        f.ri(sop::Ieq, 28, 28, 0).op(sop::Break, 0, 28);
        f.op(sop::Fmul, 26, 20, 21).op(sop::Fadd, 26, 26, 26).op(sop::Fadd, 21, 26, 30);
        f.op(sop::Fsub, 20, 24, 25).op(sop::Fadd, 20, 20, 29).ri(sop::Iadd, 22, 22, 1);
        f.op(sop::EndLoop).ri(sop::Imul, 22, 22, 0x00030507).ri(sop::Ior, 22, 22, 0xFF000000).op(sop::Out, 0, 22);
        cases.push_back({"Mandelbrot flottant, LOOP 64 + BREAK", f, false});
        Asm g;  // greatest common divisor of two texels by subtraction, nested IF / ELSE
        g.op(sop::Tex, 20, 0, 1, 0).ri(sop::Iand, 20, 20, 255).ri(sop::Iadd, 20, 20, 1);
        g.op(sop::Tex, 21, 1, 0, 1).ri(sop::Iand, 21, 21, 255).ri(sop::Iadd, 21, 21, 1);
        g.op(sop::Loop, 0, 0, 0, 600).op(sop::Ieq, 22, 20, 21).op(sop::Break, 0, 22).op(sop::Ult, 23, 20, 21);
        g.op(sop::If, 0, 23).op(sop::Isub, 21, 21, 20).op(sop::Else).op(sop::Isub, 20, 20, 21).op(sop::EndIf);
        g.ri(sop::Iadd, 24, 24, 1).op(sop::EndLoop).ri(sop::Shl, 24, 24, 8).op(sop::Ior, 20, 20, 24).op(sop::Out, 0, 20);
        cases.push_back({"PGCD de deux texels, IF / ELSE dans une boucle", g, true});
        Asm d;  // DISCARD inside nested branches, colour chosen by nested IF
        d.op(sop::Ixor, 20, 0, 1).ri(sop::Iand, 21, 20, 1).ri(sop::Iand, 22, 20, 2).ri(sop::Iand, 23, 20, 12);
        d.op(sop::If, 0, 21).op(sop::If, 0, 22).op(sop::Discard, 0, 23).movi(24, 0xFF0000FF).op(sop::Else);
        d.movi(24, 0xFF00FF00).op(sop::EndIf).op(sop::Else).op(sop::Loop, 0, 0, 0, 8).ri(sop::Iadd, 24, 24, 0x00102030);
        d.ri(sop::Ult, 25, 24, 0x00406080).ri(sop::Ieq, 25, 25, 0).op(sop::Break, 0, 25).op(sop::EndLoop).op(sop::EndIf);
        d.op(sop::Out, 0, 24);
        cases.push_back({"DISCARD et IF imbriques", d, true});
        // Regression (found by the random programs): a texture read first inside an IF, then after
        // it. The translation cached the texture size defined inside the branch, a value that does
        // not dominate the read after the ENDIF: Vulkan returned 0 on every pixel.
        Asm t;
        t.ri(sop::Iand, 20, 0, 1).op(sop::If, 0, 20).op(sop::Tex, 21, 0, 1, 2).op(sop::EndIf);
        t.op(sop::Tex, 22, 1, 0, 2).op(sop::Ixor, 22, 22, 21).op(sop::Out, 0, 22);
        cases.push_back({"texture lue dans un IF puis apres", t, true});
    }
    unsigned id = 0;
    for (Case& c : cases) {
        const ShaderProgram p = build(c.program);
        ProgramDraw d;
        d.program = id;
        d.textures = {1, 2, 3, kNoTexture};
        const std::vector<Vertex> fullscreen = {{0, 0, 0}, {Executors::kW16, 0, 0}, {0, Executors::kH16, 0},
                                                {Executors::kW16, 0, 0}, {Executors::kW16, Executors::kH16, 0},
                                                {0, Executors::kH16, 0}};
        const auto [a, b] = e.render(id, p, d, fullscreen, 0xDEADBEEF);
        id = (id + 1) % kMaxPrograms;
        uint64_t differing = 0;
        for (std::size_t i = 0; i < a.size(); i += 4) differing += std::memcmp(&a[i], &b[i], 4) != 0 ? 1U : 0U;
        std::cout << std::format("[ shaders ] {} : {} pixels sur {} differents (pire cas {} instructions par pixel)\n",
                                 c.name, differing, a.size() / 4, p.worstCase);
        if (c.exact) {
            EXPECT_EQ(differing, 0U) << c.name;
        }
    }
}

// ---------------------------------------------------------------------------
// Each instruction alone, on every pixel of the surface with varied inputs
// (texels of random textures, some special values), its 32-bit result written
// as the pixel: compared bit for bit. A wrong translation of one instruction
// cannot hide here (random programs may overwrite a result before the output).
// FDIV and FSQRT, whose precision Vulkan leaves free, are measured in ulps.
// ---------------------------------------------------------------------------
TEST(ShaderVulkanTest, EachInstructionMatchesTheReference) {
    if (const std::string why = vulkanUnavailable(); !why.empty()) GTEST_SKIP() << why;
    Rng rng(555);
    Executors e(rng);
    // Texture 2 (64 x 32) also holds special values on its first rows.
    {
        std::vector<uint32_t> px(64 * 32);
        constexpr uint32_t special[] = {0, 1, 2, 7, 31, 32, 33, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFF, 0xFFFF0000};
        for (std::size_t i = 0; i < px.size(); ++i) px[i] = i < 64 * 4 ? special[rng() % std::size(special)] : rng();
        e.each([&](Backend& b) {
            b.upload(2, {0, 0, 64, 32}, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(px.data()), px.size() * 4));
        });
    }
    ProgramDraw d;
    d.textures = {kNoTexture, 1, 2, 3};
    d.constants = {0, 0, 0, 0, bits(0.5F), bits(300.0F), bits(7.25F), bits(1.0F / 64.0F)};
    const std::vector<Vertex> fullscreen = {{0, 0, 0x11223344}, {Executors::kW16, 0, 0}, {0, Executors::kH16, 0},
                                            {Executors::kW16, 0, 0x55667788}, {Executors::kW16, Executors::kH16, 0},
                                            {0, Executors::kH16, 0}};
    // Inputs: r20 = texel of texture 1 at (x, y), r21 = texel of texture 2 at (y, x) (integers);
    // r26, r27 = floats with fractions in about [-150, 150] and [-4, 4] built from them.
    auto inputs = [](Asm& a) {
        a.op(sop::Tex, 20, 0, 1, 1).op(sop::Tex, 21, 1, 0, 2);
        a.op(sop::Unpf, 22, 20).op(sop::Fsub, 26, 22, 14).op(sop::Fmul, 26, 26, 15);   // (r - 0.5) * 300
        a.op(sop::Fadd, 26, 26, 23);                                                   // + g
        a.op(sop::Unpf, 22, 21).op(sop::Fsub, 27, 24, 14).op(sop::Fmul, 27, 27, 16);   // (b - 0.5) * 7.25
        a.op(sop::Fadd, 27, 27, 9);                                                    // + y + 0.5
        a.op(sop::Ixor, 29, 20, 21).ri(sop::Iand, 29, 29, 3).ri(sop::Ieq, 29, 29, 0);  // 1 pixel in 4
        a.op(sop::Itof, 30, 21).op(sop::Sel, 27, 29, 30, 27);                          // there: a large float
        a.op(sop::Fmul, 30, 27, 17).op(sop::Ffloor, 30, 30).op(sop::Feq, 30, 27, 8);   // keep r30 harmless
    };
    auto canonical = [](Asm& a, uint8_t r) {  // NaN -> 0 (payload free in IEEE), other bits kept
        a.op(sop::Feq, 18, r, r).ri(sop::Imul, 18, 18, 0xFFFFFFFF).op(sop::Iand, r, r, 18);
    };
    struct Case {
        std::string name;
        Asm program;
        bool ulps = false;  // measured in ulps instead of compared bit for bit
    };
    std::vector<Case> cases;
    for (uint8_t o = sop::Iadd; o <= sop::Ieq; ++o) {
        Asm a;
        inputs(a);
        a.op(o, 28, 20, 21).op(sop::Out, 0, 28);
        cases.push_back({std::string(shaderOpcodeName(o)), a});
        Asm b;  // immediate form
        inputs(b);
        b.ri(o, 28, 20, rng() % 2 ? 31 : 0x80000003).op(sop::Out, 0, 28);
        cases.push_back({std::string(shaderOpcodeName(o)) + " imm", b});
    }
    {
        Asm a;
        inputs(a);
        a.op(sop::Sel, 28, 29, 20, 21).op(sop::Out, 0, 28);
        cases.push_back({"SEL", a});
    }
    for (uint8_t o = sop::Fadd; o <= sop::Feq; ++o) {
        Asm a;
        inputs(a);
        a.op(o, 28, 26, 27);
        canonical(a, 28);
        a.op(sop::Out, 0, 28);
        cases.push_back({std::string(shaderOpcodeName(o)), a, o == sop::Fdiv});
    }
    for (uint8_t o : {sop::Fsqrt, sop::Ffloor, sop::Fabs, sop::Ftoi}) {
        for (const uint8_t src : {uint8_t{26}, uint8_t{27}}) {
            Asm a;
            inputs(a);
            if (o == sop::Fsqrt) a.op(sop::Fabs, src, src);
            a.op(o, 28, src);
            canonical(a, 28);
            a.op(sop::Out, 0, 28);
            cases.push_back({std::format("{} r{}", shaderOpcodeName(o), src), a, o == sop::Fsqrt});
        }
    }
    // The same float instructions on raw 32-bit patterns (denormals, huge values, infinities, NaN):
    // measured only (Vulkan lets a GPU flush denormals, FDIV and FSQRT are not required to be exact).
    // Second variant: denormal operands and results replaced by 0 (sign kept) on both executors,
    // to see whether denormals explain every difference.
    auto flush = [](Asm& a, uint8_t r) {  // r = (exponent == 0) ? r & 0x80000000 : r
        a.ri(sop::Iand, 18, r, 0x7F800000).ri(sop::Ieq, 18, 18, 0).ri(sop::Imul, 18, 18, 0x7FFFFFFF);
        a.ri(sop::Ixor, 18, 18, 0xFFFFFFFF).op(sop::Iand, r, r, 18);
    };
    for (const bool flushed : {false, true}) {
        for (uint8_t o : {sop::Fadd, sop::Fsub, sop::Fmul, sop::Fdiv, sop::Fsqrt, sop::Ffloor, sop::Ftoi}) {
            Asm a;
            inputs(a);
            if (flushed) {
                flush(a, 20);
                flush(a, 21);
            }
            a.op(o, 28, 21, 20);  // r21: texels of the 64 x 32 texture (2048 patterns, special ones included)
            canonical(a, 28);
            if (flushed && o != sop::Ftoi) flush(a, 28);
            a.op(sop::Out, 0, 28);
            cases.push_back({std::format("{} (bits quelconques{})", shaderOpcodeName(o), flushed ? ", denormaux a 0" : ""), a,
                             true});
        }
    }
    {
        Asm a;
        inputs(a);
        a.op(sop::Itof, 28, 20).op(sop::Out, 0, 28);
        cases.push_back({"ITOF", a});
        Asm b;
        inputs(b);
        b.op(sop::Unpf, 22, 20).op(sop::Ixor, 28, 22, 23).op(sop::Ixor, 28, 28, 24).op(sop::Ixor, 28, 28, 25).op(sop::Out, 0, 28);
        cases.push_back({"UNPF", b});
        Asm c;  // OUTF over [-0.25, 1.25): clamping and rounding of every channel
        inputs(c);
        c.op(sop::Unpf, 22, 21).ri(sop::Fmul, 22, 22, bits(1.5F)).ri(sop::Fsub, 22, 22, bits(0.25F));
        c.ri(sop::Fmul, 24, 24, bits(1.5F)).ri(sop::Fsub, 24, 24, bits(0.25F)).op(sop::Outf, 0, 22);
        cases.push_back({"OUTF", c});
        Asm t;  // TEX with wrapping on the 7 x 5 texture, from large coordinates
        inputs(t);
        t.op(sop::Tex, 28, 20, 21, 1).op(sop::Out, 0, 28);
        cases.push_back({"TEX", t});
        Asm empty;  // slot without texture: 0
        inputs(empty);
        empty.op(sop::Tex, 28, 20, 21, 0).op(sop::Out, 0, 28);
        cases.push_back({"TEX vide", empty});
        Asm tf;  // TEXF on the 64 x 32 texture from floats around [-1, 2]
        inputs(tf);
        tf.ri(sop::Fmul, 22, 26, bits(0.01F)).ri(sop::Fmul, 23, 27, bits(0.25F)).op(sop::Texf, 28, 22, 23, 2).op(sop::Out, 0, 28);
        cases.push_back({"TEXF", tf});
        Asm k;  // DISCARD: 1 pixel in 4 keeps the background
        inputs(k);
        k.op(sop::Discard, 0, 29).op(sop::Out, 0, 21);
        cases.push_back({"DISCARD", k});
        for (uint8_t r = 4; r <= 7; ++r) {  // interpolated colour: precision left to the GPU, measured
            Asm interpolated;
            interpolated.op(sop::Out, 0, r);
            cases.push_back({std::format("couleur interpolee r{}", r), interpolated, true});
        }
        Asm f;  // inputs: flat colour, triangle index, pixel centre, constants
        f.op(sop::Ixor, 28, 3, 2).op(sop::Iadd, 28, 28, 8).op(sop::Iadd, 28, 28, 9).op(sop::Ixor, 28, 28, 17).op(sop::Out, 0, 28);
        cases.push_back({"entrees", f});
    }
    unsigned id = 0;
    uint64_t compared = 0;
    for (Case& c : cases) {
        ShaderProgram p = build(c.program);
        d.program = id;
        const auto [a, b] = e.render(id, p, d, fullscreen, 0xDEADBEEF);
        id = (id + 1) % kMaxPrograms;
        uint64_t differing = 0, worstUlps = 0;
        std::string firstDifferences;  // reference / Vulkan bits of the first ones
        for (std::size_t i = 0; i < a.size(); i += 4) {
            uint32_t x = 0, y = 0;
            std::memcpy(&x, &a[i], 4);
            std::memcpy(&y, &b[i], 4);
            if (x == y) continue;
            if (++differing <= 3) firstDifferences += std::format("{}0x{:08X}/0x{:08X}", differing > 1 ? ", " : "", x, y);
            auto ordered = [](uint32_t v) { return (v >> 31) ? -int64_t{v & 0x7FFFFFFF} : int64_t{v}; };
            worstUlps = std::max<uint64_t>(worstUlps, static_cast<uint64_t>(std::llabs(ordered(x) - ordered(y))));
        }
        compared += a.size() / 4;
        if (c.ulps) {
            std::cout << std::format("[ shaders ] {} : {} pixels sur {} differents, ecart max {} ulp{}\n", c.name, differing,
                                     a.size() / 4, worstUlps, differing ? " ; " + firstDifferences : std::string{});
        } else {
            EXPECT_EQ(differing, 0U) << c.name << " : resultats differents (ecart max " << worstUlps << " ulp)\n"
                                     << disassemble(c.program.w);
        }
    }
    std::cout << std::format("[ shaders ] {} programmes d'une instruction : {} pixels compares bit a bit\n", cases.size(),
                             compared);
}

// ---------------------------------------------------------------------------
// Packets LOAD_PROGRAM, DRAW_PROGRAM and PRESENT in the command processor.
// ---------------------------------------------------------------------------
TEST(ShaderCommandsTest, MalformedPacketsAreRefusedExplicitly) {
    const std::vector<uint32_t> good = Asm{}.op(sop::Out, 0, 0).w;
    const std::array<uint32_t, 4> none = {kNoTexture, kNoTexture, kNoTexture, kNoTexture};
    struct Case {
        std::string what;
        Builder b;
        int64_t code;
        std::string message;
    };
    std::vector<Case> cases;
    cases.push_back({"programme sans numero", Builder{}.raw({header(op::LoadProgram, 0)}), kErrInvalid, "numero de programme manquant"});
    cases.push_back({"programme 16", Builder{}.loadProgram(16, good), kErrInvalid, "programme 16 hors limites"});
    cases.push_back({"programme invalide", Builder{}.loadProgram(2, Asm{}.movi(40, 1).w), kErrInvalid,
                     "LOAD_PROGRAM 2 refuse : instruction 0 (MOVI) : registre de destination hors de r0..r31"});
    cases.push_back({"programme non charge", Builder{}.create(0, 8, 8).drawProgram(0, 3, none, {}, 3, kBase), kErrInvalid,
                     "programme 3 non charge"});
    cases.push_back({"lecture et ecriture", Builder{}.create(0, 8, 8).loadProgram(0, good).drawProgram(0, 0, {kNoTexture, 0, kNoTexture, kNoTexture}, {}, 3, kBase),
                     kErrInvalid, "la surface 0 serait lue (texture 1) et dessinee a la fois"});
    cases.push_back({"texture inexistante", Builder{}.create(0, 8, 8).loadProgram(0, good).drawProgram(0, 0, {5, kNoTexture, kNoTexture, kNoTexture}, {}, 3, kBase),
                     kErrInvalid, "texture 0 : surface 5 inexistante"});
    cases.push_back({"destination inexistante", Builder{}.loadProgram(0, good).drawProgram(4, 0, none, {}, 3, kBase), kErrInvalid,
                     "surface 4 inexistante"});
    cases.push_back({"mots de DRAW_PROGRAM", Builder{}.raw({header(op::DrawProgram, 16), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}),
                     kErrInvalid, "17 mots attendus, 16 recus"});
    cases.push_back({"sommets", Builder{}.create(0, 8, 8).loadProgram(0, good).drawProgram(0, 0, none, {}, 4, kBase), kErrInvalid,
                     "multiple de 3"});
    cases.push_back({"sommets illisibles", Builder{}.create(0, 8, 8).loadProgram(0, good).drawProgram(0, 0, none, {}, 3, 0x20),
                     kErrFault, "sommets illisibles"});
    cases.push_back({"present inexistant", Builder{}.present(7), kErrInvalid, "PRESENT : surface 7 inexistante"});
    cases.push_back({"present sans surface", Builder{}.raw({header(op::Present, 0)}), kErrInvalid, "1 mot attendu, 0 recus"});
    for (Case& c : cases) {
        auto p = CommandProcessor::create(Mode::Reference).value();
        FakeGuest guest;
        EXPECT_EQ(submit(*p, guest, c.b), c.code) << c.what;
        const GpuReport r = p->report();
        ASSERT_EQ(r.errors.size(), 1U) << c.what;
        EXPECT_NE(r.errors[0].find(c.message), std::string::npos) << c.what << " : " << r.errors[0];
    }
}

TEST(ShaderCommandsTest, ProgramsDrawAndPresentFramesThroughTheProcessor) {
    auto p = CommandProcessor::create(Mode::Reference).value();
    std::vector<PresentedFrame> frames;
    p->setPresentHandler([&](const PresentedFrame& f) { frames.push_back(f); }, true);
    FakeGuest g;
    // Texture 1 (2 x 1): two texels; program: colour = texel at (x + c0, 0) of slot 2, + triangle index.
    const uint32_t texels[2] = {0x01020304, 0xA0B0C0D0};
    const uint64_t tex = g.put(texels, sizeof(texels));
    const std::vector<uint32_t> code = Asm{}.op(sop::Iadd, 20, 0, 10).op(sop::Tex, 21, 20, 31, 2).op(sop::Iadd, 21, 21, 2).op(sop::Out, 0, 21).w;
    const Vertex v[6] = {{0, 0, 0}, {4 * 16, 0, 0}, {0, 2 * 16, 0}, {4 * 16, 0, 0}, {4 * 16, 2 * 16, 0}, {0, 2 * 16, 0}};
    const uint64_t vertices = g.put(v, sizeof(v));
    Builder b;
    b.create(0, 4, 2).create(1, 2, 1).transfer(op::Upload, 1, {0, 0, 2, 1}, tex, 8).loadProgram(5, code);
    b.drawProgram(0, 5, {kNoTexture, kNoTexture, 1, kNoTexture}, {1, 0, 0, 0, 0, 0, 0, 0}, 6, vertices).present(0).present(1);
    ASSERT_EQ(submit(*p, g, b), 0) << p->report().errors.at(0);
    const GpuReport r = p->report();
    EXPECT_EQ(r.programsLoaded, 1U);
    EXPECT_EQ(r.programDraws, 1U);
    EXPECT_EQ(r.shadedTriangles, 2U);
    EXPECT_EQ(r.frames, 2U);
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_EQ(frames[0].number, 1U);
    EXPECT_EQ(frames[0].surface, 0U);
    ASSERT_EQ(frames[0].rgba.size(), 4U * 2 * 4);
    // Pixel (x, y): texel (x + 1) mod 2, + triangle index (0 above the diagonal from (4,0) to (0,2), 1 below).
    auto pixel = [&](uint32_t x, uint32_t y) {
        uint32_t c = 0;
        std::memcpy(&c, frames[0].rgba.data() + (y * 4 + x) * 4, 4);
        return c;
    };
    EXPECT_EQ(pixel(0, 0), 0xA0B0C0D0U);
    EXPECT_EQ(pixel(1, 0), 0x01020304U);
    EXPECT_EQ(pixel(3, 1), 0x01020304U + 1);
    EXPECT_EQ(pixel(2, 1), 0xA0B0C0D0U + 1);
    EXPECT_EQ(frames[1].width, 2U);
    // Throttled delivery: every PRESENT is counted, few images are read back.
    auto q = CommandProcessor::create(Mode::Reference).value();
    unsigned delivered = 0;
    q->setPresentHandler([&](const PresentedFrame&) { ++delivered; }, false, 3600.0);
    Builder many;
    many.create(0, 4, 4);
    for (int i = 0; i < 50; ++i) many.present(0);
    ASSERT_EQ(submit(*q, g, many), 0);
    EXPECT_EQ(q->report().frames, 50U);
    EXPECT_EQ(delivered, 1U);
}

TEST(ShaderCommandsTest, CompareModeIsExactForIntegerProgramsAndMeasuresFloats) {
    if (const std::string why = vulkanUnavailable(); !why.empty()) GTEST_SKIP() << why;
    auto p = CommandProcessor::create(Mode::Compare).value();
    FakeGuest g;
    Rng rng(8);
    std::vector<uint32_t> texels(32 * 16);
    for (auto& t : texels) t = rng();
    const uint64_t tex = g.put(texels.data(), texels.size() * 4);
    const Vertex v[6] = {{0, 0, 0xFF00FF00}, {64 * 16, 0, 0x00FF00FF}, {0, 48 * 16, 0x12345678},
                         {64 * 16, 0, 0x9ABCDEF0}, {64 * 16, 48 * 16, 0x0F0F0F0F}, {0, 48 * 16, 0xF0F0F0F0}};
    const uint64_t vertices = g.put(v, sizeof(v));
    // Integer program: texel at (x * 3, y ^ x), rotated by the triangle index.
    const std::vector<uint32_t> integer =
        Asm{}.ri(sop::Imul, 20, 0, 3).op(sop::Ixor, 21, 1, 0).op(sop::Tex, 22, 20, 21, 0).op(sop::Shl, 23, 22, 2).op(sop::Out, 0, 23).w;
    // Float program: interpolated colour squared, divided by the pixel centre.
    const std::vector<uint32_t> floats = Asm{}.op(sop::Fmul, 20, 4, 4).op(sop::Fmul, 21, 5, 5).op(sop::Fdiv, 22, 6, 8)
                                             .op(sop::Fsqrt, 23, 7).op(sop::Outf, 0, 20).w;
    Builder b;
    b.create(0, 32, 16).create(1, 64, 48).create(2, 64, 48).create(3, 64, 48);
    b.transfer(op::Upload, 0, {0, 0, 32, 16}, tex, 32 * 4).loadProgram(0, integer).loadProgram(1, floats);
    b.drawProgram(1, 0, {0, kNoTexture, kNoTexture, kNoTexture}, {}, 6, vertices);
    b.drawProgram(2, 1, {kNoTexture, kNoTexture, kNoTexture, kNoTexture}, {}, 6, vertices);
    b.drawProgram(3, 0, {2, kNoTexture, kNoTexture, kNoTexture}, {}, 6, vertices);  // samples the float surface
    ASSERT_EQ(submit(*p, g, b), 0);
    const GpuReport r = p->report();
    EXPECT_EQ(r.differingPixelsExact, 0U);
    ASSERT_EQ(r.surfaces.size(), 4U);
    EXPECT_TRUE(r.surfaces[1].exact());
    EXPECT_EQ(r.surfaces[1].differing, 0U);
    EXPECT_TRUE(r.surfaces[2].floats);
    EXPECT_TRUE(r.surfaces[3].floats);  // sampled from a float surface: compared with tolerance too
    std::cout << std::format("[ shaders ] processeur en comparaison : programme entier {} pixels differents ; programme "
                             "flottant {} pixels differents (ecart max {})\n",
                             r.surfaces[1].differing, r.surfaces[2].differing, r.surfaces[2].maxDifference);
}

// ---------------------------------------------------------------------------
// Throughput (PS5V_SHADER_BENCH=1; skipped otherwise): reference interpreter
// against Vulkan, and the cost of translating a program into a pipeline.
// ---------------------------------------------------------------------------
TEST(ShaderVulkanTest, Throughput) {
    if (!std::getenv("PS5V_SHADER_BENCH")) GTEST_SKIP() << "mesure : PS5V_SHADER_BENCH=1";
    if (const std::string why = vulkanUnavailable(); !why.empty()) GTEST_SKIP() << why;
    using clock = std::chrono::steady_clock;
    SoftwareGpu reference;
    auto vulkan = VulkanGpu::create().value();
    auto both = [&](auto&& f) {
        f(static_cast<Backend&>(reference));
        f(static_cast<Backend&>(*vulkan));
    };
    constexpr uint32_t W = 1024, H = 768;
    both([](Backend& b) { b.createSurface(0, W, H); });
    both([](Backend& b) { b.createSurface(1, 16, 1); });
    Rng rng(3);
    std::vector<uint32_t> pal(16);
    for (auto& p : pal) p = rng();
    both([&](Backend& b) { b.upload(1, {0, 0, 16, 1}, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(pal.data()), 64)); });
    const std::vector<Vertex> quad = {{0, 0, 0xFF0000FF}, {W * 16, 0, 0xFF00FF00}, {0, H * 16, 0xFFFF0000},
                                      {W * 16, 0, 0xFF00FF00}, {W * 16, H * 16, 0xFFFFFFFF}, {0, H * 16, 0xFFFF0000}};
    struct Bench {
        std::string name;
        Asm program;
        int draws;
    };
    std::vector<Bench> benches;
    {
        Asm m;  // the Mandelbrot of tests/x86/src/shaders.c
        m.op(sop::Imul, 29, 0, 10).op(sop::Iadd, 29, 29, 11).op(sop::Imul, 30, 1, 12).op(sop::Iadd, 30, 30, 13);
        m.op(sop::Rep, 0, 0, 0, 20);
        m.op(sop::Imul, 24, 20, 20).ri(sop::Sar, 24, 24, 12).op(sop::Imul, 25, 21, 21).ri(sop::Sar, 25, 25, 12);
        m.op(sop::Imul, 26, 20, 21).ri(sop::Sar, 26, 26, 11).op(sop::Iadd, 21, 26, 30).op(sop::Isub, 20, 24, 25);
        m.op(sop::Iadd, 20, 20, 29).op(sop::Iadd, 27, 24, 25).op(sop::Ilt, 28, 14, 27).op(sop::Ior, 23, 23, 28);
        m.ri(sop::Ixor, 28, 23, 1).op(sop::Iadd, 22, 22, 28).op(sop::EndRep);
        m.op(sop::Tex, 24, 22, 31, 0).op(sop::Out, 0, 24);
        benches.push_back({"Mandelbrot entier (4 + 20 x 14 + 2 instructions)", m, 2});
        Asm s;  // short integer program with a texture
        s.op(sop::Ixor, 20, 0, 1).ri(sop::Shr, 20, 20, 3).op(sop::Iadd, 20, 20, 10).op(sop::Tex, 21, 20, 31, 0).op(sop::Out, 0, 21);
        benches.push_back({"court entier + texture (5 instructions)", s, 10});
        Asm f;  // float program on the interpolated colour
        f.op(sop::Fmul, 20, 4, 4).op(sop::Fsqrt, 21, 5).op(sop::Fmul, 22, 6, 9).ri(sop::Fdiv, 22, 22, bits(768.0F));
        f.op(sop::Fadd, 22, 22, 7).op(sop::Fmin, 22, 22, 4).op(sop::Fmax, 23, 7, 6).op(sop::Outf, 0, 20);
        benches.push_back({"flottant, couleurs interpolees (8 instructions)", f, 10});
    }
    unsigned id = 0;
    for (const Bench& b : benches) {
        const ShaderProgram p = build(b.program);
        both([&](Backend& x) { x.loadProgram(id, p); });
        ProgramDraw d;
        d.program = id;
        d.textures = {1, kNoTexture, kNoTexture, kNoTexture};
        d.constants = {4, static_cast<uint32_t>(-9011), 4, static_cast<uint32_t>(-6144), 4 << 12, 0, 0, 0};
        vulkan->drawProgram(d, quad);  // warm-up (first use of the pipeline)
        vulkan->finish();
        auto t0 = clock::now();
        for (int i = 0; i < b.draws; ++i) reference.drawProgram(d, quad);
        const double ref = std::chrono::duration<double>(clock::now() - t0).count();
        t0 = clock::now();
        for (int i = 0; i < b.draws; ++i) vulkan->drawProgram(d, quad);
        vulkan->finish();
        const double vk = std::chrono::duration<double>(clock::now() - t0).count();
        const double pixels = static_cast<double>(W) * H * b.draws;
        const double instructions = pixels * static_cast<double>(p.code.size());
        std::cout << std::format("[ shaders ] {} : {} x {}x{} ; reference {:.3f} s ({:.1f} M pixels/s, {:.0f} M instr/s) ; "
                                 "Vulkan {:.4f} s ({:.0f} M pixels/s)\n",
                                 b.name, b.draws, W, H, ref, pixels / ref / 1e6, instructions / ref / 1e6, vk, pixels / vk / 1e6);
        id = (id + 1) % kMaxPrograms;
    }
    // Translation: 16 random programs of about 30 instructions -> SPIR-V -> Vulkan pipeline.
    const double before = vulkan->translationSeconds();
    double spirvOnly = 0;
    std::size_t words = 0;
    for (unsigned k = 0; k < kMaxPrograms; ++k) {
        ProgramGenerator g(rng, k % 2 == 1, false, 0b0001, true);
        ShaderProgram p;
        ASSERT_EQ(buildShaderProgram(g.generate(), p), "");
        const auto t0 = clock::now();
        words += translateToSpirv(p).size();
        spirvOnly += std::chrono::duration<double>(clock::now() - t0).count();
        vulkan->loadProgram(k, p);
    }
    const double total = vulkan->translationSeconds() - before;
    std::cout << std::format("[ shaders ] traduction : {} programmes, {:.2f} ms par programme dont {:.3f} ms de PVS -> "
                             "SPIR-V ({} mots en moyenne) ; le reste : creation du pipeline par le pilote\n",
                             kMaxPrograms, total * 1000 / kMaxPrograms, spirvOnly * 1000 / kMaxPrograms,
                             words / kMaxPrograms);
}
