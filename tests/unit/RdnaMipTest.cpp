// RDNA 2 graphics pipeline (v0.16): pixel waves made of 2 x 2 quads with helper lanes, the implicit level of detail
// of image_sample from the quad's addresses, mipmapped textures (levels stacked in a surface), filtering between
// levels and image_sample_b (docs/gpu-rdna.md section 15). The quad rasterization is compared with the pixel one,
// the reference's images with a model of the definition written here (independently of the interpreter), Vulkan's
// implicit level of detail (llvmpipe here) with the reference: the gaps of level and of colour are measured.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <random>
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
// The sampler of the project with levels, from its definition (docs/gpu-rdna.md sections 13 and 15).
// ---------------------------------------------------------------------------------------------

int64_t addressed(int64_t i, int64_t n, uint32_t mode) {
    if (mode == kAddressRepeat) {
        const int64_t r = i % n;
        return r < 0 ? r + n : r;
    }
    if (mode == kAddressMirroredRepeat) {
        int64_t p = i % (2 * n);
        if (p < 0) p += 2 * n;
        return p < n ? p : 2 * n - 1 - p;
    }
    return std::min(std::max(i, int64_t{0}), n - 1);
}

std::array<float, 4> texelAt(const Texture& t, uint32_t state, int64_t x, int64_t y) {
    const int64_t ax = addressed(x, t.w, samplerAddressU(state)), ay = addressed(y, t.h, samplerAddressV(state));
    const uint32_t v = t.texels[static_cast<std::size_t>(ay * t.w + ax)];
    std::array<float, 4> c{};
    for (unsigned k = 0; k < 4; ++k) c[k] = static_cast<float>((v >> (8 * k)) & 0xFF) / 255.0F;
    return c;
}

float inTexels(float c, uint32_t n) {
    const float x = c * static_cast<float>(n);
    if (std::isnan(x) || std::isinf(x)) return 0.0F;
    return std::min(std::max(x, -0x1p30F), 0x1p30F);
}

