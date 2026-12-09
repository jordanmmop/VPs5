// RDNA 2 (gfx1030) subset (v0.10): decoder compared with llvm-objdump,
// wave32 interpreter, translation to SPIR-V and Vulkan execution compared
// with the interpreter. Reference files: scripts/rdna-references.py.

#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <format>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "gpu/rdna/RdnaIsa.h"

using namespace ps5v::gpu;

namespace {

std::string rdnaPath(const std::string& relative) { return std::string(PS5V_RDNA_DIR) + "/" + relative; }

std::vector<uint32_t> readWords(const std::string& name) {
    std::ifstream f(rdnaPath("bin/" + name + ".bin"), std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), words.size() * 4);
    return words;
}

struct Line {
    uint32_t offset;
    std::string text;
};
std::vector<Line> readListing(const std::string& name) {
    std::ifstream f(rdnaPath("expected/" + name + ".txt"));
    std::vector<Line> out;
    std::string line;
    while (std::getline(f, line)) {
        if (line.size() < 9) continue;
        out.push_back({static_cast<uint32_t>(std::stoul(line.substr(0, 6), nullptr, 16)), line.substr(8)});
    }
    return out;
}

// Decodes a reference binary and compares every instruction with llvm-objdump.
void compareWithObjdump(const std::string& name, std::size_t& compared) {
    const std::vector<uint32_t> words = readWords(name);
    const std::vector<Line> expected = readListing(name);
    ASSERT_FALSE(words.empty()) << name;
    std::vector<rdna::Instruction> code;
    const std::string error = rdna::decode(words, code);
    EXPECT_EQ(error, "") << name;
    ASSERT_EQ(code.size(), expected.size()) << name;
    for (std::size_t i = 0; i < code.size(); ++i) {
        EXPECT_EQ(code[i].offset, expected[i].offset) << name << " instruction " << i;
        EXPECT_EQ(rdna::disassemble(code[i]), expected[i].text) << name << " a l'octet " << std::hex << expected[i].offset;
        ++compared;
    }
}

}  // namespace

TEST(RdnaDecoderTest, SubsetListingIsIdenticalToLlvmObjdump) {
    std::size_t compared = 0;
    compareWithObjdump("isa-subset", compared);
    std::cout << std::format("[ rdna ] liste du sous-ensemble : {} instructions identiques a llvm-objdump\n", compared);
}

TEST(RdnaDecoderTest, ProjectShadersAreIdenticalToLlvmObjdump) {
    std::size_t compared = 0;
    for (const char* name : {"pattern", "branches", "mandelbrot_int", "mandelbrot_float", "gcd", "blur", "shading", "cs_reduce",
                             "cs_scan", "cs_transpose", "cs_histogram", "cs_wave", "cs_heat", "gfx_vs_basic", "gfx_vs_transform",
                             "gfx_ps_colour", "gfx_ps_texture", "gfx_ps_bits", "gfx_ps_checker", "gfx_ps_gbuffer", "gfx_ps_mrt8", "gfx_ps_sample",
                             "gfx_ps_sample_uv", "gfx_ps_mip", "gfx_ps_mip_bias", "gfx_ps_deriv", "gfx_ps_swizzle", "gfx_ps_grad"}) {
        compareWithObjdump(name, compared);
    }
    std::cout << std::format("[ rdna ] 28 shaders compiles par LLVM (7 de pixels, 6 de calcul, 15 du pipeline graphique) : {} "
                             "instructions identiques a llvm-objdump\n", compared);
}

// Each instruction of tests/rdna/refused.s is outside the subset: decoding stops on it, with a reason.
TEST(RdnaDecoderTest, InstructionsOutsideTheSubsetAreRefused) {
    const std::vector<uint32_t> words = readWords("refused");
    const std::vector<Line> expected = readListing("refused");
    ASSERT_FALSE(expected.empty());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const std::size_t end = i + 1 < expected.size() ? expected[i + 1].offset / 4 : words.size();
        const std::span<const uint32_t> one(words.data() + expected[i].offset / 4, end - expected[i].offset / 4);
        std::vector<rdna::Instruction> code;
        const std::string error = rdna::decode(one, code);
        EXPECT_NE(error, "") << expected[i].text << " : accepte a tort";
        std::cout << std::format("[ rdna ] refuse : {:<44} -> {}\n", expected[i].text.substr(0, 44), error);
    }
}

// ---------------------------------------------------------------------------
// Interpreter: the compiled shaders compute what their SOURCE means. Each
// shader of tests/rdna/*.ll has a model below written from the LLVM IR (not
// from the machine code); the RDNA 2 code produced by LLVM, run by the
// interpreter in waves of 32 lanes, must give the model's pixel everywhere.
// ---------------------------------------------------------------------------
#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <set>

#include "gpu/rdna/RdnaShader.h"
#include "GpuTestSupport.h"

namespace {

uint32_t flagsOf(const std::string& name) {
    std::ifstream f(rdnaPath("bin/" + name + ".info"));
    std::string key, value;
    uint32_t flags = 0;
    while (f >> key >> value) {
        if (key == "float_mode") flags |= static_cast<uint32_t>(std::stoul(value, nullptr, 16)) << 8;
        if (key == "output" && value == "packed") flags |= kRdnaPackedOutput;
    }
    return flags;
}

RdnaProgram loadShader(const std::string& name) {
    RdnaProgram p;
    const std::string why = buildRdnaProgram(readWords(name), flagsOf(name), p);
    EXPECT_EQ(why, "") << name;
    return p;
}

uint32_t bitsOf(float v) { return std::bit_cast<uint32_t>(v); }

// Textures of the tests: slot k is a w x h image of pseudo-random texels.
struct TestTextures {
    std::array<std::vector<uint32_t>, 4> texels;
    ShaderTextures view;
    TestTextures(std::array<std::pair<uint32_t, uint32_t>, 4> sizes, uint32_t seed) {
        for (unsigned k = 0; k < 4; ++k) {
            view.width[k] = sizes[k].first;
            view.height[k] = sizes[k].second;
            texels[k].resize(std::size_t{sizes[k].first} * sizes[k].second);
            for (auto& t : texels[k]) {
                seed = seed * 1664525U + 1013904223U;
                t = seed;
            }
        }
        view.texel = [this](unsigned slot, uint32_t x, uint32_t y) { return texels[slot][std::size_t{y} * view.width[slot] + x]; };
    }
    uint32_t at(unsigned slot, uint32_t x, uint32_t y) const {
        return x < view.width[slot] && y < view.height[slot] ? texels[slot][std::size_t{y} * view.width[slot] + x] : 0;
    }
    float channel(unsigned slot, uint32_t x, uint32_t y, unsigned c) const {
        return static_cast<float>((at(slot, x, y) >> (8 * c)) & 0xFF) / 255.0F;
    }
};

uint32_t outf(std::array<float, 4> c) {
    uint32_t r = 0;
    for (unsigned k = 0; k < 4; ++k) {
        float v = c[k];
        if (std::isnan(v) || v < 0.0F) v = 0.0F;
        if (v > 1.0F) v = 1.0F;
        r |= static_cast<uint32_t>(std::nearbyint(v * 255.0F)) << (8 * k);
    }
    return r;
}

ShaderPixel pixelAt(uint32_t x, uint32_t y, const std::array<uint32_t, 8>& constants) {
    ShaderPixel p;
    p.x = x;
    p.y = y;
    p.triangle = (x + 3 * y) % 5;
    p.flat = 0xFF000000U | (x * 0x010203U + y * 0x030201U);
    p.smooth = {static_cast<float>(x % 17) / 16.0F, static_cast<float>(y % 13) / 12.0F, static_cast<float>((x + y) % 11) / 10.0F,
                0.25F + static_cast<float>(x % 3) / 4.0F};
    p.constants = constants;
    return p;
}

// Runs a program on a w x h grid in waves of `lanes` pixels (raster order).
std::vector<uint32_t> runGrid(const RdnaProgram& p, uint32_t w, uint32_t h, const std::array<uint32_t, 8>& constants,
                              const ShaderTextures& t, unsigned lanes) {
    std::vector<ShaderPixel> pixels;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) pixels.push_back(pixelAt(x, y, constants));
    }
    std::vector<uint32_t> out(pixels.size());
    for (std::size_t i = 0; i < pixels.size(); i += lanes) {
        const std::size_t n = std::min<std::size_t>(lanes, pixels.size() - i);
        const std::string why = runRdnaWave(p, std::span(pixels).subspan(i, n), t, std::span(out).subspan(i, n));
        EXPECT_EQ(why, "");
    }
    return out;
}

struct ShaderCase {
    std::string name;
    std::array<uint32_t, 8> constants;
    std::function<uint32_t(const ShaderPixel&, const TestTextures&)> model;
};

