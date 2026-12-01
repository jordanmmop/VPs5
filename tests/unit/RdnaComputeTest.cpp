// RDNA 2 (gfx1030) compute shaders (v0.11): the project's shaders (tests/rdna/cs_*.ll, compiled by
// LLVM) executed by the interpreter in workgroups of waves, compared with models of their LLVM IR
// sources written here independently of the ISA; refusals of the compute subset.

#include <gtest/gtest.h>

#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "gpu/rdna/RdnaShader.h"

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

// A compute shader of tests/rdna with its .info: float mode, LDS size, group size.
struct ComputeShader {
    RdnaProgram program;
    std::array<uint32_t, 3> group{1, 1, 1};
    uint32_t flags = 0;
};
ComputeShader loadCompute(const std::string& name) {
    ComputeShader c;
    std::ifstream f(rdnaPath("bin/" + name + ".info"));
    std::string key;
    uint32_t floatMode = 0, lds = 0;
    while (f >> key) {
        if (key == "float_mode") {
            std::string v;
            f >> v;
            floatMode = static_cast<uint32_t>(std::stoul(v, nullptr, 16));
        } else if (key == "lds_bytes") {
            f >> lds;
        } else if (key == "group") {
            f >> c.group[0] >> c.group[1] >> c.group[2];
        } else {
            std::string v;
            f >> v;
        }
    }
    c.flags = kRdnaCompute | floatMode << 8 | (lds / 512) << 16;
    const std::string why = buildRdnaProgram(readWords(name), c.flags, c.program);
    EXPECT_EQ(why, "") << name;
    return c;
}

// Buffers of a dispatch, as bytes (words little endian).
struct Buffers {
    std::array<std::vector<uint8_t>, kRdnaBufferSlots> bytes;
    void setWords(unsigned slot, const std::vector<uint32_t>& w) {
        bytes[slot].assign(w.size() * 4, 0);
        for (std::size_t i = 0; i < w.size(); ++i) {
            for (unsigned k = 0; k < 4; ++k) bytes[slot][4 * i + k] = static_cast<uint8_t>(w[i] >> (8 * k));
        }
    }
    [[nodiscard]] std::vector<uint32_t> words(unsigned slot) const {
        std::vector<uint32_t> w(bytes[slot].size() / 4);
        std::memcpy(w.data(), bytes[slot].data(), w.size() * 4);
        return w;
    }
    std::array<RdnaBuffer, kRdnaBufferSlots> spans() {
        std::array<RdnaBuffer, kRdnaBufferSlots> s{};
        for (unsigned k = 0; k < kRdnaBufferSlots; ++k) s[k].bytes = std::span<uint8_t>(bytes[k]);
        return s;
    }
};

// Runs every group of the dispatch (x fastest), in order.
std::string dispatch(const ComputeShader& c, const std::array<uint32_t, 3>& groups, Buffers& b) {
    const auto spans = b.spans();
    for (uint32_t z = 0; z < groups[2]; ++z) {
        for (uint32_t y = 0; y < groups[1]; ++y) {
            for (uint32_t x = 0; x < groups[0]; ++x) {
                if (std::string e = runRdnaGroup(c.program, {x, y, z}, c.group, spans); !e.empty()) return e;
            }
        }
    }
    return {};
}

std::vector<uint32_t> randomWords(std::mt19937& rng, std::size_t n) {
    std::vector<uint32_t> w(n);
    for (uint32_t& x : w) x = static_cast<uint32_t>(rng());
    return w;
}

// ---------------------------------------------------------------------------------------------
// Models of the LLVM IR sources (tests/rdna/cs_*.ll), written from the sources, not from the ISA.
// ---------------------------------------------------------------------------------------------

std::vector<uint32_t> modelReduce(const std::vector<uint32_t>& in, uint32_t k, unsigned groups) {
    std::vector<uint32_t> out(groups, 0);
    for (unsigned g = 0; g < groups; ++g) {
        for (unsigned t = 0; t < 64; ++t) out[g] += in[g * 64 + t] * k;
    }
    return out;
}

std::vector<uint32_t> modelScan(const std::vector<uint32_t>& in) {
    std::vector<uint32_t> out(in.size());
    for (std::size_t g = 0; g < in.size(); g += 128) {
        uint32_t s = 0;
        for (std::size_t t = 0; t < 128; ++t) out[g + t] = s += in[g + t];
    }
    return out;
}

