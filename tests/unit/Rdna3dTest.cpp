// RDNA 2 graphics pipeline, 3D scenes (v0.13): triangles clipped against the near and far planes, index
// buffers, depth surface and blending with the exported alpha. The reference rendering is compared with a
// model written from the specification (docs/gpu-rdna.md, section 11); Vulkan with the reference, the depth
// difference measured in ulp and the clipped triangles counted by both.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "GpuTestSupport.h"
#include "RdnaGraphicsSupport.h"
#include "gpu/CommandProcessor.h"
#include "gpu/SoftwareGpu.h"
#include "gpu/VulkanGpu.h"

using namespace ps5v::gpu;
using namespace ps5v::gpu::test;

namespace {

constexpr uint32_t kW = 64, kH = 48;
constexpr uint32_t kBackground = 0xFF302010U;
const uint32_t kDepthFar = u(1.0F);  // clear value of the depth surface
constexpr uint32_t kNone = 0xFFFFFFFFU;

// A 3D scene: a pool of vertices (12 floats each, gfx_vs_transform) and two lists of indices into it,
// opaque triangles (alpha 1) then transparent ones.
struct Scene3d {
    Scene pool;
    std::vector<uint32_t> opaque, transparent;
};

// Perspective projection with the camera looking along +z, y down: w = z, z / w from 0 on the near plane
// z = 1 to 1 on the far plane z = 8. A ground grid from z = 0.4 to z = 10 (its triangles cross both planes,
// share their edges), free triangles close to the camera (crossing the near plane), and transparent
// triangles in the middle of the scene.
Scene3d scene3d(std::mt19937& rng, unsigned grid, unsigned extra, unsigned transparent) {
    Scene3d s;
    const float n = 1.0F, fa = 8.0F;
    const float a = fa / (fa - n), b = -fa * n / (fa - n);
    s.pool.matrix = {1.2F, 0.0F, 0.0F, 0.0F, 0.0F, 1.6F, 0.0F, 0.0F, 0.0F, 0.0F, a, b, 0.0F, 0.0F, 1.0F, 0.0F};
    auto unit = [&](unsigned steps) { return static_cast<float>(rng() % (steps + 1)) / static_cast<float>(steps); };
    auto vertex = [&](float x, float y, float z, float alpha) {
        s.pool.vertices.insert(s.pool.vertices.end(), {x, y, z, 1.0F});
        for (int c = 0; c < 3; ++c) s.pool.vertices.push_back(static_cast<float>(rng() % 256) / 255.0F);
        s.pool.vertices.insert(s.pool.vertices.end(), {alpha, unit(1024), unit(1024), 0.0F, 0.0F});
        return s.pool.count() - 1;
    };
    const uint32_t first = s.pool.count();
    for (unsigned j = 0; j < grid; ++j) {
        for (unsigned i = 0; i < grid; ++i) {
            const float x = -3.0F + 6.0F * static_cast<float>(i) / static_cast<float>(grid - 1);
            const float z = 0.4F + 9.6F * static_cast<float>(j) / static_cast<float>(grid - 1);
            vertex(x, 0.7F + 0.5F * unit(100), z, 1.0F);
        }
    }
    for (unsigned j = 0; j + 1 < grid; ++j) {
        for (unsigned i = 0; i + 1 < grid; ++i) {
            const uint32_t v00 = first + j * grid + i, v10 = v00 + 1, v01 = v00 + grid, v11 = v01 + 1;
            s.opaque.insert(s.opaque.end(), {v00, v10, v11, v00, v11, v01});
        }
    }
    auto triangle = [&](std::vector<uint32_t>& list, float alpha, float zMin, float zMax) {
        const float cx = -2.0F + 4.0F * unit(1000), cy = -1.2F + 2.0F * unit(1000), cz = zMin + (zMax - zMin) * unit(1000);
        for (int k = 0; k < 3; ++k) {
            const float x = cx + 1.6F * unit(1000) - 0.8F, y = cy + 1.2F * unit(1000) - 0.6F;
            const float z = std::max(0.2F, cz + 2.0F * unit(1000) - 1.0F);
            list.push_back(vertex(x, y, z, alpha));
        }
    };
    for (unsigned t = 0; t < extra; ++t) triangle(s.opaque, 1.0F, 0.3F, 9.5F);
    for (unsigned t = 0; t < transparent; ++t) triangle(s.transparent, 0.2F + 0.6F * unit(255), 1.5F, 7.0F);
    return s;
}

// Triangles inside the cone of the view volume (|x| <= 0.9 w, |y| <= 0.9 w, the same projection), their
// vertices within 1.5 of a depth between 0 and 10: only the near and far planes cut them, never the sides.
Scene3d frustumScene(std::mt19937& rng, unsigned triangles) {
    Scene3d s = scene3d(rng, 2, 0, 0);
    s.pool.vertices.clear();
    s.opaque.clear();
    auto unit = [&] { return static_cast<float>(rng() % 1001) / 1000.0F; };
    float centre = 0;
    for (uint32_t k = 0; k < 3 * triangles; ++k) {
        if (k % 3 == 0) centre = 10.0F * unit();
        const float z = std::max(0.2F, centre + 3.0F * unit() - 1.5F);
        const float x = (2.0F * unit() - 1.0F) * 0.9F * z / 1.2F, y = (2.0F * unit() - 1.0F) * 0.9F * z / 1.6F;
        s.pool.vertices.insert(s.pool.vertices.end(), {x, y, z, 1.0F, unit(), unit(), unit(), 1.0F, unit(), unit(), 0.0F, 0.0F});
        s.opaque.push_back(k);
    }
    return s;
}

// --------------------------------------------------------------------------------------------------
// Model of the 3D pipeline, written from docs/gpu-rdna.md (section 11); it shares with the reference only
// the rasterizer (SoftwareGpu::rasterize, tested since v0.8) and the models of the shaders' sources.
// --------------------------------------------------------------------------------------------------

struct ModelVertex {
    std::array<float, 4> p{};
    std::array<double, 3> b{};  // weights of the corners of the drawn triangle
};

double planeDistance(const ModelVertex& v, int plane) {
    return plane == 0 ? static_cast<double>(v.p[2]) : static_cast<double>(v.p[3]) - static_cast<double>(v.p[2]);
}

// Sutherland-Hodgman against z >= 0 then w - z >= 0; the point on an edge computed from its inside vertex.
std::vector<ModelVertex> modelClip(std::vector<ModelVertex> polygon, bool& clipped) {
    clipped = false;
    for (int plane = 0; plane < 2; ++plane) {
        if (std::all_of(polygon.begin(), polygon.end(), [&](const ModelVertex& v) { return planeDistance(v, plane) >= 0.0; })) continue;
        clipped = true;
        std::vector<ModelVertex> next;
        const std::size_t count = polygon.size();
        for (std::size_t k = 0; k < count; ++k) {
            const ModelVertex& cur = polygon[k];
            const ModelVertex& nxt = polygon[(k + 1) % count];
            const double dc = planeDistance(cur, plane), dn = planeDistance(nxt, plane);
            if (dc >= 0.0) next.push_back(cur);
            if ((dc >= 0.0) == (dn >= 0.0)) continue;
            const ModelVertex& in = dc >= 0.0 ? cur : nxt;
            const ModelVertex& out = dc >= 0.0 ? nxt : cur;
            const double di = planeDistance(in, plane), dout = planeDistance(out, plane);
            const double t = di / (di - dout);
            ModelVertex m;
            for (std::size_t c = 0; c < 4; ++c) {
                const double from = in.p[c], to = out.p[c];
                const double moved = t * (to - from);
                m.p[c] = static_cast<float>(from + moved);
            }
            for (std::size_t c = 0; c < 3; ++c) {
                const double moved = t * (out.b[c] - in.b[c]);
                m.b[c] = in.b[c] + moved;
            }
            next.push_back(m);
        }
        if (next.size() < 3) return {};
        polygon = std::move(next);
    }
    return polygon;
}

// Nearest integer to n / 255 from the quotient and the remainder (n / 255 is never halfway: 255 is odd).
uint32_t nearestOf255(uint32_t n) { return n / 255 + (2 * (n % 255) > 255 ? 1 : 0); }

uint32_t modelBlend(uint32_t src, uint32_t dst) {
    const uint32_t a = src >> 24;
    uint32_t r = 0;
    for (unsigned c = 0; c < 3; ++c) {
        const uint32_t s = (src >> (8 * c)) & 0xFF, d = (dst >> (8 * c)) & 0xFF;
        r |= nearestOf255(s * a + d * (255 - a)) << (8 * c);
    }
    return r | nearestOf255(255 * a + (dst >> 24) * (255 - a)) << 24;
}

bool modelCompare(uint8_t op, float fragment, float stored) {
    const bool less = fragment < stored, equal = fragment == stored, greater = fragment > stored;
    const std::array<bool, 8> result = {false, less, equal, less || equal, greater, !equal, greater || equal, true};
    return result[op & 7];
}

struct DrawState {
    bool depthTest = false, depthWrite = false, blend = false;
    uint8_t compare = 1;
};

// Options of the model. unsnappedDepth: the depth interpolated with barycentric coordinates computed from the
// float pixel positions of the vertices (before their rounding to 1/256 pixel), at the pixel centre, in double:
// not the reference's definition, used to explain the depth difference measured with Vulkan.
struct ModelOptions {
    bool unsnappedDepth = false;
    uint64_t* failedTests = nullptr;  // fragments hidden by the depth test
};

struct Frame {
    std::vector<uint32_t> colour = std::vector<uint32_t>(std::size_t{kW} * kH, kBackground);
    std::vector<uint32_t> depth = std::vector<uint32_t>(std::size_t{kW} * kH, kDepthFar);
};

// One draw of the list `ids` (vertex ids, 3 per triangle) with gfx_vs_transform and `ps`.
ClipStats modelDraw(const Scene& pool, const std::vector<uint32_t>& ids, const std::string& ps, const Texture& tex,
                    const DrawState& st, Frame& frame, const ModelOptions& options = {}) {
    ClipStats c;
    for (std::size_t t = 0; t + 2 < ids.size(); t += 3) {
        ++c.triangles;
        const std::array<RdnaExports, 3> tri = {modelVertex("gfx_vs_transform", pool, ids[t]), modelVertex("gfx_vs_transform", pool, ids[t + 1]),
                                                modelVertex("gfx_vs_transform", pool, ids[t + 2])};
        std::vector<ModelVertex> polygon(3);
        for (std::size_t k = 0; k < 3; ++k) {
            for (std::size_t q = 0; q < 4; ++q) polygon[k].p[q] = f(tri[k].pos[q]);
            polygon[k].b[k] = 1.0;
        }
        bool clipped = false;
        const std::vector<ModelVertex> poly = modelClip(polygon, clipped);
        if (poly.empty()) {
            ++c.rejected;
            continue;
        }
        if (clipped) {
            ++c.clipped;
            c.produced += poly.size() - 2;
        } else {
            ++c.inside;
        }
        for (std::size_t fan = 1; fan + 1 < poly.size(); ++fan) {
            const std::array<const ModelVertex*, 3> sub = {&poly[0], &poly[fan], &poly[fan + 1]};
            std::array<Vertex, 3> screen{};
            std::array<double, 3> zn{}, w{}, fx{}, fy{};
            bool ok = true;
            for (std::size_t k = 0; k < 3; ++k) {
                const auto& p = sub[k]->p;
                const float x = 32.0F * (p[0] / p[3]) + 32.0F, y = 24.0F * (p[1] / p[3]) + 24.0F;
                ok = ok && p[3] > 0.0F && std::fabs(x) < 2048.0F && std::fabs(y) < 2048.0F;
                screen[k] = {static_cast<int32_t>(std::nearbyint(x * 256.0F)), static_cast<int32_t>(std::nearbyint(y * 256.0F)), 0};
                zn[k] = p[2] / p[3];
                w[k] = p[3];
                fx[k] = x;
                fy[k] = y;
            }
            if (!ok) {
                ++c.dropped;
                continue;
            }
            SoftwareGpu::rasterize(screen[0], screen[1], screen[2], kW, kH, [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
                const double ar = static_cast<double>(area);
                const std::array<double, 3> l = {static_cast<double>(wa) / ar, static_cast<double>(wb) / ar, static_cast<double>(wc) / ar};
                float z = std::clamp(static_cast<float>(l[0] * zn[0] + l[1] * zn[1] + l[2] * zn[2]), 0.0F, 1.0F);
                if (options.unsnappedDepth) {
                    const double px = x + 0.5, py = y + 0.5;
                    auto edge = [&](std::size_t a, std::size_t b, double cx, double cy) {
                        return (fx[b] - fx[a]) * (cy - fy[a]) - (fy[b] - fy[a]) * (cx - fx[a]);
                    };
                    const double whole = edge(0, 1, fx[2], fy[2]);
                    const double l0 = edge(1, 2, px, py) / whole, l1 = edge(2, 0, px, py) / whole, l2 = edge(0, 1, px, py) / whole;
                    z = std::clamp(static_cast<float>(l0 * zn[0] + l1 * zn[1] + l2 * zn[2]), 0.0F, 1.0F);
                }
                const std::size_t at = std::size_t{y} * kW + x;
                if (st.depthTest && !modelCompare(st.compare, z, f(frame.depth[at]))) {
                    if (options.failedTests) ++*options.failedTests;
                    return;
                }
                const std::array<double, 3> q = {l[0] / w[0], l[1] / w[1], l[2] / w[2]};
                const double sum = q[0] + q[1] + q[2];
                auto weight = [&](const std::array<double, 3>& coef, std::size_t corner) {
                    return coef[0] * sub[0]->b[corner] + coef[1] * sub[1]->b[corner] + coef[2] * sub[2]->b[corner];
                };
                const std::array<double, 3> beta = {q[0] / sum, q[1] / sum, q[2] / sum};
                RdnaFragment fr;
                fr.i = static_cast<float>(weight(beta, 1));
                fr.j = static_cast<float>(weight(beta, 2));
                fr.li = static_cast<float>(weight(l, 1));
                fr.lj = static_cast<float>(weight(l, 2));
                fr.x = x;
                fr.y = y;
                const uint32_t colour = modelPixel(ps, tri, fr, tex);
                frame.colour[at] = st.blend ? modelBlend(colour, frame.colour[at]) : colour;
                if (st.depthTest && st.depthWrite) frame.depth[at] = u(z);
            }, 8);
        }
    }
    return c;
}

// --------------------------------------------------------------------------------------------------
// Executors: 0 = target (64 x 48), 1 = vertex pool, 2 = matrix, 3 = texture, 4 = depth (64 x 48),
// 5 = indices (16-bit opaque list at byte 6, 32-bit transparent list after it).
// --------------------------------------------------------------------------------------------------

struct Executors3d {
    SoftwareGpu reference;
    std::unique_ptr<VulkanGpu> vulkan;
    uint32_t offset16 = 6, offset32 = 0;
    explicit Executors3d(bool withVulkan) {
        if (withVulkan) vulkan = VulkanGpu::create().value();
    }
    template <typename F>
    void each(F&& fn) {
        fn(static_cast<Backend&>(reference));
        if (vulkan) fn(static_cast<Backend&>(*vulkan));
    }
    void surface(unsigned id, uint32_t w, uint32_t h, const std::vector<uint32_t>& words) {
        std::vector<uint8_t> bytes(std::size_t{w} * h * 4, 0);
        std::memcpy(bytes.data(), words.data(), std::min(bytes.size(), words.size() * 4));
        each([&](Backend& b) {
            b.createSurface(id, w, h);
            b.upload(id, Rect{0, 0, w, h}, bytes);
        });
    }
    void setup(const Scene3d& s, const Texture& tex) {
        surface(0, kW, kH, std::vector<uint32_t>(std::size_t{kW} * kH, kBackground));
        std::vector<uint32_t> vb(s.pool.vertices.size()), m(16);
        std::memcpy(vb.data(), s.pool.vertices.data(), vb.size() * 4);
        std::memcpy(m.data(), s.pool.matrix.data(), 64);
        surface(1, 12, s.pool.count(), vb);
        surface(2, 16, 1, m);
        surface(3, tex.w, tex.h, tex.texels);
        surface(4, kW, kH, std::vector<uint32_t>(std::size_t{kW} * kH, kDepthFar));
        offset32 = (offset16 + 2 * static_cast<uint32_t>(s.opaque.size()) + 3) / 4 * 4 + 4;
        std::vector<uint8_t> bytes(offset32 + 4 * s.transparent.size() + 256, 0xEE);
        for (std::size_t k = 0; k < s.opaque.size(); ++k) {
            bytes[offset16 + 2 * k] = static_cast<uint8_t>(s.opaque[k]);
            bytes[offset16 + 2 * k + 1] = static_cast<uint8_t>(s.opaque[k] >> 8);
        }
        for (std::size_t k = 0; k < s.transparent.size(); ++k) {
            for (unsigned b = 0; b < 4; ++b) bytes[offset32 + 4 * k + b] = static_cast<uint8_t>(s.transparent[k] >> (8 * b));
        }
        const uint32_t rows = static_cast<uint32_t>((bytes.size() + 255) / 256);
        std::vector<uint32_t> words(std::size_t{rows} * 64, 0);
        std::memcpy(words.data(), bytes.data(), bytes.size());
        surface(5, 64, rows, words);
    }
    void loadPrograms(const std::string& ps) {
        const RdnaProgram v = loadGraphics("gfx_vs_transform"), p = loadGraphics(ps);
        each([&](Backend& b) {
            b.loadRdnaProgram(0, v);
            b.loadRdnaProgram(1, p);
        });
    }
    static RdnaDraw draw(uint32_t count, bool indexed32, uint32_t offset, const DrawState& st) {
        RdnaDraw d;
        d.surface = 0;
        d.vertexProgram = 0;
        d.pixelProgram = 1;
        d.count = count;
        d.buffers = {1, 2, kNoBuffer, kNoBuffer};
        d.textures = {3, kNoTexture, kNoTexture, kNoTexture};
        d.indices = 5;
        d.indexOffset = offset;
        d.index32 = indexed32;
        d.depth = st.depthTest ? 4 : kNoBuffer;
        d.depthTest = st.depthTest;
        d.depthWrite = st.depthWrite;
        d.depthCompare = st.compare;
        d.blend = st.blend;
        return d;
    }
    void run(const RdnaDraw& d) {
        each([&](Backend& b) {
            b.drawRdnaPipeline(d);
            b.finish();
        });
    }
    static std::vector<uint32_t> words(const std::vector<uint8_t>& bytes) {
        std::vector<uint32_t> w(bytes.size() / 4);
        std::memcpy(w.data(), bytes.data(), w.size() * 4);
        return w;
    }
};

const DrawState kOpaque{true, true, false, 1};       // depth test <, write
const DrawState kTransparent{true, false, true, 3};  // depth test <=, no write, blending

bool sameStats(const ClipStats& a, const ClipStats& b) {
    return a.triangles == b.triangles && a.inside == b.inside && a.clipped == b.clipped && a.produced == b.produced &&
           a.rejected == b.rejected && a.dropped == b.dropped;
}
ClipStats minus(const ClipStats& a, const ClipStats& b) {
    return {a.triangles - b.triangles, a.inside - b.inside, a.clipped - b.clipped, a.produced - b.produced, a.rejected - b.rejected,
            a.dropped - b.dropped};
}
std::string describe(const ClipStats& c) {
    return std::format("{} triangles : {} entiers, {} decoupes (-> {}), {} rejetes, {} ecartes", c.triangles, c.inside, c.clipped,
                       c.produced, c.rejected, c.dropped);
}

}  // namespace