std::vector<ShaderCase> shaderCases() {
    std::vector<ShaderCase> cases;
    cases.push_back({"pattern", {37, 91, 0x00F0F0F0, 0, 0, 0, 0, 0}, [](const ShaderPixel& p, const TestTextures&) {
                         const uint32_t v = ((p.x * 37U) ^ (p.y * 91U)) >> 3;
                         return (v & 0x00F0F0F0U) ^ (p.triangle << 20) ^ p.flat;
                     }});
    cases.push_back({"branches", {0x9E3779B1U, 0x12345678, 0x01000000, 0xDEADBEEF, 41, 0, 0, 0},
                     [](const ShaderPixel& p, const TestTextures&) {
                         int32_t res;
                         if (((p.x ^ p.y) & 8) == 0) {
                             res = static_cast<int32_t>(((p.x * 0x9E3779B1U) >> 3) | p.flat);
                         } else {
                             res = static_cast<int32_t>(0x12345678U - ((p.y / 3) << p.triangle)) >> 2;
                         }
                         const uint32_t r2 = res > 0x01000000 ? static_cast<uint32_t>(res) : 0xDEADBEEFU;
                         return p.x < 41 ? r2 + 77 : r2;
                     }});
    cases.push_back({"mandelbrot_int", {128, static_cast<uint32_t>(-9011), 128, static_cast<uint32_t>(-4096), 48, 0, 0, 0},
                     [](const ShaderPixel& p, const TestTextures&) {
                         const int32_t cr = static_cast<int32_t>(p.x * 128U - 9011U), ci = static_cast<int32_t>(p.y * 128U - 4096U);
                         int32_t zr = 0, zi = 0;
                         uint32_t n = 0;
                         for (;;) {
                             const int32_t zr2 = static_cast<int32_t>(static_cast<uint32_t>(zr) * static_cast<uint32_t>(zr)) >> 12;
                             const int32_t zi2 = static_cast<int32_t>(static_cast<uint32_t>(zi) * static_cast<uint32_t>(zi)) >> 12;
                             if (static_cast<int32_t>(static_cast<uint32_t>(zr2) + static_cast<uint32_t>(zi2)) > 16384 || n >= 48) break;
                             const int32_t nzr = static_cast<int32_t>(static_cast<uint32_t>(zr2) - static_cast<uint32_t>(zi2) + static_cast<uint32_t>(cr));
                             zi = static_cast<int32_t>((static_cast<int32_t>(static_cast<uint32_t>(zr) * static_cast<uint32_t>(zi)) >> 11) + ci);
                             zr = nzr;
                             ++n;
                         }
                         return (n * 197379U) | 0xFF000000U;
                     }});
    cases.push_back({"mandelbrot_float", {bitsOf(0.047F), bitsOf(-2.2F), bitsOf(0.0625F), bitsOf(-1.2F), 40, 0, 0, 0},
                     [](const ShaderPixel& p, const TestTextures& t) {
                         const float crr = static_cast<float>(p.x) * 0.047F + -2.2F;
                         const float ci = static_cast<float>(p.y) * 0.0625F + -1.2F;
                         float zr = 0.0F, zi = 0.0F;
                         uint32_t n = 0;
                         for (;;) {
                             const float zr2 = zr * zr, zi2 = zi * zi;
                             if (zr2 + zi2 > 4.0F || n >= 40) break;
                             const float nzr = (zr2 - zi2) + crr;
                             const float pr = zr * zi;
                             zi = (pr + pr) + ci;
                             zr = nzr;
                             ++n;
                         }
                         return t.at(0, n & 15, 0);
                     }});
    cases.push_back({"gcd", {0, 0, 0, 0, 0, 0, 0, 0}, [](const ShaderPixel& p, const TestTextures& t) {
                         const float sa = t.channel(0, p.x, p.y, 0) * 255.0F, sb = t.channel(1, p.y, p.x, 1) * 255.0F;
                         uint32_t a = static_cast<uint32_t>(sa) + 1, b = static_cast<uint32_t>(sb) + 1, n = 0;
                         while (a != b) {
                             if (a < b) {
                                 b -= a;
                             } else {
                                 a -= b;
                             }
                             ++n;
                         }
                         return a | (n << 8);
                     }});
    cases.push_back({"blur", {2, 29, 17, 0, 0, 0, 0, 0}, [](const ShaderPixel& p, const TestTextures& t) {
                         std::array<float, 4> acc{};
                         for (int dy = -2; dy <= 2; ++dy) {
                             for (int dx = -2; dx <= 2; ++dx) {
                                 const int sx = std::min(std::max(static_cast<int>(p.x) + dx, 0), 28);
                                 const int sy = std::min(std::max(static_cast<int>(p.y) + dy, 0), 16);
                                 for (unsigned c = 0; c < 4; ++c) acc[c] = acc[c] + t.channel(1, static_cast<uint32_t>(sx), static_cast<uint32_t>(sy), c);
                             }
                         }
                         const float inv = 1.0F / 25.0F;
                         return outf({acc[0] * inv, acc[1] * inv, acc[2] * inv, acc[3] * inv});
                     }});
    cases.push_back({"shading", {bitsOf(0.3F), 0, 0, 0, 0, 0, 0, 0}, [](const ShaderPixel& p, const TestTextures&) {
                         const float u = static_cast<float>(p.x) * 0.3F, v = static_cast<float>(static_cast<int32_t>(p.y)) * 0.3F;
                         const float fr = u - std::floor(u);
                         const float s = std::sqrt(std::fabs(p.smooth[0] - p.smooth[1]));
                         const float m = std::fma(p.smooth[2], v, fr);
                         const float hi = std::max(std::min(m, 1.0F), 0.0F);
                         const float qq = -p.smooth[3] * s + 1.0F;
                         const float fb = static_cast<float>(static_cast<int32_t>(v) & 1);
                         return outf({hi, s, qq, fb});
                     }});
    return cases;
}

}  // namespace

TEST(RdnaInterpreterTest, CompiledShadersComputeWhatTheirSourceMeans) {
    const TestTextures t({std::pair<uint32_t, uint32_t>{16, 1}, {29, 17}, {7, 5}, {1, 1}}, 2024);
    constexpr uint32_t W = 61, H = 37;
    uint64_t pixels = 0;
    for (const ShaderCase& c : shaderCases()) {
        const RdnaProgram p = loadShader(c.name);
        const std::vector<uint32_t> got = runGrid(p, W, H, c.constants, t.view, 32);
        uint64_t differing = 0;
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const uint32_t expected = c.model(pixelAt(x, y, c.constants), t);
                if (got[std::size_t{y} * W + x] != expected && ++differing <= 3) {
                    ADD_FAILURE() << std::format("{} ({}, {}) : 0x{:08X} au lieu de 0x{:08X}", c.name, x, y, got[std::size_t{y} * W + x], expected);
                }
            }
        }
        pixels += std::size_t{W} * H;
        // The image must not be trivial (a loop that exits at once, a constant colour...).
        std::vector<uint32_t> distinct = got;
        std::sort(distinct.begin(), distinct.end());
        const auto colours = std::unique(distinct.begin(), distinct.end()) - distinct.begin();
        EXPECT_GE(colours, 8) << c.name << " : image trop uniforme pour etre un test";
        std::cout << std::format("[ rdna ] {} ({} instructions) : {} pixels sur {} differents du modele de la source "
                                 "({} couleurs distinctes)\n",
                                 c.name, p.code.size(), differing, W * H, colours);
    }
}

TEST(RdnaInterpreterTest, WavesOf1And7And32LanesGiveTheSameImage) {
    const TestTextures t({std::pair<uint32_t, uint32_t>{16, 1}, {29, 17}, {7, 5}, {1, 1}}, 77);
    for (const ShaderCase& c : shaderCases()) {
        const RdnaProgram p = loadShader(c.name);
        const auto full = runGrid(p, 45, 29, c.constants, t.view, 32);
        EXPECT_EQ(runGrid(p, 45, 29, c.constants, t.view, 7), full) << c.name;
        EXPECT_EQ(runGrid(p, 45, 29, c.constants, t.view, 1), full) << c.name;
    }
}

// ---------------------------------------------------------------------------
// Translation to SPIR-V and Vulkan execution against the interpreter.
// ---------------------------------------------------------------------------
#include <cstdlib>
#include <filesystem>

#include "gpu/SoftwareGpu.h"
#include "gpu/VulkanGpu.h"

namespace {

std::string spirvValidatorTool() {
    const char* env = std::getenv("PS5V_SPIRV_VAL");
    const std::string tool = env ? env : "spirv-val";
#if defined(_WIN32)
    const std::string probe = "\"" + tool + "\" --version >NUL 2>&1";
#else
    const std::string probe = "\"" + tool + "\" --version >/dev/null 2>&1";
#endif
    return std::system(probe.c_str()) == 0 ? tool : std::string{};
}

// The two executors with the same surfaces: 0 = destination (96 x 64), 1 = palette 16 x 1,
// 2 = 29 x 17, 3 = 7 x 5, 4 = 1 x 1, all with pseudo-random texels.
struct RdnaExecutors {
    SoftwareGpu reference;
    std::unique_ptr<VulkanGpu> vulkan;
    static constexpr uint32_t kW = 96, kH = 64;
    explicit RdnaExecutors(uint32_t seed) : vulkan(VulkanGpu::create().value()) {
        const uint32_t sizes[5][2] = {{kW, kH}, {16, 1}, {29, 17}, {7, 5}, {1, 1}};
        for (unsigned id = 0; id < 5; ++id) {
            each([&](Backend& b) { b.createSurface(id, sizes[id][0], sizes[id][1]); });
            if (id == 0) continue;
            std::vector<uint8_t> px(std::size_t{sizes[id][0]} * sizes[id][1] * 4);
            for (auto& v : px) {
                seed = seed * 1664525U + 1013904223U;
                v = static_cast<uint8_t>(seed >> 24);
            }
            each([&](Backend& b) { b.upload(id, {0, 0, sizes[id][0], sizes[id][1]}, px); });
        }
    }
    template <typename F>
    void each(F&& f) {
        f(static_cast<Backend&>(reference));
        f(static_cast<Backend&>(*vulkan));
    }
    // Whole surface (two triangles) plus a few others; returns both images.
    std::pair<std::vector<uint8_t>, std::vector<uint8_t>> draw(unsigned id, const RdnaProgram& p, const std::array<uint32_t, 8>& constants) {
        each([&](Backend& b) { b.loadRdnaProgram(id, p); });
        each([](Backend& b) { b.clear(0, {0, 0, kW, kH}, 0xFF203040); });
        ProgramDraw d;
        d.program = id;
        d.textures = {1, 2, 3, 4};
        d.constants = constants;
        constexpr int32_t W = kW * 16, H = kH * 16;
        const std::vector<Vertex> v = {{0, 0, 0xFF0000FF}, {W, 0, 0xFF00FF00}, {0, H, 0xFFFF0000}, {W, 0, 0x80808080},
                                       {W, H, 0xFFFFFFFF}, {0, H, 0x00000000}, {100, 37, 0x12345678}, {1400, 200, 0x9ABCDEF0},
                                       {700, 1000, 0x0F1E2D3C}};
        each([&](Backend& b) { b.drawProgram(d, v); });
        each([](Backend& b) { b.finish(); });
        return {reference.image(0), vulkan->image(0)};
    }
};

std::string vulkanMissing() {
    auto v = VulkanGpu::create();
    return v ? std::string{} : v.error();
}

}  // namespace

TEST(RdnaSpirvTest, TranslatedShadersAreValidModules) {
    const std::string validator = spirvValidatorTool();
    if (validator.empty()) GTEST_SKIP() << "spirv-val introuvable (PS5V_SPIRV_VAL pour l'indiquer)";
    const auto dir = std::filesystem::temp_directory_path() / "ps5v-rdna-spirv";
    std::filesystem::create_directories(dir);
    for (const ShaderCase& c : shaderCases()) {
        const RdnaProgram p = loadShader(c.name);
        for (const bool float64 : {false, true}) {
            const std::vector<uint32_t> spirv = translateRdnaToSpirv(p, float64);
            const auto file = dir / (c.name + (float64 ? "-f64" : "") + ".spv");
            std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(spirv.data()), static_cast<std::streamsize>(spirv.size() * 4));
            const std::string cmd = std::format("\"{}\" --target-env vulkan1.0 \"{}\"", validator, file.string());
            EXPECT_EQ(std::system(cmd.c_str()), 0) << c.name << (float64 ? " (FMA en doubles)" : "");
            if (!float64) std::cout << std::format("[ rdna ] {} : {} instructions RDNA 2 -> {} mots SPIR-V\n", c.name, p.code.size(), spirv.size());
        }
    }
    std::filesystem::remove_all(dir);
}