std::vector<uint32_t> modelTranspose(const std::vector<uint32_t>& in, uint32_t w, uint32_t h) {
    std::vector<uint32_t> out(std::size_t{w} * h);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) out[std::size_t{x} * h + y] = in[std::size_t{y} * w + x];
    }
    return out;
}

std::vector<uint32_t> modelHistogram(const std::vector<uint32_t>& in, unsigned groups) {
    std::vector<uint32_t> hist(256, 0);
    for (std::size_t i = 0; i < std::size_t{groups} * 256; ++i) {
        for (unsigned b = 0; b < 4; ++b) ++hist[(in[i] >> (8 * b)) & 0xFF];
    }
    return hist;
}

// cs_wave: 4 words per lane into out1, odd values packed by rank into out2 (other words unchanged).
void modelWave(const std::vector<uint32_t>& in, unsigned groups, std::vector<uint32_t>& out1, std::vector<uint32_t>& out2) {
    for (unsigned g = 0; g < groups; ++g) {
        const uint32_t* v = &in[g * 32];
        uint32_t scan[32], mask = 0, s = 0;
        for (unsigned l = 0; l < 32; ++l) scan[l] = s += v[l];
        for (unsigned l = 0; l < 32; ++l) mask |= (v[l] & 1) << l;
        const uint32_t total = scan[31], count = static_cast<uint32_t>(std::popcount(mask));
        for (unsigned l = 0; l < 32; ++l) {
            const uint32_t rank = static_cast<uint32_t>(std::popcount(mask & ((1U << l) - 1)));
            const uint32_t sr = v[l ^ 16] + v[31 - l];                        // ds_swizzle (SWAP,16) + ds_bpermute
            const uint32_t mirror = v[(l & 16) + 15 - (l & 15)];               // row_mirror
            const uint32_t x2 = v[l ^ 16] ^ mirror ^ v[0];                     // permlanex16 ^ mirror ^ first lane
            uint32_t* o = &out1[(g * 32 + l) * 4];
            o[0] = scan[l];
            o[1] = rank | count << 16;
            o[2] = sr;
            o[3] = l == 5 ? total : x2;                                       // writelane(total, 5, x2)
            if (v[l] & 1) out2[g * 32 + rank] = v[l];
        }
    }
}

std::vector<float> modelHeat(const std::vector<float>& u, float k) {
    std::vector<float> out(u);
    const std::size_t n = u.size();
    for (std::size_t i = 1; i + 1 < n; ++i) {
        const float lap = (u[i - 1] + u[i + 1]) - u[i] * 2.0F;
        out[i] = std::fma(k, lap, u[i]);
    }
    return out;
}

}  // namespace

