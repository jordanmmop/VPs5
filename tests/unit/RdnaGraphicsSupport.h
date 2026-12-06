#pragma once

// Helpers shared by the RDNA 2 graphics pipeline tests (RdnaGraphicsTest.cpp, v0.12; Rdna3dTest.cpp, v0.13, v0.14):
// the project's graphics shaders (tests/rdna/gfx_*.ll compiled by LLVM) and models of their sources.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "gpu/GpuCommands.h"
#include "gpu/SoftwareGpu.h"
#include "gpu/rdna/RdnaShader.h"

namespace ps5v::gpu::test {

inline std::string rdnaPath(const std::string& relative) { return std::string(PS5V_RDNA_DIR) + "/" + relative; }

inline std::vector<uint32_t> readWords(const std::string& name) {
    std::ifstream f(rdnaPath("bin/" + name + ".bin"), std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), words.size() * 4);
    return words;
}

// A graphics shader of tests/rdna with its .info (kind, float mode, inputs).
inline RdnaProgram loadGraphics(const std::string& name, uint32_t* flagsOut = nullptr) {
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

inline float f(uint32_t b) { return std::bit_cast<float>(b); }
inline uint32_t u(float x) { return std::bit_cast<uint32_t>(x); }

// Vertices: 12 floats each (position x, y, z, w; colour r, g, b, a; texture u, v; 2 unused).
struct Scene {
    std::vector<float> vertices;
    std::array<float, 16> matrix{};  // gfx_vs_transform (rows)
    [[nodiscard]] uint32_t count() const { return static_cast<uint32_t>(vertices.size() / 12); }
};

// ---------------------------------------------------------------------------------------------
// Models of the LLVM IR sources (tests/rdna/gfx_*.ll), written from the sources.
// ---------------------------------------------------------------------------------------------

inline RdnaExports modelVertex(const std::string& vs, const Scene& s, uint32_t k) {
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
inline float interp(const std::array<RdnaExports, 3>& t, unsigned attr, unsigned chan, float i, float j) {
    const float p0 = f(t[0].params[attr][chan]), p10 = f(t[1].params[attr][chan]) - p0, p20 = f(t[2].params[attr][chan]) - p0;
    return std::fma(p20, j, std::fma(p10, i, p0));
}

inline uint32_t outf(const std::array<float, 4>& c) {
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
inline uint32_t modelPixel(const std::string& ps, const std::array<RdnaExports, 3>& t, const RdnaFragment& fr, const Texture& tex) {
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

// v0.14: the exports of `ps` at one pixel: the packed colour of each target it exports (bit k of `mask`: mrtk)
// and the depth it exports (mrtz), if any.
struct PixelExports {
    std::array<uint32_t, kRdnaMaxTargets> colour{};
    uint32_t mask = 0;
    bool depth = false;
    float z = 0.0F;
};
inline bool modelExportsDepth(const std::string& ps) { return ps == "gfx_ps_gbuffer"; }
inline PixelExports modelPixelExports(const std::string& ps, const std::array<RdnaExports, 3>& t, const RdnaFragment& fr, const Texture& tex) {
    PixelExports e;
    const std::array<float, 4> c = {interp(t, 0, 0, fr.i, fr.j), interp(t, 0, 1, fr.i, fr.j), interp(t, 0, 2, fr.i, fr.j),
                                    interp(t, 0, 3, fr.i, fr.j)};
    if (ps == "gfx_ps_gbuffer") {  // mrt0 colour, mrt1 (u, v, 0, 1), mrt2 (1 - rgb, a), mrtz 1.5 u - 0.25 (fmul, fsub), NaN if a < 0.75
        const float uu = interp(t, 1, 0, fr.i, fr.j), vv = interp(t, 1, 1, fr.i, fr.j);
        e.colour[0] = outf(c);
        e.colour[1] = outf({uu, vv, 0.0F, 1.0F});
        e.colour[2] = outf({1.0F - c[0], 1.0F - c[1], 1.0F - c[2], c[3]});
        e.mask = 7;
        e.depth = true;
        const float scaled = uu * 1.5F;
        e.z = c[3] < 0.75F ? std::numeric_limits<float>::quiet_NaN() : scaled - 0.25F;
        return e;
    }
    if (ps == "gfx_ps_mrt8") {  // mrtk: the channels turned by k mod 4, complemented for k >= 4
        const std::array<float, 4> n = {1.0F - c[0], 1.0F - c[1], 1.0F - c[2], 1.0F - c[3]};
        for (unsigned k = 0; k < 8; ++k) {
            const std::array<float, 4>& src = k < 4 ? c : n;
            const unsigned r = k % 4;
            e.colour[k] = outf({src[r], src[(r + 1) % 4], src[(r + 2) % 4], src[(r + 3) % 4]});
        }
        e.mask = 0xFF;
        return e;
    }
    e.colour[0] = modelPixel(ps, t, fr, tex);
    e.mask = 1;
    return e;
}

// The rasterization of a scene by the models (w x h target): vertex model, the reference's viewport transform,
// rasterization and barycentric coordinates (SoftwareGpu::rasterize), and `pixel(triangle, fragment)` for each
// covered pixel, in the order of the draw (the triangles inside the view volume only: no clipping here).
template <typename Pixel>
void modelRaster(const std::string& vs, const Scene& s, uint32_t w, uint32_t h, Pixel&& pixel) {
    const float hw = static_cast<float>(w) / 2.0F, hh = static_cast<float>(h) / 2.0F;
    for (uint32_t t = 0; t + 2 < s.count(); t += 3) {
        const std::array<RdnaExports, 3> tri = {modelVertex(vs, s, t), modelVertex(vs, s, t + 1), modelVertex(vs, s, t + 2)};
        std::array<Vertex, 3> screen{};
        std::array<double, 3> ws{};
        bool visible = true;
        for (unsigned k = 0; k < 3; ++k) {
            const float x = f(tri[k].pos[0]), y = f(tri[k].pos[1]), z = f(tri[k].pos[2]), ww = f(tri[k].pos[3]);
            const float fx = hw * (x / ww) + hw, fy = hh * (y / ww) + hh;
            visible = visible && ww > 0.0F && z >= 0.0F && z <= ww;
            screen[k] = {static_cast<int32_t>(std::nearbyint(fx * 256.0F)), static_cast<int32_t>(std::nearbyint(fy * 256.0F)), 0};
            ws[k] = ww;
        }
        if (!visible) continue;
        SoftwareGpu::rasterize(screen[0], screen[1], screen[2], w, h, [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
            const double a = static_cast<double>(area);
            const double la = static_cast<double>(wa) / a, lb = static_cast<double>(wb) / a, lc = static_cast<double>(wc) / a;
            const double qa = la / ws[0], qb = lb / ws[1], qc = lc / ws[2], sum = qa + qb + qc;
            RdnaFragment fr;
            fr.i = static_cast<float>(qb / sum);
            fr.j = static_cast<float>(qc / sum);
            fr.li = static_cast<float>(lb);
            fr.lj = static_cast<float>(lc);
            fr.x = x;
            fr.y = y;
            pixel(tri, fr);
        }, 8);
    }
}

inline Texture randomTexture(std::mt19937& rng) {
    Texture t{16, 16, {}};
    for (int k = 0; k < 256; ++k) t.texels.push_back(static_cast<uint32_t>(rng()));
    return t;
}

}  // namespace ps5v::gpu::test