TEST(RdnaVulkanTest, CompiledShadersMatchTheInterpreter) {
    if (const std::string why = vulkanMissing(); !why.empty()) GTEST_SKIP() << why;
    RdnaExecutors e(31);
    // Texture slots of the draw: 0 = palette 16 x 1, 1 = 29 x 17 (blur reads its size from c1, c2), 2 = 7 x 5, 3 = 1 x 1.
    unsigned id = 0;
    for (const ShaderCase& c : shaderCases()) {
        const RdnaProgram p = loadShader(c.name);
        const auto [a, b] = e.draw(id, p, c.constants);
        id = (id + 1) % kMaxPrograms;
        uint64_t differing = 0;
        unsigned worst = 0;
        for (std::size_t i = 0; i < a.size(); i += 4) {
            unsigned d = 0;
            for (std::size_t k = 0; k < 4; ++k) d = std::max(d, static_cast<unsigned>(std::abs(int{a[i + k]} - int{b[i + k]})));
            if (d) {
                ++differing;
                worst = std::max(worst, d);
            }
        }
        std::cout << std::format("[ rdna ] {} : Vulkan / interprete : {} pixels sur {} differents (ecart max {})\n", c.name,
                                 differing, a.size() / 4, worst);
        if (!p.usesFloat || c.name == "gcd") {
            EXPECT_EQ(differing, 0U) << c.name;
        }
    }
}

// ---------------------------------------------------------------------------
// Random RDNA 2 programs covering the whole subset (not only what LLVM
// emitted): straight-line code encoded here (and decoded back by the decoder),
// typed registers (integer / float) so that a NaN's free payload never reaches
// integers, lane masks only from comparisons and carries (lane-consistent), the
// result folded into the packed colour. Interpreter (waves of 32) against
// Vulkan (one lane per invocation). Floats are compared up to the sign of zero,
// which Vulkan does not preserve (llvmpipe: -3.5 x 0 = +0), and the interpolated
// colour (precision left to the GPU) is only read by the inexact category.
// ---------------------------------------------------------------------------
namespace {

using rdna::Op;

struct Encoder {
    std::vector<uint32_t> w;
    static const rdna::OpInfo& of(Op op) { return rdna::info(op); }
    void sop2(Op op, uint32_t d, uint32_t a, uint32_t b, uint32_t lit = 0) {
        w.push_back(0x80000000U | uint32_t{of(op).opcode} << 23 | d << 16 | b << 8 | a);
        if (a == 255 || b == 255) w.push_back(lit);
    }
    void sop1(Op op, uint32_t d, uint32_t a, uint32_t lit = 0) {
        w.push_back(0xBE800000U | d << 16 | uint32_t{of(op).opcode} << 8 | a);
        if (a == 255) w.push_back(lit);
    }
    void sopc(Op op, uint32_t a, uint32_t b, uint32_t lit = 0) {
        w.push_back(0xBF000000U | uint32_t{of(op).opcode} << 16 | b << 8 | a);
        if (a == 255 || b == 255) w.push_back(lit);
    }
    void sopk(Op op, uint32_t d, uint16_t k) { w.push_back(0xB0000000U | uint32_t{of(op).opcode} << 23 | d << 16 | k); }
    void vop1(Op op, uint32_t vd, uint32_t a, uint32_t lit = 0) {
        w.push_back(0x7E000000U | vd << 17 | uint32_t{of(op).opcode} << 9 | a);
        if (a == 255) w.push_back(lit);
    }
    void vop2(Op op, uint32_t vd, uint32_t a, uint32_t vb, uint32_t lit = 0) {
        w.push_back(uint32_t{of(op).opcode} << 25 | vd << 17 | vb << 9 | a);
        if (a == 255 || op == Op::V_FMAMK_F32 || op == Op::V_FMAAK_F32) w.push_back(lit);
    }
    void vopc(Op op, uint32_t a, uint32_t vb, uint32_t lit = 0) {
        w.push_back(0x7C000000U | uint32_t{of(op).opcode} << 17 | vb << 9 | a);
        if (a == 255) w.push_back(lit);
    }
    // VOP3 (also the _e64 forms): abs / neg bits per source, clamp, omod; sdst for VOP3B.
    void vop3(Op op, uint32_t vd, std::array<uint32_t, 3> s, unsigned abs = 0, unsigned neg = 0, bool clamp = false,
              unsigned omod = 0, int sdst = -1, uint32_t lit = 0) {
        const rdna::OpInfo& i = of(op);
        const uint32_t opcode = i.format == rdna::Format::VOP3 ? i.opcode : static_cast<uint32_t>(i.opcodeE64);
        const uint32_t mid = sdst >= 0 ? static_cast<uint32_t>(sdst) << 8 : abs << 8;
        w.push_back(0xD4000000U | opcode << 16 | (clamp ? 0x8000U : 0U) | mid | vd);
        w.push_back(s[0] | s[1] << 9 | s[2] << 18 | omod << 27 | neg << 29);
        if (s[0] == 255 || s[1] == 255 || s[2] == 255) w.push_back(lit);
    }
    void image(uint32_t vdata, uint32_t vaddr, uint32_t rsrc, uint32_t dmask) {
        w.push_back(0xF0000000U | uint32_t{of(Op::IMAGE_LOAD).opcode} << 18 | 1U << 12 | dmask << 8 | 1U << 3);
        w.push_back(vaddr | vdata << 8 | (rsrc / 4) << 16);
    }
};

struct RdnaGenerator {
    ps5v::gpu::test::Rng& rng;
    int category = 0;  // 0 integers, 1 floats (exact operations), 2 floats with rcp / rsq / sqrt
    Encoder e;
    bool compute = false;  // compute shader (v0.11): no image_load
    std::array<char, 16> vkind{};      // v0..v15: 'i', 'f', 'x' (not read)
    std::array<char, 16> skind{};      // s40..s55: 'i' value, 'm' lane mask
    static constexpr uint32_t V = 256, S = 40;

    uint32_t vreg(char k) {
        for (int t = 0; t < 64; ++t) {
            const uint32_t r = rng() % 16;
            if (vkind[r] == k) return r;
        }
        return k == 'i' ? 0 : 16 + 2;  // r0; v18 is 0 (0.0 as a float) and never written
    }
    uint32_t sreg(char k) {
        for (int t = 0; t < 64; ++t) {
            const uint32_t r = rng() % 16;
            if (skind[r] == k) return S + r;
        }
        return k == 'm' ? 106 /* vcc_lo */ : 32 + rng() % 8;
    }
    uint32_t vdest() { return 8 + rng() % 8; }  // v8..v15 (inputs v0..v7 stay readable)
    uint32_t sdest() { return S + rng() % 16; }
    uint32_t mask() { return rng() % 3 ? sreg('m') : 106; }  // a lane mask: an SGPR or vcc_lo
    // Source of kind k for a VALU instruction: VGPR, uniform SGPR value, inline constant or literal.
    uint32_t vsrc(char k, uint32_t& lit) {
        switch (rng() % 8) {
            case 0: return k == 'i' ? sreg('i') : 32 + 4 + rng() % 4;  // c4..c7 hold floats in these tests
            case 1: return k == 'i' ? 128 + rng() % 81 : 240 + rng() % 9;
            case 2:
                lit = k == 'i' ? rng() : std::bit_cast<uint32_t>(static_cast<float>(static_cast<int>(rng() % 4001) - 2000) / 64.0F);
                return 255;
            default: return V + vreg(k);
        }
    }
    uint32_t ssrc(uint32_t& lit) {
        switch (rng() % 5) {
            case 0: return 128 + rng() % 81;
            case 1: lit = rng(); return 255;
            default: return sreg('i');
        }
    }

    void salu() {
        static constexpr Op sop2s[] = {Op::S_ADD_U32, Op::S_SUB_U32, Op::S_ADD_I32, Op::S_SUB_I32, Op::S_ADDC_U32, Op::S_SUBB_U32,
                                       Op::S_MIN_I32, Op::S_MIN_U32, Op::S_MAX_I32, Op::S_MAX_U32, Op::S_CSELECT_B32, Op::S_AND_B32,
                                       Op::S_OR_B32, Op::S_XOR_B32, Op::S_ANDN2_B32, Op::S_ORN2_B32, Op::S_NAND_B32, Op::S_NOR_B32,
                                       Op::S_XNOR_B32, Op::S_LSHL_B32, Op::S_LSHR_B32, Op::S_ASHR_I32, Op::S_BFM_B32, Op::S_MUL_I32,
                                       Op::S_BFE_U32, Op::S_BFE_I32, Op::S_MUL_HI_U32, Op::S_MUL_HI_I32, Op::S_ABSDIFF_I32,
                                       Op::S_LSHL1_ADD_U32, Op::S_LSHL2_ADD_U32, Op::S_LSHL3_ADD_U32, Op::S_LSHL4_ADD_U32};
        static constexpr Op sop1s[] = {Op::S_MOV_B32, Op::S_CMOV_B32, Op::S_NOT_B32, Op::S_BREV_B32, Op::S_BCNT0_I32_B32,
                                       Op::S_BCNT1_I32_B32, Op::S_FF0_I32_B32, Op::S_FF1_I32_B32, Op::S_FLBIT_I32_B32, Op::S_FLBIT_I32,
                                       Op::S_SEXT_I32_I8, Op::S_SEXT_I32_I16, Op::S_BITSET0_B32, Op::S_BITSET1_B32, Op::S_ABS_I32};
        static constexpr Op sopcs[] = {Op::S_CMP_EQ_I32, Op::S_CMP_LG_I32, Op::S_CMP_GT_I32, Op::S_CMP_GE_I32, Op::S_CMP_LT_I32,
                                       Op::S_CMP_LE_I32, Op::S_CMP_EQ_U32, Op::S_CMP_LG_U32, Op::S_CMP_GT_U32, Op::S_CMP_GE_U32,
                                       Op::S_CMP_LT_U32, Op::S_CMP_LE_U32, Op::S_BITCMP0_B32, Op::S_BITCMP1_B32};
        static constexpr Op sopks[] = {Op::S_MOVK_I32, Op::S_CMOVK_I32, Op::S_CMPK_EQ_I32, Op::S_CMPK_LG_I32, Op::S_CMPK_GT_I32,
                                       Op::S_CMPK_GE_I32, Op::S_CMPK_LT_I32, Op::S_CMPK_LE_I32, Op::S_CMPK_EQ_U32, Op::S_CMPK_LG_U32,
                                       Op::S_CMPK_GT_U32, Op::S_CMPK_GE_U32, Op::S_CMPK_LT_U32, Op::S_CMPK_LE_U32, Op::S_ADDK_I32,
                                       Op::S_MULK_I32};
        uint32_t lit = 0;
        const uint32_t d = sdest();
        switch (rng() % 4) {
            case 0: {
                const uint32_t a = ssrc(lit);
                const uint32_t b = a == 255 ? sreg('i') : ssrc(lit);
                e.sop2(sop2s[rng() % std::size(sop2s)], d, a, b, lit);
                skind[d - S] = 'i';
                break;
            }
            case 1: {
                const Op o = sop1s[rng() % std::size(sop1s)];
                if ((o == Op::S_CMOV_B32 || o == Op::S_BITSET0_B32 || o == Op::S_BITSET1_B32) && skind[d - S] != 'i') return;
                e.sop1(o, d, ssrc(lit), lit);
                skind[d - S] = 'i';
                break;
            }
            case 2: {
                const uint32_t a = ssrc(lit);
                e.sopc(sopcs[rng() % std::size(sopcs)], a, a == 255 ? sreg('i') : ssrc(lit), lit);
                break;
            }
            default: {
                const Op o = sopks[rng() % std::size(sopks)];
                const bool reads = o != Op::S_MOVK_I32;
                const uint32_t r = reads ? sreg('i') : d;
                if (o == Op::S_CMOVK_I32 && skind[r - S] != 'i') return;
                e.sopk(o, r, static_cast<uint16_t>(rng()));
                if (r >= S) skind[r - S] = 'i';
                break;
            }
        }
    }