// Each compute shader compiled by LLVM, run by the interpreter (workgroups of waves of 32 lanes,
// barriers, LDS, buffers), gives exactly what the model of its source gives.
TEST(RdnaComputeTest, ShadersMatchTheModelsOfTheirSources) {
    std::mt19937 rng(1107);
    for (int round = 0; round < 4; ++round) {
        {  // reduction: 64 groups of 64 words
            const ComputeShader c = loadCompute("cs_reduce");
            Buffers b;
            const auto in = randomWords(rng, 64 * 64);
            const uint32_t k = static_cast<uint32_t>(rng() % 1000);
            b.setWords(0, in);
            b.setWords(1, std::vector<uint32_t>(64, 0xDEADBEEF));
            b.setWords(3, {k, 0, 0, 0});
            ASSERT_EQ(dispatch(c, {64, 1, 1}, b), "");
            EXPECT_EQ(b.words(1), modelReduce(in, k, 64)) << "cs_reduce";
        }
        {  // prefix sum: 32 groups of 128 words
            const ComputeShader c = loadCompute("cs_scan");
            Buffers b;
            const auto in = randomWords(rng, 128 * 32);
            b.setWords(0, in);
            b.setWords(1, std::vector<uint32_t>(in.size(), 0));
            ASSERT_EQ(dispatch(c, {32, 1, 1}, b), "");
            EXPECT_EQ(b.words(1), modelScan(in)) << "cs_scan";
        }
        {  // transposition of a 72 x 40 matrix (9 x 5 groups of 8 x 8)
            const ComputeShader c = loadCompute("cs_transpose");
            Buffers b;
            const uint32_t w = 72, h = 40;
            const auto in = randomWords(rng, std::size_t{w} * h);
            b.setWords(0, in);
            b.setWords(1, std::vector<uint32_t>(in.size(), 0));
            b.setWords(3, {w, h, 0, 0});
            ASSERT_EQ(dispatch(c, {w / 8, h / 8, 1}, b), "");
            EXPECT_EQ(b.words(1), modelTranspose(in, w, h)) << "cs_transpose";
        }
        {  // histogram of 16 groups x 1024 bytes (skewed values: many equal bytes)
            const ComputeShader c = loadCompute("cs_histogram");
            Buffers b;
            std::vector<uint32_t> in(16 * 256);
            for (uint32_t& x : in) x = static_cast<uint32_t>(rng()) & (round % 2 ? 0x0F0F0F0FU : 0xFFFFFFFFU);
            b.setWords(0, in);
            b.setWords(1, std::vector<uint32_t>(256, 0));
            ASSERT_EQ(dispatch(c, {16, 1, 1}, b), "");
            EXPECT_EQ(b.words(1), modelHistogram(in, 16)) << "cs_histogram";
        }
        {  // wave operations: 24 groups of one wave
            const ComputeShader c = loadCompute("cs_wave");
            Buffers b;
            auto in = randomWords(rng, 24 * 32);
            if (round == 1) {
                for (uint32_t& x : in) x |= 1;  // all odd
            }
            if (round == 2) {
                for (uint32_t& x : in) x &= ~1U;  // all even
            }
            std::vector<uint32_t> out1(in.size() * 4, 0), out2(in.size(), 0x55555555);
            b.setWords(0, in);
            b.setWords(1, out1);
            b.setWords(2, out2);
            modelWave(in, 24, out1, out2);
            ASSERT_EQ(dispatch(c, {24, 1, 1}, b), "");
            EXPECT_EQ(b.words(1), out1) << "cs_wave";
            EXPECT_EQ(b.words(2), out2) << "cs_wave (valeurs impaires)";
        }
        {  // heat equation on 1024 floats
            const ComputeShader c = loadCompute("cs_heat");
            Buffers b;
            std::vector<float> u(1024);
            std::uniform_real_distribution<float> d(-100.0F, 100.0F);
            for (float& x : u) x = d(rng);
            const float k = 0.05F * static_cast<float>(round + 1);
            std::vector<uint32_t> uw(u.size());
            std::memcpy(uw.data(), u.data(), u.size() * 4);
            b.setWords(0, uw);
            b.setWords(1, std::vector<uint32_t>(u.size(), 0));
            b.setWords(3, {static_cast<uint32_t>(u.size()), std::bit_cast<uint32_t>(k), 0, 0});
            ASSERT_EQ(dispatch(c, {16, 1, 1}, b), "");
            const auto expected = modelHeat(u, k);
            std::vector<uint32_t> ew(expected.size());
            std::memcpy(ew.data(), expected.data(), ew.size() * 4);
            EXPECT_EQ(b.words(1), ew) << "cs_heat";
        }
    }
}

// A barrier really separates the steps: without it (s_barrier replaced by s_nop), the 2-wave reduction
// reads LDS words that the other wave has not written yet, and the result differs.
TEST(RdnaComputeTest, BarriersOrderTheWavesOfAGroup) {
    ComputeShader c = loadCompute("cs_reduce");
    std::vector<uint32_t> words = readWords("cs_reduce");
    unsigned replaced = 0;
    for (uint32_t& w : words) {
        if (w == 0xBF8A0000U) {  // s_barrier
            w = 0xBF800000U;     // s_nop 0
            ++replaced;
        }
    }
    ASSERT_GT(replaced, 0U);
    ComputeShader broken = c;
    ASSERT_EQ(buildRdnaProgram(words, c.flags, broken.program), "");
    std::mt19937 rng(5);
    const auto in = randomWords(rng, 64 * 8);
    Buffers good, bad;
    for (Buffers* b : {&good, &bad}) {
        b->setWords(0, in);
        b->setWords(1, std::vector<uint32_t>(8, 0));
        b->setWords(3, {1, 0, 0, 0});
    }
    ASSERT_EQ(dispatch(c, {8, 1, 1}, good), "");
    ASSERT_EQ(dispatch(broken, {8, 1, 1}, bad), "");
    EXPECT_EQ(good.words(1), modelReduce(in, 1, 8));
    EXPECT_NE(bad.words(1), good.words(1));
}