// Clipping of random triangles: what is inside is kept bit for bit, what is outside a plane disappears, the
// new vertices lie on the planes and are the weighted sums of the corners their weights say.
TEST(Rdna3dTest, ClippingKeepsThePartBetweenTheNearAndFarPlanes) {
    std::mt19937 rng(13);
    uint64_t inside = 0, rejected = 0, clipped = 0, maxVertices = 0;
    for (int round = 0; round < 20000; ++round) {
        std::array<SoftwareGpu::ClipVertex, 3> tri{};
        for (std::size_t k = 0; k < 3; ++k) {
            const float w = 0.5F + static_cast<float>(rng() % 1000) / 100.0F;
            const float z = w * (static_cast<float>(rng() % 3001) / 1000.0F - 1.0F);  // z / w in [-1, 2]
            tri[k].pos = {static_cast<float>(rng() % 2001) / 1000.0F - 1.0F, static_cast<float>(rng() % 2001) / 1000.0F - 1.0F, z, w};
            tri[k].weights[k] = 1.0;
        }
        bool isClipped = false;
        const auto poly = SoftwareGpu::clipNearFar(tri, isClipped);
        bool allIn = true, allOutNear = true, allOutFar = true;
        for (const auto& v : tri) {
            const bool near = v.pos[2] >= 0.0F, far = static_cast<double>(v.pos[3]) - static_cast<double>(v.pos[2]) >= 0.0;
            allIn = allIn && near && far;
            allOutNear = allOutNear && !near;
            allOutFar = allOutFar && !far;
        }
        if (allIn) {
            ++inside;
            EXPECT_FALSE(isClipped);
            ASSERT_EQ(poly.size(), 3U);
            for (std::size_t k = 0; k < 3; ++k) EXPECT_EQ(std::memcmp(poly[k].pos.data(), tri[k].pos.data(), 16), 0);
            continue;
        }
        EXPECT_TRUE(isClipped);
        if (allOutNear || allOutFar) {
            EXPECT_TRUE(poly.empty());
        }
        if (poly.empty()) {
            ++rejected;
            continue;
        }
        ++clipped;
        maxVertices = std::max<uint64_t>(maxVertices, poly.size());
        EXPECT_LE(poly.size(), 5U);  // a triangle cut by two planes
        for (const auto& v : poly) {
            double sum = 0, x[4] = {0, 0, 0, 0};
            for (std::size_t k = 0; k < 3; ++k) {
                EXPECT_GE(v.weights[k], -1e-12);
                sum += v.weights[k];
                for (std::size_t c = 0; c < 4; ++c) x[c] += v.weights[k] * static_cast<double>(tri[k].pos[c]);
            }
            EXPECT_NEAR(sum, 1.0, 1e-12);
            const double w = v.pos[3];
            for (std::size_t c = 0; c < 4; ++c) EXPECT_NEAR(v.pos[c], x[c], 1e-5 * (1.0 + std::fabs(x[c])));
            EXPECT_GE(v.pos[2], -1e-6 * w);  // on or inside the near plane (rounded to float)
            EXPECT_GE(w - static_cast<double>(v.pos[2]), -1e-6 * w);
        }
    }
    std::cout << std::format("[ rdna ] decoupage de 20000 triangles : {} entiers, {} decoupes (jusqu'a {} sommets), {} rejetes\n",
                             inside, clipped, maxVertices, rejected);
    EXPECT_GT(inside, 500U);
    EXPECT_GT(clipped, 1000U);
    EXPECT_GT(rejected, 1000U);
    EXPECT_EQ(maxVertices, 5U);
}