    // VALU instruction with float sources: e32 or e64 with modifiers, clamp and omod.
    void valuFloat() {
        static constexpr Op two[] = {Op::V_ADD_F32, Op::V_SUB_F32, Op::V_SUBREV_F32, Op::V_MUL_F32, Op::V_MIN_F32, Op::V_MAX_F32};
        static constexpr Op one[] = {Op::V_TRUNC_F32, Op::V_CEIL_F32, Op::V_RNDNE_F32, Op::V_FLOOR_F32};
        static constexpr Op hardOne[] = {Op::V_RCP_F32, Op::V_RCP_IFLAG_F32, Op::V_RSQ_F32, Op::V_SQRT_F32};
        static constexpr Op three[] = {Op::V_FMA_F32, Op::V_MIN3_F32, Op::V_MAX3_F32, Op::V_MED3_F32};
        static constexpr const char* conds[] = {"f", "lt", "eq", "le", "gt", "lg", "ge", "o", "u", "nge", "nlg", "ngt", "nle", "neq", "nlt", "tru"};
        uint32_t lit = 0;
        const uint32_t d = vdest();
        const bool e64 = rng() % 2;
        const unsigned abs = e64 ? rng() % 8 : 0, neg = e64 ? rng() % 8 : 0;
        const bool clamp = e64 && rng() % 4 == 0;
        const unsigned omod = e64 && rng() % 4 == 0 ? rng() % 4 : 0;
        switch (rng() % 8) {
            case 0: case 1: {
                const Op o = two[rng() % std::size(two)];
                if (e64) {
                    const uint32_t a = vsrc('f', lit), b = a == 255 ? V + vreg('f') : vsrc('f', lit);
                    e.vop3(o, d, {a, b, 0}, abs & 3, neg & 3, clamp, omod, -1, lit);
                } else {
                    e.vop2(o, d, vsrc('f', lit), vreg('f'), lit);
                }
                vkind[d] = 'f';
                break;
            }
            case 2: {
                const Op o = category == 2 && rng() % 2 ? hardOne[rng() % std::size(hardOne)] : one[rng() % std::size(one)];
                if (e64) {
                    e.vop3(o, d, {vsrc('f', lit), 0, 0}, abs & 1, neg & 1, clamp, omod, -1, lit);
                } else {
                    e.vop1(o, d, vsrc('f', lit), lit);
                }
                vkind[d] = 'f';
                break;
            }
            case 3: {
                const uint32_t a = vsrc('f', lit), b = a == 255 ? V + vreg('f') : vsrc('f', lit), c = (a == 255 || b == 255) ? V + vreg('f') : vsrc('f', lit);
                e.vop3(three[rng() % std::size(three)], d, {a, b, c}, abs, neg, clamp, omod, -1, lit);
                vkind[d] = 'f';
                break;
            }
            case 4: {  // fmac / fmamk / fmaak
                const unsigned k = rng() % 3;
                const uint32_t kf = std::bit_cast<uint32_t>(static_cast<float>(static_cast<int>(rng() % 201) - 100) / 16.0F);
                if (k == 0 && vkind[d] == 'f') {
                    e.vop2(Op::V_FMAC_F32, d, vsrc('f', lit), vreg('f'), lit);
                } else if (k == 1) {
                    e.vop2(Op::V_FMAMK_F32, d, V + vreg('f'), vreg('f'), kf);
                } else {
                    e.vop2(Op::V_FMAAK_F32, d, V + vreg('f'), vreg('f'), kf);
                }
                vkind[d] = 'f';
                break;
            }
            case 5: {  // comparison -> lane mask
                const char* c = conds[rng() % std::size(conds)];
                const Op o = rng() % 8 == 0 ? Op::V_CMP_CLASS_F32 : opNamed(std::string("v_cmp_") + c + "_f32");
                if (o == Op::V_CMP_CLASS_F32) {
                    const uint32_t m = sdest();
                    // Class mask without the zero classes (5, 6): the sign of a zero is not preserved by Vulkan.
                    e.vop3(o, m, {vsrc('f', lit), 128 + ((rng() % 65) & ~0x60U), 0}, abs & 1, neg & 1, false, 0, -1, lit);
                    skind[m - S] = 'm';
                } else if (e64) {
                    const uint32_t m = sdest();
                    const uint32_t a = vsrc('f', lit);
                    e.vop3(o, m, {a, a == 255 ? V + vreg('f') : vsrc('f', lit), 0}, abs & 3, neg & 3, false, 0, -1, lit);
                    skind[m - S] = 'm';
                } else {
                    e.vopc(o, vsrc('f', lit), vreg('f'), lit);
                }
                break;
            }
            case 6: {  // float -> int, int -> float
                static constexpr Op toInt[] = {Op::V_CVT_I32_F32, Op::V_CVT_U32_F32};
                static constexpr Op toFloat[] = {Op::V_CVT_F32_I32, Op::V_CVT_F32_U32, Op::V_CVT_F32_UBYTE0, Op::V_CVT_F32_UBYTE1,
                                                 Op::V_CVT_F32_UBYTE2, Op::V_CVT_F32_UBYTE3};
                if (rng() % 2) {
                    e.vop1(toInt[rng() % 2], d, vsrc('f', lit), lit);
                    vkind[d] = 'i';
                } else {
                    const Op o = toFloat[rng() % std::size(toFloat)];
                    if (e64) {
                        e.vop3(o, d, {vsrc('i', lit), 0, 0}, 0, 0, clamp, omod, -1, lit);
                    } else {
                        e.vop1(o, d, vsrc('i', lit), lit);
                    }
                    vkind[d] = 'f';
                }
                break;
            }
            default: {  // cndmask between two floats
                const uint32_t m = mask();
                if (m == 106 && !e64) {
                    e.vop2(Op::V_CNDMASK_B32, d, vsrc('f', lit), vreg('f'), lit);
                } else {
                    const uint32_t a = vsrc('f', lit);
                    e.vop3(Op::V_CNDMASK_B32, d, {a, a == 255 ? V + vreg('f') : vsrc('f', lit), m}, abs & 3, neg & 3, false, 0, -1, lit);
                }
                vkind[d] = 'f';
                break;
            }
        }
    }

    void valuInt() {
        static constexpr Op two[] = {Op::V_MUL_I32_I24, Op::V_MUL_HI_I32_I24, Op::V_MUL_U32_U24, Op::V_MUL_HI_U32_U24, Op::V_MIN_I32,
                                     Op::V_MAX_I32, Op::V_MIN_U32, Op::V_MAX_U32, Op::V_LSHRREV_B32, Op::V_ASHRREV_I32,
                                     Op::V_LSHLREV_B32, Op::V_AND_B32, Op::V_OR_B32, Op::V_XOR_B32, Op::V_XNOR_B32, Op::V_ADD_NC_U32,
                                     Op::V_SUB_NC_U32, Op::V_SUBREV_NC_U32};
        static constexpr Op one[] = {Op::V_MOV_B32, Op::V_NOT_B32, Op::V_BFREV_B32, Op::V_FFBH_U32, Op::V_FFBL_B32, Op::V_FFBH_I32};
        static constexpr Op three[] = {Op::V_MAD_U32_U24, Op::V_MAD_I32_I24, Op::V_BFE_U32, Op::V_BFE_I32, Op::V_BFI_B32,
                                       Op::V_ALIGNBIT_B32, Op::V_MIN3_I32, Op::V_MAX3_I32, Op::V_MED3_I32, Op::V_MIN3_U32,
                                       Op::V_MAX3_U32, Op::V_MED3_U32, Op::V_LSHL_ADD_U32, Op::V_ADD_LSHL_U32, Op::V_ADD3_U32,
                                       Op::V_LSHL_OR_B32, Op::V_AND_OR_B32, Op::V_OR3_B32, Op::V_XOR3_B32};
        static constexpr Op vop3two[] = {Op::V_MUL_LO_U32, Op::V_MUL_HI_U32, Op::V_MUL_HI_I32, Op::V_BCNT_U32_B32};
        static constexpr const char* conds[] = {"f", "lt", "eq", "le", "gt", "ne", "ge", "t"};
        uint32_t lit = 0;
        const uint32_t d = vdest();
        const bool e64 = rng() % 2;
        switch (rng() % 9) {
            case 0: case 1: {
                const Op o = two[rng() % std::size(two)];
                if (e64) {
                    const uint32_t a = vsrc('i', lit);
                    e.vop3(o, d, {a, a == 255 ? V + vreg('i') : vsrc('i', lit), 0}, 0, 0, false, 0, -1, lit);
                } else {
                    e.vop2(o, d, vsrc('i', lit), vreg('i'), lit);
                }
                break;
            }
            case 2:
                if (e64) {
                    e.vop3(one[rng() % std::size(one)], d, {vsrc('i', lit), 0, 0}, 0, 0, false, 0, -1, lit);
                } else {
                    e.vop1(one[rng() % std::size(one)], d, vsrc('i', lit), lit);
                }
                break;
            case 3: case 4: {
                const uint32_t a = vsrc('i', lit), b = a == 255 ? V + vreg('i') : vsrc('i', lit), c = (a == 255 || b == 255) ? V + vreg('i') : vsrc('i', lit);
                e.vop3(three[rng() % std::size(three)], d, {a, b, c}, 0, 0, false, 0, -1, lit);
                break;
            }
            case 5: {
                const uint32_t a = vsrc('i', lit);
                e.vop3(vop3two[rng() % std::size(vop3two)], d, {a, a == 255 ? V + vreg('i') : vsrc('i', lit), 0}, 0, 0, false, 0, -1, lit);
                break;
            }
            case 6: {  // comparison -> lane mask
                const char* c = conds[rng() % std::size(conds)];
                const Op o = opNamed(std::string("v_cmp_") + c + (rng() % 2 ? "_i32" : "_u32"));
                if (e64) {
                    const uint32_t m = sdest();
                    const uint32_t a = vsrc('i', lit);
                    e.vop3(o, m, {a, a == 255 ? V + vreg('i') : vsrc('i', lit), 0}, 0, 0, false, 0, -1, lit);
                    skind[m - S] = 'm';
                } else {
                    e.vopc(o, vsrc('i', lit), vreg('i'), lit);
                }
                return;
            }
            case 7: {  // carries
                const uint32_t m = sdest();
                const unsigned k = rng() % 4;
                if (k == 0) {
                    static constexpr Op co[] = {Op::V_ADD_CO_U32, Op::V_SUB_CO_U32, Op::V_SUBREV_CO_U32};
                    const uint32_t a = vsrc('i', lit);
                    e.vop3(co[rng() % 3], d, {a, a == 255 ? V + vreg('i') : vsrc('i', lit), 0}, 0, 0, false, 0, static_cast<int>(m), lit);
                    skind[m - S] = 'm';
                } else if (k == 1) {
                    static constexpr Op ci[] = {Op::V_ADD_CO_CI_U32, Op::V_SUB_CO_CI_U32, Op::V_SUBREV_CO_CI_U32};
                    const uint32_t a = vsrc('i', lit);
                    e.vop3(ci[rng() % 3], d, {a, a == 255 ? V + vreg('i') : vsrc('i', lit), mask()}, 0, 0, false, 0, static_cast<int>(m), lit);
                    skind[m - S] = 'm';
                } else if (k == 2) {
                    static constexpr Op ci[] = {Op::V_ADD_CO_CI_U32, Op::V_SUB_CO_CI_U32, Op::V_SUBREV_CO_CI_U32};
                    e.vop2(ci[rng() % 3], d, vsrc('i', lit), vreg('i'), lit);  // carry in and out: vcc_lo
                } else {
                    // v_mad_u64_u32 v[14:15] (or v[8:9]), sdst, a, b, c64 (a VGPR pair of integers or an inline constant)
                    const uint32_t pair = rng() % 2 ? 14 : 8;
                    const uint32_t c = rng() % 2 ? 128 + rng() % 65 : V + (vkind[10] == 'i' && vkind[11] == 'i' ? 10 : 0);
                    const uint32_t a = vsrc('i', lit);
                    const bool carry = rng() % 2;
                    e.vop3(Op::V_MAD_U64_U32, pair, {a, a == 255 ? V + vreg('i') : vsrc('i', lit), c}, 0, 0, false, 0,
                           static_cast<int>(carry ? m : 125), lit);
                    vkind[pair] = vkind[pair + 1] = 'i';
                    if (carry) skind[m - S] = 'm';
                    return;
                }
                break;
            }
            default: {  // cndmask between two integers
                const uint32_t m = mask();
                if (m == 106 && !e64) {
                    e.vop2(Op::V_CNDMASK_B32, d, vsrc('i', lit), vreg('i'), lit);
                } else {
                    const uint32_t a = vsrc('i', lit);
                    e.vop3(Op::V_CNDMASK_B32, d, {a, a == 255 ? V + vreg('i') : vsrc('i', lit), m}, 0, 0, false, 0, -1, lit);
                }
                break;
            }
        }
        vkind[d] = 'i';
    }

