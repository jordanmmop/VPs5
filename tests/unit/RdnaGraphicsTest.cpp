// RDNA 2 (gfx1030) graphics pipeline (v0.12): vertex shaders exporting position and parameters, pixel
// shaders interpolating them (v_interp_*) and exporting their colour, all written for the project in
// LLVM IR (tests/rdna/gfx_*.ll) and compiled by LLVM. The reference rendering is compared with models of
// the sources; Vulkan with the reference, the interpolation difference being measured.

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "gpu/SoftwareGpu.h"
#include "gpu/VulkanGpu.h"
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

// A graphics shader of tests/rdna with its .info (kind, float mode, inputs).
RdnaProgram loadGraphics(const std::string& name, uint32_t* flagsOut = nullptr) {
    std::ifstream f(rdnaPath("bin/" + name + ".info"));
    std::string key, value, kind;
    uint32_t floatMode = 0, inputs = 0;
    while (f >> key >> value) {
        if (key == "kind") kind = value;
        if (key == "float_mode") floatMode = static_cast<uint32_t>(std::stoul(value, nullptr, 16));
        if (key == "inputs") inputs = static_cast<uint32_t>(std::stoul(value, nullptr, 16));
    }
    const uint32_t flags = (kind == "vertex" ? kRdnaVertex : kRdnaPixelExport) | floatMode << 8 | inputs << 16;
    if (flagsOut) *flagsOut = flags;
    RdnaProgram p;
    EXPECT_EQ(buildRdnaProgram(readWords(name), flags, p), "") << name;
    return p;
}

float f(uint32_t b) { return std::bit_cast<float>(b); }
uint32_t u(float x) { return std::bit_cast<uint32_t>(x); }

// Vertices: 12 floats each (position x, y, z, w; colour r, g, b, a; texture u, v; 2 unused).
struct Scene {
    std::vector<float> vertices;
    std::array<float, 16> matrix{};  // gfx_vs_transform (rows)
    [[nodiscard]] uint32_t count() const { return static_cast<uint32_t>(vertices.size() / 12); }
};

constexpr uint32_t kW = 64, kH = 48;

// Triangles on the 1/16-pixel grid (w = 1), some partly outside the surface: exact in both rasterizers.
Scene gridScene(std::mt19937& rng, unsigned triangles) {
    Scene s;
    for (unsigned t = 0; t < 3 * triangles; ++t) {
        const float xs = static_cast<float>(static_cast<int>(rng() % (96 * 16)) - 16 * 16) / 16.0F;
        const float ys = static_cast<float>(static_cast<int>(rng() % (72 * 16)) - 12 * 16) / 16.0F;
        s.vertices.insert(s.vertices.end(), {xs / (kW / 2.0F) - 1.0F, ys / (kH / 2.0F) - 1.0F, 0.5F, 1.0F});
        for (int c = 0; c < 4; ++c) s.vertices.push_back(static_cast<float>(rng() % 256) / 255.0F);
        s.vertices.insert(s.vertices.end(), {static_cast<float>(rng() % 1024) / 1024.0F, static_cast<float>(rng() % 1024) / 1024.0F, 0, 0});
    }
    return s;
}

// Perspective on the grid: screen positions on the 1/16-pixel grid, w a power of two per vertex (0.5 to 4):
// x w and x / w are exact, so the two rasterizers see the same positions; the interpolation is perspective.
Scene gridPerspectiveScene(std::mt19937& rng, unsigned triangles) {
    Scene s = gridScene(rng, triangles);
    for (std::size_t k = 0; k < s.vertices.size(); k += 12) {
        const float w = std::ldexp(1.0F, static_cast<int>(rng() % 4) - 1);
        for (std::size_t c = 0; c < 4; ++c) s.vertices[k + c] *= w;  // z = 0.5 w: inside [0, w]
    }
    return s;
}