// Two triangles sharing an edge that crosses a plane, the edge given in both orders: the clipped points
// on it are the same bits (computed from the inside vertex), so no crack opens between them.
TEST(Rdna3dTest, SharedEdgesAreClippedAtTheSamePoints) {
    std::mt19937 rng(5);
    for (int round = 0; round < 2000; ++round) {
        auto random = [&](float zw) {
            const float w = 1.0F + static_cast<float>(rng() % 1000) / 200.0F;
            return std::array<float, 4>{static_cast<float>(rng() % 2001) / 1000.0F - 1.0F, static_cast<float>(rng() % 2001) / 1000.0F - 1.0F, zw * w, w};
        };
        const int plane = round % 2;
        const auto in = random(0.5F), out = random(plane == 0 ? -0.5F : 1.5F), c = random(0.4F), d = random(0.6F);
        std::array<SoftwareGpu::ClipVertex, 3> t1{}, t2{};
        t1[0].pos = in;
        t1[1].pos = out;
        t1[2].pos = c;
        t2[0].pos = out;
        t2[1].pos = in;
        t2[2].pos = d;
        for (std::size_t k = 0; k < 3; ++k) t1[k].weights[k] = t2[k].weights[k] = 1.0;
        bool clipped = false;
        const auto p1 = SoftwareGpu::clipNearFar(t1, clipped);
        const auto p2 = SoftwareGpu::clipNearFar(t2, clipped);
        // The point of the shared edge: weight 0 on the third corner.
        auto onEdge = [](const std::vector<SoftwareGpu::ClipVertex>& p, std::size_t third) {
            for (const auto& v : p) {
                if (v.weights[third] == 0.0 && v.weights[0] != 1.0 && v.weights[1] != 1.0) return v.pos;
            }
            return std::array<float, 4>{NAN, NAN, NAN, NAN};
        };
        const auto a = onEdge(p1, 2), b = onEdge(p2, 2);
        ASSERT_TRUE(std::isfinite(a[0])) << round;
        EXPECT_EQ(std::memcmp(a.data(), b.data(), 16), 0) << "manche " << round;
    }
}