    void imageLoad() {
        // Coordinates: two integer registers copied to v8:v9 (small values often inside the textures).
        uint32_t lit = 0;
        e.vop3(Op::V_AND_B32, 8, {V + vreg('i'), 128 + 31, 0}, 0, 0, false, 0, -1, lit);
        e.vop3(Op::V_AND_B32, 9, {V + vreg('i'), 128 + 15, 0}, 0, 0, false, 0, -1, lit);
        vkind[8] = vkind[9] = 'i';
        const uint32_t dmask = 1 + rng() % 15;
        const uint32_t base = 10 + rng() % (7 - static_cast<uint32_t>(std::popcount(dmask)));
        e.image(base, 8, 8 * (rng() % 4), dmask);
        for (int k = 0; k < std::popcount(dmask); ++k) vkind[base + static_cast<uint32_t>(k)] = 'f';
    }

    static Op opNamed(const std::string& name) {
        for (std::size_t i = 0; i < static_cast<std::size_t>(Op::Count); ++i) {
            if (name == rdna::info(static_cast<Op>(i)).name) return static_cast<Op>(i);
        }
        return Op::V_NOP;
    }

    std::vector<uint32_t> generate() {
        e.w.clear();
        vkind.fill('i');
        // v4..v7: interpolated colour, whose precision is left to the GPU: only the inexact category reads it.
        for (unsigned r = 4; r < 8; ++r) vkind[r] = category == 2 ? 'f' : 'x';
        skind.fill('i');
        const unsigned n = 20 + rng() % 40;
        for (unsigned i = 0; i < n; ++i) {
            const unsigned k = rng() % 10;
            if (k < 3) {
                salu();
            } else if (k == 3 && !compute) {
                imageLoad();
            } else if (category > 0 && k < 7) {
                valuFloat();
            } else {
                valuInt();
            }
        }
        // Fold: acc (v16) = acc * 0x9E3779B1 + r over the VGPRs (NaN replaced by 0) and the scalar values.
        uint32_t lit = 0;
        e.vop1(Op::V_MOV_B32, 16, 255, 0x12345678);
        for (uint32_t r = 0; r < 16; ++r) {
            if (vkind[r] == 'x' || (r >= 4 && r < 8)) continue;  // the interpolated inputs themselves are not folded
            uint32_t src = V + r;
            if (vkind[r] == 'f') {
                // NaN (free payload) and zeros (Vulkan does not preserve their sign) -> +0: classes 0, 1, 5, 6.
                e.vop3(Op::V_CMP_CLASS_F32, 106, {V + r, 255, 0}, 0, 0, false, 0, -1, 0x63);
                e.vop2(Op::V_CNDMASK_B32, 17, V + r, 18 /* v18 = 0 */);
                src = V + 17;
            }
            e.vop3(Op::V_MUL_LO_U32, 16, {V + 16, 255, 0}, 0, 0, false, 0, -1, 0x9E3779B1U);
            e.vop2(Op::V_ADD_NC_U32, 16, src, 16);
        }
        for (uint32_t r = 0; r < 16; ++r) {
            if (skind[r] == 'm' && !compute) {  // a lane mask: this lane's bit only (compute: the whole mask)
                e.vop3(Op::V_CNDMASK_B32, 17, {128, 129, S + r}, 0, 0, false, 0, -1, lit);
                e.vop3(Op::V_MUL_LO_U32, 16, {V + 16, 255, 0}, 0, 0, false, 0, -1, 0x9E3779B1U);
                e.vop2(Op::V_ADD_NC_U32, 16, V + 17, 16);
            } else {
                e.vop3(Op::V_MUL_LO_U32, 16, {V + 16, 255, 0}, 0, 0, false, 0, -1, 0x9E3779B1U);
                e.vop2(Op::V_ADD_NC_U32, 16, S + r, 16);
            }
        }
        if (compute) {  // vcc_lo: the whole mask of the wave
            e.vop3(Op::V_MUL_LO_U32, 16, {V + 16, 255, 0}, 0, 0, false, 0, -1, 0x9E3779B1U);
            e.vop2(Op::V_ADD_NC_U32, 16, 106, 16);
        }
        e.sop2(Op::S_CSELECT_B32, S, 129, 128);  // SCC
        e.vop2(Op::V_XOR_B32, 0, S, 16);         // packed output: v0
        return e.w;
    }
};

}  // namespace

// The same random programs run as compute shaders in groups of one wave (v0.11): every lane gets other
// inputs (prologue), the lane masks of compares and carries become masks of the whole wave (votes through
// shared memory in the translation); each lane writes its result into a buffer (epilogue).
TEST(RdnaVulkanTest, RandomProgramsAsWavesOfComputeShadersMatchTheInterpreter) {
    if (const std::string why = vulkanMissing(); !why.empty()) GTEST_SKIP() << why;
    const char* env = std::getenv("PS5V_RDNA_PROGRAMS");
    const int n = env ? std::max(1, std::atoi(env)) : 30;
    SoftwareGpu reference;
    auto vulkan = VulkanGpu::create().value();
    constexpr uint32_t kGroups = 6;
    for (int category = 0; category < 2; ++category) {
        ps5v::gpu::test::Rng rng(static_cast<uint32_t>(7171 + category));
        uint64_t compared = 0, differing = 0;
        unsigned programsDiffering = 0;
        for (int i = 0; i < n; ++i) {
            Encoder pro;
            for (uint32_t k = 0; k < 4; ++k) pro.sop1(Op::S_MOV_B32, 32 + k, 255, rng());
            for (uint32_t k = 4; k < 8; ++k) {
                pro.sop1(Op::S_MOV_B32, 32 + k, 255, std::bit_cast<uint32_t>(static_cast<float>(static_cast<int>(rng() % 2001) - 1000) / 128.0F));
            }
            // v1..v3 from the lane (v0) and the group (s16); v20 = address of the lane's result.
            const uint32_t V = 256;
            pro.vop3(Op::V_MUL_LO_U32, 1, {V + 0, 255, 0}, 0, 0, false, 0, -1, 0x9E3779B1U);
            pro.vop2(Op::V_XOR_B32, 1, 16, 1);
            pro.vop3(Op::V_MUL_LO_U32, 2, {V + 1, 255, 0}, 0, 0, false, 0, -1, rng() | 1);
            pro.vop3(Op::V_MUL_LO_U32, 3, {V + 0, 255, 0}, 0, 0, false, 0, -1, rng());
            pro.vop2(Op::V_ADD_NC_U32, 3, 255, 3, rng());
            pro.vop3(Op::V_LSHL_ADD_U32, 20, {16, 128 + 5, V + 0}, 0, 0, false, 0, -1, 0);
            pro.vop2(Op::V_LSHLREV_B32, 20, 128 + 2, 20);
            RdnaGenerator g{rng, category, {}, {}, {}};
            g.compute = true;
            const std::vector<uint32_t> body = g.generate();
            std::vector<uint32_t> words = pro.w;
            words.insert(words.end(), body.begin(), body.end());
            words.push_back(0xBEFE03C1U);  // s_mov_b32 exec_lo, -1: every lane writes
            words.push_back(0xE0701000U);  // buffer_store_dword v0, v20, s[4:7], 0 offen
            words.push_back(0x80010014U);
            words.push_back(0xBF810000U);  // s_endpgm
            RdnaProgram p;
            const std::string why = buildRdnaProgram(words, kRdnaCompute, p);
            ASSERT_EQ(why, "") << "programme " << i;
            RdnaDispatch d;
            d.program = 7;
            d.groups = {kGroups, 1, 1};
            d.size = {32, 1, 1};
            d.buffers = {kNoBuffer, 1, kNoBuffer, kNoBuffer};
            std::vector<uint8_t> zeros(kGroups * 32 * 4, 0);
            for (Backend* b : {static_cast<Backend*>(&reference), static_cast<Backend*>(vulkan.get())}) {
                b->createSurface(1, 64, kGroups / 2);
                b->upload(1, Rect{0, 0, 64, kGroups / 2}, zeros);
                b->loadRdnaProgram(7, p);
                b->dispatchRdna(d);
                b->finish();
            }
            const std::vector<uint8_t> a = reference.image(1), b = vulkan->image(1);
            uint64_t dif = 0;
            for (std::size_t k = 0; k < a.size(); k += 4) dif += std::memcmp(&a[k], &b[k], 4) != 0 ? 1U : 0U;
            compared += a.size() / 4;
            differing += dif;
            programsDiffering += dif ? 1U : 0U;
            if (dif) {
                std::string listing;
                for (const rdna::Instruction& in : p.code) listing += std::format("  {:04x}  {}\n", in.offset, rdna::disassemble(in));
                ADD_FAILURE() << std::format("categorie {} programme {} : {} voies differentes\n", category, i, dif) << listing;
            }
        }
        std::cout << std::format("[ rdna ] {} programmes aleatoires en vagues de calcul ({}) : {} voies comparees, {} differentes, "
                                 "{} programmes concernes\n",
                                 n, category == 0 ? "entiers" : "flottants exacts", compared, differing, programsDiffering);
    }
}

