// RDNA 2 graphics pipeline, texture sampling (v0.15): image_sample (implicit LOD, preceded by s_wqm_b32),
// image_sample_l and image_sample_lz (NSA addresses), with the project's sampler (docs/gpu-rdna.md section 13):
// nearest or bilinear filter, repeat, clamp to edge or mirrored repeat for u and for v, one level (the LOD is
// ignored). The reference rendering is compared with a model of that definition written here, independently of
// the interpreter; Vulkan's sampler (a VkSampler of the same state) with the reference, the difference measured
// for each filter and addressing.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "GpuTestSupport.h"
#include "RdnaGraphicsSupport.h"
#include "gpu/CommandProcessor.h"
#include "gpu/ShaderIsa.h"
#include "gpu/SoftwareGpu.h"
#include "gpu/VulkanGpu.h"

using namespace ps5v::gpu;
using namespace ps5v::gpu::test;

namespace {

constexpr uint32_t kW = 64, kH = 48;
constexpr uint32_t kClear = 0xFF302010U;
constexpr uint32_t kNone = 0xFFFFFFFFU;

// ---------------------------------------------------------------------------------------------
// The sampler of the project, from its definition (docs/gpu-rdna.md section 13).
// ---------------------------------------------------------------------------------------------

// Texel index i on n texels after addressing (VkSamplerAddressMode).
int64_t addressed(int64_t i, int64_t n, uint32_t mode) {
    if (mode == kAddressRepeat) {
        const int64_t r = i % n;
        return r < 0 ? r + n : r;
    }
    if (mode == kAddressMirroredRepeat) {  // period 2n: 0, 1 .. n-1, n-1 .. 1, 0
        int64_t p = i % (2 * n);
        if (p < 0) p += 2 * n;
        return p < n ? p : 2 * n - 1 - p;
    }
    return std::min(std::max(i, int64_t{0}), n - 1);  // clamp to edge
}

// The texel (x, y) addressed, its channels read like image_load (byte / 255).
std::array<float, 4> texelAt(const Texture& t, uint32_t state, int64_t x, int64_t y) {
    const int64_t ax = addressed(x, t.w, samplerAddressU(state)), ay = addressed(y, t.h, samplerAddressV(state));
    const uint32_t v = t.texels[static_cast<std::size_t>(ay * t.w + ax)];
    std::array<float, 4> c{};
    for (unsigned k = 0; k < 4; ++k) c[k] = static_cast<float>((v >> (8 * k)) & 0xFF) / 255.0F;
    return c;
}

// A coordinate in texels: c x n in float, 0 if not finite, kept in [-2^30, 2^30].
float inTexels(float c, uint32_t n) {
    const float x = c * static_cast<float>(n);
    if (std::isnan(x) || std::isinf(x)) return 0.0F;
    return std::min(std::max(x, -0x1p30F), 0x1p30F);
}

// Nearest: the texel (floor u, floor v). Bilinear: the four texels around (u - 0.5, v - 0.5) weighted by the
// fractions alpha, beta: (1 - a)(1 - b), a (1 - b), (1 - a) b, a b, the products added in that order (float).
std::array<float, 4> modelSample(const Texture& t, uint32_t state, float s, float tc) {
    const float uu = inTexels(s, t.w), vv = inTexels(tc, t.h);
    if (!(state & kSamplerBilinear)) {
        return texelAt(t, state, static_cast<int64_t>(std::floor(uu)), static_cast<int64_t>(std::floor(vv)));
    }
    const float a = uu - 0.5F, b = vv - 0.5F;
    const float x0 = std::floor(a), y0 = std::floor(b);
    const float alpha = a - x0, beta = b - y0;
    const int64_t i = static_cast<int64_t>(x0), j = static_cast<int64_t>(y0);
    const std::array<std::array<float, 4>, 4> q = {texelAt(t, state, i, j), texelAt(t, state, i + 1, j), texelAt(t, state, i, j + 1),
                                                   texelAt(t, state, i + 1, j + 1)};
    const std::array<float, 4> weight = {(1.0F - alpha) * (1.0F - beta), alpha * (1.0F - beta), (1.0F - alpha) * beta, alpha * beta};
    std::array<float, 4> c{};
    for (unsigned k = 0; k < 4; ++k) {
        float sum = weight[0] * q[0][k];
        for (unsigned n = 1; n < 4; ++n) {
            const float term = weight[n] * q[n][k];
            sum = sum + term;
        }
        c[k] = sum;
    }
    return c;
}

// The 18 states: nearest then bilinear, addressing of u then of v (repeat, clamp to edge, mirrored repeat).
std::vector<uint32_t> allStates() {
    std::vector<uint32_t> s;
    for (const bool bilinear : {false, true}) {
        for (uint32_t au = 0; au <= kAddressMirroredRepeat; ++au) {
            for (uint32_t av = 0; av <= kAddressMirroredRepeat; ++av) s.push_back(samplerState(bilinear, au, av));
        }
    }
    return s;
}
std::string stateName(uint32_t state) {
    static const char* const modes[] = {"repetition", "bord", "miroir"};
    return std::format("{}, {} / {}", (state & kSamplerBilinear) ? "bilineaire " : "plus proche", modes[samplerAddressU(state)],
                       modes[samplerAddressV(state)]);
}

Texture noise(std::mt19937& rng, uint32_t w, uint32_t h) {
    Texture t{w, h, {}};
    for (uint32_t k = 0; k < w * h; ++k) t.texels.push_back(static_cast<uint32_t>(rng()));
    return t;
}

// gfx_ps_sample at pixel (x, y): s = (x + 0.5) c0 + c1, t = (y + 0.5) c2 + c3 (fmul then fadd; the pixel centres
// are exact in both renderers), mrt0 = the sample of texture 0 with the sampler `state`.
std::vector<uint32_t> modelSampleImage(const Texture& tex, uint32_t state, const std::array<float, 4>& c) {
    std::vector<uint32_t> image(std::size_t{kW} * kH);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const float px = static_cast<float>(x) + 0.5F, py = static_cast<float>(y) + 0.5F;
            const float xs = px * c[0], ys = py * c[2];
            image[std::size_t{y} * kW + x] = outf(modelSample(tex, state, xs + c[1], ys + c[3]));
        }
    }
    return image;
}