// A tilted plane seen in perspective: w = 1 + a y (gfx_vs_transform); positions off the 1/16-pixel grid.
Scene perspectiveScene(std::mt19937& rng, unsigned triangles) {
    Scene s;
    const float a = 0.8F;
    s.matrix = {0.9F, 0.0F, 0.0F, 0.05F, 0.0F, 0.9F, 0.0F, 0.1F, 0.0F, 0.5F * a, 0.0F, 0.5F, 0.0F, a, 0.0F, 1.0F};
    for (unsigned t = 0; t < 3 * triangles; ++t) {
        const float x = static_cast<float>(static_cast<int>(rng() % 2001) - 1000) / 1000.0F;
        const float y = static_cast<float>(static_cast<int>(rng() % 1201) - 600) / 1000.0F;
        s.vertices.insert(s.vertices.end(), {x, y, 0.0F, 1.0F});
        for (int c = 0; c < 4; ++c) s.vertices.push_back(static_cast<float>(rng() % 256) / 255.0F);
        s.vertices.insert(s.vertices.end(), {static_cast<float>(rng() % 1024) / 1024.0F, static_cast<float>(rng() % 1024) / 1024.0F, 0, 0});
    }
    return s;
}

// ---------------------------------------------------------------------------------------------
// Models of the LLVM IR sources (tests/rdna/gfx_*.ll), written from the sources.
// ---------------------------------------------------------------------------------------------

RdnaExports modelVertex(const std::string& vs, const Scene& s, uint32_t k) {
    const float* v = &s.vertices[12 * std::size_t{k}];
    RdnaExports e;
    float pos[4] = {v[0], v[1], v[2], v[3]};
    if (vs == "gfx_vs_transform") {
        const auto& m = s.matrix;
        for (std::size_t r = 0; r < 4; ++r) pos[r] = ((m[4 * r] * v[0] + m[4 * r + 1] * v[1]) + m[4 * r + 2] * v[2]) + m[4 * r + 3];
    }
    for (std::size_t c = 0; c < 4; ++c) e.pos[c] = u(pos[c]);
    e.position = true;
    for (std::size_t c = 0; c < 4; ++c) e.params[0][c] = u(v[4 + c]);
    e.params[1] = {u(v[8]), u(v[9]), u(0.0F), u(1.0F)};
    e.paramMask = 3;
    return e;
}

// v_interp_p1 then v_interp_p2 of a channel: fma(P20, j, fma(P10, i, P0)), float32.
float interp(const std::array<RdnaExports, 3>& t, unsigned attr, unsigned chan, float i, float j) {
    const float p0 = f(t[0].params[attr][chan]), p10 = f(t[1].params[attr][chan]) - p0, p20 = f(t[2].params[attr][chan]) - p0;
    return std::fma(p20, j, std::fma(p10, i, p0));
}

uint32_t outf(const std::array<float, 4>& c) {
    uint32_t r = 0;
    for (unsigned k = 0; k < 4; ++k) {
        float v = c[k];
        if (std::isnan(v) || v < 0.0F) v = 0.0F;
        if (v > 1.0F) v = 1.0F;
        r |= static_cast<uint32_t>(std::nearbyint(v * 255.0F)) << (8 * k);
    }
    return r;
}

struct Texture {
    uint32_t w = 0, h = 0;
    std::vector<uint32_t> texels;
};