TEST(RdnaVulkanTest, RandomProgramsOfTheWholeSubsetMatchTheInterpreter) {
    if (const std::string why = vulkanMissing(); !why.empty()) GTEST_SKIP() << why;
    const char* env = std::getenv("PS5V_RDNA_PROGRAMS");
    const int n = env ? std::max(1, std::atoi(env)) : 40;
    for (int category = 0; category < 3; ++category) {
        ps5v::gpu::test::Rng rng(static_cast<uint32_t>(4040 + category));
        RdnaExecutors e(rng());
        std::set<Op> seen;
        uint64_t compared = 0, differing = 0;
        unsigned programsDiffering = 0;
        for (int i = 0; i < n; ++i) {
            RdnaGenerator g{rng, category, {}, {}, {}};
            const std::vector<uint32_t> words = g.generate();
            RdnaProgram p;
            const std::string why = buildRdnaProgram(words, kRdnaPackedOutput, p);
            ASSERT_EQ(why, "") << "programme " << i;
            for (const rdna::Instruction& in : p.code) seen.insert(in.op);
            std::array<uint32_t, 8> constants{};
            for (std::size_t k = 0; k < 4; ++k) constants[k] = rng();
            for (std::size_t k = 4; k < 8; ++k) constants[k] = std::bit_cast<uint32_t>(static_cast<float>(static_cast<int>(rng() % 2001) - 1000) / 128.0F);
            const auto [a, b] = e.draw(static_cast<unsigned>(i) % kMaxPrograms, p, constants);
            uint64_t d = 0;
            for (std::size_t k = 0; k < a.size(); k += 4) d += std::memcmp(&a[k], &b[k], 4) != 0 ? 1U : 0U;
            compared += a.size() / 4;
            differing += d;
            programsDiffering += d ? 1 : 0;
            if (category < 2 && d) {
                e.reference.setRdnaWaveLanes(1);
                const auto [a1, b1] = e.draw(15, p, constants);
                e.reference.setRdnaWaveLanes(32);
                uint64_t d1 = 0, dl = 0;
                for (std::size_t k = 0; k < a1.size(); k += 4) {
                    d1 += std::memcmp(&a1[k], &b1[k], 4) != 0 ? 1U : 0U;
                    dl += std::memcmp(&a1[k], &a[k], 4) != 0 ? 1U : 0U;
                }
                // Waves of 1 lane tell a lane-interaction effect from an error of the translation.
                std::string listing;
                for (const rdna::Instruction& in : p.code) listing += std::format("  {:04x}  {}\n", in.offset, rdna::disassemble(in));
                ADD_FAILURE() << std::format("categorie {} programme {} : {} pixels differents (vagues de 1 voie : {} "
                                             "differents de Vulkan, {} differents des vagues de 32)\n",
                                             category, i, d, d1, dl)
                              << listing;
            }
        }
        std::cout << std::format("[ rdna ] {} programmes aleatoires ({}) : {} instructions differentes du sous-ensemble, {} pixels "
                                 "compares, {} differents, {} programmes concernes\n",
                                 n, category == 0 ? "entiers" : category == 1 ? "flottants exacts" : "avec rcp / rsq / sqrt",
                                 seen.size(), compared, differing, programsDiffering);
    }
}

// v0.16: the pre-decoded instructions (fast path of the interpreter) give the results of the generic path, bit for
// bit. A program without its pre-decoded table (fast empty) runs every instruction through the generic path, as up
// to v0.15. The random programs above (3 categories) in the 4 denormal modes, as pixel shaders (waves of 32 and of
// 7 lanes: partial EXEC) and as compute shaders (groups of one wave); the random interpolation programs below.
RdnaProgram withoutPredecoding(const RdnaProgram& p) {
    RdnaProgram q = p;
    q.fast.clear();
    return q;
}

std::size_t predecodedCount(const RdnaProgram& p) {
    return static_cast<std::size_t>(std::count_if(p.fast.begin(), p.fast.end(), [](const RdnaFastOp& f) { return f.kind != 0; }));
}

TEST(RdnaInterpreterTest, PredecodedRandomProgramsGiveTheResultsOfTheGenericPath) {
    const char* env = std::getenv("PS5V_RDNA_PROGRAMS");
    const int n = env ? std::max(1, std::atoi(env)) : 40;
    const TestTextures t({std::pair<uint32_t, uint32_t>{16, 1}, {29, 17}, {7, 5}, {1, 1}}, 1606);
    uint64_t pixels = 0, lanes = 0, instructions = 0, predecoded = 0;
    for (int category = 0; category < 3; ++category) {
        ps5v::gpu::test::Rng rng(static_cast<uint32_t>(1600 + category));
        for (int i = 0; i < n; ++i) {
            RdnaGenerator g{rng, category, {}, {}, {}};
            const std::vector<uint32_t> words = g.generate();
            std::array<uint32_t, 8> constants{};
            for (std::size_t k = 0; k < 4; ++k) constants[k] = rng();
            for (std::size_t k = 4; k < 8; ++k) constants[k] = std::bit_cast<uint32_t>(static_cast<float>(static_cast<int>(rng() % 2001) - 1000) / 128.0F);
            for (uint32_t denorm = 0; denorm < 4; ++denorm) {  // MODE.FP_DENORM: flushing of inputs / outputs
                RdnaProgram p;
                ASSERT_EQ(buildRdnaProgram(words, kRdnaPackedOutput | denorm << 12, p), "") << "programme " << i;
                ASSERT_EQ(p.fast.size(), p.code.size());
                const RdnaProgram generic = withoutPredecoding(p);
                instructions += p.code.size();
                predecoded += predecodedCount(p);
                for (const unsigned waveLanes : {32U, 7U}) {
                    const auto fast = runGrid(p, 23, 11, constants, t.view, waveLanes);
                    const auto slow = runGrid(generic, 23, 11, constants, t.view, waveLanes);
                    EXPECT_EQ(fast, slow) << std::format("categorie {} programme {} mode {} vagues de {}", category, i, denorm, waveLanes);
                    pixels += fast.size();
                }
            }
            if (category == 2) continue;  // compute shaders: the categories of the Vulkan comparison
            ps5v::gpu::test::Rng crng(static_cast<uint32_t>(rng()));
            Encoder pro;
            for (uint32_t k = 0; k < 4; ++k) pro.sop1(Op::S_MOV_B32, 32 + k, 255, crng());
            for (uint32_t k = 4; k < 8; ++k) {
                pro.sop1(Op::S_MOV_B32, 32 + k, 255, std::bit_cast<uint32_t>(static_cast<float>(static_cast<int>(crng() % 2001) - 1000) / 128.0F));
            }
            const uint32_t V = 256;
            pro.vop3(Op::V_MUL_LO_U32, 1, {V + 0, 255, 0}, 0, 0, false, 0, -1, 0x9E3779B1U);
            pro.vop2(Op::V_XOR_B32, 1, 16, 1);
            pro.vop3(Op::V_MUL_LO_U32, 2, {V + 1, 255, 0}, 0, 0, false, 0, -1, crng() | 1);
            pro.vop3(Op::V_MUL_LO_U32, 3, {V + 0, 255, 0}, 0, 0, false, 0, -1, crng());
            pro.vop2(Op::V_ADD_NC_U32, 3, 255, 3, crng());
            pro.vop3(Op::V_LSHL_ADD_U32, 20, {16, 128 + 5, V + 0}, 0, 0, false, 0, -1, 0);
            pro.vop2(Op::V_LSHLREV_B32, 20, 128 + 2, 20);
            RdnaGenerator cg{crng, category, {}, {}, {}};
            cg.compute = true;
            const std::vector<uint32_t> body = cg.generate();
            std::vector<uint32_t> cw = pro.w;
            cw.insert(cw.end(), body.begin(), body.end());
            cw.push_back(0xBEFE03C1U);  // s_mov_b32 exec_lo, -1
            cw.push_back(0xE0701000U);  // buffer_store_dword v0, v20, s[4:7], 0 offen
            cw.push_back(0x80010014U);
            cw.push_back(0xBF810000U);  // s_endpgm
            RdnaProgram cp;
            ASSERT_EQ(buildRdnaProgram(cw, kRdnaCompute, cp), "") << "programme de calcul " << i;
            const RdnaProgram cgeneric = withoutPredecoding(cp);
            instructions += cp.code.size();
            predecoded += predecodedCount(cp);
            constexpr uint32_t kGroups = 4;
            std::array<std::vector<uint8_t>, 2> out;
            for (unsigned k = 0; k < 2; ++k) {
                out[k].assign(kGroups * 32 * 4, 0);
                const std::array<RdnaBuffer, 4> buffers{RdnaBuffer{}, RdnaBuffer{out[k]}, RdnaBuffer{}, RdnaBuffer{}};
                for (uint32_t gid = 0; gid < kGroups; ++gid) {
                    ASSERT_EQ(runRdnaGroup(k == 0 ? cp : cgeneric, {gid, 0, 0}, {32, 1, 1}, buffers), "");
                }
            }
            EXPECT_TRUE(out[0] == out[1]) << std::format("categorie {} programme de calcul {}", category, i);
            lanes += kGroups * 32;
        }
    }
    EXPECT_GT(predecoded, instructions / 4);  // the fast path is taken, not only the generic one
    std::cout << std::format("[ rdna ] chemin pre-decode / generique : {} pixels et {} voies de calcul identiques ; {} instructions "
                             "sur {} pre-decodees ({:.0f} %)\n",
                             pixels, lanes, predecoded, instructions, 100.0 * static_cast<double>(predecoded) / static_cast<double>(instructions));
}