// Out-of-range accesses (beyond num_records / the buffer): loads 0, stores ignored.
TEST(RdnaComputeTest, OutOfRangeBufferAccessesAreBounded) {
    const ComputeShader c = loadCompute("cs_scan");
    std::mt19937 rng(9);
    const auto in = randomWords(rng, 128 + 40);  // second group: 40 words, then out of range
    Buffers b;
    b.setWords(0, in);
    b.setWords(1, std::vector<uint32_t>(200, 7));
    ASSERT_EQ(dispatch(c, {2, 1, 1}, b), "");
    std::vector<uint32_t> padded(in);
    padded.resize(256, 0);
    std::vector<uint32_t> expected = modelScan(padded);
    expected.resize(200);  // stores beyond 200 words ignored
    EXPECT_EQ(b.words(1), expected);
}

// What the compute subset refuses, with the reason.
TEST(RdnaComputeTest, RefusalsAreExplicit) {
    RdnaProgram p;
    // A compute shader loaded as a pixel shader: memory and barriers are refused.
    EXPECT_NE(buildRdnaProgram(readWords("cs_reduce"), 0, p).find("reservees aux shaders de calcul"), std::string::npos);
    // LDS used without LDS allocated.
    EXPECT_NE(buildRdnaProgram(readWords("cs_reduce"), kRdnaCompute | 0xF0 << 8, p).find("sans LDS allouee"), std::string::npos);
    // Too much LDS, unknown flags, packed output for a compute shader.
    EXPECT_NE(buildRdnaProgram(readWords("cs_reduce"), kRdnaCompute | 65U << 16, p).find("au plus 32768"), std::string::npos);
    EXPECT_NE(buildRdnaProgram(readWords("cs_reduce"), kRdnaCompute | 1U << 24, p).find("inconnus"), std::string::npos);
    EXPECT_NE(buildRdnaProgram(readWords("cs_reduce"), kRdnaCompute | kRdnaPackedOutput | 1U << 16, p).find("empaquetee"),
              std::string::npos);
    // image_load in a compute shader.
    EXPECT_NE(buildRdnaProgram(readWords("blur"), kRdnaCompute, p).find("image_load reserve"), std::string::npos);
    // A pixel program dispatched, groups of 0 or more than 1024 threads.
    ASSERT_EQ(buildRdnaProgram(readWords("pattern"), kRdnaPackedOutput, p), "");
    Buffers b;
    EXPECT_NE(runRdnaGroup(p, {0, 0, 0}, {32, 1, 1}, b.spans()).find("de pixels"), std::string::npos);
    const ComputeShader c = loadCompute("cs_scan");
    EXPECT_NE(runRdnaGroup(c.program, {0, 0, 0}, {1025, 1, 1}, b.spans()).find("1 a 1024"), std::string::npos);
    EXPECT_NE(runRdnaGroup(c.program, {0, 0, 0}, {0, 1, 1}, b.spans()).find("1 a 1024"), std::string::npos);
    // Unaligned buffer access: buffer_load_dword v1, off, s[0:3], 0 offset:2 ; s_endpgm.
    const std::vector<uint32_t> unaligned = {0xE0300002U, 0x80000100U, 0xBF810000U};
    ASSERT_EQ(buildRdnaProgram(unaligned, kRdnaCompute, p), "");
    b.setWords(0, std::vector<uint32_t>(8, 0));
    EXPECT_NE(runRdnaGroup(p, {0, 0, 0}, {32, 1, 1}, b.spans()).find("non aligne"), std::string::npos);
}

// ---------------------------------------------------------------------------------------------
// Translation to SPIR-V compute shaders and execution by Vulkan, compared with the interpreter.
// ---------------------------------------------------------------------------------------------

#include <cstdlib>
#include <filesystem>

#include "gpu/SoftwareGpu.h"
#include "gpu/VulkanGpu.h"