// The pixel shader of `ps` at one pixel: the packed colour (all shaders export mrt0).
uint32_t modelPixel(const std::string& ps, const std::array<RdnaExports, 3>& t, const RdnaFragment& fr, const Texture& tex) {
    if (ps == "gfx_ps_colour") {
        return outf({interp(t, 0, 0, fr.i, fr.j), interp(t, 0, 1, fr.i, fr.j), interp(t, 0, 2, fr.i, fr.j), interp(t, 0, 3, fr.i, fr.j)});
    }
    if (ps == "gfx_ps_bits") return u(interp(t, 1, 0, fr.i, fr.j));
    if (ps == "gfx_ps_texture") {
        const float uu = interp(t, 1, 0, fr.i, fr.j), vv = interp(t, 1, 1, fr.i, fr.j);
        auto toInt = [](float x) -> int64_t {  // fptosi (v_cvt_i32_f32: truncation, saturated)
            if (std::isnan(x)) return 0;
            return static_cast<int64_t>(std::clamp(std::trunc(x), -2147483648.0F, 2147483520.0F));
        };
        const int64_t x = toInt(uu * static_cast<float>(tex.w)), y = toInt(vv * static_cast<float>(tex.h));
        const uint32_t texel = (x >= 0 && y >= 0 && x < tex.w && y < tex.h) ? tex.texels[static_cast<std::size_t>(y * tex.w + x)] : 0;
        auto channel = [&](unsigned c) { return static_cast<float>((texel >> (8 * c)) & 0xFF) / 255.0F; };
        return outf({channel(0) * interp(t, 0, 0, fr.i, fr.j), channel(1) * interp(t, 0, 1, fr.i, fr.j),
                     channel(2) * interp(t, 0, 2, fr.i, fr.j), channel(3)});
    }
    // gfx_ps_checker: linear interpolation, cells of 8 x 8 pixels
    std::array<float, 4> c = {interp(t, 0, 0, fr.li, fr.lj), interp(t, 0, 1, fr.li, fr.lj), interp(t, 0, 2, fr.li, fr.lj), 1.0F};
    if (((fr.x >> 3) ^ (fr.y >> 3)) & 1) {
        for (std::size_t k = 0; k < 3; ++k) c[k] = 1.0F - c[k];
    }
    return outf(c);
}

// The rendering of a scene by the models: vertex model, the reference's viewport transform, rasterization
// and barycentric coordinates (SoftwareGpu::rasterize), pixel model.
std::vector<uint32_t> modelImage(const std::string& vs, const std::string& ps, const Scene& s, const Texture& tex, uint32_t clear) {
    std::vector<uint32_t> image(std::size_t{kW} * kH, clear);
    for (uint32_t t = 0; t + 2 < s.count(); t += 3) {
        const std::array<RdnaExports, 3> tri = {modelVertex(vs, s, t), modelVertex(vs, s, t + 1), modelVertex(vs, s, t + 2)};
        std::array<Vertex, 3> screen{};
        std::array<double, 3> w{};
        bool visible = true;
        for (unsigned k = 0; k < 3; ++k) {
            const float x = f(tri[k].pos[0]), y = f(tri[k].pos[1]), z = f(tri[k].pos[2]), ww = f(tri[k].pos[3]);
            const float fx = 32.0F * (x / ww) + 32.0F, fy = 24.0F * (y / ww) + 24.0F;
            visible = visible && ww > 0.0F && z >= 0.0F && z <= ww;
            screen[k] = {static_cast<int32_t>(std::nearbyint(fx * 256.0F)), static_cast<int32_t>(std::nearbyint(fy * 256.0F)), 0};
            w[k] = ww;
        }
        if (!visible) continue;
        SoftwareGpu::rasterize(screen[0], screen[1], screen[2], kW, kH, [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
            const double a = static_cast<double>(area);
            const double la = static_cast<double>(wa) / a, lb = static_cast<double>(wb) / a, lc = static_cast<double>(wc) / a;
            const double qa = la / w[0], qb = lb / w[1], qc = lc / w[2], sum = qa + qb + qc;
            RdnaFragment fr;
            fr.i = static_cast<float>(qb / sum);
            fr.j = static_cast<float>(qc / sum);
            fr.li = static_cast<float>(lb);
            fr.lj = static_cast<float>(lc);
            fr.x = x;
            fr.y = y;
            image[std::size_t{y} * kW + x] = modelPixel(ps, tri, fr, tex);
        }, 8);
    }
    return image;
}