// Blending on the bytes: every source, alpha and destination, against the nearest integer of the exact
// rational (S A + D (255 - A)) / 255; alpha: A + Da (255 - A) / 255.
TEST(Rdna3dTest, BlendingRoundsToTheNearestByteForEveryValue) {
    uint64_t checked = 0;
    for (uint32_t a = 0; a < 256; ++a) {
        for (uint32_t s = 0; s < 256; ++s) {
            for (uint32_t d = 0; d < 256; ++d) {
                const uint32_t src = a << 24 | s << 16 | s << 8 | s, dst = d << 24 | (255 - d) << 16 | d << 8 | d;
                if (SoftwareGpu::blendPixel(src, dst) != modelBlend(src, dst)) {
                    FAIL() << std::format("S {} A {} D {} : {:08X} au lieu de {:08X}", s, a, d, SoftwareGpu::blendPixel(src, dst), modelBlend(src, dst));
                }
                ++checked;
            }
        }
    }
    EXPECT_EQ(checked, 256U * 256U * 256U);
    // Spot values: opaque source replaces, transparent keeps, half and half.
    EXPECT_EQ(SoftwareGpu::blendPixel(0xFF112233U, 0x80445566U), 0xFF112233U);
    EXPECT_EQ(SoftwareGpu::blendPixel(0x00112233U, 0x80445566U), 0x80445566U);
    EXPECT_EQ(SoftwareGpu::blendPixel(0x80FF00FFU, 0x0000FF00U), 0x80807F80U);
}