namespace {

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

const char* const kComputeShaders[] = {"cs_reduce", "cs_scan", "cs_transpose", "cs_histogram", "cs_wave", "cs_heat"};

// Interpreter (SoftwareGpu) and Vulkan with the same surfaces used as buffers (64 words per row).
struct ComputeExecutors {
    SoftwareGpu reference;
    std::unique_ptr<VulkanGpu> vulkan;
    ComputeExecutors() : vulkan(VulkanGpu::create().value()) {}
    template <typename F>
    void each(F&& f) {
        f(static_cast<Backend&>(reference));
        f(static_cast<Backend&>(*vulkan));
    }
    void buffer(unsigned id, std::vector<uint32_t> words, uint32_t width = 64) {
        const uint32_t rows = static_cast<uint32_t>((words.size() + width - 1) / width);
        words.resize(std::size_t{width} * rows, 0);
        std::vector<uint8_t> bytes(words.size() * 4);
        std::memcpy(bytes.data(), words.data(), bytes.size());
        each([&](Backend& b) {
            b.createSurface(id, width, rows);
            b.upload(id, Rect{0, 0, width, rows}, bytes);
        });
    }
    std::pair<std::vector<uint32_t>, std::vector<uint32_t>> words(unsigned id) {
        const std::vector<uint8_t> a = reference.image(id), b = vulkan->image(id);
        std::vector<uint32_t> wa(a.size() / 4), wb(b.size() / 4);
        std::memcpy(wa.data(), a.data(), a.size());
        std::memcpy(wb.data(), b.data(), b.size());
        return {wa, wb};
    }
};

// One dispatch of a shader of tests/rdna on both executors: buffers given as word vectors (none: empty).
struct ComputeRun {
    std::string name;
    std::array<uint32_t, 3> groups;
    std::array<std::vector<uint32_t>, 4> buffers;
    std::array<uint32_t, 4> widths{64, 64, 64, 64};
};

uint64_t compareDispatch(ComputeExecutors& ex, const ComputeRun& r, unsigned program, uint64_t& compared,
                         std::vector<uint32_t>* out1 = nullptr) {
    const ComputeShader c = loadCompute(r.name);
    RdnaDispatch d;
    d.program = program;
    d.groups = r.groups;
    d.size = c.group;
    for (unsigned k = 0; k < 4; ++k) {
        d.buffers[k] = r.buffers[k].empty() ? kNoBuffer : k;
        if (!r.buffers[k].empty()) ex.buffer(k, r.buffers[k], r.widths[k]);
    }
    ex.each([&](Backend& b) {
        b.loadRdnaProgram(program, c.program);
        b.dispatchRdna(d);
        b.finish();
    });
    uint64_t differing = 0;
    for (unsigned k = 0; k < 4; ++k) {
        if (r.buffers[k].empty()) continue;
        const auto [a, b] = ex.words(k);
        compared += a.size();
        for (std::size_t i = 0; i < a.size(); ++i) differing += a[i] != b[i] ? 1U : 0U;
        if (k == 1 && out1) *out1 = a;
    }
    return differing;
}

}  // namespace