// Executors with the same surfaces: 0 = target (64 x 48), 1 = vertex buffer (12 words per row),
// 2 = matrix (16 x 1), 3 = texture (16 x 16).
struct GraphicsExecutors {
    SoftwareGpu reference;
    std::unique_ptr<VulkanGpu> vulkan;
    explicit GraphicsExecutors(bool withVulkan) {
        if (withVulkan) vulkan = VulkanGpu::create().value();
    }
    template <typename F>
    void each(F&& fn) {
        fn(static_cast<Backend&>(reference));
        if (vulkan) fn(static_cast<Backend&>(*vulkan));
    }
    void surface(unsigned id, uint32_t w, uint32_t h, const std::vector<uint32_t>& words) {
        std::vector<uint8_t> bytes(words.size() * 4);
        if (!bytes.empty()) std::memcpy(bytes.data(), words.data(), bytes.size());
        each([&](Backend& b) {
            b.createSurface(id, w, h);
            b.upload(id, Rect{0, 0, w, h}, bytes);
        });
    }
    // Draws the scene (vertex program 0, pixel program 1); returns the images (reference, Vulkan or empty).
    std::pair<std::vector<uint32_t>, std::vector<uint32_t>> draw(const std::string& vs, const std::string& ps, const Scene& s,
                                                                 const Texture& tex, uint32_t clear) {
        const RdnaProgram v = loadGraphics(vs), p = loadGraphics(ps);
        surface(0, kW, kH, std::vector<uint32_t>(std::size_t{kW} * kH, clear));
        std::vector<uint32_t> vb(s.vertices.size());
        std::memcpy(vb.data(), s.vertices.data(), vb.size() * 4);
        surface(1, 12, s.count(), vb);
        std::vector<uint32_t> m(16);
        std::memcpy(m.data(), s.matrix.data(), 64);
        surface(2, 16, 1, m);
        surface(3, tex.w, tex.h, tex.texels);
        RdnaDraw d;
        d.surface = 0;
        d.vertexProgram = 0;
        d.pixelProgram = 1;
        d.count = s.count();
        d.buffers = {1, 2, kNoBuffer, kNoBuffer};
        d.textures = {3, kNoTexture, kNoTexture, kNoTexture};
        each([&](Backend& b) {
            b.loadRdnaProgram(0, v);
            b.loadRdnaProgram(1, p);
            b.drawRdnaPipeline(d);
            b.finish();
        });
        auto words = [](const std::vector<uint8_t>& bytes) {
            std::vector<uint32_t> w(bytes.size() / 4);
            std::memcpy(w.data(), bytes.data(), bytes.size());
            return w;
        };
        return {words(reference.image(0)), vulkan ? words(vulkan->image(0)) : std::vector<uint32_t>{}};
    }
};

Texture randomTexture(std::mt19937& rng) {
    Texture t{16, 16, {}};
    for (int k = 0; k < 256; ++k) t.texels.push_back(static_cast<uint32_t>(rng()));
    return t;
}

enum class Kind { Grid, GridPerspective, Free };
struct Case {
    const char* vs;
    const char* ps;
    Kind kind;
};
const Case kCases[] = {{"gfx_vs_basic", "gfx_ps_colour", Kind::Grid},
                       {"gfx_vs_basic", "gfx_ps_texture", Kind::Grid},
                       {"gfx_vs_basic", "gfx_ps_checker", Kind::Grid},
                       {"gfx_vs_basic", "gfx_ps_bits", Kind::Grid},
                       {"gfx_vs_basic", "gfx_ps_colour", Kind::GridPerspective},
                       {"gfx_vs_basic", "gfx_ps_texture", Kind::GridPerspective},
                       {"gfx_vs_basic", "gfx_ps_bits", Kind::GridPerspective},
                       {"gfx_vs_transform", "gfx_ps_colour", Kind::Free},
                       {"gfx_vs_transform", "gfx_ps_texture", Kind::Free},
                       {"gfx_vs_transform", "gfx_ps_bits", Kind::Free}};
Scene sceneOf(Kind k, std::mt19937& rng, unsigned triangles) {
    if (k == Kind::Grid) return gridScene(rng, triangles);
    if (k == Kind::GridPerspective) return gridPerspectiveScene(rng, triangles);
    return perspectiveScene(rng, triangles);
}
const char* kindName(Kind k) {
    return k == Kind::Grid ? "grille, w = 1" : k == Kind::GridPerspective ? "grille, perspective" : "perspective libre";
}

}  // namespace