// Random interpolation programs (pixel shaders with export): v_interp_p1 / p2 / mov of random attributes and channels
// with i, j or the linear barycentrics, f32 arithmetic with VOP3 modifiers (abs, neg, clamp, omod), comparisons,
// v_cndmask and v_cmpx (EXEC shrinks, restored before the exports), v_mov of special bit patterns, v_fmamk / v_fmaak
// with a special K (a denormal K times i = 2^100 in lanes 0..3), a denormal accumulator for v_interp_p2 (a flat
// triangle: its result is the accumulator), exports to mrt0, mrt1 and mrtz; vertex parameters with denormals, zeros of
// both signs, infinities, NaNs; the lanes of a wave from 3 triangles, in runs and alternating (the fast path computes
// the parameter differences once per run of a triangle); waves of 32, 13 and 1 lanes, the 4 denormal modes.
TEST(RdnaInterpreterTest, PredecodedInterpolationGivesTheResultsOfTheGenericPath) {
    ps5v::gpu::test::Rng rng(16016);
    auto special = [&]() -> uint32_t {
        switch (rng() % 10) {
            case 0: return rng() & 0x807FFFFFU;  // denormal (or zero)
            case 1: return rng() & 0x80000000U;  // +-0
            case 2: return 0x7F800000U | (rng() & 0x80000000U);
            case 3: return 0x7FC00000U | (rng() & 0x803FFFFFU);  // NaN
            case 4: return std::bit_cast<uint32_t>(static_cast<float>(static_cast<int>(rng() % 4001) - 2000) * 1e30F);
            default: return std::bit_cast<uint32_t>(static_cast<float>(static_cast<int>(rng() % 4001) - 2000) / 256.0F);
        }
    };
    // The same bits, except the payload of a NaN: which NaN an operation of two NaN operands returns depends on the
    // code the C++ compiler generates (the order of the operands of a commutative operation is its choice; the
    // language does not fix the result), in the generic path as in the fast one. Measured: the generic path alone
    // returns 0xFFD7CC7A in Release where it returns 0x7FC31D70 in Debug (program 21 before v_mov and v_fmamk were
    // added, lane 13, mrt1.w); in Debug, the differences all come from v_add_f32 of two NaNs (fa() + fb() in the
    // generic path, x + y in the fast one: each returns the NaN of another operand). The images do not depend on it:
    // the renderer converts a NaN colour channel and a NaN exported depth to 0.
    uint64_t waves = 0, lanesCompared = 0, values = 0, nanPayloads = 0;
    auto compare = [&](uint32_t x, uint32_t y, const std::string& where) {
        auto nan = [](uint32_t v) { return (v & 0x7F800000U) == 0x7F800000U && (v & 0x7FFFFFU) != 0; };
        ++values;
        if (x != y && nan(x) && nan(y)) {
            ++nanPayloads;
            return;
        }
        EXPECT_EQ(x, y) << where;
    };
    for (int program = 0; program < 60; ++program) {
        Encoder e;
        e.w.push_back(0xBEFC0328U);  // s_mov_b32 m0, s40
        e.sop1(Op::S_MOV_B32, 60, 126);  // s60 = EXEC, restored before the exports
        const uint32_t V = 256;
        auto vr = [&] { return 4 + rng() % 12; };  // v4..v15
        auto denormal = [&] { return (rng() & 0x807FFFFFU) | 1U; };
        for (int k = 0; k < 24; ++k) {
            switch (rng() % 14) {
                case 0:
                case 1:
                case 2: {  // v_interp_p1 / p2 / mov
                    const uint32_t op = rng() % 3, attr = rng() % 3, chan = rng() % 4;
                    const uint32_t src = op == 2 ? rng() % 3 : rng() % 4;  // i, j, li, lj (v0..v3) / p10, p20, p0
                    e.w.push_back(0xC8000000U | vr() << 18 | op << 16 | attr << 10 | chan << 8 | src);
                    break;
                }
                case 3: e.vop2(rng() % 2 ? Op::V_MUL_F32 : Op::V_SUB_F32, vr(), V + vr(), vr()); break;
                case 4:
                    e.vop3(Op::V_FMA_F32, vr(), {V + vr(), V + vr(), rng() % 2 ? V + vr() : 242U}, rng() % 8, rng() % 8, rng() % 2 == 0,
                           rng() % 4);
                    break;
                case 5: e.vop3(Op::V_ADD_F32, vr(), {V + vr(), 32 + rng() % 8, 0}, rng() % 4, rng() % 4, rng() % 3 == 0, rng() % 4); break;
                case 6:
                    e.vopc(rng() % 2 ? Op::V_CMP_LT_F32 : Op::V_CMP_NGT_F32, V + vr(), vr());
                    e.vop2(Op::V_CNDMASK_B32, vr(), V + vr(), vr());
                    break;
                case 7:
                    if (rng() % 3 == 0) e.vopc(Op::V_CMPX_LE_F32, V + vr(), vr());  // EXEC: the lanes where v <= v'
                    break;
                case 8: e.vop1(Op::V_MOV_B32, vr(), 255, special()); break;  // raw bits: a denormal reaches v_interp_p2
                case 9: e.vop2(rng() % 2 ? Op::V_FMAMK_F32 : Op::V_FMAAK_F32, vr(), V + vr(), vr(), special()); break;
                case 10: {  // a denormal accumulator for v_interp_p2 (the flat triangle: P20 = 0, the result is the accumulator)
                    const uint32_t d = vr();
                    e.vop1(Op::V_MOV_B32, d, 255, denormal());
                    e.w.push_back(0xC8000000U | d << 18 | 1U << 16 | (rng() % 3) << 10 | (rng() % 4) << 8 | rng() % 4);
                    break;
                }
                case 11: {  // a denormal K times i = 2^100 (lanes 0..3): a normal product, unless K is flushed
                    const uint32_t b = vr(), d = vr();
                    e.vop1(Op::V_MOV_B32, b, 128);
                    e.vop2(rng() % 2 ? Op::V_FMAMK_F32 : Op::V_FMAAK_F32, d, V + 0, b, denormal());
                    break;
                }
                default: e.vop2(Op::V_FMAC_F32, vr(), V + vr(), vr()); break;
            }
        }
        e.sop1(Op::S_MOV_B32, 126, 60);  // EXEC restored: the lanes switched off by v_cmpx export what they kept
        auto exp = [&](uint32_t target, uint32_t en, std::array<uint32_t, 4> src, bool done) {
            e.w.push_back(0xF8000000U | (done ? 1U << 11 : 0U) | target << 4 | en);
            e.w.push_back(src[0] | src[1] << 8 | src[2] << 16 | src[3] << 24);
        };
        exp(1, 1 + rng() % 15, {vr(), vr(), vr(), vr()}, false);
        exp(8, 1, {vr(), 0, 0, 0}, false);
        exp(0, 0xF, {4, 5, 6, 7}, true);
        e.w.push_back(0xBF810000U);  // s_endpgm
        std::array<std::array<RdnaExports, 3>, 3> tris{};
        for (auto& tri : tris) {
            for (auto& vtx : tri) {
                for (unsigned a = 0; a < 3; ++a) {
                    for (unsigned c = 0; c < 4; ++c) vtx.params[a][c] = special();
                }
            }
        }
        tris[2][1] = tris[2][2] = tris[2][0];  // a flat triangle: P10 = P20 = 0
        std::array<RdnaFragment, 32> frags{};
        for (unsigned l = 0; l < 32; ++l) {
            RdnaFragment& fr = frags[l];
            fr.i = std::bit_cast<float>(rng() % 8 == 0 ? special() : std::bit_cast<uint32_t>(static_cast<float>(rng() % 2001) / 1000.0F - 0.5F));
            fr.j = static_cast<float>(rng() % 2001) / 1000.0F - 0.5F;
            fr.li = static_cast<float>(rng() % 1001) / 1000.0F;
            fr.lj = std::bit_cast<float>(rng() % 8 == 0 ? special() : std::bit_cast<uint32_t>(static_cast<float>(rng() % 1001) / 1000.0F));
            if (l < 4) fr.i = std::ldexp(l % 2 ? -1.0F : 1.0F, 100);
            fr.x = l % 8;
            fr.y = l / 8;
            // Runs of one triangle (lanes 0..15), then alternating triangles (16..31).
            fr.vertices = &tris[l < 16 ? (l / 6) % 3 : rng() % 3];
        }
        std::array<uint32_t, 8> constants{};
        for (auto& c : constants) c = special();
        const TestTextures t({std::pair<uint32_t, uint32_t>{4, 4}, {4, 4}, {4, 4}, {4, 4}}, 3);
        for (uint32_t denorm = 0; denorm < 4; ++denorm) {
            RdnaProgram p;
            const uint32_t flags = kRdnaPixelExport | denorm << 12 | ((1U << 1) | (1U << 5)) << 16;
            ASSERT_EQ(buildRdnaProgram(e.w, flags, p), "") << "programme " << program;
            const RdnaProgram generic = withoutPredecoding(p);
            ASSERT_GE(predecodedCount(p), 8U);
            for (const unsigned n : {32U, 13U, 1U}) {
                std::array<RdnaExports, 32> a{}, b{};
                const std::span<const RdnaFragment> fr(frags.data(), n);
                ASSERT_EQ(runRdnaPixelWave(p, fr, t.view, constants, std::span(a).first(n)), "");
                ASSERT_EQ(runRdnaPixelWave(generic, fr, t.view, constants, std::span(b).first(n)), "");
                for (unsigned l = 0; l < n; ++l) {
                    const std::string where = std::format("programme {} mode {} vague de {} voie {}", program, denorm, n, l);
                    EXPECT_EQ(a[l].colourMask, b[l].colourMask) << where;
                    EXPECT_EQ(a[l].depthExported, b[l].depthExported) << where;
                    compare(a[l].depth, b[l].depth, where + " mrtz");
                    for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
                        for (unsigned c = 0; c < 4; ++c) compare(a[l].colours[k][c], b[l].colours[k][c], std::format("{} mrt{}.{}", where, k, c));
                    }
                }
                ++waves;
                lanesCompared += n;
            }
        }
    }
    std::cout << std::format("[ rdna ] interpolation pre-decodee / generique : {} vagues, {} voies, {} valeurs exportees identiques sauf {} "
                             "NaN de charge utile differente\n",
                             waves, lanesCompared, values - nanPayloads, nanPayloads);
}