// The eight comparisons, numbered like VkCompareOp.
TEST(Rdna3dTest, DepthComparisonsFollowTheVulkanNumbering) {
    const std::array<std::array<bool, 3>, 8> expected = {{{false, false, false},  // never
                                                          {true, false, false},   // less
                                                          {false, true, false},   // equal
                                                          {true, true, false},    // less or equal
                                                          {false, false, true},   // greater
                                                          {true, false, true},    // not equal
                                                          {false, true, true},    // greater or equal
                                                          {true, true, true}}};   // always
    for (uint8_t op = 0; op < 8; ++op) {
        EXPECT_EQ(SoftwareGpu::depthPasses(op, 0.25F, 0.5F), expected[op][0]) << int{op};
        EXPECT_EQ(SoftwareGpu::depthPasses(op, 0.5F, 0.5F), expected[op][1]) << int{op};
        EXPECT_EQ(SoftwareGpu::depthPasses(op, 0.75F, 0.5F), expected[op][2]) << int{op};
    }
}

// The reference renders the 3D scenes like the model: colours and depth bit for bit, the same clipping
// counts; for every depth comparison, in waves of 32 and of 1 lane.
TEST(Rdna3dTest, ReferenceScenesMatchTheModel) {
    std::mt19937 rng(303);
    Executors3d ex(false);
    ClipStats total;
    uint64_t blended = 0, hidden = 0;
    for (int round = 0; round < 4; ++round) {
        const Scene3d s = scene3d(rng, 7, 24, 10);
        const Texture tex = randomTexture(rng);
        for (unsigned lanes : {32U, 1U}) {
            ex.reference.setRdnaWaveLanes(lanes);
            ex.setup(s, tex);
            ex.loadPrograms("gfx_ps_colour");
            Frame model;
            const ClipStats before = ex.reference.clipStats();
            const ClipStats a = modelDraw(s.pool, s.opaque, "gfx_ps_colour", tex, kOpaque, model, {false, lanes == 32 ? &hidden : nullptr});
            ex.run(Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, ex.offset16, kOpaque));
            const Frame opaque = model;
            const ClipStats b = modelDraw(s.pool, s.transparent, "gfx_ps_colour", tex, kTransparent, model);
            ex.run(Executors3d::draw(static_cast<uint32_t>(s.transparent.size()), true, ex.offset32, kTransparent));
            EXPECT_EQ(Executors3d::words(ex.reference.image(0)), model.colour) << "manche " << round << ", vagues de " << lanes;
            EXPECT_EQ(Executors3d::words(ex.reference.image(4)), model.depth) << "manche " << round << ", vagues de " << lanes;
            const ClipStats got = minus(ex.reference.clipStats(), before);
            ClipStats want = a;
            want.triangles += b.triangles, want.inside += b.inside, want.clipped += b.clipped, want.produced += b.produced;
            want.rejected += b.rejected, want.dropped += b.dropped;
            EXPECT_TRUE(sameStats(got, want)) << describe(got) << " / modele : " << describe(want);
            if (lanes == 32) {
                total.triangles += want.triangles, total.inside += want.inside, total.clipped += want.clipped;
                total.produced += want.produced, total.rejected += want.rejected, total.dropped += want.dropped;
                for (std::size_t k = 0; k < model.colour.size(); ++k) blended += model.colour[k] != opaque.colour[k] ? 1U : 0U;
            }
        }
        ex.reference.setRdnaWaveLanes(32);
        // Every comparison on the opaque list, starting from a depth surface at 0.5.
        for (uint8_t op = 0; op < 8; ++op) {
            ex.setup(s, tex);
            ex.surface(4, kW, kH, std::vector<uint32_t>(std::size_t{kW} * kH, u(0.5F)));
            Frame model;
            std::fill(model.depth.begin(), model.depth.end(), u(0.5F));
            DrawState st = kOpaque;
            st.compare = op;
            modelDraw(s.pool, s.opaque, "gfx_ps_colour", tex, st, model);
            ex.run(Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, ex.offset16, st));
            EXPECT_EQ(Executors3d::words(ex.reference.image(0)), model.colour) << "comparaison " << int{op};
            EXPECT_EQ(Executors3d::words(ex.reference.image(4)), model.depth) << "comparaison " << int{op};
        }
    }
    std::cout << std::format("[ rdna ] scenes 3D (reference = modele) : {} ; {} fragments caches par le test de profondeur, {} pixels "
                             "modifies par le melange\n",
                             describe(total), hidden, blended);
    // The scenes exercise what they are meant to: clipping at both planes, rejection, blending, hiding.
    EXPECT_GT(total.clipped, 20U);
    EXPECT_GT(total.produced, total.clipped);  // some polygons became two triangles or more
    EXPECT_GT(total.rejected, 5U);
    EXPECT_GT(total.inside, 50U);
    EXPECT_GT(blended, 500U);
    EXPECT_GT(hidden, 100U);
}