// The vertex shaders compiled by LLVM, run by waves of 32 vertices: the exports of their source's model.
TEST(RdnaGraphicsTest, VertexShadersExportWhatTheirSourcesCompute) {
    std::mt19937 rng(31);
    for (const char* vs : {"gfx_vs_basic", "gfx_vs_transform"}) {
        const RdnaProgram p = loadGraphics(vs);
        const Scene s = std::string(vs) == "gfx_vs_basic" ? gridScene(rng, 40) : perspectiveScene(rng, 40);
        std::vector<uint32_t> vb(s.vertices.size()), m(16);
        std::memcpy(vb.data(), s.vertices.data(), vb.size() * 4);
        std::memcpy(m.data(), s.matrix.data(), 64);
        std::vector<uint8_t> b0(vb.size() * 4), b1(64);
        std::memcpy(b0.data(), vb.data(), b0.size());
        std::memcpy(b1.data(), m.data(), 64);
        std::array<RdnaBuffer, 4> buffers{};
        buffers[0].bytes = b0;
        buffers[1].bytes = b1;
        std::vector<uint32_t> ids(s.count());
        for (uint32_t k = 0; k < s.count(); ++k) ids[k] = k;
        std::vector<RdnaExports> out(s.count());
        for (uint32_t k = 0; k < s.count(); k += 32) {
            const std::size_t n = std::min<std::size_t>(32, s.count() - k);
            ASSERT_EQ(runRdnaVertexWave(p, std::span(ids).subspan(k, n), buffers, std::span(out).subspan(k, n)), "") << vs;
        }
        for (uint32_t k = 0; k < s.count(); ++k) {
            const RdnaExports e = modelVertex(vs, s, k);
            EXPECT_EQ(out[k].pos, e.pos) << vs << " sommet " << k;
            EXPECT_EQ(out[k].params[0], e.params[0]) << vs << " sommet " << k;
            EXPECT_EQ(out[k].params[1], e.params[1]) << vs << " sommet " << k;
            EXPECT_EQ(out[k].paramMask, 3U);
        }
        EXPECT_EQ(p.params, 2U) << vs;
    }
}

// The whole reference pipeline (vertex shader, rasterization, interpolation, pixel shader, export) gives
// the image of the models of the sources, in waves of 32 and of 1 lane.
TEST(RdnaGraphicsTest, ReferenceImagesMatchTheModelsOfTheSources) {
    std::mt19937 rng(77);
    GraphicsExecutors ex(false);
    uint64_t pixels = 0;
    for (const Case& c : kCases) {
        for (int round = 0; round < 3; ++round) {
            const Scene s = sceneOf(c.kind, rng, 12);
            const Texture tex = randomTexture(rng);
            const auto expected = modelImage(c.vs, c.ps, s, tex, 0xFF102030U);
            for (unsigned lanes : {32U, 1U}) {
                ex.reference.setRdnaWaveLanes(lanes);
                const auto [ref, vk] = ex.draw(c.vs, c.ps, s, tex, 0xFF102030U);
                EXPECT_EQ(ref, expected) << c.vs << " + " << c.ps << " (vagues de " << lanes << ")";
            }
            ex.reference.setRdnaWaveLanes(32);
            for (uint32_t px : expected) pixels += px != 0xFF102030U ? 1 : 0;
        }
    }
    EXPECT_GT(pixels, 10000U);  // the scenes really draw
}