// UNORM8 -> float conversion of image_load: the interpreter computes c / 255 correctly rounded;
// Vulkan leaves the method to the implementation. Measured on the 256 values of a channel.
TEST(RdnaVulkanTest, Unorm8ConversionIsMeasured) {
    if (const std::string why = vulkanMissing(); !why.empty()) GTEST_SKIP() << why;
    SoftwareGpu reference;
    auto vulkan = VulkanGpu::create().value();
    auto each = [&](auto&& f) {
        f(static_cast<Backend&>(reference));
        f(static_cast<Backend&>(*vulkan));
    };
    each([](Backend& b) { b.createSurface(0, 16, 16); });
    each([](Backend& b) { b.createSurface(1, 16, 16); });
    std::vector<uint8_t> px(16 * 16 * 4);
    for (std::size_t i = 0; i < 256; ++i) px[i * 4] = static_cast<uint8_t>(i);  // R = 16 y + x
    each([&](Backend& b) { b.upload(1, {0, 0, 16, 16}, px); });
    Encoder e;
    e.image(10, 0, 0, 0x1);                       // v10 = R / 255 of texel (x, y), slot 0
    e.vop1(Op::V_MOV_B32, 0, 256 + 10);           // packed output: the float's bits
    RdnaProgram p;
    ASSERT_EQ(buildRdnaProgram(e.w, kRdnaPackedOutput, p), "");
    each([&](Backend& b) { b.loadRdnaProgram(0, p); });
    ProgramDraw d;
    d.textures = {1, kNoTexture, kNoTexture, kNoTexture};
    const std::vector<Vertex> quad = {{0, 0, 0}, {256, 0, 0}, {0, 256, 0}, {256, 0, 0}, {256, 256, 0}, {0, 256, 0}};
    each([&](Backend& b) { b.drawProgram(d, quad); });
    const std::vector<uint8_t> a = reference.image(0), b = vulkan->image(0);
    unsigned exactRef = 0, exactVk = 0, productVk = 0;
    for (uint32_t c = 0; c < 256; ++c) {
        uint32_t ra = 0, rb = 0;
        std::memcpy(&ra, &a[c * 4], 4);
        std::memcpy(&rb, &b[c * 4], 4);
        const uint32_t quotient = bitsOf(static_cast<float>(c) / 255.0F);
        const uint32_t product = bitsOf(static_cast<float>(c) * (1.0F / 255.0F));
        exactRef += ra == quotient ? 1 : 0;
        exactVk += rb == quotient ? 1 : 0;
        productVk += rb == product ? 1 : 0;
    }
    EXPECT_EQ(exactRef, 256U);
    std::cout << std::format("[ rdna ] UNORM8 -> float sur les 256 valeurs : interprete = c / 255 pour {} ; Vulkan = c / 255 "
                             "pour {}, = c x (1 / 255) pour {}\n",
                             exactRef, exactVk, productVk);
}

// v_fma_f32 is fused (one rounding) in the interpreter; Vulkan's Fma is "inherited from OpFMul
// followed by OpFAdd" in precision: an implementation may round twice. Measured per pixel.
TEST(RdnaVulkanTest, FmaFusionIsMeasured) {
    if (const std::string why = vulkanMissing(); !why.empty()) GTEST_SKIP() << why;
    RdnaExecutors ex(9);
    Encoder e;
    e.vop1(Op::V_CVT_F32_U32, 8, 256 + 0);              // x
    e.vop1(Op::V_CVT_F32_U32, 9, 256 + 1);              // y
    e.vop2(Op::V_MUL_F32, 8, 32 + 4, 8);                // a = x * c4
    e.vop2(Op::V_MUL_F32, 9, 32 + 5, 9);                // b = y * c5
    e.vop3(Op::V_FMA_F32, 10, {256 + 8, 256 + 9, 32 + 6});  // a * b + c6
    e.vop1(Op::V_MOV_B32, 0, 256 + 10);
    RdnaProgram p;
    ASSERT_EQ(buildRdnaProgram(e.w, kRdnaPackedOutput, p), "");
    std::array<uint32_t, 8> c{};
    const float c4 = 0.1F, c5 = 0.3F, c6 = -0.7F;
    c[4] = bitsOf(c4);
    c[5] = bitsOf(c5);
    c[6] = bitsOf(c6);
    const auto [a, b] = ex.draw(0, p, c);
    unsigned same = 0, fused = 0, unfused = 0, total = 0;
    for (uint32_t y = 0; y < RdnaExecutors::kH; ++y) {
        for (uint32_t x = 0; x < RdnaExecutors::kW; ++x) {
            const std::size_t i = (std::size_t{y} * RdnaExecutors::kW + x) * 4;
            uint32_t ra = 0, rb = 0;
            std::memcpy(&ra, &a[i], 4);
            std::memcpy(&rb, &b[i], 4);
            const float fa = static_cast<float>(x) * c4, fb = static_cast<float>(y) * c5;
            const uint32_t one = bitsOf(std::fma(fa, fb, c6));
            volatile float product = fa * fb;  // rounded on its own
            const uint32_t two = bitsOf(product + c6);
            ++total;
            same += ra == rb ? 1 : 0;
            fused += rb == one ? 1 : 0;
            unfused += rb == two ? 1 : 0;
        }
    }
    std::cout << std::format("[ rdna ] v_fma_f32 sur {} pixels{} : Vulkan = interprete pour {} ; = fma (un arrondi) pour {}, "
                             "= produit puis somme (deux arrondis) pour {}\n",
                             total, ex.vulkan->exactFma() ? " (traduction exacte en doubles)" : " (Fma de GLSL)", same, fused, unfused);
    if (ex.vulkan->exactFma()) {
        EXPECT_EQ(same, total);
    }
}

// Throughput (PS5V_SHADER_BENCH=1; skipped otherwise): RDNA 2 shaders on a 1024 x 768 surface,
// interpreter (waves of 32 lanes) against Vulkan, and the cost of the translation.
TEST(RdnaVulkanTest, Throughput) {
    if (!std::getenv("PS5V_SHADER_BENCH")) GTEST_SKIP() << "mesure : PS5V_SHADER_BENCH=1";
    if (const std::string why = vulkanMissing(); !why.empty()) GTEST_SKIP() << why;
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
    both([](Backend& b) { b.createSurface(2, 29, 17); });
    std::vector<uint8_t> px(29 * 17 * 4, 0x80);
    both([&](Backend& b) { b.upload(2, {0, 0, 29, 17}, px); });
    const std::vector<Vertex> quad = {{0, 0, 0xFF0000FF}, {W * 16, 0, 0xFF00FF00}, {0, H * 16, 0xFFFF0000},
                                      {W * 16, 0, 0xFF00FF00}, {W * 16, H * 16, 0xFFFFFFFF}, {0, H * 16, 0xFFFF0000}};
    struct Bench {
        const char* name;
        std::array<uint32_t, 8> constants;
    };
    const Bench benches[] = {{"mandelbrot_int", {4, static_cast<uint32_t>(-9011), 8, static_cast<uint32_t>(-4096), 48, 0, 0, 0}},
                             {"mandelbrot_float", {bitsOf(0.003F), bitsOf(-2.2F), bitsOf(0.003F), bitsOf(-1.2F), 40, 0, 0, 0}},
                             {"blur", {2, 29, 17, 0, 0, 0, 0, 0}},
                             {"shading", {bitsOf(0.3F), 0, 0, 0, 0, 0, 0, 0}}};
    unsigned id = 0;
    for (const Bench& b : benches) {
        const RdnaProgram p = loadShader(b.name);
        auto t0 = clock::now();
        both([&](Backend& x) { x.loadRdnaProgram(id, p); });
        const double load = std::chrono::duration<double>(clock::now() - t0).count();
        ProgramDraw d;
        d.program = id;
        d.textures = {1, 2, kNoTexture, kNoTexture};
        d.constants = b.constants;
        vulkan->drawProgram(d, quad);
        vulkan->finish();
        t0 = clock::now();
        reference.drawProgram(d, quad);
        const double ref = std::chrono::duration<double>(clock::now() - t0).count();
        t0 = clock::now();
        for (int k = 0; k < 4; ++k) vulkan->drawProgram(d, quad);
        vulkan->finish();
        const double vk = std::chrono::duration<double>(clock::now() - t0).count() / 4;
        const double pixels = static_cast<double>(W) * H;
        std::cout << std::format("[ rdna ] {} ({} instructions) : interprete {:.3f} s ({:.2f} M pixels/s) ; Vulkan {:.4f} s ({:.0f} M "
                                 "pixels/s) ; chargement et traduction {:.1f} ms\n",
                                 b.name, p.code.size(), ref, pixels / ref / 1e6, vk, pixels / vk / 1e6, load * 1000);
        id = (id + 1) % kMaxPrograms;
    }
}

// Bit field extract at the edges (error found by the long random campaign: s_bfe's width has 7 bits).
// Expected values computed by hand from the definition (v >> offset) & ((1 << width) - 1), sign-extended
// for _i32, the shift alone (arithmetic for _i32) when the field reaches bit 31. The cases that
// llvm.amdgcn.ubfe / sbfe can express (5-bit width) give the same values in LLVM 18's constant folding
// (opt -passes=instcombine); s_bfe's 7-bit widths 32 and 40 cannot be expressed there.
TEST(RdnaVulkanTest, BitFieldExtractEdgeCases) {
    struct Case {
        const char* what;
        bool scalar, sign;
        uint32_t value, offset, width, expected;
    };
    const Case cases[] = {
        {"s_bfe_u32 largeur 40", true, false, 0xF0F0F0F0U, 4, 40, 0x0F0F0F0FU},
        {"s_bfe_u32 largeur 32", true, false, 0x89ABCDEFU, 0, 32, 0x89ABCDEFU},
        {"s_bfe_u32 largeur 8", true, false, 0xABCD1234U, 8, 8, 0x12U},
        {"s_bfe_i32 jusqu'au bit 31, negatif", true, true, 0x80000000U, 28, 8, 0xFFFFFFF8U},
        {"s_bfe_i32 largeur 0", true, true, 0xFFFFFFFFU, 3, 0, 0U},
        {"v_bfe_i32 champ signe", false, true, 0x00008000U, 12, 4, 0xFFFFFFF8U},
        {"v_bfe_i32 jusqu'au bit 31", false, true, 0x80000000U, 30, 4, 0xFFFFFFFEU},
        {"v_bfe_u32 jusqu'au bit 31", false, false, 0x80000000U, 30, 4, 0x2U},
        {"v_bfe_u32 largeur 31", false, false, 0xFFFFFFFFU, 0, 31, 0x7FFFFFFFU},
    };
    std::unique_ptr<RdnaExecutors> ex;
    if (vulkanMissing().empty()) ex = std::make_unique<RdnaExecutors>(3);
    unsigned id = 0;
    for (const Case& c : cases) {
        Encoder e;
        if (c.scalar) {
            // One literal per instruction: the control word goes through s41, the value is the literal.
            e.sop1(Op::S_MOV_B32, 41, 255, c.offset | c.width << 16);
            e.sop2(c.sign ? Op::S_BFE_I32 : Op::S_BFE_U32, 40, 255, 41, c.value);
            e.vop1(Op::V_MOV_B32, 0, 40);
        } else {
            e.vop1(Op::V_MOV_B32, 8, 255, c.value);
            e.vop3(c.sign ? Op::V_BFE_I32 : Op::V_BFE_U32, 0, {256 + 8, 128 + c.offset, 128 + c.width});
        }
        RdnaProgram p;
        ASSERT_EQ(buildRdnaProgram(e.w, kRdnaPackedOutput, p), "") << c.what;
        ShaderPixel px;
        uint32_t got = 0;
        ASSERT_EQ(runRdnaWave(p, std::span(&px, 1), ShaderTextures{}, std::span(&got, 1)), "");
        EXPECT_EQ(got, c.expected) << c.what;
        if (ex) {
            const auto [a, b] = ex->draw(id++ % kMaxPrograms, p, {});
            uint32_t vk = 0;
            std::memcpy(&vk, b.data(), 4);
            EXPECT_EQ(vk, c.expected) << c.what << " (Vulkan)";
        }
    }
}