// An indexed draw gives the image of the same triangles listed vertex by vertex (the vertex shader runs
// on the ids read from the index buffer); 16- and 32-bit indices, offsets.
TEST(Rdna3dTest, IndexedDrawsEqualTheExpandedLists) {
    std::mt19937 rng(91);
    const Scene3d s = scene3d(rng, 6, 12, 6);
    const Texture tex = randomTexture(rng);
    Executors3d ex(false);
    ex.setup(s, tex);
    ex.loadPrograms("gfx_ps_colour");
    ex.run(Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, ex.offset16, kOpaque));
    ex.run(Executors3d::draw(static_cast<uint32_t>(s.transparent.size()), true, ex.offset32, kTransparent));
    const auto indexed = Executors3d::words(ex.reference.image(0));
    // The same triangles with their vertices copied in list order.
    Scene3d flat = s;
    flat.pool.vertices.clear();
    for (uint32_t id : s.opaque) flat.pool.vertices.insert(flat.pool.vertices.end(), &s.pool.vertices[12 * std::size_t{id}], &s.pool.vertices[12 * std::size_t{id} + 12]);
    for (uint32_t id : s.transparent) flat.pool.vertices.insert(flat.pool.vertices.end(), &s.pool.vertices[12 * std::size_t{id}], &s.pool.vertices[12 * std::size_t{id} + 12]);
    Executors3d plain(false);
    plain.setup(flat, tex);
    plain.loadPrograms("gfx_ps_colour");
    RdnaDraw d = Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, 0, kOpaque);
    d.indices = kNoBuffer;
    plain.run(d);
    // The transparent triangles follow the opaque ones in the copied pool: draw them through 32-bit indices.
    std::vector<uint32_t> ids(s.transparent.size());
    for (std::size_t k = 0; k < ids.size(); ++k) ids[k] = static_cast<uint32_t>(s.opaque.size() + k);
    std::vector<uint32_t> words(64 * 4, 0);
    std::memcpy(words.data() + 3, ids.data(), ids.size() * 4);
    plain.surface(5, 64, 4, words);
    plain.run(Executors3d::draw(static_cast<uint32_t>(ids.size()), true, 12, kTransparent));
    EXPECT_EQ(Executors3d::words(plain.reference.image(0)), indexed);
    EXPECT_EQ(Executors3d::words(plain.reference.image(4)), Executors3d::words(ex.reference.image(4)));
}