// gfx_ps_sample_uv: (u, v) = param1, s = u c0 + c1, t = v c2 + c3; A = image_sample_l of texture 1 with the
// sampler of slot 1 at (s, t), the LOD c4 ignored; B = image_sample_lz of texture 2 with the sampler of slot 2 at
// (t, s); mrt0 = (A.r x r, A.g x g, B.b x b, B.a) with the colour param0.
uint32_t modelSampleUv(const std::array<RdnaExports, 3>& tri, const RdnaFragment& fr, const Texture& t1, uint32_t st1, const Texture& t2,
                       uint32_t st2, const std::array<float, 4>& c) {
    const float uu = interp(tri, 1, 0, fr.i, fr.j), vv = interp(tri, 1, 1, fr.i, fr.j);
    const float us = uu * c[0], vs = vv * c[2];
    const float s = us + c[1], t = vs + c[3];
    const std::array<float, 4> a = modelSample(t1, st1, s, t), b = modelSample(t2, st2, t, s);
    return outf({a[0] * interp(tri, 0, 0, fr.i, fr.j), a[1] * interp(tri, 0, 1, fr.i, fr.j), b[2] * interp(tri, 0, 2, fr.i, fr.j), b[3]});
}

// Two triangles covering the target (gfx_vs_basic: positions as given).
Scene fullScreen() {
    Scene s;
    const float corners[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    for (const auto& c : corners) s.vertices.insert(s.vertices.end(), {c[0], c[1], 0.5F, 1.0F, 1, 1, 1, 1, 0, 0, 0, 0});
    return s;
}

// Triangles on the 1/16-pixel grid with w a power of two per vertex (exact positions in both rasterizers,
// perspective interpolation), some partly outside the target; colours and texture coordinates in [0, 1).
Scene perspectiveGrid(std::mt19937& rng, unsigned triangles) {
    Scene s;
    for (unsigned t = 0; t < 3 * triangles; ++t) {
        const float xs = static_cast<float>(static_cast<int>(rng() % (96 * 16)) - 16 * 16) / 16.0F;
        const float ys = static_cast<float>(static_cast<int>(rng() % (72 * 16)) - 12 * 16) / 16.0F;
        const float w = std::ldexp(1.0F, static_cast<int>(rng() % 4) - 1);
        s.vertices.insert(s.vertices.end(), {(xs / (kW / 2.0F) - 1.0F) * w, (ys / (kH / 2.0F) - 1.0F) * w, 0.5F * w, w});
        for (int c = 0; c < 4; ++c) s.vertices.push_back(static_cast<float>(rng() % 256) / 255.0F);
        s.vertices.insert(s.vertices.end(), {static_cast<float>(rng() % 1024) / 1024.0F, static_cast<float>(rng() % 1024) / 1024.0F, 0, 0});
    }
    return s;
}

// The sets of coordinates of gfx_ps_sample (texture 0: 13 x 10, or 16 x 8): magnified beyond [0, 1], minified
// over several periods, exactly at the texel centres (u = x - 7.5, v = y - 3.5), exactly on their edges
// (u = x - 8, v = y - 4); not finite or beyond 2^30 texels (the reference and the model only: not defined by
// Vulkan).
struct Coordinates {
    const char* what;
    unsigned texture;  // 0: 13 x 10, 1: 16 x 8
    std::array<float, 4> c;
    bool vulkan;
};
const Coordinates kCoordinates[] = {
    {"agrandie, de -0.75 a 1.75", 0, {2.5F / 64.0F, -0.75F, 2.5F / 48.0F, -0.75F}, true},
    {"reduite, 7 periodes", 0, {7.0F / 64.0F, -3.0F, 7.0F / 48.0F, -3.0F}, true},
    {"centres des texels", 1, {1.0F / 16.0F, -0.5F, 1.0F / 8.0F, -0.5F}, true},
    {"bords des texels", 1, {1.0F / 16.0F, -0.53125F, 1.0F / 8.0F, -0.5625F}, true},
    {"non finies, au-dela de 2^30", 0, {0x1p126F, 0.0F, -0x1p126F, 0.0F}, false},
    {"NaN", 0, {2.5F / 64.0F, -0.75F, 0.0F, std::numeric_limits<float>::quiet_NaN()}, false},
};

// Executors with the same surfaces: 0 = target (64 x 48), 1 = vertex buffer, 2 = matrix, 3 = texture 13 x 10,
// 4 = texture 16 x 8.
struct SampleExecutors {
    SoftwareGpu reference;
    std::unique_ptr<VulkanGpu> vulkan;
    std::vector<Texture> textures;
    explicit SampleExecutors(bool withVulkan, std::mt19937& rng) {
        if (withVulkan) vulkan = VulkanGpu::create().value();
        textures = {noise(rng, 13, 10), noise(rng, 16, 8)};
        for (unsigned k = 0; k < textures.size(); ++k) surface(3 + k, textures[k].w, textures[k].h, textures[k].texels);
        surface(2, 16, 1, std::vector<uint32_t>(16, 0));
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
    void load(const std::string& vs, const RdnaProgram& ps) {
        const RdnaProgram v = loadGraphics(vs);
        each([&](Backend& b) {
            b.loadRdnaProgram(0, v);
            b.loadRdnaProgram(1, ps);
        });
    }
    void scene(const Scene& s) {
        std::vector<uint32_t> vb(s.vertices.size());
        std::memcpy(vb.data(), s.vertices.data(), vb.size() * 4);
        surface(1, 12, s.count(), vb);
    }
    // Draws the scene already set (programs 0 and 1); returns the images (reference, Vulkan or empty).
    std::pair<std::vector<uint32_t>, std::vector<uint32_t>> draw(uint32_t count, const std::array<uint32_t, 4>& tex,
                                                                 const std::array<uint32_t, 4>& samplers, const std::array<float, 8>& c) {
        surface(0, kW, kH, std::vector<uint32_t>(std::size_t{kW} * kH, kClear));
        RdnaDraw d;
        d.surface = 0;
        d.vertexProgram = 0;
        d.pixelProgram = 1;
        d.count = count;
        d.buffers = {1, 2, kNoBuffer, kNoBuffer};
        d.textures = tex;
        d.samplers = samplers;
        for (unsigned k = 0; k < 8; ++k) d.constants[k] = u(c[k]);
        each([&](Backend& b) {
            b.drawRdnaPipeline(d);
            b.finish();
        });
        auto words = [](const std::vector<uint8_t>& bytes) {
            std::vector<uint32_t> w(bytes.size() / 4);
            std::memcpy(w.data(), bytes.data(), w.size() * 4);
            return w;
        };
        return {words(reference.image(0)), vulkan ? words(vulkan->image(0)) : std::vector<uint32_t>{}};
    }
};

std::array<float, 8> constants(const std::array<float, 4>& c, float lod = 0.0F) { return {c[0], c[1], c[2], c[3], lod, 0, 0, 0}; }

// gfx_ps_sample with the sampler of slot `slot` (s[8 slot + 4 : 8 slot + 7]) instead of slot 0's: SSAMP of the
// image_sample (bits 25..21 of its second dword, in units of 4 registers).
RdnaProgram sampleWithSamplerOf(unsigned slot) {
    std::vector<uint32_t> w = readWords("gfx_ps_sample");
    EXPECT_EQ(w[7], 0xF0800F08U);  // image_sample v[0:3], v[0:1], s[0:7], s[4:7]
    w[8] = (w[8] & ~(0x1FU << 21)) | ((2 * slot + 1) << 21);
    uint32_t flags = 0;
    loadGraphics("gfx_ps_sample", &flags);
    RdnaProgram p;
    EXPECT_EQ(buildRdnaProgram(w, flags, p), "");
    return p;
}

struct Difference {
    uint64_t pixels = 0, differing = 0, aboveOne = 0;
    uint32_t max = 0;
    void add(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        for (std::size_t p = 0; p < a.size(); ++p) {
            ++pixels;
            uint32_t worst = 0;
            for (unsigned c = 0; c < 4; ++c) {
                const int d = std::abs(static_cast<int>((a[p] >> (8 * c)) & 0xFF) - static_cast<int>((b[p] >> (8 * c)) & 0xFF));
                worst = std::max(worst, static_cast<uint32_t>(d));
            }
            differing += worst != 0;
            aboveOne += worst > 1;
            max = std::max(max, worst);
        }
    }
    [[nodiscard]] std::string describe() const {
        return std::format("{:>5} pixels differents sur {} ({:>4} de plus de 1), ecart max {:>3}", differing, pixels, aboveOne, max);
    }
};

}  // namespace

// gfx_ps_sample on the whole target for the 18 states and each set of coordinates: the reference's image is the
// model's, bit for bit. The 18 images of a set differ from one another (every part of the state is used), and
// the same with the sampler of slot 1 or 3 read by the program (the state of slot 0 then different).
TEST(RdnaSampleTest, ReferenceSamplesLikeTheModelForEveryState) {
    std::mt19937 rng(1501);
    SampleExecutors ex(false, rng);
    const Scene quad = fullScreen();
    ex.scene(quad);
    const std::vector<uint32_t> states = allStates();
    ASSERT_EQ(states.size(), 18U);
    unsigned images = 0;
    for (const Coordinates& set : kCoordinates) {
        ex.load("gfx_vs_basic", loadGraphics("gfx_ps_sample"));
        const Texture& tex = ex.textures[set.texture];
        std::set<std::vector<uint32_t>> distinct;
        for (const uint32_t st : states) {
            const auto [image, unused] = ex.draw(quad.count(), {3 + set.texture, kNoTexture, kNoTexture, kNoTexture}, {st, 0, 0, 0},
                                                 constants(set.c));
            const std::vector<uint32_t> expected = modelSampleImage(tex, st, set.c);
            EXPECT_TRUE(image == expected) << set.what << " : " << stateName(st);
            distinct.insert(expected);
            ++images;
        }
        if (set.texture == 0 && set.vulkan) {
            EXPECT_EQ(distinct.size(), 18U) << set.what;
        }
    }
    // The sampler of another slot than the texture's: slots 1 and 3, slot 0's sampler set to another state.
    const Coordinates& set = kCoordinates[0];
    for (const unsigned slot : {1U, 3U}) {
        ex.load("gfx_vs_basic", sampleWithSamplerOf(slot));
        for (std::size_t k = 0; k < states.size(); ++k) {
            std::array<uint32_t, 4> samplers = {states[17 - k], 0, 0, 0};
            samplers[slot] = states[k];
            const auto [image, unused] = ex.draw(quad.count(), {3, kNoTexture, kNoTexture, kNoTexture}, samplers, constants(set.c));
            EXPECT_TRUE(image == modelSampleImage(ex.textures[0], states[k], set.c)) << "echantillonneur " << slot << " : " << stateName(states[k]);
            ++images;
        }
    }
    std::cout << std::format("[ rdna ] image_sample : {} images de la reference identiques au modele (18 etats x {} jeux de "
                             "coordonnees, echantillonneurs des emplacements 1 et 3)\n",
                             images, std::size(kCoordinates));
}

// gfx_ps_sample_uv on triangles in perspective: image_sample_l (NSA: three addresses in three VGPRs, the LOD
// ignored) and image_sample_lz of two textures with two samplers, the coordinates interpolated: the model's
// image for the 18 states of slot 1 (slot 2's the 18 in the reverse order) and three LOD.
TEST(RdnaSampleTest, LodVariantsAndNsaAddressesMatchTheModel) {
    std::mt19937 rng(1502);
    SampleExecutors ex(false, rng);
    const Scene s = perspectiveGrid(rng, 40);
    ex.scene(s);
    ex.load("gfx_vs_basic", loadGraphics("gfx_ps_sample_uv"));
    const std::vector<uint32_t> states = allStates();
    const std::array<float, 4> c = {3.0F, -1.0F, 2.5F, -0.75F};
    uint64_t pixels = 0;
    unsigned images = 0;
    for (const float lod : {0.0F, 2.5F, -1.0F}) {
        for (std::size_t k = 0; k < states.size(); ++k) {
            const uint32_t st1 = states[k], st2 = states[17 - k];
            const auto [image, unused] = ex.draw(s.count(), {kNoTexture, 3, 4, kNoTexture}, {0, st1, st2, 0}, constants(c, lod));
            std::vector<uint32_t> expected(std::size_t{kW} * kH, kClear);
            modelRaster("gfx_vs_basic", s, kW, kH, [&](const std::array<RdnaExports, 3>& tri, const RdnaFragment& fr) {
                expected[std::size_t{fr.y} * kW + fr.x] = modelSampleUv(tri, fr, ex.textures[0], st1, ex.textures[1], st2, c);
            });
            EXPECT_TRUE(image == expected) << "LOD " << lod << " : " << stateName(st1) << " ; " << stateName(st2);
            for (const uint32_t p : expected) pixels += p != kClear;
            ++images;
        }
    }
    EXPECT_GT(pixels, 54U * kW * kH / 2);  // most of the target drawn, in each image
    std::cout << std::format("[ rdna ] image_sample_l / image_sample_lz (NSA) : {} images identiques au modele\n", images);
}

// Vulkan's sampler against the reference's: gfx_ps_sample for the 18 states on the sets of coordinates Vulkan
// defines, the difference counted per state and per set (pixels differing, by more than 1, largest difference
// of a channel); gfx_ps_sample_uv beside it (interpolation and sampling). Exactly at the texel centres both
// samplers read the same texel (bilinear weights 1, 0, 0, 0): no difference there, whatever the state.
TEST(RdnaSampleVulkanTest, SamplerDifferenceIsMeasured) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    std::mt19937 rng(1503);
    SampleExecutors ex(true, rng);
    const bool llvmpipe = ex.vulkan->deviceName().find("llvmpipe") != std::string::npos;
    std::cout << std::format("[ rdna ] Vulkan : {}\n", ex.vulkan->deviceName());
    const Scene quad = fullScreen();
    ex.scene(quad);
    ex.load("gfx_vs_basic", loadGraphics("gfx_ps_sample"));
    const std::vector<uint32_t> states = allStates();
    std::array<Difference, 2> perFilter{};
    Difference nearestMirrorEdges;  // nearest, mirrored repeat in u or v, coordinates exactly on the texel edges
    uint64_t nearestElsewhere = 0;
    for (const Coordinates& set : kCoordinates) {
        if (!set.vulkan) continue;
        const bool edges = std::string(set.what) == "bords des texels";
        std::array<Difference, 2> filters{};
        for (const uint32_t st : states) {
            const auto [ref, vk] = ex.draw(quad.count(), {3 + set.texture, kNoTexture, kNoTexture, kNoTexture}, {st, 0, 0, 0},
                                           constants(set.c));
            Difference d;
            d.add(ref, vk);
            filters[st & kSamplerBilinear].add(ref, vk);
            perFilter[st & kSamplerBilinear].add(ref, vk);
            const bool mirror = samplerAddressU(st) == kAddressMirroredRepeat || samplerAddressV(st) == kAddressMirroredRepeat;
            if (!(st & kSamplerBilinear) && edges && mirror) {
                nearestMirrorEdges.add(ref, vk);
            } else if (!(st & kSamplerBilinear)) {
                nearestElsewhere += d.differing;
            }
            std::cout << std::format("[ rdna ]   {:<28} {:<36} : {}\n", set.what, stateName(st), d.describe());
            if (std::string(set.what) == "centres des texels") {
                EXPECT_EQ(d.differing, 0U) << stateName(st);
            }
        }
        for (unsigned f = 0; f < 2; ++f) {
            std::cout << std::format("[ rdna ] {:<28} {:<36} : {}\n", set.what, f ? "bilineaire (9 adressages)" : "plus proche (9 adressages)",
                                     filters[f].describe());
        }
    }
    for (unsigned f = 0; f < 2; ++f) {
        std::cout << std::format("[ rdna ] echantillonneur Vulkan, {:<12} (4 jeux x 9 adressages) : {}\n", f ? "bilineaire" : "plus proche",
                                 perFilter[f].describe());
    }
    // The sampler of slot 3 read by the program, at the texel centres: exact.
    ex.load("gfx_vs_basic", sampleWithSamplerOf(3));
    for (const uint32_t st : states) {
        const auto [ref, vk] = ex.draw(quad.count(), {4, kNoTexture, kNoTexture, kNoTexture}, {0, 0, 0, st}, constants(kCoordinates[2].c));
        EXPECT_TRUE(ref == vk) << "echantillonneur 3 : " << stateName(st);
    }
    // Interpolated coordinates: gfx_ps_sample_uv.
    const Scene s = perspectiveGrid(rng, 40);
    ex.scene(s);
    ex.load("gfx_vs_basic", loadGraphics("gfx_ps_sample_uv"));
    Difference uv;
    for (std::size_t k = 0; k < states.size(); ++k) {
        const auto [ref, vk] = ex.draw(s.count(), {kNoTexture, 3, 4, kNoTexture}, {0, states[k], states[17 - k], 0},
                                       constants({3.0F, -1.0F, 2.5F, -0.75F}, 1.0F));
        uv.add(ref, vk);
    }
    std::cout << std::format("[ rdna ] image_sample_l / _lz, coordonnees interpolees (18 paires d'etats) : {}\n", uv.describe());
    std::cout << std::format("[ rdna ] plus proche, repetition miroir, coordonnees sur les bords des texels : {} ; ailleurs : {} pixels "
                             "differents\n",
                             nearestMirrorEdges.describe(), nearestElsewhere);
    if (llvmpipe) {
        // Measured on llvmpipe (docs/gpu-rdna.md section 13): the nearest texel is the reference's except for the
        // mirrored repeat exactly on the texel edges (llvmpipe mirrors the coordinate, not the texel index: one
        // texel further in the mirrored periods); the bilinear filter differs by 1 at most (weights in fixed point).
        EXPECT_EQ(nearestElsewhere, 0U);
        EXPECT_GT(nearestMirrorEdges.differing, 0U);
        EXPECT_LE(perFilter[1].max, 1U);
        EXPECT_LE(uv.max, 1U);
    }
}