// What the graphics pipeline refuses, with the reason.
TEST(RdnaGraphicsTest, RefusalsAreExplicit) {
    RdnaProgram p;
    uint32_t vsFlags = 0, psFlags = 0;
    loadGraphics("gfx_vs_basic", &vsFlags);
    loadGraphics("gfx_ps_colour", &psFlags);
    // A pixel shader with interpolation as a vertex shader, and the reverse.
    EXPECT_NE(buildRdnaProgram(readWords("gfx_ps_colour"), kRdnaVertex, p).find("interpolation reservee"), std::string::npos);
    EXPECT_NE(buildRdnaProgram(readWords("gfx_vs_basic"), kRdnaPixelExport | 2U << 16, p).find("reservees aux shaders de calcul"),
              std::string::npos);
    // Exports and interpolation outside the graphics pipeline.
    EXPECT_NE(buildRdnaProgram(readWords("gfx_ps_colour"), 0, p).find("reservee aux shaders de pixels a export"), std::string::npos);
    EXPECT_NE(buildRdnaProgram(readWords("gfx_vs_basic"), kRdnaCompute, p).find("export reserve au pipeline graphique"), std::string::npos);
    // Inputs outside PERSP_CENTER, LINEAR_CENTER, POS_X_FLOAT, POS_Y_FLOAT; two stages at once.
    EXPECT_NE(buildRdnaProgram(readWords("gfx_ps_colour"), kRdnaPixelExport | 1U << 16, p).find("non prises en charge"), std::string::npos);
    EXPECT_NE(buildRdnaProgram(readWords("gfx_vs_basic"), kRdnaVertex | kRdnaCompute, p).find("plusieurs etages"), std::string::npos);
    // A vertex shader exporting mrt0: exp mrt0 v0, v1, v2, v3 done ; s_endpgm.
    EXPECT_NE(buildRdnaProgram(std::vector<uint32_t>{0xF800080FU, 0x03020100U, 0xBF810000U}, kRdnaVertex, p).find("exporte pos0"),
              std::string::npos);
    // A pixel shader exporting a parameter: exp param0 ...
    EXPECT_NE(buildRdnaProgram(std::vector<uint32_t>{0xF800020FU, 0x03020100U, 0xBF810000U}, kRdnaPixelExport, p).find("exporte mrt0"),
              std::string::npos);
    // attr8: v_interp_p1_f32_e32 v0, v0, attr8.x
    EXPECT_NE(buildRdnaProgram(std::vector<uint32_t>{0xC8002000U, 0xBF810000U}, kRdnaPixelExport | 2U << 16, p).find("attr7"),
              std::string::npos);
}

// The translations (vertex and pixel shaders, with and without FMA in doubles) are valid SPIR-V modules.
TEST(RdnaGraphicsSpirvTest, TranslatedShadersAreValidModules) {
    const char* env = std::getenv("PS5V_SPIRV_VAL");
    const std::string tool = env ? env : "spirv-val";
#if defined(_WIN32)
    const std::string probe = "\"" + tool + "\" --version >NUL 2>&1";
#else
    const std::string probe = "\"" + tool + "\" --version >/dev/null 2>&1";
#endif
    if (std::system(probe.c_str()) != 0) GTEST_SKIP() << "spirv-val introuvable (PS5V_SPIRV_VAL pour l'indiquer)";
    const auto dir = std::filesystem::temp_directory_path() / "ps5v-rdna-graphics-spirv";
    std::filesystem::create_directories(dir);
    for (const char* name : {"gfx_vs_basic", "gfx_vs_transform", "gfx_ps_colour", "gfx_ps_texture", "gfx_ps_bits", "gfx_ps_checker"}) {
        const RdnaProgram p = loadGraphics(name);
        for (const bool float64 : {false, true}) {
            const std::vector<uint32_t> spirv = translateRdnaGraphicsToSpirv(p, float64);
            ASSERT_FALSE(spirv.empty()) << name;
            const auto file = dir / std::format("{}{}.spv", name, float64 ? "-f64" : "");
            std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(spirv.data()), static_cast<std::streamsize>(spirv.size() * 4));
            const std::string cmd = std::format("\"{}\" --target-env vulkan1.0 \"{}\"", tool, file.string());
            EXPECT_EQ(std::system(cmd.c_str()), 0) << name << (float64 ? " (FMA en doubles)" : "");
            if (!float64) {
                std::cout << std::format("[ rdna ] {} : {} instructions RDNA 2 -> {} mots SPIR-V\n", name, p.code.size(), spirv.size());
            }
        }
    }
    std::filesystem::remove_all(dir);
}