// DRAW_RDNA_3D through the processor: what it refuses, with the reason; a valid draw counted.
TEST(Rdna3dCommandsTest, RefusalsAreExplicitAndDrawsAreCounted) {
    uint32_t vsFlags = 0, psFlags = 0;
    loadGraphics("gfx_vs_basic", &vsFlags);
    loadGraphics("gfx_ps_colour", &psFlags);
    const std::vector<uint32_t> vs = readWords("gfx_vs_basic"), ps = readWords("gfx_ps_colour");
    auto base = [&] {
        Builder b;
        b.create(0, 16, 16).create(1, 16, 16).create(2, 8, 8).create(3, 4, 1);
        b.raw({header(op::LoadRdnaVs, static_cast<uint32_t>(2 + vs.size())), 0, vsFlags & ~0xFFU});
        b.w.insert(b.w.end(), vs.begin(), vs.end());
        b.raw({header(op::LoadRdnaPs, static_cast<uint32_t>(2 + ps.size())), 1, psFlags & ~0xFFU});
        b.w.insert(b.w.end(), ps.begin(), ps.end());
        return b;
    };
    auto draw3d = [&](uint32_t depth, uint32_t count, uint32_t indices, uint32_t offset, uint32_t state, uint32_t buffer0 = kNone) {
        Builder b = base();
        b.raw({header(op::DrawRdna3d, 24), 0, depth, 0, 1, count, indices, offset, state, buffer0, kNone, kNone, kNone, kNone, kNone, kNone,
               kNone, 0, 0, 0, 0, 0, 0, 0, 0});
        return b;
    };
    const uint32_t test = kDraw3dDepthTest, write = kDraw3dDepthWrite, less = 1U << kDraw3dCompareShift;
    struct Case {
        const char* what;
        Builder b;
        const char* message;
    };
    std::vector<Case> cases;
    Builder shortPacket = base();
    shortPacket.raw({header(op::DrawRdna3d, 23), 0, kNone, 0, 1, 3, kNone, 0, 0, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, 0, 0, 0, 0, 0,
                     0, 0});
    cases.push_back({"paquet court", shortPacket, "24 mots attendus, 23 recus"});
    cases.push_back({"etat inconnu", draw3d(kNone, 3, kNone, 0, 1U << 9), "etat 0x200 inconnu"});
    cases.push_back({"profondeur inexistante", draw3d(7, 3, kNone, 0, test | less), "profondeur : surface 7 inexistante"});
    cases.push_back({"profondeur = cible", draw3d(0, 3, kNone, 0, test | less), "couleur et profondeur a la fois"});
    cases.push_back({"profondeur d'une autre taille", draw3d(2, 3, kNone, 0, test | less), "profondeur 8x8 pour une cible 16x16"});
    cases.push_back({"profondeur sans test", draw3d(1, 3, kNone, 0, write), "surface de profondeur sans test"});
    cases.push_back({"test sans surface", draw3d(kNone, 3, kNone, 0, test | less), "sans surface de profondeur"});
    cases.push_back({"ecriture sans surface", draw3d(kNone, 3, kNone, 0, write), "sans surface de profondeur"});
    cases.push_back({"indices inexistants", draw3d(kNone, 3, 9, 0, 0), "indices : surface 9 inexistante"});
    cases.push_back({"indices = cible", draw3d(kNone, 3, 0, 0, 0), "serait lue (indices) et dessinee"});
    cases.push_back({"indices = profondeur", draw3d(1, 3, 1, 0, test | less), "serait lue (indices) et dessinee"});
    cases.push_back({"decalage non aligne", draw3d(kNone, 3, 3, 2, kDraw3dIndex32), "non aligne sur 4 octets"});
    cases.push_back({"indices au-dela de la surface", draw3d(kNone, 6, 3, 6, 0), "a partir de l'octet 6 : au-dela des 16 octets de la surface 3"});
    cases.push_back({"format sans indices", draw3d(kNone, 3, kNone, 0, kDraw3dIndex32), "sans tampon d'indices"});
    cases.push_back({"decalage sans indices", draw3d(kNone, 3, kNone, 4, 0), "sans tampon d'indices"});
    cases.push_back({"tampon = profondeur", draw3d(1, 3, kNone, 0, test | less, 1), "serait lue (tampon 0) et dessinee"});
    cases.push_back({"sommets", draw3d(kNone, 4, kNone, 0, 0), "multiple de 3"});
    for (Case& c : cases) {
        auto p = CommandProcessor::create(Mode::Reference).value();
        FakeGuest guest;
        EXPECT_EQ(submit(*p, guest, c.b), kErrInvalid) << c.what;
        const GpuReport r = p->report();
        ASSERT_EQ(r.errors.size(), 1U) << c.what;
        EXPECT_NE(r.errors[0].find(c.message), std::string::npos) << c.what << " : " << r.errors[0];
    }
    // Valid: six 16-bit indices from byte 2 of surface 3 (bytes 2 to 13 of its 16), depth tested and written,
    // blending; then a draw without indices nor depth.
    auto p = CommandProcessor::create(Mode::Reference).value();
    FakeGuest guest;
    Builder ok = draw3d(1, 6, 3, 2, test | write | less | kDraw3dBlend);
    ok.raw({header(op::DrawRdna3d, 24), 0, kNone, 0, 1, 3, kNone, 0, 0, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, 0, 0, 0, 0, 0, 0, 0, 0});
    EXPECT_EQ(submit(*p, guest, ok), 0);
    const GpuReport r = p->report();
    EXPECT_TRUE(r.errors.empty());
    EXPECT_EQ(r.rdnaDraws, 2U);
    EXPECT_EQ(r.rdnaDraws3d, 2U);
    EXPECT_EQ(r.rdnaIndexedDraws, 1U);
    EXPECT_EQ(r.clipReference.triangles, 3U);
}