// Programs refused when loaded: sampling or whole quad mode outside the pixel shaders with export (vertex,
// compute, v0.10 pixel shaders), a descriptor elsewhere than s[8k:8k+7], a sampler elsewhere than its words 4
// to 7, a descriptor or sampler register written by the program (SOP1, v_readfirstlane, carry of a VOP3B
// instruction into s0). Registers the sampling does not read can be written.
TEST(RdnaSampleTest, ProgramRefusalsAreExplicit) {
    uint32_t flags = 0;
    loadGraphics("gfx_ps_sample", &flags);
    const std::vector<uint32_t> w = readWords("gfx_ps_sample");
    ASSERT_EQ(w.size(), 13U);
    // 0 s_mov_b32 s9, exec_lo; 1 s_wqm_b32; 2-5 VALU; 6 s_and_b32; 7-8 image_sample; 9 s_waitcnt; 10-11 exp; 12 s_endpgm
    auto pick = [&](std::initializer_list<unsigned> idx) {
        std::vector<uint32_t> out;
        for (const unsigned k : idx) out.push_back(w[k]);
        return out;
    };
    auto with = [&](unsigned index, uint32_t word) {
        std::vector<uint32_t> out = w;
        out[index] = word;
        return out;
    };
    auto prefixed = [&](std::initializer_list<uint32_t> words) {
        std::vector<uint32_t> out(words);
        out.insert(out.end(), w.begin(), w.end());
        return out;
    };
    const uint32_t ssamp = w[8] & ~(0x1FU << 21), srsrc = w[8] & ~(0x1FU << 16);
    struct Case {
        const char* what;
        std::vector<uint32_t> code;
        uint32_t flags;
        const char* message;  // empty: accepted
    };
    const char* const reserved = "echantillonnage et mode quad entier reserves aux shaders de pixels a export (v0.15)";
    const Case cases[] = {
        {"image_sample, shader de sommets", pick({7, 8, 9, 12}), kRdnaVertex, reserved},
        {"image_sample, shader de calcul", pick({7, 8, 9, 12}), kRdnaCompute | (1U << 16), reserved},
        {"image_sample, shader de pixels v0.10", pick({7, 8, 9, 12}), kRdnaPackedOutput, reserved},
        {"s_wqm_b32, shader de pixels v0.10", pick({1, 12}), kRdnaPackedOutput, reserved},
        {"s_wqm_b32, shader de sommets", pick({1, 12}), kRdnaVertex, reserved},
        {"descripteur s[4:11]", with(8, srsrc | (1U << 16)), flags, "descripteur de texture ailleurs que dans s[8k:8k+7]"},
        {"descripteur s[32:39]", with(8, srsrc | (8U << 16)), flags, "descripteur de texture ailleurs que dans s[8k:8k+7]"},
        {"echantillonneur s[8:11]", with(8, ssamp | (2U << 21)), flags, "echantillonneur ailleurs que dans les mots 4 a 7"},
        {"echantillonneur s[0:3]", with(8, ssamp), flags, "echantillonneur ailleurs que dans les mots 4 a 7"},
        {"echantillonneur s[36:39]", with(8, ssamp | (9U << 21)), flags, "echantillonneur ailleurs que dans les mots 4 a 7"},
        {"s_mov_b32 s5 (echantillonneur ecrit)", with(0, 0xBE85037EU), flags, "descripteur ou echantillonneur ecrit par le programme (s5)"},
        {"s_mov_b32 s4, 0", prefixed({0xBE840380U}), flags, "ecrit par le programme (s4)"},
        {"v_readfirstlane_b32 s1", prefixed({0x7E020500U}), flags, "ecrit par le programme (s1)"},
        {"retenue de v_add_co_u32 dans s0", prefixed({0xD70F0000U, 0x00020300U}), flags, "ecrit par le programme (s0)"},
        {"s_mov_b32 s12, 0 (registre non lu)", prefixed({0xBE8C0380U}), flags, ""},
        {"retenue dans s4 sans echantillonnage", {0xD70F0400U, 0x00020300U, 0xBF810000U}, flags, ""},
    };
    for (const Case& c : cases) {
        RdnaProgram p;
        const std::string why = buildRdnaProgram(c.code, c.flags, p);
        if (std::string(c.message).empty()) {
            EXPECT_EQ(why, "") << c.what;
        } else {
            EXPECT_NE(why.find(c.message), std::string::npos) << c.what << " : " << why;
        }
    }
}

