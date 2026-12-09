// RDNA 2 pixel shaders that exchange values inside their 2 x 2 quads (v0.17, docs/gpu-rdna.md section 16): DPP
// quad_perm and ds_swizzle_b32 in quad mode, as LLVM writes the derivatives (llvm.amdgcn.mov.dpp in whole quad mode)
// and exchanges in exact mode (helper lanes outside EXEC), translated by the quad operations of SPIR-V
// (OpGroupNonUniformQuadBroadcast); then image_sample_d, the derivatives given. The reference's images are compared
// with a model of the definitions written here (the lanes of each quad from rasterizeQuads, independently of the
// interpreter), Vulkan's (llvmpipe here) with the reference; the exchanges the pipeline cannot place are refused.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "GpuTestSupport.h"
#include "RdnaGraphicsSupport.h"
#include "RdnaMipSupport.h"
#include "gpu/SoftwareGpu.h"
#include "gpu/VulkanGpu.h"

using namespace ps5v::gpu;
using namespace ps5v::gpu::test;

namespace {

// ---------------------------------------------------------------------------------------------
// The quads of a scene by the models: vertex model (gfx_vs_basic), the reference's viewport transform, the quads
// of rasterizeQuads (the covered pixels and the others of the quad, their edge functions extrapolated) and the
// perspective-correct barycentrics of every lane, as the covered pixels of modelRaster.
// ---------------------------------------------------------------------------------------------

struct ModelQuad {
    uint32_t qx = 0, qy = 0;
    unsigned mask = 0;                 // bit k: pixel k (TL, TR, BL, BR) covered
    std::array<RdnaFragment, 4> lanes;  // i, j (perspective), x, y
    std::array<RdnaExports, 3> tri;
};

template <typename F>
void modelQuads(const Scene& s, F&& quad) {
    const float hw = static_cast<float>(kW) / 2.0F, hh = static_cast<float>(kH) / 2.0F;
    for (uint32_t t = 0; t + 2 < s.count(); t += 3) {
        ModelQuad q;
        q.tri = {modelVertex("gfx_vs_basic", s, t), modelVertex("gfx_vs_basic", s, t + 1), modelVertex("gfx_vs_basic", s, t + 2)};
        std::array<Vertex, 3> screen{};
        std::array<double, 3> ws{};
        bool visible = true;
        for (unsigned k = 0; k < 3; ++k) {
            const float x = f(q.tri[k].pos[0]), y = f(q.tri[k].pos[1]), z = f(q.tri[k].pos[2]), ww = f(q.tri[k].pos[3]);
            const float fx = hw * (x / ww) + hw, fy = hh * (y / ww) + hh;
            visible = visible && ww > 0.0F && z >= 0.0F && z <= ww;
            screen[k] = {static_cast<int32_t>(std::nearbyint(fx * 256.0F)), static_cast<int32_t>(std::nearbyint(fy * 256.0F)), 0};
            ws[k] = ww;
        }
        if (!visible) continue;
        SoftwareGpu::rasterizeQuads(screen[0], screen[1], screen[2], SoftwareGpu::Box{0, 0, kW, kH},
                                    [&](uint32_t qx, uint32_t qy, unsigned mask, const SoftwareGpu::QuadWeights& w, int64_t area) {
                                        q.qx = qx;
                                        q.qy = qy;
                                        q.mask = mask;
                                        const double a = static_cast<double>(area);
                                        for (unsigned k = 0; k < 4; ++k) {
                                            const double qa = static_cast<double>(w[k][0]) / a / ws[0];
                                            const double qb = static_cast<double>(w[k][1]) / a / ws[1];
                                            const double qc = static_cast<double>(w[k][2]) / a / ws[2];
                                            const double sum = qa + qb + qc;
                                            RdnaFragment& fr = q.lanes[k];
                                            fr.i = static_cast<float>(qb / sum);
                                            fr.j = static_cast<float>(qc / sum);
                                            fr.x = qx + (k & 1);
                                            fr.y = qy + (k >> 1);
                                        }
                                        quad(static_cast<const ModelQuad&>(q));
                                    },
                                    8);
    }
}

// The pixel centre (POS_X_FLOAT, POS_Y_FLOAT): exact.
float posX(const RdnaFragment& fr) { return static_cast<float>(fr.x) + 0.5F; }
float posY(const RdnaFragment& fr) { return static_cast<float>(fr.y) + 0.5F; }

// The lanes read by quad_perm [p0, p1, p2, p3] (2 bits each, lane k reads lane p_k of its quad).
constexpr std::array<unsigned, 4> perm(unsigned p0, unsigned p1, unsigned p2, unsigned p3) { return {p0, p1, p2, p3}; }

// gfx_ps_deriv (whole quad mode: every lane of the quad computes f and u), its 4 targets: mrt0 = fine ddx(f) (the
// right pixel of the row minus its left pixel), mrt1 = fine ddy(f) (bottom minus top of the column), mrt2 = coarse
// ddx(u) (TR - TL), mrt3 = coarse ddy(u) (BL - TL), each pixel holding the 32 bits of the float.
std::array<std::vector<uint32_t>, 4> modelDeriv(const Scene& s, float c0, float c1) {
    std::array<std::vector<uint32_t>, 4> img;
    for (auto& i : img) i.assign(std::size_t{kW} * kH, kClear);
    modelQuads(s, [&](const ModelQuad& q) {
        std::array<float, 4> fv{}, uv{};
        for (unsigned k = 0; k < 4; ++k) {
            const float x = posX(q.lanes[k]), y = posY(q.lanes[k]);
            const float xx = x * x;
            const float a = xx * c0, b = y * c1;
            fv[k] = a + b;
            uv[k] = interp(q.tri, 1, 0, q.lanes[k].i, q.lanes[k].j);
        }
        constexpr auto right = perm(1, 1, 3, 3), left = perm(0, 0, 2, 2), bottom = perm(2, 3, 2, 3), top = perm(0, 1, 0, 1);
        for (unsigned k = 0; k < 4; ++k) {
            if (!((q.mask >> k) & 1)) continue;
            const std::size_t p = std::size_t{q.lanes[k].y} * kW + q.lanes[k].x;
            img[0][p] = u(fv[right[k]] - fv[left[k]]);
            img[1][p] = u(fv[bottom[k]] - fv[top[k]]);
            img[2][p] = u(uv[1] - uv[0]);
            img[3][p] = u(uv[2] - uv[0]);
        }
    });
    return img;
}

// gfx_ps_swizzle (exact mode: the lanes of the uncovered pixels stay outside EXEC), n = 1 + (x mod 16) + 16 (y mod 8):
// r = n of lane (1,0,3,2) or 0 (ds_swizzle_b32 reading an inactive lane), g = lane (3,3,0,0) or 0, b = lane (2,3,0,1)
// or c0 (DPP without bound_ctrl: the lane keeps its value), a = lane (3,2,1,0) or 0 (DPP with bound_ctrl).
struct SwizzleCount {
    uint64_t pixels = 0, zero = 0, kept = 0;
};
std::vector<uint32_t> modelSwizzle(const Scene& s, uint32_t c0, SwizzleCount& count) {
    std::vector<uint32_t> img(std::size_t{kW} * kH, kClear);
    modelQuads(s, [&](const ModelQuad& q) {
        std::array<uint32_t, 4> n{};
        for (unsigned k = 0; k < 4; ++k) n[k] = 1 + (q.lanes[k].x & 15) + 16 * (q.lanes[k].y & 7);
        auto read = [&](unsigned lane, uint32_t otherwise) { return ((q.mask >> lane) & 1) ? n[lane] : otherwise; };
        constexpr auto pr = perm(1, 0, 3, 2), pg = perm(3, 3, 0, 0), pb = perm(2, 3, 0, 1), pa = perm(3, 2, 1, 0);
        for (unsigned k = 0; k < 4; ++k) {
            if (!((q.mask >> k) & 1)) continue;
            const uint32_t r = read(pr[k], 0), g = read(pg[k], 0), b = read(pb[k], c0), a = read(pa[k], 0);
            ++count.pixels;
            count.zero += static_cast<uint64_t>(r == 0) + static_cast<uint64_t>(g == 0) + static_cast<uint64_t>(a == 0);
            count.kept += b == c0;
            img[std::size_t{q.lanes[k].y} * kW + q.lanes[k].x] = r | g << 8 | b << 16 | a << 24;
        }
    });
    return img;
}

// gfx_ps_grad: s = u c0 + c1, t = v c2 + c3 at every lane, their fine derivatives (as gfx_ps_deriv), dsdx = ddx(s) c4
// + c6, dtdx = ddx(t) c4, dsdy = ddy(s) c5, dtdy = ddy(t) c5 + c7; the level of detail of the lane from them (W, H of
// level 0, double): lambda = 0.5 log2(max((dsdx W)^2 + (dtdx H)^2, (dsdy W)^2 + (dtdy H)^2)), and the texture
// sampled there.
std::vector<uint32_t> modelGrad(const Scene& s, const MipTexture& m, uint32_t state, const std::array<float, 8>& c, std::vector<double>* lambdas = nullptr) {
    std::vector<uint32_t> img(std::size_t{kW} * kH, kClear);
    if (lambdas) lambdas->assign(img.size(), std::numeric_limits<double>::quiet_NaN());
    modelQuads(s, [&](const ModelQuad& q) {
        std::array<float, 4> sv{}, tv{};
        for (unsigned k = 0; k < 4; ++k) {
            const float uu = interp(q.tri, 1, 0, q.lanes[k].i, q.lanes[k].j), vv = interp(q.tri, 1, 1, q.lanes[k].i, q.lanes[k].j);
            const float us = uu * c[0], vs = vv * c[2];
            sv[k] = us + c[1];
            tv[k] = vs + c[3];
        }
        constexpr auto right = perm(1, 1, 3, 3), left = perm(0, 0, 2, 2), bottom = perm(2, 3, 2, 3), top = perm(0, 1, 0, 1);
        for (unsigned k = 0; k < 4; ++k) {
            if (!((q.mask >> k) & 1)) continue;
            const float sdx = sv[right[k]] - sv[left[k]], tdx = tv[right[k]] - tv[left[k]];
            const float sdy = sv[bottom[k]] - sv[top[k]], tdy = tv[bottom[k]] - tv[top[k]];
            const float g0 = sdx * c[4], g3 = tdy * c[5];
            const float dsdx = g0 + c[6], dtdx = tdx * c[4], dsdy = sdy * c[5], dtdy = g3 + c[7];
            const double W = m.w(), H = m.h();
            const double a = static_cast<double>(dsdx) * W, b = static_cast<double>(dtdx) * H;
            const double cc = static_cast<double>(dsdy) * W, d = static_cast<double>(dtdy) * H;
            const double x = a * a + b * b, y = cc * cc + d * d;
            const double lambda = (std::isnan(x) || std::isnan(y)) ? std::numeric_limits<double>::quiet_NaN() : 0.5 * std::log2(std::max(x, y));
            const std::size_t p = std::size_t{q.lanes[k].y} * kW + q.lanes[k].x;
            img[p] = outf(modelSampleMip(m, state, sv[k], tv[k], lambda));
            if (lambdas) (*lambdas)[p] = lambda;
        }
    });
    return img;
}

// The 4 targets of gfx_ps_deriv: surfaces 0, 5, 6 and 7.
constexpr std::array<uint32_t, 4> kDerivTargets = {0, 5, 6, 7};
RdnaDraw derivDraw(uint32_t count, float c0, float c1) {
    RdnaDraw d = MipExecutors::drawOf(count, {kNone, kNone, kNone, kNone}, {0, 0, 0, 0}, {c0, c1, 0, 0, 0, 0, 0, 0});
    for (unsigned k = 0; k < 4; ++k) d.targets[k] = kDerivTargets[k];
    return d;
}

// Floats held in two images (differences of u in [0, 1)), compared: identical bits, and the largest gap in units of
// 2^-24 (the unit in the last place of a u in [0.5, 1): a difference of two u loses the bits they share, so its own
// unit in the last place would say little).
struct FloatGap {
    uint64_t pixels = 0, identical = 0, within4 = 0;
    double max = 0;
    void add(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        for (std::size_t p = 0; p < a.size(); ++p) {
            if (a[p] == kClear && b[p] == kClear) continue;
            ++pixels;
            identical += a[p] == b[p];
            const double gap = std::abs(static_cast<double>(f(a[p])) - static_cast<double>(f(b[p])));
            within4 += gap <= 0x1p-22;
            max = std::max(max, gap);
        }
    }
    [[nodiscard]] std::string describe() const {
        return std::format("{:>5} / {:>5} identiques au bit pres, {:>5} a 4 x 2^-24 pres, ecart max {:.3g} ({:.0f} x 2^-24)", identical, pixels,
                           within4, max, std::ldexp(max, 24));
    }
};

// Triangles inside the view volume (the models do not clip; with several targets the reference clips at the view
// volume, without guard band, section 12), in perspective (w a power of two), on the 1/16-pixel grid, texture
// coordinates in [0, 1); `size` > 0: the second and third vertices within `size` pixels of the first.
Scene insideGrid(std::mt19937& rng, unsigned triangles, int size) {
    Scene s;
    for (unsigned t = 0; t < triangles; ++t) {
        int x0 = 0, y0 = 0;
        for (unsigned k = 0; k < 3; ++k) {
            int xs = static_cast<int>(rng() % (kW * 16)), ys = static_cast<int>(rng() % (kH * 16));
            if (k == 0) {
                x0 = xs, y0 = ys;
            } else if (size > 0) {
                xs = std::clamp(x0 + static_cast<int>(rng() % static_cast<unsigned>(32 * size + 1)) - 16 * size, 0, static_cast<int>(kW) * 16);
                ys = std::clamp(y0 + static_cast<int>(rng() % static_cast<unsigned>(32 * size + 1)) - 16 * size, 0, static_cast<int>(kH) * 16);
            }
            const float w = std::ldexp(1.0F, static_cast<int>(rng() % 4) - 1);
            const float x = static_cast<float>(xs) / 16.0F, y = static_cast<float>(ys) / 16.0F;
            s.vertices.insert(s.vertices.end(), {(x / (kW / 2.0F) - 1.0F) * w, (y / (kH / 2.0F) - 1.0F) * w, 0.5F * w, w});
            for (int c = 0; c < 4; ++c) s.vertices.push_back(static_cast<float>(rng() % 256) / 255.0F);
            s.vertices.insert(s.vertices.end(), {static_cast<float>(rng() % 1024) / 1024.0F, static_cast<float>(rng() % 1024) / 1024.0F, 0, 0});
        }
    }
    return s;
}

// The scenes of the tests; `beyond`: with triangles beyond the target too (one target: the reference's guard band
// keeps them whole, the models apply).
std::vector<std::pair<const char*, Scene>> derivScenes(std::mt19937& rng, bool beyond = false) {
    std::vector<std::pair<const char*, Scene>> s = {{"plein ecran (2 triangles, w = 1)", fullScreen()},
                                                    {"40 triangles en perspective", insideGrid(rng, 40, 0)},
                                                    {"300 petits triangles en perspective", insideGrid(rng, 300, 5)}};
    if (beyond) s.emplace_back("60 triangles debordant de la cible", perspectiveGrid(rng, 60));
    return s;
}

// The environment variable `name` set (value) or removed (nullptr).
void setVariable(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

// Words of a pixel shader: `body`, then exp mrt0 v1, v1, v1, v1 done vm and s_endpgm.
std::string buildPixel(std::vector<uint32_t> body) {
    body.insert(body.end(), {0xF800180FU, 0x01010101U, 0xBF810000U});
    RdnaProgram p;
    return buildRdnaProgram(body, kRdnaPixelExport | 2U << 16, p);
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// The reference against the models
// ---------------------------------------------------------------------------------------------

// gfx_ps_deriv on the whole target and on triangles in perspective (partial quads: the derivatives read the helper
// lanes, extrapolated): the 4 targets of the reference are the model's, bit for bit.
TEST(RdnaDerivTest, ReferenceDerivativesFollowTheModel) {
    std::mt19937 rng(1701);
    MipExecutors ex(false);
    ex.load(loadGraphics("gfx_ps_deriv"));
    uint64_t pixels = 0, nonzero = 0;
    for (const auto& [what, scene] : derivScenes(rng)) {
        ex.scene(scene);
        for (const auto& [c0, c1] : {std::pair{1.0F / 64.0F, 1.0F / 32.0F}, {3.1F, -0.7F}, {1e-3F, 7.25F}}) {
            ex.run(derivDraw(scene.count(), c0, c1));
            const auto model = modelDeriv(scene, c0, c1);
            for (unsigned k = 0; k < 4; ++k) {
                const auto got = ex.images(kDerivTargets[k]).first;
                EXPECT_TRUE(got == model[k]) << what << ", c0 = " << c0 << ", mrt" << k;
                for (const uint32_t v : model[k]) {
                    pixels += v != kClear;
                    nonzero += v != kClear && v != 0 && v != 0x80000000U;
                }
            }
        }
    }
    std::cout << std::format("[ rdna ] gfx_ps_deriv (3 scenes x 3 constantes x 4 cibles) : {} pixels identiques au modele ({} derivees non "
                             "nulles)\n",
                             pixels, nonzero);
    EXPECT_GT(nonzero, pixels / 2);
}

// gfx_ps_swizzle on triangles in perspective: the exchanges in exact mode read 0 (ds_swizzle_b32, DPP with
// bound_ctrl) or keep their value (DPP without bound_ctrl) when the lane read is not covered.
TEST(RdnaDerivTest, ExactModeExchangesFollowTheModel) {
    std::mt19937 rng(1702);
    MipExecutors ex(false);
    ex.load(loadGraphics("gfx_ps_swizzle"));
    SwizzleCount count;
    for (const auto& [what, scene] : derivScenes(rng, true)) {
        ex.scene(scene);
        for (const uint32_t c0 : {200U, 255U}) {
            const auto got = ex.draw(scene.count(), {kNone, kNone, kNone, kNone}, {0, 0, 0, 0}, {std::bit_cast<float>(c0), 0, 0, 0, 0, 0, 0, 0}).first;
            EXPECT_TRUE(got == modelSwizzle(scene, c0, count)) << what << ", c0 = " << c0;
        }
    }
    std::cout << std::format("[ rdna ] gfx_ps_swizzle : {} pixels identiques au modele ; {} lectures d'une voie inactive (0) et {} valeurs "
                             "gardees (DPP sans bound_ctrl)\n",
                             count.pixels, count.zero, count.kept);
    EXPECT_GT(count.zero, 0U);
    EXPECT_GT(count.kept, 0U);
}

// gfx_ps_grad with constant derivatives (c4 = c5 = 0: dsdx = c6, dtdy = c7, the others 0) on the whole target and in
// perspective: the level of detail given, for the 8 states with levels, magnified, between levels, anisotropic,
// beyond the last level, null derivatives (lambda = -inf: level 0) and NaN (level 0). Then the fine derivatives of
// s and t themselves (c4 = c5 = 1, c6 = c7 = 0): a level per lane. The reference's images are the model's.
TEST(RdnaDerivTest, GivenDerivativesChooseTheLevelLikeTheModel) {
    std::mt19937 rng(1703);
    const MipTexture tex = noiseMip(rng, 32, 24, 6);
    MipExecutors ex(false);
    ex.texture(3, tex);
    ex.load(loadGraphics("gfx_ps_grad"));
    const float nan = std::numeric_limits<float>::quiet_NaN();
    auto constant = [&](double lx, double ly) {
        return std::array<float, 8>{1, 0, 1, 0, 0, 0, static_cast<float>(std::exp2(lx) / 32.0), static_cast<float>(-std::exp2(ly) / 24.0)};
    };
    struct Set {
        const char* what;
        std::array<float, 8> c;
    };
    const std::vector<Set> sets = {
        {"agrandie (lambda -1.5)", constant(-1.5, -2.0)},
        {"lambda 0.3", constant(0.3, 0.1)},
        {"lambda 1.5 exact", constant(1.5, 0.0)},
        {"anisotrope, lambda 3.4 en y", constant(0.5, 3.4)},
        {"au-dela du dernier niveau (7.2)", constant(7.2, 6.0)},
        {"derivees nulles", {1, 0, 1, 0, 0, 0, 0, 0}},
        {"derivee NaN", {1, 0, 1, 0, 0, 0, nan, 0}},
        {"derivees fines de s et t", {3.0F, -1.0F, 2.5F, -0.75F, 1, 1, 0, 0}},
        {"derivees fines x 8", {1.0F, 0.25F, 1.0F, 0.5F, 8, 8, 0, 0}},
    };
    std::mt19937 sceneRng(1704);
    uint64_t pixels = 0;
    for (const auto& [what, scene] : derivScenes(sceneRng, true)) {
        ex.scene(scene);
        for (const Set& set : sets) {
            for (const uint32_t state : mipStates(6)) {
                const auto got = ex.draw(scene.count(), {3, kNone, kNone, kNone}, {state, 0, 0, 0}, set.c).first;
                const auto model = modelGrad(scene, tex, state, set.c);
                EXPECT_TRUE(got == model) << what << ", " << set.what << ", " << mipStateName(state);
                for (const uint32_t v : model) pixels += v != kClear;
            }
        }
    }
    std::cout << std::format("[ rdna ] gfx_ps_grad (image_sample_d, 4 scenes x {} jeux de derivees x 8 etats) : {} pixels identiques au modele\n",
                             sets.size(), pixels);
}

// The reference's images do not depend on the size of its waves (rounded to whole quads), its threads, its tiles,
// nor on the compact waves of the programs that do not see their quads (these keep whole quads).
TEST(RdnaDerivTest, ImagesDoNotDependOnWavesThreadsOrTiles) {
    std::mt19937 rng(1705);
    const MipTexture tex = noiseMip(rng, 32, 24, 6);
    const Scene s = perspectiveGrid(rng, 120);
    struct Case {
        const char* ps;
        std::array<float, 8> c;
        std::array<uint32_t, 4> tex;
    };
    const std::vector<Case> cases = {{"gfx_ps_deriv", {0.01F, -0.3F, 0, 0, 0, 0, 0, 0}, {kNone, kNone, kNone, kNone}},
                                     {"gfx_ps_swizzle", {std::bit_cast<float>(200U), 0, 0, 0, 0, 0, 0, 0}, {kNone, kNone, kNone, kNone}},
                                     {"gfx_ps_grad", {3.0F, -1.0F, 2.5F, -0.75F, 1, 1, 0, 0}, {3, kNone, kNone, kNone}}};
    unsigned images = 0;
    for (const Case& c : cases) {
        std::vector<std::vector<uint32_t>> base;
        for (const auto& [lanes, threads, tile, compact] :
             {std::tuple{32U, 1U, 64U, true}, {1U, 1U, 64U, true}, {7U, 4U, 9U, true}, {13U, 3U, 37U, false}, {32U, 8U, 8U, false}}) {
            MipExecutors ex(false);
            ex.reference.setRdnaWaveLanes(lanes);
            ex.reference.setRdnaThreads(threads);
            ex.reference.setRdnaTileSize(tile);
            ex.reference.setRdnaCompactWaves(compact);
            ex.texture(3, tex);
            ex.scene(s);
            ex.load(loadGraphics(c.ps));
            RdnaDraw d = MipExecutors::drawOf(s.count(), c.tex, {samplerState(true, kAddressRepeat, kAddressRepeat, 6, true), 0, 0, 0}, c.c);
            if (std::string(c.ps) == "gfx_ps_deriv") {
                for (unsigned k = 0; k < 4; ++k) d.targets[k] = kDerivTargets[k];
            }
            ex.run(d);
            std::vector<std::vector<uint32_t>> got;
            for (unsigned k = 0; k < 4; ++k) {
                if (d.target(k) != kNoBuffer) got.push_back(ex.images(d.target(k)).first);
            }
            if (base.empty()) {
                base = got;
                continue;
            }
            ++images;
            EXPECT_TRUE(got == base) << c.ps << " : " << lanes << " voies, " << threads << " threads, tuiles de " << tile << ", compactes " << compact;
        }
    }
    std::cout << std::format("[ rdna ] echanges dans les quads : {} rendus (voies, threads, tuiles, vagues compactes) identiques au premier\n", images);
}

// ---------------------------------------------------------------------------------------------
// Refusals
// ---------------------------------------------------------------------------------------------

// A pixel shader exchanges values only inside its quads, the whole quad going through the same instructions: DPP
// quad_perm on every row and bank, ds_swizzle_b32 in quad mode, no branch beside them. The rest is refused with its
// reason; v_readfirstlane_b32 stays allowed (a value of the first active lane, as since v0.12).
TEST(RdnaDerivTest, ExchangesThePipelineCannotPlaceAreRefused) {
    const uint32_t dppWord = 0x7E0202FAU;  // v_mov_b32_dpp v1, v0
    EXPECT_EQ(buildPixel({dppWord, 0xFF00B100U}), "") << "quad_perm:[1,0,3,2]";
    EXPECT_EQ(buildPixel({dppWord, 0xFF04B100U}), "") << "quad_perm fi:1";
    EXPECT_EQ(buildPixel({dppWord, 0xFF08B100U}), "") << "quad_perm bound_ctrl:1";
    EXPECT_EQ(buildPixel({0xD8D480B1U, 0x01000000U}), "") << "ds_swizzle_b32 QUAD_PERM";
    EXPECT_EQ(buildPixel({0x7E000500U, 0x7E0202F2U}), "") << "v_readfirstlane_b32";
    struct Refused {
        const char* what;
        std::vector<uint32_t> words;
        const char* reason;
    };
    const std::vector<Refused> refused = {
        {"DPP row_shl:1", {dppWord, 0xFF010100U}, "n'echange des valeurs qu'entre les voies d'un quad"},
        {"DPP row_xmask:1", {dppWord, 0xFF016100U}, "n'echange des valeurs qu'entre les voies d'un quad"},
        {"DPP quad_perm row_mask:0xe", {dppWord, 0xEF00B100U}, "row_mask ou bank_mask partiel"},
        {"DPP quad_perm bank_mask:0x7", {dppWord, 0xF700B100U}, "row_mask ou bank_mask partiel"},
        {"ds_swizzle_b32 SWAP,1 (masque de bits)", {0xD8D4041FU, 0x01000000U}, "n'echange des valeurs qu'entre les voies d'un quad"},
        {"ds_bpermute_b32", {0xDACC0000U, 0x01000002U}, "n'echange des valeurs qu'entre les voies d'un quad"},
        {"v_readlane_b32", {0xD7600000U, 0x00010300U, 0x7E0202F2U}, "n'echange des valeurs qu'entre les voies d'un quad"},
        {"v_permlane16_b32", {0xD7770001U, 0x00040100U}, "n'echange des valeurs qu'entre les voies d'un quad"},
        {"v_mbcnt_lo_u32_b32", {0xD7650001U, 0x000100C1U}, "n'echange des valeurs qu'entre les voies d'un quad"},
        {"quad_perm puis s_cbranch_execz", {dppWord, 0xFF00B100U, 0xBF880001U, 0x7E0202F2U}, "branchement dans un shader de pixels qui echange"},
        {"s_cbranch_execz puis ds_swizzle_b32", {0xBF880001U, 0x7E0202F2U, 0xD8D480B1U, 0x01000000U}, "branchement dans un shader de pixels qui echange"},
    };
    for (const Refused& r : refused) {
        const std::string error = buildPixel(r.words);
        EXPECT_NE(error.find(r.reason), std::string::npos) << r.what << " : " << error;
        std::cout << std::format("[ rdna ] refus {:<38} : {}\n", r.what, error);
    }
}

// Vulkan without the quad operations of subgroups in fragment shaders (PS5V_GPU_NO_QUAD: as a Vulkan 1.0 device
// would be): the draw of a pixel shader with quad exchanges is refused with its reason; the others still draw.
TEST(RdnaDerivVulkanTest, WithoutQuadOperationsTheDrawIsRefused) {
    setVariable("PS5V_GPU_NO_QUAD", "1");
    auto created = VulkanGpu::create();
    setVariable("PS5V_GPU_NO_QUAD", nullptr);
    if (!created) GTEST_SKIP() << "pas de peripherique Vulkan : " << created.error();
    std::unique_ptr<VulkanGpu> vk = std::move(created.value());
    EXPECT_FALSE(vk->quadOperations());
    const Scene s = fullScreen();
    std::vector<uint32_t> vb(s.vertices.size());
    std::memcpy(vb.data(), s.vertices.data(), vb.size() * 4);
    for (const auto& [id, w, h, words] : {std::tuple{0U, kW, kH, std::vector<uint32_t>(std::size_t{kW} * kH, kClear)},
                                         {1U, 12U, s.count(), vb}, {2U, 16U, 1U, std::vector<uint32_t>(16, 0)}}) {
        std::vector<uint8_t> bytes(words.size() * 4);
        std::memcpy(bytes.data(), words.data(), bytes.size());
        vk->createSurface(id, w, h);
        vk->upload(id, Rect{0, 0, w, h}, bytes);
    }
    vk->loadRdnaProgram(0, loadGraphics("gfx_vs_basic"));
    vk->loadRdnaProgram(1, loadGraphics("gfx_ps_swizzle"));
    vk->loadRdnaProgram(2, loadGraphics("gfx_ps_colour"));
    RdnaDraw d = MipExecutors::drawOf(s.count(), {kNone, kNone, kNone, kNone}, {0, 0, 0, 0}, {0, 0, 0, 0, 0, 0, 0, 0});
    std::string error;
    try {
        vk->drawRdnaPipeline(d);
        vk->finish();
    } catch (const std::exception& e) {
        error = e.what();
    }
    EXPECT_NE(error.find("echanges entre les voies d'un quad"), std::string::npos) << error;
    std::cout << std::format("[ rdna ] Vulkan sans operations de quad : {}\n", error);
    d.pixelProgram = 2;
    EXPECT_NO_THROW({
        vk->drawRdnaPipeline(d);
        vk->finish();
    });
}

// ---------------------------------------------------------------------------------------------
// Vulkan against the reference
// ---------------------------------------------------------------------------------------------

// The quad operations of Vulkan (llvmpipe here) against the reference: the derivatives of f (from the pixel centre,
// exact in both) and the exact-mode exchanges are expected bit for bit (the same quads, the same lanes inside, the
// same helper lanes); the derivatives of u (interpolated: Vulkan's interpolation is not the reference's, section
// 12) are measured.
TEST(RdnaDerivVulkanTest, QuadExchangesMatchTheReference) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << "pas de peripherique Vulkan : " << probe.error();
    if (!probe.value()->quadOperations()) GTEST_SKIP() << "Vulkan sans operations de quad en fragment";
    std::mt19937 rng(1706);
    MipExecutors ex(true);
    ex.load(loadGraphics("gfx_ps_deriv"));
    uint64_t exact = 0;
    for (const auto& [what, scene] : derivScenes(rng)) {
        ex.scene(scene);
        std::array<FloatGap, 2> gaps{};
        for (const auto& [c0, c1] : {std::pair{1.0F / 64.0F, 1.0F / 32.0F}, {3.1F, -0.7F}}) {
            ex.run(derivDraw(scene.count(), c0, c1));
            for (unsigned k = 0; k < 4; ++k) {
                const auto [ref, vk] = ex.images(kDerivTargets[k]);
                if (k < 2) {
                    EXPECT_TRUE(ref == vk) << what << ", mrt" << k;
                    for (const uint32_t v : ref) exact += v != kClear;
                } else if (c0 == 3.1F) {  // u does not depend on the constants: one draw measured
                    gaps[k - 2].add(ref, vk);
                }
            }
        }
        // Whole target: the same plane on both triangles, no extrapolation in perspective. Small triangles in
        // perspective: the helper lanes extrapolate u far from the triangle, where 1/w nears 0 (the gaps grow).
        std::cout << std::format("[ rdna ] Vulkan gfx_ps_deriv, {:<36} ddx(u) : {}\n", what, gaps[0].describe());
        std::cout << std::format("[ rdna ] Vulkan gfx_ps_deriv, {:<36} ddy(u) : {}\n", what, gaps[1].describe());
    }
    std::cout << std::format("[ rdna ] Vulkan gfx_ps_deriv : derivees fines de f (mrt0, mrt1) : {} pixels identiques au bit pres\n", exact);
    ex.load(loadGraphics("gfx_ps_swizzle"));
    uint64_t swizzled = 0;
    for (const auto& [what, scene] : derivScenes(rng, true)) {
        ex.scene(scene);
        const auto [ref, vk] = ex.draw(scene.count(), {kNone, kNone, kNone, kNone}, {0, 0, 0, 0}, {std::bit_cast<float>(200U), 0, 0, 0, 0, 0, 0, 0});
        EXPECT_TRUE(ref == vk) << what;
        for (const uint32_t v : ref) swizzled += v != kClear;
    }
    std::cout << std::format("[ rdna ] Vulkan gfx_ps_swizzle (mode exact) : {} pixels identiques au bit pres\n", swizzled);
}

// image_sample_d on Vulkan (ImageSampleExplicitLod with Grad) against the reference: the gaps of level and colour are
// measured (llvmpipe computes its level of detail its own way, as for the implicit one, section 15), for the given
// constant derivatives and for the fine derivatives in perspective.
TEST(RdnaDerivVulkanTest, GivenDerivativesGapIsMeasured) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << "pas de peripherique Vulkan : " << probe.error();
    if (!probe.value()->quadOperations()) GTEST_SKIP() << "Vulkan sans operations de quad en fragment";
    std::mt19937 rng(1707);
    const MipTexture tex = noiseMip(rng, 32, 24, 6);
    MipExecutors ex(true);
    ex.texture(3, tex);
    ex.load(loadGraphics("gfx_ps_grad"));
    Difference constant, fine, nearestLevel;
    for (const auto& [what, scene] : derivScenes(rng, true)) {
        ex.scene(scene);
        for (const double lambda : {-1.0, 0.25, 0.8, 1.3, 2.2, 3.6, 4.7, 8.0}) {
            for (const uint32_t state : mipStates(6)) {
                const std::array<float, 8> c = {1, 0, 1, 0, 0, 0, static_cast<float>(std::exp2(lambda) / 32.0), static_cast<float>(std::exp2(lambda - 0.5) / 24.0)};
                const auto [ref, vk] = ex.draw(scene.count(), {3, kNone, kNone, kNone}, {state, 0, 0, 0}, c);
                constant.add(ref, vk);
                if (!(state & kSamplerMipLinear)) nearestLevel.add(ref, vk);
            }
        }
        for (const uint32_t state : mipStates(6)) {
            const auto [ref, vk] = ex.draw(scene.count(), {3, kNone, kNone, kNone}, {state, 0, 0, 0}, {3.0F, -1.0F, 2.5F, -0.75F, 1, 1, 0, 0});
            fine.add(ref, vk);
        }
    }
    std::cout << std::format("[ rdna ] Vulkan gfx_ps_grad, derivees constantes (8 lambdas x 8 etats x 4 scenes) : {}\n", constant.describe());
    std::cout << std::format("[ rdna ] Vulkan gfx_ps_grad, dont niveau le plus proche                         : {}\n", nearestLevel.describe());
    std::cout << std::format("[ rdna ] Vulkan gfx_ps_grad, derivees fines en perspective (8 etats x 4 scenes) : {}\n", fine.describe());
    EXPECT_GT(constant.pixels, 0U);
    // Bounds from the measures on llvmpipe (docs/gpu-rdna.md section 16.7): away from the thresholds, the nearest level
    // is the same and only the filters differ (at most 1, as a given LOD in section 15.5); between levels, the position
    // differs a little (at most 2 measured, on 124 of 786 432 pixels). A wrong level of detail (derivatives of another
    // axis, for instance) puts colours of other levels on a large part of the image (up to 253 measured).
    EXPECT_LE(nearestLevel.max, 1U);
    EXPECT_LT(static_cast<double>(constant.aboveOne), 0.01 * static_cast<double>(constant.pixels));
    EXPECT_LT(static_cast<double>(fine.aboveOne), 0.01 * static_cast<double>(fine.pixels));
}

// ---------------------------------------------------------------------------------------------
// Throughput
// ---------------------------------------------------------------------------------------------

// Throughput of the three shaders (PS5V_SHADER_BENCH=1; skipped otherwise): the reference on a 64 x 48 target, 1
// and 4 threads, the best time per draw over at least 0.3 s; Vulkan beside it (the best of 3 draws after the first).
TEST(RdnaDerivTest, Throughput) {
    if (!std::getenv("PS5V_SHADER_BENCH")) GTEST_SKIP() << "mesure de debit : PS5V_SHADER_BENCH=1";
    using clock = std::chrono::steady_clock;
    std::mt19937 rng(1708);
    const MipTexture tex = noiseMip(rng, 32, 24, 6);
    const Scene s = perspectiveGrid(rng, 400);
    auto probe = VulkanGpu::create();
    const bool withVulkan = probe && probe.value()->quadOperations();
    struct Case {
        const char* ps;
        std::array<float, 8> c;
        std::array<uint32_t, 4> tex;
    };
    for (const Case& c : {Case{"gfx_ps_deriv", {0.01F, -0.3F, 0, 0, 0, 0, 0, 0}, {kNone, kNone, kNone, kNone}},
                          Case{"gfx_ps_swizzle", {std::bit_cast<float>(200U), 0, 0, 0, 0, 0, 0, 0}, {kNone, kNone, kNone, kNone}},
                          Case{"gfx_ps_grad", {3.0F, -1.0F, 2.5F, -0.75F, 1, 1, 0, 0}, {3, kNone, kNone, kNone}},
                          Case{"gfx_ps_mip", {3.0F, -1.0F, 2.5F, -0.75F, 0, 0, 0, 0}, {3, kNone, kNone, kNone}}}) {
        MipExecutors ex(withVulkan);
        ex.texture(3, tex);
        ex.scene(s);
        ex.load(loadGraphics(c.ps));
        RdnaDraw d = MipExecutors::drawOf(s.count(), c.tex, {samplerState(true, kAddressRepeat, kAddressRepeat, 6, true), 0, 0, 0}, c.c);
        if (std::string(c.ps) == "gfx_ps_deriv") {
            for (unsigned k = 0; k < 4; ++k) d.targets[k] = kDerivTargets[k];
        }
        // The backends take validated draws (the command processor checks the surfaces): run() creates the targets.
        ex.run(d);
        ASSERT_GT(ex.reference.rdnaFragments(), 0U) << c.ps;
        std::string line;
        for (const unsigned threads : {1U, 4U}) {
            ex.reference.setRdnaThreads(threads);
            double best = 1e9, seconds = 0;
            uint64_t fragments = 0;
            for (unsigned draws = 0; (seconds < 0.3 || draws < 3) && draws < 400; ++draws) {
                const uint64_t before = ex.reference.rdnaFragments();
                const auto t0 = clock::now();
                ex.reference.drawRdnaPipeline(d);
                const double t = std::chrono::duration<double>(clock::now() - t0).count();
                seconds += t;
                best = std::min(best, t);
                fragments = ex.reference.rdnaFragments() - before;
            }
            line += std::format(" ; {} thread(s) {:.2f} ms ({:.2f} M pixels/s)", threads, 1e3 * best, static_cast<double>(fragments) / best / 1e6);
        }
        if (ex.vulkan) {
            double vk = 1e9;
            for (int k = 0; k < 4; ++k) {
                ex.vulkan->finish();
                const auto t0 = clock::now();
                ex.vulkan->drawRdnaPipeline(d);
                ex.vulkan->finish();
                if (k > 0) vk = std::min(vk, std::chrono::duration<double>(clock::now() - t0).count());
            }
            line += std::format(" ; Vulkan {:.2f} ms", 1e3 * vk);
        }
        std::cout << std::format("[ rdna ] debit {:<15} ({} triangles en perspective, 64 x 48){}\n", c.ps, s.count() / 3, line);
    }
}