// Vulkan against the reference on the 3D scenes: colours compared pixel by pixel, the depth surface in ulp
// of float32 (against the reference, and against the model with the depth computed from the unsnapped
// positions), the clipped triangles counted by the reference and by the Vulkan pipeline statistics.
TEST(Rdna3dVulkanTest, ScenesAreComparedAndTheDepthIsMeasured) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    const bool llvmpipe = probe.value()->deviceName().find("llvmpipe") != std::string::npos;
    std::mt19937 rng(4242);
    Executors3d ex(true);
    const char* env = std::getenv("PS5V_RDNA_SCENES");
    const int rounds = env ? std::max(1, std::atoi(env)) : 4;
    uint64_t pixels = 0, colourDiff = 0, colourOver1 = 0, depthPixels = 0, depthCoverage = 0;
    unsigned maxChannel = 0;
    struct Gap {
        uint64_t differing = 0, sum = 0, max = 0;
        void add(uint32_t a, uint32_t b) {
            const uint64_t d = floatUlpDistance(a, b);
            differing += d ? 1U : 0U;
            sum += d;
            max = std::max(max, d);
        }
    } gapReference, gapUnsnapped;
    uint64_t vkIn0 = 0, vkOut0 = 0;
    (void)ex.vulkan->clippingStatistics(vkIn0, vkOut0);
    const ClipStats refBefore = ex.reference.clipStats();
    for (int round = 0; round < rounds; ++round) {
        const Scene3d s = scene3d(rng, 7, 24, 10);
        const Texture tex = randomTexture(rng);
        ex.setup(s, tex);
        ex.loadPrograms("gfx_ps_colour");
        ex.run(Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, ex.offset16, kOpaque));
        ex.run(Executors3d::draw(static_cast<uint32_t>(s.transparent.size()), true, ex.offset32, kTransparent));
        Frame unsnapped;
        modelDraw(s.pool, s.opaque, "gfx_ps_colour", tex, kOpaque, unsnapped, {true, nullptr});
        const auto refColour = Executors3d::words(ex.reference.image(0)), vkColour = Executors3d::words(ex.vulkan->image(0));
        const auto refDepth = Executors3d::words(ex.reference.image(4)), vkDepth = Executors3d::words(ex.vulkan->image(4));
        ASSERT_EQ(refColour.size(), vkColour.size());
        for (std::size_t k = 0; k < refColour.size(); ++k) {
            pixels += refColour[k] != kBackground ? 1U : 0U;
            if (refColour[k] != vkColour[k]) {
                ++colourDiff;
                unsigned m = 0;
                for (unsigned c = 0; c < 4; ++c) {
                    const int a = static_cast<int>((refColour[k] >> (8 * c)) & 0xFF), b = static_cast<int>((vkColour[k] >> (8 * c)) & 0xFF);
                    m = std::max(m, static_cast<unsigned>(std::abs(a - b)));
                }
                maxChannel = std::max(maxChannel, m);
                colourOver1 += m > 1 ? 1U : 0U;
            }
            const bool writtenRef = refDepth[k] != kDepthFar, writtenVk = vkDepth[k] != kDepthFar;
            depthPixels += writtenRef ? 1U : 0U;
            if (writtenRef != writtenVk) {
                ++depthCoverage;
            } else if (writtenRef && unsnapped.depth[k] != kDepthFar) {
                gapReference.add(refDepth[k], vkDepth[k]);
                gapUnsnapped.add(unsnapped.depth[k], vkDepth[k]);
            }
        }
    }
    const ClipStats ref = minus(ex.reference.clipStats(), refBefore);
    uint64_t vkIn = 0, vkOut = 0;
    const bool statistics = ex.vulkan->clippingStatistics(vkIn, vkOut);
    vkIn -= vkIn0;
    vkOut -= vkOut0;
    auto mean = [](const Gap& g, uint64_t n) { return n ? static_cast<double>(g.sum) / static_cast<double>(n) : 0.0; };
    const uint64_t compared = depthPixels - depthCoverage;
    std::cout << std::format("[ rdna ] scenes 3D Vulkan ({} scenes) : {} pixels dessines ; couleur : {} pixels differents ({} de plus de 1), "
                             "ecart max {}\n",
                             rounds, pixels, colourDiff, colourOver1, maxChannel);
    std::cout << std::format("[ rdna ] profondeur : {} pixels ecrits, {} ecrits d'un seul cote ; ecart avec la reference : {} pixels differents, "
                             "{:.1f} ulp en moyenne, {} au plus ; avec la profondeur des positions non arrondies : {} differents, {:.2f} ulp "
                             "en moyenne, {} au plus\n",
                             depthPixels, depthCoverage, gapReference.differing, mean(gapReference, compared), gapReference.max,
                             gapUnsnapped.differing, mean(gapUnsnapped, compared), gapUnsnapped.max);
    std::cout << std::format("[ rdna ] decoupage : reference {} ; Vulkan : {}\n", describe(ref),
                             statistics ? std::format("{} primitives a l'etage de decoupage, {} en sortie (la reference : {})", vkIn, vkOut,
                                                      ref.inside + ref.produced)
                                        : std::string("statistiques indisponibles"));
    EXPECT_GT(pixels, 4000U);
    EXPECT_GT(ref.clipped, 0U);
    // Bounds measured on llvmpipe (other drivers: measured and printed only). llvmpipe interpolates the depth
    // from the unsnapped positions: a few ulp from that model, hundreds from the reference's. A wrong depth
    // path (comparison, copies to and from the D32 image, viewport) moves whole triangles.
    if (llvmpipe) {
        EXPECT_LE(maxChannel, 3U);
        EXPECT_LE(colourOver1, pixels / 500);
        EXPECT_LE(depthCoverage, depthPixels / 500);
        EXPECT_LE(mean(gapUnsnapped, compared), 4.0);
        EXPECT_LE(gapUnsnapped.max, 64U);
        EXPECT_LE(gapReference.max, 1U << 16);
        if (statistics) {
            EXPECT_EQ(vkIn, ref.triangles);  // every triangle reaches the clipping stage
        }
    }
}

// Triangles inside the view cone (only the near and far planes cut them), drawn one by one: the number
// of triangles leaving the Vulkan clipping stage (pipeline statistics) against the reference's (whole
// triangles + triangles of the clipped polygons). Outside the cone, Vulkan also clips against the side
// planes, which the reference does not (the rasterizer bounds the pixels): the counts are then not comparable.
TEST(Rdna3dVulkanTest, ClippedTrianglesAreCountedTriangleByTriangle) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    const bool llvmpipe = probe.value()->deviceName().find("llvmpipe") != std::string::npos;
    std::mt19937 rng(808);
    Executors3d ex(true);
    uint64_t probeIn = 0, probeOut = 0;
    if (!ex.vulkan->clippingStatistics(probeIn, probeOut)) GTEST_SKIP() << "statistiques du pipeline indisponibles";
    uint64_t same = 0, different = 0;
    ClipStats total;
    for (int round = 0; round < 2; ++round) {
        const Scene3d s = frustumScene(rng, 100);
        const Texture tex = randomTexture(rng);
        ex.setup(s, tex);
        ex.loadPrograms("gfx_ps_colour");
        for (uint32_t t = 0; t < s.opaque.size() / 3; ++t) {
            const ClipStats before = ex.reference.clipStats();
            uint64_t in0 = 0, out0 = 0, in1 = 0, out1 = 0;
            (void)ex.vulkan->clippingStatistics(in0, out0);
            ex.run(Executors3d::draw(3, false, ex.offset16 + 6 * t, DrawState{}));
            (void)ex.vulkan->clippingStatistics(in1, out1);
            const ClipStats c = minus(ex.reference.clipStats(), before);
            const bool equal = in1 - in0 == 1 && out1 - out0 == c.inside + c.produced;
            (equal ? same : different) += 1;
            if (!equal && different <= 5) {
                std::cout << std::format("[ rdna ] triangle {} : reference {} ; Vulkan {} -> {}\n", t, describe(c), in1 - in0, out1 - out0);
            }
            total.triangles += c.triangles, total.inside += c.inside, total.clipped += c.clipped, total.produced += c.produced;
            total.rejected += c.rejected, total.dropped += c.dropped;
        }
    }
    std::cout << std::format("[ rdna ] decoupage triangle par triangle (cone de vue) : {} ; meme nombre en sortie de Vulkan : {} sur {}\n",
                             describe(total), same, same + different);
    EXPECT_GT(total.clipped, 30U);
    EXPECT_GT(total.rejected, 10U);
    if (llvmpipe) {
        EXPECT_EQ(different, 0U);
    }
}