// s_wqm_b32 on its own (the sampling shaders cannot show it: the lanes it adds never export, and the LOD does
// not count): each group of 4 bits with a bit set becomes 0xF, SCC = result != 0. A program assembled by llvm-mc
// (LLVM 18, gfx1030) compares the result with the value computed here and exports R = B = (equal), G = A = SCC;
// for 10 values, in the reference and in Vulkan.
//   s_wqm_b32 s41, L ; s_cselect_b32 s43, 1.0, 0 ; s_cmp_eq_u32 s41, E ; s_cselect_b32 s42, 1.0, 0 ;
//   v_mov_b32 v0, s42 ; v_mov_b32 v1, s43 ; exp mrt0 v0, v1, v0, v1 done vm ; s_endpgm
TEST(RdnaSampleTest, WholeQuadModeOfLiteralValues) {
    std::mt19937 rng(1517);
    const bool withVulkan = static_cast<bool>(VulkanGpu::create());
    SampleExecutors ex(withVulkan, rng);
    const Scene quad = fullScreen();
    ex.scene(quad);
    uint32_t flags = 0;
    loadGraphics("gfx_ps_sample", &flags);
    std::vector<uint32_t> values = {0, 1, 0x80000000U, 0x12345678U, 0x10204080U, 0xFFFFFFFFU, 0x00F000F0U};
    for (int k = 0; k < 3; ++k) values.push_back(static_cast<uint32_t>(rng()) & static_cast<uint32_t>(rng()));
    for (const uint32_t v : values) {
        uint32_t expected = 0;
        for (unsigned q = 0; q < 32; q += 4) {
            if ((v >> q) & 0xF) expected |= 0xFU << q;
        }
        const std::vector<uint32_t> words = {0xBEA909FFU, v,          0x852B80F2U, 0xBF06FF29U, expected,   0x852A80F2U,
                                             0x7E00022AU, 0x7E02022BU, 0xF800180FU, 0x01000100U, 0xBF810000U};
        RdnaProgram p;
        ASSERT_EQ(buildRdnaProgram(words, flags, p), "");
        EXPECT_EQ(rdna::disassemble(p.code[0]).rfind("s_wqm_b32 s41, ", 0), 0U) << rdna::disassemble(p.code[0]);
        ex.load("gfx_vs_basic", p);
        const auto [ref, vk] = ex.draw(quad.count(), {kNoTexture, kNoTexture, kNoTexture, kNoTexture}, {0, 0, 0, 0}, {});
        const uint32_t colour = expected ? 0xFFFFFFFFU : 0x00FF00FFU;
        EXPECT_TRUE(ref == std::vector<uint32_t>(ref.size(), colour)) << std::format("valeur 0x{:08X} : 0x{:08X}", v, ref[0]);
        if (withVulkan) {
            EXPECT_TRUE(vk == ref) << std::format("valeur 0x{:08X}, Vulkan : 0x{:08X}", v, vk[0]);
        }
    }
}