// Every compute shader translated in its model (lane model for groups of 2 to 8 waves, wave model for
// one wave), and in the wave model for a group of 32 threads, gives a valid SPIR-V module.
TEST(RdnaComputeSpirvTest, TranslatedComputeShadersAreValidModules) {
    const std::string validator = spirvValidator();
    if (validator.empty()) GTEST_SKIP() << "spirv-val introuvable (PS5V_SPIRV_VAL pour l'indiquer)";
    const auto dir = std::filesystem::temp_directory_path() / "ps5v-rdna-compute-spirv";
    std::filesystem::create_directories(dir);
    for (const char* name : kComputeShaders) {
        const ComputeShader c = loadCompute(name);
        std::vector<std::array<uint32_t, 3>> sizes = {c.group};
        if (!c.program.crossLane) sizes.push_back({32, 1, 1});
        for (const auto& size : sizes) {
            for (const bool float64 : {false, true}) {
                const std::vector<uint32_t> spirv = translateRdnaComputeToSpirv(c.program, size, float64);
                ASSERT_FALSE(spirv.empty()) << name;
                const auto file = dir / std::format("{}-{}{}.spv", name, size[0] * size[1] * size[2], float64 ? "-f64" : "");
                std::ofstream(file, std::ios::binary)
                    .write(reinterpret_cast<const char*>(spirv.data()), static_cast<std::streamsize>(spirv.size() * 4));
                const std::string cmd = std::format("\"{}\" --target-env vulkan1.0 \"{}\"", validator, file.string());
                EXPECT_EQ(std::system(cmd.c_str()), 0) << name << " groupe " << size[0] * size[1] * size[2];
                if (!float64 && size == c.group) {
                    std::cout << std::format("[ rdna ] {} : {} instructions RDNA 2 -> {} mots SPIR-V (modele {})\n", name,
                                             c.program.code.size(), spirv.size(),
                                             size[0] * size[1] * size[2] <= 32 ? "vague" : "voie");
                }
            }
        }
    }
    // Cross-lane operations in a group of more than one wave: not translated.
    const ComputeShader wave = loadCompute("cs_wave");
    EXPECT_TRUE(translateRdnaComputeToSpirv(wave.program, {64, 1, 1}).empty());
    std::filesystem::remove_all(dir);
}

// The six compute shaders compiled by LLVM: Vulkan (translation) gives the same buffers as the interpreter,
// word for word, on several data sets.
TEST(RdnaComputeVulkanTest, ComputeShadersMatchTheInterpreter) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    ComputeExecutors ex;
    std::mt19937 rng(2024);
    uint64_t compared = 0, differing = 0;
    for (int round = 0; round < 3; ++round) {
        const uint32_t k = static_cast<uint32_t>(rng() % 1000);
        std::vector<uint32_t> out;
        {
            const auto in = randomWords(rng, 64 * 64);
            differing += compareDispatch(ex, {"cs_reduce", {64, 1, 1}, {in, std::vector<uint32_t>(64, 0xDEADBEEF), {}, {k, 0, 0, 0}},
                                              {64, 64, 64, 4}}, 1, compared, &out);
            out.resize(64);
            EXPECT_EQ(out, modelReduce(in, k, 64));
        }
        {
            const auto in = randomWords(rng, 128 * 32);
            differing += compareDispatch(ex, {"cs_scan", {32, 1, 1}, {in, std::vector<uint32_t>(in.size(), 0), {}, {}}}, 2, compared, &out);
            EXPECT_EQ(out, modelScan(in));
        }
        {
            const uint32_t w = 72, h = 40;
            const auto in = randomWords(rng, std::size_t{w} * h);
            differing += compareDispatch(ex, {"cs_transpose", {w / 8, h / 8, 1}, {in, std::vector<uint32_t>(in.size(), 0), {}, {w, h, 0, 0}},
                                              {64, 64, 64, 4}}, 3, compared, &out);
            EXPECT_EQ(out, modelTranspose(in, w, h));
        }
        {
            std::vector<uint32_t> in(16 * 256);
            for (uint32_t& x : in) x = static_cast<uint32_t>(rng()) & (round == 1 ? 0x03030303U : 0xFFFFFFFFU);
            differing += compareDispatch(ex, {"cs_histogram", {16, 1, 1}, {in, std::vector<uint32_t>(256, 0), {}, {}}}, 4, compared, &out);
            EXPECT_EQ(out, modelHistogram(in, 16));
        }
        {
            auto in = randomWords(rng, 24 * 32);
            if (round == 1) {
                for (uint32_t& x : in) x |= 1;
            }
            std::vector<uint32_t> out1(in.size() * 4, 0), out2(in.size(), 0x55555555);
            std::vector<uint32_t> e1 = out1, e2 = out2;
            modelWave(in, 24, e1, e2);
            differing += compareDispatch(ex, {"cs_wave", {24, 1, 1}, {in, out1, out2, {}}}, 5, compared, &out);
            EXPECT_EQ(out, e1);
        }
        {
            std::vector<float> u(1024);
            std::uniform_real_distribution<float> dist(-100.0F, 100.0F);
            for (float& x : u) x = dist(rng);
            const float kf = 0.07F * static_cast<float>(round + 1);
            std::vector<uint32_t> uw(u.size());
            std::memcpy(uw.data(), u.data(), uw.size() * 4);
            differing += compareDispatch(ex, {"cs_heat", {16, 1, 1}, {uw, std::vector<uint32_t>(u.size(), 0), {},
                                                                     {static_cast<uint32_t>(u.size()), std::bit_cast<uint32_t>(kf), 0, 0}},
                                              {64, 64, 64, 4}}, 6, compared, &out);
            const auto expected = modelHeat(u, kf);
            std::vector<uint32_t> ew(expected.size());
            std::memcpy(ew.data(), expected.data(), ew.size() * 4);
            EXPECT_EQ(out, ew);
        }
    }
    EXPECT_EQ(differing, 0U);
    std::cout << std::format("[ rdna ] 6 shaders de calcul x 3 jeux de donnees : {} mots compares (interprete / Vulkan), {} differents\n",
                             compared, differing);
}