// One level: nearest texel, or the four around (u - 0.5, v - 0.5) weighted and added in that order (float).
std::array<float, 4> modelSample(const Texture& t, uint32_t state, float s, float tc) {
    const float uu = inTexels(s, t.w), vv = inTexels(tc, t.h);
    if (!(state & kSamplerBilinear)) return texelAt(t, state, static_cast<int64_t>(std::floor(uu)), static_cast<int64_t>(std::floor(vv)));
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

// A mipmapped texture: its levels (level l: max(1, w >> l) x max(1, h >> l)), stacked in one surface.
struct MipTexture {
    std::vector<Texture> levels;
    [[nodiscard]] uint32_t w() const { return levels[0].w; }
    [[nodiscard]] uint32_t h() const { return levels[0].h; }
    [[nodiscard]] uint32_t count() const { return static_cast<uint32_t>(levels.size()); }
    [[nodiscard]] uint32_t surfaceHeight() const {
        uint32_t sum = 0;
        for (const Texture& t : levels) sum += t.h;
        return sum;
    }
    // Level l at x = 0, y = the heights of the levels before it; the rest of each row: 0.
    [[nodiscard]] std::vector<uint32_t> stacked() const {
        std::vector<uint32_t> out(std::size_t{w()} * surfaceHeight(), 0);
        uint32_t y0 = 0;
        for (const Texture& t : levels) {
            for (uint32_t y = 0; y < t.h; ++y) {
                for (uint32_t x = 0; x < t.w; ++x) out[std::size_t{y0 + y} * w() + x] = t.texels[std::size_t{y} * t.w + x];
            }
            y0 += t.h;
        }
        return out;
    }
};

MipTexture mipTexture(uint32_t w, uint32_t h, uint32_t levels, const std::function<uint32_t(uint32_t level, uint32_t x, uint32_t y)>& texel) {
    MipTexture m;
    for (uint32_t l = 0; l < levels; ++l) {
        Texture t{std::max(1U, w >> l), std::max(1U, h >> l), {}};
        for (uint32_t y = 0; y < t.h; ++y) {
            for (uint32_t x = 0; x < t.w; ++x) t.texels.push_back(texel(l, x, y));
        }
        m.levels.push_back(std::move(t));
    }
    return m;
}

MipTexture noiseMip(std::mt19937& rng, uint32_t w, uint32_t h, uint32_t levels) {
    return mipTexture(w, h, levels, [&](uint32_t, uint32_t, uint32_t) { return static_cast<uint32_t>(rng()); });
}

// The level of detail of a quad from the coordinates of its top-left, top-right and bottom-left pixels (double):
// lambda = 0.5 log2(max(dsdx^2 + dtdx^2, dsdy^2 + dtdy^2)), the derivatives in texels of level 0.
double modelLambda(const std::array<float, 3>& s, const std::array<float, 3>& t, uint32_t w, uint32_t h) {
    const double W = w, H = h;
    const double s0 = s[0], t0 = t[0];
    const double dsdx = (static_cast<double>(s[1]) - s0) * W, dtdx = (static_cast<double>(t[1]) - t0) * H;
    const double dsdy = (static_cast<double>(s[2]) - s0) * W, dtdy = (static_cast<double>(t[2]) - t0) * H;
    const double x = dsdx * dsdx + dtdx * dtdx, y = dsdy * dsdy + dtdy * dtdy;
    if (std::isnan(x) || std::isnan(y)) return std::numeric_limits<double>::quiet_NaN();
    return 0.5 * std::log2(std::max(x, y));
}

// The texture sampled at lambda with the sampler `state` (samplerState: filter, addressing, linear between levels,
// levels of the sampler's slot): NaN -> 0, clamped to [0, last level], nearest level (0 up to 0.5, then
// ceil(d + 0.5) - 1) or the two levels around d weighted 1 - delta and delta (float, in that order).
std::array<float, 4> modelSampleMip(const MipTexture& m, uint32_t state, float s, float t, double lambda) {
    const uint32_t q = std::min(m.count(), samplerLevels(state)) - 1;
    if (std::isnan(lambda)) lambda = 0.0;
    const double d = std::min(std::max(lambda, 0.0), static_cast<double>(q));
    if (!(state & kSamplerMipLinear)) {
        const uint32_t l = d <= 0.5 ? 0 : static_cast<uint32_t>(std::ceil(d + 0.5)) - 1;
        return modelSample(m.levels[l], state, s, t);
    }
    const uint32_t hi = static_cast<uint32_t>(std::floor(d)), lo = std::min(hi + 1, q);
    const float delta = static_cast<float>(d - std::floor(d));
    const std::array<float, 4> a = modelSample(m.levels[hi], state, s, t);
    if (delta == 0.0F) return a;
    const std::array<float, 4> b = modelSample(m.levels[lo], state, s, t);
    std::array<float, 4> c{};
    for (unsigned k = 0; k < 4; ++k) {
        const float pa = (1.0F - delta) * a[k], pb = delta * b[k];
        c[k] = pa + pb;
    }
    return c;
}

// gfx_ps_sample on the whole target: s = (x + 0.5) c0 + c1, t = (y + 0.5) c2 + c3 at every pixel, the level of
// detail of each aligned quad from its pixels (all inside the target: 64 x 48).
std::vector<uint32_t> modelFullScreen(const MipTexture& m, uint32_t state, const std::array<float, 4>& c) {
    auto sAt = [&](uint32_t x) { return (static_cast<float>(x) + 0.5F) * c[0] + c[1]; };
    auto tAt = [&](uint32_t y) { return (static_cast<float>(y) + 0.5F) * c[2] + c[3]; };
    std::vector<uint32_t> image(std::size_t{kW} * kH);
    for (uint32_t qy = 0; qy < kH; qy += 2) {
        for (uint32_t qx = 0; qx < kW; qx += 2) {
            const double lambda = modelLambda({sAt(qx), sAt(qx + 1), sAt(qx)}, {tAt(qy), tAt(qy), tAt(qy + 1)}, m.w(), m.h());
            for (uint32_t k = 0; k < 4; ++k) {
                const uint32_t x = qx + (k & 1), y = qy + (k >> 1);
                image[std::size_t{y} * kW + x] = outf(modelSampleMip(m, state, sAt(x), tAt(y), lambda));
            }
        }
    }
    return image;
}

// The 8 states with levels: nearest or bilinear, nearest level or linear between levels, repeat or mirrored repeat.
std::vector<uint32_t> mipStates(uint32_t levels) {
    std::vector<uint32_t> s;
    for (const bool mipLinear : {false, true}) {
        for (const bool bilinear : {false, true}) {
            for (const uint32_t mode : {kAddressRepeat, kAddressMirroredRepeat}) s.push_back(samplerState(bilinear, mode, mode, levels, mipLinear));
        }
    }
    return s;
}
std::string mipStateName(uint32_t state) {
    return std::format("{}, {}, {}", (state & kSamplerBilinear) ? "bilineaire " : "plus proche",
                       (state & kSamplerMipLinear) ? "lineaire entre niveaux" : "niveau le plus proche ",
                       samplerAddressU(state) == kAddressRepeat ? "repetition" : "miroir    ");
}

Scene fullScreen() {
    Scene s;
    const float corners[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    for (const auto& c : corners) s.vertices.insert(s.vertices.end(), {c[0], c[1], 0.5F, 1.0F, 1, 1, 1, 1, (c[0] + 1) / 2, (c[1] + 1) / 2, 0, 0});
    return s;
}

// Triangles on the 1/16-pixel grid in perspective (w a power of two), texture coordinates in [0, 1).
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

// Executors with the same surfaces: 0 = target (64 x 48), 1 = vertex buffer, 2 = matrix, 3 and 4 = textures.
struct MipExecutors {
    SoftwareGpu reference;
    std::unique_ptr<VulkanGpu> vulkan;
    explicit MipExecutors(bool withVulkan) {
        if (withVulkan) vulkan = VulkanGpu::create().value();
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
    void texture(unsigned id, const MipTexture& m) { surface(id, m.w(), m.surfaceHeight(), m.stacked()); }
    void load(const RdnaProgram& ps) {
        const RdnaProgram v = loadGraphics("gfx_vs_basic");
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
        return std::format("{:>6} pixels differents sur {:>6} ({:>5} de plus de 1), ecart max {:>3}", differing, pixels, aboveOne, max);
    }
};

// gfx_ps_sample constants for a level of detail lambda along x (s = (x + 0.5) 2^lx / W) and ly along y.
std::array<float, 8> lodConstants(double lx, double ly, uint32_t w, uint32_t h, float offset = 0.0F) {
    return {static_cast<float>(std::exp2(lx) / w), offset, static_cast<float>(std::exp2(ly) / h), offset, 0, 0, 0, 0};
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Quads
// ---------------------------------------------------------------------------------------------

// rasterizeQuads covers the pixels of rasterizeBox with the same weights; its quads are aligned, in rows of
// quads, inside the box; the weights of the other pixels are the edge functions at their centres (extrapolated).
TEST(RdnaQuadTest, QuadsCoverThePixelsOfTheTriangleWithTheirWeights) {
    std::mt19937 rng(1601);
    uint64_t covered = 0, helpers = 0, quads = 0;
    for (int n = 0; n < 3000; ++n) {
        std::array<Vertex, 3> v{};
        const bool sliver = n % 7 == 0;
        for (Vertex& p : v) {
            p.x = static_cast<int32_t>(rng() % (80 * 256)) - 8 * 256;
            p.y = sliver ? v[0].y + static_cast<int32_t>(rng() % 300) : static_cast<int32_t>(rng() % (60 * 256)) - 6 * 256;
        }
        const SoftwareGpu::Box box{static_cast<uint32_t>(rng() % 3) * 16, static_cast<uint32_t>(rng() % 3) * 16, 64 - static_cast<uint32_t>(rng() % 2),
                                   48 - static_cast<uint32_t>(rng() % 2)};
        std::map<std::pair<uint32_t, uint32_t>, std::array<int64_t, 4>> byPixel;
        std::vector<std::pair<uint32_t, uint32_t>> order;
        SoftwareGpu::rasterizeBox(v[0], v[1], v[2], box, [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
            byPixel[{x, y}] = {wa, wb, wc, area};
        }, 8);
        std::map<std::pair<uint32_t, uint32_t>, std::array<int64_t, 4>> fromQuads;
        std::pair<uint32_t, uint32_t> last{0, 0};
        bool first = true;
        SoftwareGpu::rasterizeQuads(v[0], v[1], v[2], box, [&](uint32_t qx, uint32_t qy, unsigned mask, const SoftwareGpu::QuadWeights& w, int64_t area) {
            ++quads;
            EXPECT_EQ(qx % 2, 0U);
            EXPECT_EQ(qy % 2, 0U);
            EXPECT_NE(mask, 0U);
            EXPECT_TRUE(first || std::pair(qy, qx) > last) << "ordre des quads";
            first = false;
            last = {qy, qx};
            for (unsigned k = 0; k < 4; ++k) {
                const uint32_t x = qx + (k & 1), y = qy + (k >> 1);
                // Edge functions at the centre (256 x + 128) in the order of the vertices given.
                auto edge = [](const Vertex& p, const Vertex& q, int64_t cx, int64_t cy) {
                    return (int64_t{q.x} - p.x) * (cy - p.y) - (int64_t{q.y} - p.y) * (cx - p.x);
                };
                const int64_t cx = 256 * int64_t{x} + 128, cy = 256 * int64_t{y} + 128;
                const int64_t sign = edge(v[0], v[1], v[2].x, v[2].y) < 0 ? -1 : 1;
                EXPECT_EQ(w[k][0], sign * edge(v[1], v[2], cx, cy));
                EXPECT_EQ(w[k][1], sign * edge(v[2], v[0], cx, cy));
                EXPECT_EQ(w[k][2], sign * edge(v[0], v[1], cx, cy));
                if ((mask >> k) & 1) {
                    EXPECT_TRUE(x >= box.x0 && x < box.x1 && y >= box.y0 && y < box.y1);
                    fromQuads[{x, y}] = {w[k][0], w[k][1], w[k][2], area};
                    ++covered;
                } else {
                    ++helpers;
                }
            }
        }, 8);
        EXPECT_TRUE(fromQuads == byPixel) << "triangle " << n;
    }
    std::cout << std::format("[ rdna ] quads : {} quads, {} pixels couverts, {} voies auxiliaires ({:.1f} %)\n", quads, covered, helpers,
                             100.0 * static_cast<double>(helpers) / static_cast<double>(4 * quads));
    EXPECT_GT(helpers, 0U);
}

// The helper lanes of a wave start inactive: a program without s_wqm_b32 does not run them (no export); with
// s_wqm_b32 they run, and their exports are returned (drawRdnaPipeline ignores them).
TEST(RdnaQuadTest, HelperLanesStartInactiveAndRunInWholeQuadMode) {
    std::array<RdnaExports, 3> tri{};
    for (auto& v : tri) {
        v.params[0] = {u(0.25F), u(0.5F), u(0.75F), u(1.0F)};
        v.paramMask = 1;
    }
    std::vector<RdnaFragment> frags(8);
    for (unsigned l = 0; l < 8; ++l) {
        frags[l].x = l;
        frags[l].vertices = &tri;
        frags[l].live = l != 1 && l != 6 && l != 7;  // helpers: lanes 1, 6, 7
    }
    ShaderTextures none;
    std::vector<RdnaExports> out(8);
    ASSERT_EQ(runRdnaPixelWave(loadGraphics("gfx_ps_colour"), frags, none, {}, out), "");
    for (unsigned l = 0; l < 8; ++l) EXPECT_EQ(out[l].colourMask != 0, frags[l].live) << "voie " << l;
    // s_mov s9, exec; s_wqm_b32 exec, exec; v_mov_b32 v0, 1.0; exp mrt0 v0, v0, v0, v0 done vm; s_endpgm.
    const std::vector<uint32_t> wqm = {0xBE89037EU, 0xBEFE097EU, 0x7E0002F2U, 0xF800180FU, 0x00000000U, 0xBF810000U};
    RdnaProgram p;
    ASSERT_EQ(buildRdnaProgram(wqm, kRdnaPixelExport | 2U << 16, p), "");
    out.assign(8, RdnaExports{});
    ASSERT_EQ(runRdnaPixelWave(p, frags, none, {}, out), "");
    for (unsigned l = 0; l < 8; ++l) EXPECT_EQ(out[l].colourMask, 1U) << "voie " << l;
}

// The helper lanes of a draw: counted apart from the fragments, the image the same for every wave size (rounded
// to whole quads), thread count and tile size (odd: rounded to even).
TEST(RdnaQuadTest, DrawsCountHelperLanesAndKeepTheirImages) {
    std::mt19937 rng(1602);
    const MipTexture tex = noiseMip(rng, 32, 24, 6);
    const Scene s = perspectiveGrid(rng, 30);
    std::vector<uint32_t> base;
    uint64_t baseFragments = 0, baseHelpers = 0;
    for (const auto& [lanes, threads, tile] : {std::tuple{32U, 1U, 64U}, {1U, 1U, 64U}, {7U, 4U, 9U}, {13U, 3U, 37U}, {32U, 8U, 8U}}) {
        MipExecutors ex(false);
        ex.reference.setRdnaWaveLanes(lanes);
        ex.reference.setRdnaThreads(threads);
        ex.reference.setRdnaTileSize(tile);
        EXPECT_EQ(ex.reference.rdnaTileSize() % 2, 0U);
        EXPECT_EQ(ex.reference.rdnaPixelLanes() % 4, 0U);
        ex.texture(3, tex);
        ex.scene(s);
        ex.load(loadGraphics("gfx_ps_mip"));
        const auto [ref, vk] = ex.draw(s.count(), {3, kNone, kNone, kNone}, {samplerState(true, kAddressRepeat, kAddressRepeat, 6, true), 0, 0, 0},
                                       {3.0F, -1.0F, 2.5F, -0.75F, 0, 0, 0, 0});
        if (base.empty()) {
            base = ref;
            baseFragments = ex.reference.rdnaFragments();
            baseHelpers = ex.reference.rdnaHelperLanes();
            std::cout << std::format("[ rdna ] {} triangles en perspective : {} fragments, {} voies auxiliaires, {} vagues\n", s.count() / 3,
                                     baseFragments, baseHelpers, ex.reference.rdnaPixelWaves());
            EXPECT_GT(baseHelpers, 0U);
            continue;
        }
        EXPECT_TRUE(ref == base) << lanes << " voies, " << threads << " threads, tuiles de " << tile;
        EXPECT_EQ(ex.reference.rdnaFragments(), baseFragments);
        EXPECT_EQ(ex.reference.rdnaHelperLanes(), baseHelpers);
    }
}

// ---------------------------------------------------------------------------------------------
// Levels
// ---------------------------------------------------------------------------------------------

TEST(RdnaMipTest, ChainConventionOfTheStackedLevels) {
    EXPECT_EQ(mipChainHeight(24, 6), 24U + 12 + 6 + 3 + 1 + 1);
    EXPECT_EQ(mipBaseHeight(47, 6), 24U);
    EXPECT_EQ(mipBaseHeight(47, 3), 0U);  // 27 + 13 + 6 = 46, 28 + 14 + 7 = 49
    EXPECT_EQ(mipBaseHeight(9, 5), 4U);
    EXPECT_EQ(mipBaseHeight(5, 1), 5U);
    EXPECT_EQ(mipLevelY(24, 3), 42U);
    EXPECT_EQ(mipMaxLevels(32, 24), 6U);
    EXPECT_EQ(mipMaxLevels(1, 1), 1U);
    for (uint32_t h = 1; h < 300; ++h) {
        for (uint32_t levels = 1; levels <= kMaxMipLevels; ++levels) {
            EXPECT_EQ(mipBaseHeight(static_cast<uint32_t>(mipChainHeight(h, levels)), levels), h);
        }
    }
    EXPECT_EQ(samplerLevels(samplerState(false, 0, 0, 16, true)), 16U);
    EXPECT_EQ(samplerState(true, 2, 1, 6, true), 1U | 2U << 1 | 1U << 3 | kSamplerMipLinear | 5U << 6);
}

// gfx_ps_sample (coordinates from the pixel centres, s_wqm_b32) with a 32 x 24 texture of 6 levels: the reference's
// image is the model's, bit for bit, for the 8 states with levels, magnified, between levels, anisotropic, beyond
// the last level (6 levels, then a chain of 3), and with NaN coordinates.
TEST(RdnaMipTest, ReferenceSamplesTheLevelsLikeTheModel) {
    std::mt19937 rng(1603);
    const MipTexture tex = noiseMip(rng, 32, 24, 6);
    MipExecutors ex(false);
    ex.texture(3, tex);
    ex.scene(fullScreen());
    ex.load(loadGraphics("gfx_ps_sample"));
    struct Set {
        const char* what;
        std::array<float, 8> c;
    };
    const std::vector<Set> sets = {
        {"agrandie (lambda -1)", lodConstants(-1.0, -1.25, 32, 24, -0.3F)},
        {"lambda 0.3 / 0.6", lodConstants(0.3, 0.6, 32, 24)},
        {"lambda 1.5 exact", lodConstants(1.5, 0.0, 32, 24)},
        {"lambda 2.71", lodConstants(2.71, 1.1, 32, 24, 0.17F)},
        {"anisotrope, lambda 3.4 en y", lodConstants(0.5, 3.4, 32, 24)},
        {"lambda 4.9", lodConstants(4.9, 4.0, 32, 24, -2.0F)},
        {"au-dela du dernier niveau (7.2)", lodConstants(7.2, 6.0, 32, 24)},
        {"NaN", {2.0F / 32.0F, 0.0F, 0.0F, std::numeric_limits<float>::quiet_NaN(), 0, 0, 0, 0}},
    };
    unsigned images = 0;
    for (const Set& set : sets) {
        std::vector<std::vector<uint32_t>> seen;
        for (const uint32_t st : mipStates(6)) {
            const auto [ref, vk] = ex.draw(6, {3, kNone, kNone, kNone}, {st, 0, 0, 0}, set.c);
            EXPECT_TRUE(ref == modelFullScreen(tex, st, {set.c[0], set.c[1], set.c[2], set.c[3]})) << set.what << " : " << mipStateName(st);
            seen.push_back(ref);
            ++images;
        }
        if (std::string(set.what) == "lambda 2.71") {  // every part of the state changes the image
            for (std::size_t a = 0; a < seen.size(); ++a) {
                for (std::size_t b = a + 1; b < seen.size(); ++b) EXPECT_FALSE(seen[a] == seen[b]) << a << " " << b;
            }
        }
    }
    // A chain of 3 levels: the level of detail stays under the last one.
    const MipTexture three = noiseMip(rng, 32, 24, 3);
    ex.texture(3, three);
    const auto c3 = lodConstants(4.5, 3.2, 32, 24);
    for (const uint32_t st : mipStates(3)) {
        const auto [ref, vk] = ex.draw(6, {3, kNone, kNone, kNone}, {st, 0, 0, 0}, c3);
        EXPECT_TRUE(ref == modelFullScreen(three, st, {c3[0], c3[1], c3[2], c3[3]})) << "3 niveaux : " << mipStateName(st);
        ++images;
    }
    std::cout << std::format("[ rdna ] {} images a niveaux identiques au modele\n", images);
}

// The rounding of the nearest level at the thresholds, without a model: gfx_ps_mip_bias on the whole target, u =
// (x + 0.5) / 64 exactly in the quads of the first triangle, s = u (ds/dx = 1 texel of a 64 x 64 level 0), t = v / 4
// (dt/dy = 1/3): lambda = 0 + the bias exactly there. Nearest level (Vulkan's formula): 0 up to d = 0.5, then ceil(d + 0.5) - 1 (d = 1.5 -> 1, 2.5 -> 2);
// linear between levels: delta = d - floor(d) (levels black and white in turn: byte 255 delta or 255 (1 - delta)).
TEST(RdnaMipTest, NearestLevelRoundsTheThresholdsDown) {
    MipExecutors ex(false);
    constexpr uint32_t kLevels = 7;
    static const uint32_t kColours[kLevels] = {0xFF0000FFU, 0xFF00FF00U, 0xFFFF0000U, 0xFF00FFFFU, 0xFFFF00FFU, 0xFFFFFF00U, 0xFFFFFFFFU};
    const MipTexture colours = mipTexture(64, 64, kLevels, [](uint32_t l, uint32_t, uint32_t) { return kColours[l]; });
    const MipTexture stripes = mipTexture(64, 64, kLevels, [](uint32_t l, uint32_t, uint32_t) { return l % 2 ? 0xFFFFFFFFU : 0xFF000000U; });
    ex.scene(fullScreen());
    ex.load(loadGraphics("gfx_ps_mip_bias"));
    const std::vector<std::pair<float, uint32_t>> cases = {{-1.0F, 0}, {0.5F, 0}, {0.5078125F, 1}, {1.25F, 1}, {1.5F, 1}, {1.5078125F, 2},
                                                            {2.5F, 2},  {3.0F, 3}, {5.5F, 5},       {5.75F, 6}, {9.0F, 6}};
    for (const auto& [bias, level] : cases) {
        const std::array<float, 8> c = {1.0F, 0.0F, 0.25F, 0.0F, bias, 0, 0, 0};
        ex.texture(4, colours);
        const auto [ref, vk] = ex.draw(6, {kNone, 4, kNone, kNone}, {0, samplerState(false, kAddressRepeat, kAddressRepeat, kLevels, false), 0, 0}, c);
        // The quads entirely inside the first triangle (screen (0, 0), (64, 0), (0, 48)): u = i exactly there.
        auto inside = [](uint32_t x, uint32_t y) { return 3 * (x | 1) + 4 * (y | 1) + 7 < 3 * 64; };
        uint64_t checked = 0, wrong = 0;
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                if (!inside(x, y)) continue;
                ++checked;
                wrong += ref[std::size_t{y} * kW + x] != kColours[level];
            }
        }
        EXPECT_GT(checked, 1000U);
        EXPECT_EQ(wrong, 0U) << "biais " << bias << " : niveau " << level << " attendu, 0x" << std::hex << ref[0];
        ex.texture(4, stripes);
        const auto [mixed, unused] = ex.draw(6, {kNone, 4, kNone, kNone}, {0, samplerState(false, kAddressRepeat, kAddressRepeat, kLevels, true), 0, 0}, c);
        const double d = std::clamp(static_cast<double>(bias), 0.0, 6.0), delta = d - std::floor(d);
        const double white = static_cast<uint32_t>(std::floor(d)) % 2 ? 1.0 - delta : delta;  // the weight of the white level
        const uint32_t byte = static_cast<uint32_t>(std::nearbyint(255.0 * white));
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                if (inside(x, y)) {
                    ASSERT_EQ(mixed[std::size_t{y} * kW + x] & 0xFF, byte) << "biais " << bias << " pixel " << x << ", " << y;
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Vulkan's level of detail, measured
// ---------------------------------------------------------------------------------------------

// Level selection and position between levels, measured against Vulkan (llvmpipe here) with gfx_ps_sample and a
// lambda constant over the target (s = (x + 0.5) 2^lambda / W): (1) every level of a distinct constant colour,
// nearest level: the level chosen; (2) black and white levels in turn, linear between levels: the colour gives
// the position between two levels (delta = byte / 255), hence the gap of lambda. Then the colours with a noise
// texture: implicit level of detail of interpolated coordinates in perspective (gfx_ps_mip), with a bias
// (gfx_ps_mip_bias) and a given LOD (image_sample_l of gfx_ps_sample_uv).
TEST(RdnaMipVulkanTest, LevelOfDetailGapIsMeasured) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    MipExecutors ex(true);
    const bool llvmpipe = ex.vulkan->deviceName().find("llvmpipe") != std::string::npos;
    std::cout << std::format("[ rdna ] Vulkan : {}\n", ex.vulkan->deviceName());
    constexpr uint32_t kTexW = 64, kTexH = 64, kLevels = 7;
    static const uint32_t kColours[kLevels] = {0xFF0000FFU, 0xFF00FF00U, 0xFFFF0000U, 0xFF00FFFFU, 0xFFFF00FFU, 0xFFFFFF00U, 0xFFFFFFFFU};
    const MipTexture colours = mipTexture(kTexW, kTexH, kLevels, [](uint32_t l, uint32_t, uint32_t) { return kColours[l]; });
    const MipTexture stripes = mipTexture(kTexW, kTexH, kLevels, [](uint32_t l, uint32_t, uint32_t) { return l % 2 ? 0xFFFFFFFFU : 0xFF000000U; });
    ex.scene(fullScreen());
    ex.load(loadGraphics("gfx_ps_sample"));
    auto levelOf = [](uint32_t c) {
        for (uint32_t l = 0; l < kLevels; ++l) {
            if (kColours[l] == c) return static_cast<int>(l);
        }
        return -1;
    };
    // (1) Levels chosen, lambda from -0.5 to 6.5 by 1/64, along x then along y.
    uint64_t draws = 0, pixels = 0, otherLevel = 0, unknown = 0;
    double firstGap = std::numeric_limits<double>::quiet_NaN(), widest = 0.0;
    ex.texture(3, colours);
    for (const bool alongY : {false, true}) {
        for (int k = -32; k <= 416; ++k) {
            const double lambda = k / 64.0;
            const auto c = alongY ? lodConstants(-2.0, lambda, kTexW, kTexH) : lodConstants(lambda, -2.0, kTexW, kTexH);
            const auto [ref, vk] = ex.draw(6, {3, kNone, kNone, kNone}, {samplerState(false, kAddressRepeat, kAddressRepeat, kLevels, false), 0, 0, 0}, c);
            ++draws;
            uint64_t here = 0;
            for (std::size_t p = 0; p < ref.size(); ++p) {
                ++pixels;
                const int a = levelOf(ref[p]), b = levelOf(vk[p]);
                unknown += a < 0 || b < 0;
                here += a != b;
            }
            otherLevel += here;
            if (here) {
                if (std::isnan(firstGap)) firstGap = lambda;
                const double fromHalf = std::fabs(lambda - std::floor(lambda) - 0.5);  // distance to the threshold k + 0.5
                widest = std::max(widest, fromHalf);
            }
        }
    }
    std::cout << std::format("[ rdna ] niveau le plus proche, lambda de -0.5 a 6.5 par 1/64 (x puis y) : {} dessins, {} pixels d'un autre niveau "
                             "sur {} ({} inconnus), ecart au seuil k + 0.5 le plus grand : {:.4f}\n",
                             draws, otherLevel, pixels, unknown, widest);
    EXPECT_EQ(unknown, 0U);
    // (2) Position between levels.
    ex.texture(3, stripes);
    double maxLambdaGap = 0.0, sumGap = 0.0;
    uint64_t measured = 0, exact = 0;
    for (int k = 0; k <= 384; ++k) {
        const double lambda = k / 64.0 + 1.0 / 128.0;
        const auto [ref, vk] = ex.draw(6, {3, kNone, kNone, kNone}, {samplerState(false, kAddressRepeat, kAddressRepeat, kLevels, true), 0, 0, 0},
                                       lodConstants(lambda, -2.0, kTexW, kTexH));
        for (std::size_t p = 0; p < ref.size(); ++p) {
            const int a = static_cast<int>(ref[p] & 0xFF), b = static_cast<int>(vk[p] & 0xFF);
            // Level floor(lambda) even: byte = 255 delta; odd: 255 (1 - delta). Same parity on both sides here.
            const double gap = std::fabs(a - b) / 255.0;
            maxLambdaGap = std::max(maxLambdaGap, gap);
            sumGap += gap;
            exact += a == b;
            ++measured;
        }
    }
    std::cout << std::format("[ rdna ] lineaire entre niveaux, lambda de 0 a 6 : ecart de lambda moyen {:.5f}, max {:.5f} ({} pixels sur {} "
                             "identiques)\n",
                             sumGap / static_cast<double>(measured), maxLambdaGap, exact, measured);
    // (3) Colours: noise texture of 7 levels (64 x 64), the 8 states, perspective, bias, given LOD.
    std::mt19937 rng(1604);
    const MipTexture noise = noiseMip(rng, kTexW, kTexH, kLevels);
    const MipTexture small = noiseMip(rng, 16, 8, 5);
    ex.texture(3, noise);
    ex.texture(4, small);
    Difference pixelsCentres;
    for (const double lx : {-0.75, 0.25, 1.4, 2.6, 3.5, 5.2}) {
        for (const uint32_t st : mipStates(kLevels)) {
            const auto [ref, vk] = ex.draw(6, {3, kNone, kNone, kNone}, {st, 0, 0, 0}, lodConstants(lx, lx - 0.6, kTexW, kTexH, 0.1F));
            pixelsCentres.add(ref, vk);
        }
    }
    std::cout << std::format("[ rdna ] gfx_ps_sample, 6 lambdas x 8 etats : {}\n", pixelsCentres.describe());
    const Scene s = perspectiveGrid(rng, 40);
    ex.scene(s);
    ex.load(loadGraphics("gfx_ps_mip"));
    std::map<std::string, Difference> perState;
    Difference perspective;
    for (const uint32_t st : mipStates(kLevels)) {
        for (const float scale : {1.0F, 3.0F, 9.0F}) {
            const auto [ref, vk] = ex.draw(s.count(), {3, kNone, kNone, kNone}, {st, 0, 0, 0}, {scale, -0.5F, scale * 0.75F, 0.25F, 0, 0, 0, 0});
            perState[mipStateName(st)].add(ref, vk);
            perspective.add(ref, vk);
        }
    }
    for (const auto& [name, d] : perState) std::cout << std::format("[ rdna ]   gfx_ps_mip {:<52} : {}\n", name, d.describe());
    std::cout << std::format("[ rdna ] gfx_ps_mip (LOD implicite, perspective, 3 echelles x 8 etats) : {}\n", perspective.describe());
    ex.load(loadGraphics("gfx_ps_mip_bias"));
    Difference bias;
    for (const float b : {-2.0F, -0.5F, 0.75F, 1.6F, 3.0F, 40.0F}) {
        for (const uint32_t st : {samplerState(true, kAddressRepeat, kAddressRepeat, 5, true), samplerState(false, kAddressMirroredRepeat, kAddressRepeat, 5, false)}) {
            const auto [ref, vk] = ex.draw(s.count(), {kNone, 4, kNone, kNone}, {0, st, 0, 0}, {2.0F, 0.0F, 2.0F, 0.0F, b, 0, 0, 0});
            Difference one;
            one.add(ref, vk);
            std::cout << std::format("[ rdna ]   gfx_ps_mip_bias biais {:>5} {:<52} : {}\n", b, mipStateName(st), one.describe());
            bias.add(ref, vk);
        }
    }
    std::cout << std::format("[ rdna ] gfx_ps_mip_bias (biais -2 a 40, 2 etats) : {}\n", bias.describe());
    // (4) Level chosen with a bias: gfx_ps_mip_bias on the whole target, ds/dx = 1 texel (lambda 0 before the bias,
    // dt/dy = 1/3 texel), the bias from -0.5 to 6.5 by 1/64, levels of constant colours, nearest level.
    ex.scene(fullScreen());
    ex.texture(4, colours);
    uint64_t biasPixels = 0, biasOther = 0;
    double biasWidest = 0.0;
    for (int k = -32; k <= 416; ++k) {
        const float b = static_cast<float>(k) / 64.0F;
        const auto [ref, vk] = ex.draw(6, {kNone, 4, kNone, kNone}, {0, samplerState(false, kAddressRepeat, kAddressRepeat, kLevels, false), 0, 0},
                                       {1.0F, 0.0F, 0.25F, 0.0F, b, 0, 0, 0});
        uint64_t here = 0;
        for (std::size_t p = 0; p < ref.size(); ++p) {
            ++biasPixels;
            here += levelOf(ref[p]) != levelOf(vk[p]);
        }
        biasOther += here;
        if (here) biasWidest = std::max(biasWidest, std::fabs(static_cast<double>(b) - std::floor(static_cast<double>(b)) - 0.5));
    }
    std::cout << std::format("[ rdna ] niveau le plus proche avec biais (lambda 0 + biais de -0.5 a 6.5 par 1/64) : {} pixels d'un autre niveau "
                             "sur {}, ecart au seuil k + 0.5 le plus grand : {:.4f}\n",
                             biasOther, biasPixels, biasWidest);
    ex.load(loadGraphics("gfx_ps_sample_uv"));
    Difference given;
    for (const float lod : {-1.0F, 0.4F, 1.6F, 2.5F, 3.7F, 9.0F}) {
        const auto [ref, vk] = ex.draw(s.count(), {kNone, 3, 4, kNone},
                                       {0, samplerState(true, kAddressRepeat, kAddressMirroredRepeat, kLevels, true),
                                        samplerState(false, kAddressClampToEdge, kAddressRepeat, 5, false), 0},
                                       {3.0F, -1.0F, 2.5F, -0.75F, lod, 0, 0, 0});
        given.add(ref, vk);
    }
    std::cout << std::format("[ rdna ] gfx_ps_sample_uv (image_sample_l LOD -1 a 9, image_sample_lz) : {}\n", given.describe());
    // (5) The pixels of another level with a bias in perspective: their level of detail in the reference, read from
    // the same draw with black and white levels in turn, linear between levels (byte = 255 delta or 255 (1 - delta)):
    // its distance to the threshold k + 0.5 is |byte - 127.5| / 255.
    ex.scene(s);
    ex.load(loadGraphics("gfx_ps_mip_bias"));
    uint64_t perspectiveOther = 0, perspectivePixels = 0;
    double nearestThreshold = 0.0;
    for (const float b : {0.75F, 1.3F, 2.25F}) {
        for (const float scale : {2.0F, 5.0F}) {
            const std::array<float, 8> c = {scale, 0.0F, scale, 0.0F, b, 0, 0, 0};
            ex.texture(4, colours);
            const auto [ref, vk] = ex.draw(s.count(), {kNone, 4, kNone, kNone}, {0, samplerState(false, kAddressRepeat, kAddressRepeat, kLevels, false), 0, 0}, c);
            ex.texture(4, stripes);
            const auto [delta, unused] = ex.draw(s.count(), {kNone, 4, kNone, kNone}, {0, samplerState(false, kAddressRepeat, kAddressRepeat, kLevels, true), 0, 0}, c);
            for (std::size_t p = 0; p < ref.size(); ++p) {
                if (ref[p] == kClear) continue;
                ++perspectivePixels;
                if (levelOf(ref[p]) == levelOf(vk[p])) continue;
                ++perspectiveOther;
                nearestThreshold = std::max(nearestThreshold, std::fabs(static_cast<double>(delta[p] & 0xFF) - 127.5) / 255.0);
            }
        }
    }
    std::cout << std::format("[ rdna ] gfx_ps_mip_bias en perspective (biais 0.75, 1.3, 2.25 x 2 echelles), niveau le plus proche : {} pixels "
                             "d'un autre niveau sur {} ; leur lambda (reference) est a {:.4f} au plus du seuil k + 0.5\n",
                             perspectiveOther, perspectivePixels, nearestThreshold);
    if (llvmpipe) {
        // Measured on llvmpipe (docs/gpu-rdna.md section 15), bounds of this measure, not a promise.
        EXPECT_LT(static_cast<double>(otherLevel), 0.01 * static_cast<double>(pixels));
        EXPECT_LE(maxLambdaGap, 0.05);
        EXPECT_LE(given.max, 1U);  // a given LOD: the filters alone
        EXPECT_LT(widest, 0.01);   // nearest level: other level only at the thresholds k + 0.5 themselves
        EXPECT_LT(biasWidest, 0.01);
        EXPECT_LE(nearestThreshold, maxLambdaGap + 1.0 / 255.0);  // within the measured gap of lambda
    }
}

// ---------------------------------------------------------------------------------------------
// Packets
// ---------------------------------------------------------------------------------------------

// The texture words carry the levels (bits 17..14) and the filtering between levels (bit 13): a chain that does
// not fill its surface exactly, more levels than log2 of the largest side + 1 and bits 31..18 are refused; the
// images drawn through the processor are the model's.
TEST(RdnaMipCommandsTest, TextureWordsCarryTheLevelsAndAreChecked) {
    uint32_t vsFlags = 0, psFlags = 0;
    loadGraphics("gfx_vs_basic", &vsFlags);
    loadGraphics("gfx_ps_sample", &psFlags);
    const std::vector<uint32_t> vs = readWords("gfx_vs_basic"), ps = readWords("gfx_ps_sample");
    std::mt19937 rng(1605);
    const MipTexture tex = noiseMip(rng, 32, 24, 6);
    const std::vector<uint32_t> stacked = tex.stacked();
    const Scene quad = fullScreen();
    FakeGuest guest;
    const uint64_t texAt = guest.put(stacked.data(), stacked.size() * 4);
    const uint64_t vbAt = guest.put(quad.vertices.data(), quad.vertices.size() * 4);
    const std::array<float, 8> c = lodConstants(2.3, 1.7, 32, 24, 0.05F);
    auto base = [&](uint32_t texHeight, uint32_t texWidth = 32) {
        Builder b;
        b.create(0, kW, kH).create(1, 12, quad.count()).create(2, 16, 1).create(3, texWidth, texHeight);
        b.transfer(op::Upload, 1, Rect{0, 0, 12, quad.count()}, vbAt, 48);
        if (texWidth == 32 && texHeight == tex.surfaceHeight()) b.transfer(op::Upload, 3, Rect{0, 0, 32, texHeight}, texAt, 32 * 4);
        b.raw({header(op::LoadRdnaVs, static_cast<uint32_t>(2 + vs.size())), 0, vsFlags & ~0xFFU});
        b.w.insert(b.w.end(), vs.begin(), vs.end());
        b.raw({header(op::LoadRdnaPs, static_cast<uint32_t>(2 + ps.size())), 1, psFlags & ~0xFFU});
        b.w.insert(b.w.end(), ps.begin(), ps.end());
        return b;
    };
    auto draw = [&](Builder b, uint32_t texture0) {
        b.raw({header(op::DrawRdna, 20), 0, 0, 1, quad.count(), 1, 2, kNone, kNone, texture0, kNone, kNone, kNone, u(c[0]), u(c[1]), u(c[2]),
               u(c[3]), 0, 0, 0, 0});
        return b;
    };
    auto word = [](uint32_t surface, uint32_t state) { return surface | state << 8; };
    struct Case {
        const char* what;
        Builder b;
        const char* message;
    };
    std::vector<Case> cases;
    cases.push_back({"3 niveaux dans 47 lignes", draw(base(47), word(3, samplerState(false, 0, 0, 3))),
                     "texture 0 : 3 niveaux empiles ne remplissent pas exactement la surface 3 (32 x 47)"});
    cases.push_back({"5 niveaux d'un niveau 0 de 4 x 4", draw(base(9, 4), word(3, samplerState(false, 0, 0, 5))),
                     "texture 0 : 5 niveaux pour un niveau 0 de 4 x 4 (au plus 3)"});
    cases.push_back({"bit 18", draw(base(47), word(3, samplerState(false, 0, 0, 6)) | 1U << 18), "texture 0 : bits 31 a 18 non nuls (0x00054003)"});
    for (Case& k : cases) {
        auto p = CommandProcessor::create(Mode::Reference).value();
        FakeGuest g = guest;
        EXPECT_EQ(submit(*p, g, k.b), kErrInvalid) << k.what;
        const GpuReport r = p->report();
        ASSERT_EQ(r.errors.size(), 1U) << k.what;
        EXPECT_NE(r.errors[0].find(k.message), std::string::npos) << k.what << " : " << r.errors[0];
    }
    const uint64_t out = kBase + (8U << 20);
    for (const uint32_t st : mipStates(6)) {
        auto p = CommandProcessor::create(Mode::Reference).value();
        FakeGuest g = guest;
        Builder b = draw(base(47), word(3, st));
        b.transfer(op::Download, 0, Rect{0, 0, kW, kH}, out, kW * 4);
        ASSERT_EQ(submit(*p, g, b), 0) << mipStateName(st) << " : " << (p->report().errors.empty() ? "" : p->report().errors[0]);
        std::vector<uint32_t> image(std::size_t{kW} * kH);
        std::memcpy(image.data(), g.bytes.data() + (out - kBase), image.size() * 4);
        EXPECT_TRUE(image == modelFullScreen(tex, st, {c[0], c[1], c[2], c[3]})) << mipStateName(st);
    }
}