// Vulkan against the reference: the same triangles (pixels drawn: identical coverage), colours compared,
// and the interpolation measured in ulp through the exact bits exported by gfx_ps_bits.
TEST(RdnaGraphicsVulkanTest, ImagesAreComparedAndTheInterpolationIsMeasured) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    std::mt19937 rng(2025);
    const bool llvmpipe = probe.value()->deviceName().find("llvmpipe") != std::string::npos;
    GraphicsExecutors ex(true);
    const char* env = std::getenv("PS5V_RDNA_SCENES");
    const int rounds = env ? std::max(1, std::atoi(env)) : 4;
    constexpr uint32_t kClear = 0x00000000U;
    for (const Case& c : kCases) {
        uint64_t pixels = 0, coverage = 0, differing = 0, ulpTotal = 0, ulpMax = 0, ulpPixels = 0;
        unsigned maxDiff = 0;
        for (int round = 0; round < rounds; ++round) {
            const Scene s = sceneOf(c.kind, rng, 16);
            const Texture tex = randomTexture(rng);
            const auto [ref, vk] = ex.draw(c.vs, c.ps, s, tex, kClear);
            ASSERT_EQ(ref.size(), vk.size());
            for (std::size_t k = 0; k < ref.size(); ++k) {
                const bool drawnRef = ref[k] != kClear, drawnVk = vk[k] != kClear;
                pixels += drawnRef ? 1 : 0;
                coverage += drawnRef != drawnVk ? 1 : 0;
                if (ref[k] == vk[k] || !drawnRef || !drawnVk) continue;
                ++differing;
                if (std::string(c.ps) == "gfx_ps_bits") {
                    // Both floats of the same sign here (texture coordinates in [0, 1]): ulp = distance of the bits.
                    const uint64_t d = ref[k] > vk[k] ? ref[k] - vk[k] : vk[k] - ref[k];
                    ulpTotal += d;
                    ulpMax = std::max(ulpMax, d);
                    ++ulpPixels;
                } else {
                    for (unsigned ch = 0; ch < 4; ++ch) {
                        const int a = static_cast<int>((ref[k] >> (8 * ch)) & 0xFF), b = static_cast<int>((vk[k] >> (8 * ch)) & 0xFF);
                        maxDiff = std::max(maxDiff, static_cast<unsigned>(std::abs(a - b)));
                    }
                }
            }
        }
        if (c.kind != Kind::Free) {
            EXPECT_EQ(coverage, 0U) << c.vs << " + " << c.ps << " : couverture sur la grille de 1/16 pixel";
            // Bounds measured on llvmpipe (other drivers: measured and printed only). A wrong interpolation
            // (swapped coordinates, P10 and P20 exchanged) moves colours by much more than 1 and the bits of
            // the interpolated value by millions of ulp.
            if (llvmpipe) {
                EXPECT_LE(maxDiff, 1U) << c.vs << " + " << c.ps;
                EXPECT_LE(ulpMax, 1024U) << c.vs << " + " << c.ps;
            }
        }
        std::string measure = std::string(c.ps) == "gfx_ps_bits"
                                  ? std::format("ecart d'interpolation : {} pixels differents, {:.2f} ulp en moyenne sur ceux-ci, {} ulp au plus",
                                                ulpPixels, ulpPixels ? static_cast<double>(ulpTotal) / static_cast<double>(ulpPixels) : 0.0, ulpMax)
                                  : std::format("{} pixels de couleur differente, ecart max {}", differing, maxDiff);
        std::cout << std::format("[ rdna ] {} + {} ({}, {} scenes) : {} pixels dessines, {} de couverture differente ; {}\n", c.vs,
                                 c.ps, kindName(c.kind), rounds, pixels, coverage, measure);
    }
}