// Throughput (PS5V_SHADER_BENCH=1): interpreter and Vulkan on larger dispatches (Vulkan: second run, the
// translation and the pipeline excluded; the first run gives them).
TEST(RdnaComputeVulkanTest, Throughput) {
    if (!std::getenv("PS5V_SHADER_BENCH")) GTEST_SKIP() << "mesure de debit : PS5V_SHADER_BENCH=1";
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    ComputeExecutors ex;
    std::mt19937 rng(99);
    using clock = std::chrono::steady_clock;
    struct Bench {
        const char* name;
        std::array<uint32_t, 3> groups;
        std::array<std::size_t, 4> words;  // buffer sizes (0: none)
        std::array<uint32_t, 4> params;    // buffer 3 when words[3] == 4
    };
    const Bench benches[] = {
        {"cs_reduce", {8192, 1, 1}, {524288, 8192, 0, 4}, {3, 0, 0, 0}},
        {"cs_scan", {4096, 1, 1}, {524288, 524288, 0, 0}, {}},
        {"cs_transpose", {64, 64, 1}, {262144, 262144, 0, 4}, {512, 512, 0, 0}},
        {"cs_histogram", {2048, 1, 1}, {524288, 256, 0, 0}, {}},
        {"cs_wave", {8192, 1, 1}, {262144, 1048576, 262144, 0}, {}},
        {"cs_heat", {4096, 1, 1}, {262144, 262144, 0, 4}, {262144, std::bit_cast<uint32_t>(0.1F), 0, 0}},
    };
    unsigned id = 0;
    for (const Bench& bench : benches) {
        const ComputeShader c = loadCompute(bench.name);
        RdnaDispatch d;
        d.program = id;
        d.groups = bench.groups;
        d.size = c.group;
        for (unsigned k = 0; k < 4; ++k) {
            d.buffers[k] = bench.words[k] ? k : kNoBuffer;
            if (!bench.words[k]) continue;
            if (k == 3) {
                ex.buffer(3, {bench.params[0], bench.params[1], bench.params[2], bench.params[3]}, 4);
            } else {
                ex.buffer(k, k == 0 ? randomWords(rng, bench.words[k]) : std::vector<uint32_t>(bench.words[k], 0), 2048);
            }
        }
        ex.each([&](Backend& b) { b.loadRdnaProgram(id, c.program); });
        auto t0 = clock::now();
        ex.reference.dispatchRdna(d);
        const double ref = std::chrono::duration<double>(clock::now() - t0).count();
        t0 = clock::now();
        ex.vulkan->dispatchRdna(d);
        ex.vulkan->finish();
        const double first = std::chrono::duration<double>(clock::now() - t0).count();
        t0 = clock::now();
        ex.vulkan->dispatchRdna(d);
        ex.vulkan->finish();
        const double vk = std::chrono::duration<double>(clock::now() - t0).count();
        const double threads = static_cast<double>(bench.groups[0]) * bench.groups[1] * bench.groups[2] * c.group[0] * c.group[1] * c.group[2];
        std::cout << std::format("[ rdna ] {:<13} {:>8.0f} fils : interprete {:.3f} s ({:.1f} M fils/s), Vulkan {:.3f} s ({:.1f} M fils/s), "
                                 "premier lancement avec traduction {:.3f} s\n",
                                 bench.name, threads, ref, threads / ref / 1e6, vk, threads / vk / 1e6, first);
        ++id;
    }
}