// Packets: the texture words of DRAW_RDNA carry the sampler of their slot (bits 12..8; v0.16: 17..8); bits 31..18 and the
// addressing 3 are refused, the sampling program is refused as a vertex shader. The 18 states drawn through the
// processor (upload, draw, download) give the model's images.
TEST(RdnaSampleCommandsTest, TextureWordsCarryTheSamplerAndAreChecked) {
    uint32_t vsFlags = 0, psFlags = 0;
    loadGraphics("gfx_vs_basic", &vsFlags);
    loadGraphics("gfx_ps_sample", &psFlags);
    const std::vector<uint32_t> vs = readWords("gfx_vs_basic"), ps = readWords("gfx_ps_sample");
    std::mt19937 rng(1504);
    const Texture tex = noise(rng, 13, 10);
    const Scene quad = fullScreen();
    const Coordinates& set = kCoordinates[0];
    FakeGuest guest;
    const uint64_t texAt = guest.put(tex.texels.data(), tex.texels.size() * 4);
    const uint64_t vbAt = guest.put(quad.vertices.data(), quad.vertices.size() * 4);
    const uint64_t out = kBase + (8U << 20);
    auto base = [&] {
        Builder b;
        b.create(0, kW, kH).create(1, 12, quad.count()).create(2, 16, 1).create(3, tex.w, tex.h);
        b.transfer(op::Upload, 1, Rect{0, 0, 12, quad.count()}, vbAt, 48);
        b.transfer(op::Upload, 3, Rect{0, 0, tex.w, tex.h}, texAt, tex.w * 4);
        b.raw({header(op::LoadRdnaVs, static_cast<uint32_t>(2 + vs.size())), 0, vsFlags & ~0xFFU});
        b.w.insert(b.w.end(), vs.begin(), vs.end());
        b.raw({header(op::LoadRdnaPs, static_cast<uint32_t>(2 + ps.size())), 1, psFlags & ~0xFFU});
        b.w.insert(b.w.end(), ps.begin(), ps.end());
        return b;
    };
    auto draw = [&](Builder b, uint32_t texture0, uint32_t texture1 = kNone) {
        b.raw({header(op::DrawRdna, 20), 0, 0, 1, quad.count(), 1, 2, kNone, kNone, texture0, texture1, kNone, kNone, u(set.c[0]),
               u(set.c[1]), u(set.c[2]), u(set.c[3]), 0, 0, 0, 0});
        return b;
    };
    struct Case {
        const char* what;
        Builder b;
        const char* message;
    };
    std::vector<Case> cases;
    cases.push_back({"adressage 3 en u", draw(base(), 3U | (3U << 9)), "texture 0 : adressage 3 inconnu (0 repetition, 1 bord, 2 miroir)"});
    cases.push_back({"adressage 3 en v", draw(base(), 3U | (3U << 11)), "texture 0 : adressage 3 inconnu"});
    cases.push_back({"bit 18", draw(base(), 3U | (1U << 18)), "texture 0 : bits 31 a 18 non nuls (0x00040003)"});
    cases.push_back({"bit 31", draw(base(), 3U, 3U | (1U << 31)), "texture 1 : bits 31 a 18 non nuls (0x80000003)"});
    Builder asVertex = base();
    asVertex.raw({header(op::LoadRdnaVs, static_cast<uint32_t>(2 + ps.size())), 2, 0});
    asVertex.w.insert(asVertex.w.end(), ps.begin(), ps.end());
    cases.push_back({"echantillonnage dans un shader de sommets", asVertex, "s_wqm_b32 exec_lo, exec_lo) : echantillonnage et mode quad entier"});
    for (Case& c : cases) {
        auto p = CommandProcessor::create(Mode::Reference).value();
        FakeGuest g = guest;
        EXPECT_EQ(submit(*p, g, c.b), kErrInvalid) << c.what;
        const GpuReport r = p->report();
        ASSERT_EQ(r.errors.size(), 1U) << c.what;
        EXPECT_NE(r.errors[0].find(c.message), std::string::npos) << c.what << " : " << r.errors[0];
    }
    for (const uint32_t st : allStates()) {
        auto p = CommandProcessor::create(Mode::Reference).value();
        FakeGuest g = guest;
        Builder b = draw(base(), 3U | (st << 8));
        b.transfer(op::Download, 0, Rect{0, 0, kW, kH}, out, kW * 4);
        ASSERT_EQ(submit(*p, g, b), 0) << stateName(st);
        std::vector<uint32_t> image(std::size_t{kW} * kH);
        std::memcpy(image.data(), g.bytes.data() + (out - kBase), image.size() * 4);
        EXPECT_TRUE(image == modelSampleImage(tex, st, set.c)) << stateName(st);
        EXPECT_TRUE(p->report().errors.empty());
    }
}
