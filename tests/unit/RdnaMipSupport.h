// Shared by the tests of the RDNA 2 pixel pipeline with levels and quads (RdnaMipTest.cpp, v0.16; RdnaDerivTest.cpp,
// v0.17): the sampler of the project with levels written from its definition (independently of the interpreter), the
// mipmapped textures, the scenes and the executors (reference and Vulkan) with the same surfaces.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "GpuTestSupport.h"
#include "RdnaGraphicsSupport.h"
#include "gpu/ShaderIsa.h"
#include "gpu/SoftwareGpu.h"
#include "gpu/VulkanGpu.h"

namespace ps5v::gpu::test {

inline constexpr uint32_t kW = 64, kH = 48;
inline constexpr uint32_t kClear = 0xFF302010U;
inline constexpr uint32_t kNone = 0xFFFFFFFFU;

// ---------------------------------------------------------------------------------------------
// The sampler of the project with levels, from its definition (docs/gpu-rdna.md sections 13 and 15).
// ---------------------------------------------------------------------------------------------

inline int64_t addressed(int64_t i, int64_t n, uint32_t mode) {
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

inline std::array<float, 4> texelAt(const Texture& t, uint32_t state, int64_t x, int64_t y) {
    const int64_t ax = addressed(x, t.w, samplerAddressU(state)), ay = addressed(y, t.h, samplerAddressV(state));
    const uint32_t v = t.texels[static_cast<std::size_t>(ay * t.w + ax)];
    std::array<float, 4> c{};
    for (unsigned k = 0; k < 4; ++k) c[k] = static_cast<float>((v >> (8 * k)) & 0xFF) / 255.0F;
    return c;
}

inline float inTexels(float c, uint32_t n) {
    const float x = c * static_cast<float>(n);
    if (std::isnan(x) || std::isinf(x)) return 0.0F;
    return std::min(std::max(x, -0x1p30F), 0x1p30F);
}

// One level: nearest texel, or the four around (u - 0.5, v - 0.5) weighted and added in that order (float).
inline std::array<float, 4> modelSample(const Texture& t, uint32_t state, float s, float tc) {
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

inline MipTexture mipTexture(uint32_t w, uint32_t h, uint32_t levels, const std::function<uint32_t(uint32_t level, uint32_t x, uint32_t y)>& texel) {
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

inline MipTexture noiseMip(std::mt19937& rng, uint32_t w, uint32_t h, uint32_t levels) {
    return mipTexture(w, h, levels, [&](uint32_t, uint32_t, uint32_t) { return static_cast<uint32_t>(rng()); });
}

// The level of detail of a quad from the coordinates of its top-left, top-right and bottom-left pixels (double):
// lambda = 0.5 log2(max(dsdx^2 + dtdx^2, dsdy^2 + dtdy^2)), the derivatives in texels of level 0.
inline double modelLambda(const std::array<float, 3>& s, const std::array<float, 3>& t, uint32_t w, uint32_t h) {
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
inline std::array<float, 4> modelSampleMip(const MipTexture& m, uint32_t state, float s, float t, double lambda) {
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
inline std::vector<uint32_t> modelFullScreen(const MipTexture& m, uint32_t state, const std::array<float, 4>& c) {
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
inline std::vector<uint32_t> mipStates(uint32_t levels) {
    std::vector<uint32_t> s;
    for (const bool mipLinear : {false, true}) {
        for (const bool bilinear : {false, true}) {
            for (const uint32_t mode : {kAddressRepeat, kAddressMirroredRepeat}) s.push_back(samplerState(bilinear, mode, mode, levels, mipLinear));
        }
    }
    return s;
}
inline std::string mipStateName(uint32_t state) {
    return std::format("{}, {}, {}", (state & kSamplerBilinear) ? "bilineaire " : "plus proche",
                       (state & kSamplerMipLinear) ? "lineaire entre niveaux" : "niveau le plus proche ",
                       samplerAddressU(state) == kAddressRepeat ? "repetition" : "miroir    ");
}

inline Scene fullScreen() {
    Scene s;
    const float corners[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    for (const auto& c : corners) s.vertices.insert(s.vertices.end(), {c[0], c[1], 0.5F, 1.0F, 1, 1, 1, 1, (c[0] + 1) / 2, (c[1] + 1) / 2, 0, 0});
    return s;
}

// Triangles on the 1/16-pixel grid in perspective (w a power of two), texture coordinates in [0, 1).
inline Scene perspectiveGrid(std::mt19937& rng, unsigned triangles) {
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
    // The draw of `count` vertices of surface 1 into the target 0 (cleared), with programs 0 and 1.
    [[nodiscard]] static RdnaDraw drawOf(uint32_t count, const std::array<uint32_t, 4>& tex, const std::array<uint32_t, 4>& samplers,
                                         const std::array<float, 8>& c) {
        RdnaDraw d;
        d.surface = 0;
        d.vertexProgram = 0;
        d.pixelProgram = 1;
        d.count = count;
        d.buffers = {1, 2, kNoBuffer, kNoBuffer};
        d.textures = tex;
        d.samplers = samplers;
        for (unsigned k = 0; k < 8; ++k) d.constants[k] = u(c[k]);
        return d;
    }
    // v0.17: any draw, its targets (target(k) of the draw) cleared first.
    void run(const RdnaDraw& d) {
        for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
            if (d.target(k) != kNoBuffer) surface(d.target(k), kW, kH, std::vector<uint32_t>(std::size_t{kW} * kH, kClear));
        }
        each([&](Backend& b) {
            b.drawRdnaPipeline(d);
            b.finish();
        });
    }
    // The pixels of surface `id`: the reference's, Vulkan's (empty without Vulkan).
    std::pair<std::vector<uint32_t>, std::vector<uint32_t>> images(unsigned id) {
        auto words = [](const std::vector<uint8_t>& bytes) {
            std::vector<uint32_t> w(bytes.size() / 4);
            std::memcpy(w.data(), bytes.data(), w.size() * 4);
            return w;
        };
        return {words(reference.image(id)), vulkan ? words(vulkan->image(id)) : std::vector<uint32_t>{}};
    }
    std::pair<std::vector<uint32_t>, std::vector<uint32_t>> draw(uint32_t count, const std::array<uint32_t, 4>& tex,
                                                                 const std::array<uint32_t, 4>& samplers, const std::array<float, 8>& c) {
        run(drawOf(count, tex, samplers, c));
        return images(0);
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
inline std::array<float, 8> lodConstants(double lx, double ly, uint32_t w, uint32_t h, float offset = 0.0F) {
    return {static_cast<float>(std::exp2(lx) / w), offset, static_cast<float>(std::exp2(ly) / h), offset, 0, 0, 0, 0};
}

}  // namespace ps5v::gpu::test
