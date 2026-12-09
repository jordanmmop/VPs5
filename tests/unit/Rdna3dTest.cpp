// RDNA 2 graphics pipeline, 3D scenes (v0.13 to v0.15): triangles rejected or clipped against the view volume,
// the guard band and the near and far planes, face culling, index buffers, depth surface and blending with the
// exported alpha. The reference rendering is compared with a model written from the specification
// (docs/gpu-rdna.md, sections 11 and 12); Vulkan with the reference, the depth difference measured in ulp and the
// primitives leaving the clipping counted by both. v0.15 (section 13): the tiled reference renderer on 1 to 8
// threads against the one-thread definition, its errors, and its throughput.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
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

// Closed cubes (8 vertices, 12 triangles each), rotated, wound counter-clockwise on the screen when seen from
// outside (front faces with the default front face): faces (v1 - v0) x (v2 - v0) along the outward normal. Some
// cross the near plane, some reach beyond the guard band (large and close), some lie outside the view.
Scene3d cubeScene(std::mt19937& rng, unsigned cubes) {
    Scene3d s = scene3d(rng, 2, 0, 0);
    s.pool.vertices.clear();
    s.opaque.clear();
    auto unit = [&] { return static_cast<double>(rng() % 1001) / 1000.0; };
    static constexpr std::array<std::array<uint32_t, 4>, 6> kFaces = {
        {{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}}};  // -x +x -y +y -z +z
    for (unsigned c = 0; c < cubes; ++c) {
        const double h = c % 5 == 0 ? 1.5 + 2.0 * unit() : 0.3 + 0.9 * unit();
        const std::array<double, 3> centre = {-5.0 + 10.0 * unit(), -3.5 + 7.0 * unit(), c % 5 == 0 ? 0.5 + 2.0 * unit() : 0.8 + 9.0 * unit()};
        const double a = 6.283185307179586 * unit(), b = 6.283185307179586 * unit();
        const uint32_t base = s.pool.count();
        for (uint32_t i = 0; i < 8; ++i) {
            const double x = (i & 1) ? h : -h, y = (i & 2) ? h : -h, z = (i & 4) ? h : -h;
            const double x1 = std::cos(a) * x + std::sin(a) * z, z1 = -std::sin(a) * x + std::cos(a) * z;
            const double y2 = std::cos(b) * y - std::sin(b) * z1, z2 = std::sin(b) * y + std::cos(b) * z1;
            s.pool.vertices.insert(s.pool.vertices.end(), {static_cast<float>(centre[0] + x1), static_cast<float>(centre[1] + y2),
                                                           static_cast<float>(centre[2] + z2), 1.0F});
            for (int k = 0; k < 3; ++k) s.pool.vertices.push_back(static_cast<float>(rng() % 256) / 255.0F);
            s.pool.vertices.insert(s.pool.vertices.end(), {1.0F, static_cast<float>(unit()), static_cast<float>(unit()), 0.0F, 0.0F});
        }
        for (const auto& q : kFaces) {
            s.opaque.insert(s.opaque.end(), {base + q[0], base + q[1], base + q[2], base + q[0], base + q[2], base + q[3]});
        }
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

// Distance to a plane: 0 z, 1 w - z, 2..5 the guard band (2w - x, x + 2w, 2w - y, y + 2w); `view`: the planes of
// the view volume (x and y against w), used for the rejection and for the clipping without guard band.
double planeDistance(const ModelVertex& v, int plane, bool view = false) {
    const double x = v.p[0], y = v.p[1], z = v.p[2], w = v.p[3], g = view ? w : 2.0 * w;
    const std::array<double, 6> d = {z, w - z, g - x, x + g, g - y, y + g};
    return d[static_cast<std::size_t>(plane)];
}

// Rejected when the three vertices are outside one plane of the view volume; otherwise Sutherland-Hodgman
// against z >= 0, w - z >= 0 and the four planes of the guard band (without `guardBand`: of the view volume), in
// that order; the point on an edge computed from its inside vertex. The guard band is used without depth surface
// and with one colour target (docs/gpu-rdna.md section 12).
std::vector<ModelVertex> modelClip(std::vector<ModelVertex> polygon, bool& clipped, bool guardBand = true) {
    clipped = false;
    for (int plane = 0; plane < 6; ++plane) {
        if (std::all_of(polygon.begin(), polygon.end(), [&](const ModelVertex& v) { return planeDistance(v, plane, true) < 0.0; })) return {};
    }
    for (int plane = 0; plane < 6; ++plane) {
        if (std::all_of(polygon.begin(), polygon.end(), [&](const ModelVertex& v) { return planeDistance(v, plane, !guardBand) >= 0.0; })) continue;
        clipped = true;
        std::vector<ModelVertex> next;
        const std::size_t count = polygon.size();
        for (std::size_t k = 0; k < count; ++k) {
            const ModelVertex& cur = polygon[k];
            const ModelVertex& nxt = polygon[(k + 1) % count];
            const double dc = planeDistance(cur, plane, !guardBand), dn = planeDistance(nxt, plane, !guardBand);
            if (dc >= 0.0) next.push_back(cur);
            if ((dc >= 0.0) == (dn >= 0.0)) continue;
            const ModelVertex& in = dc >= 0.0 ? cur : nxt;
            const ModelVertex& out = dc >= 0.0 ? nxt : cur;
            const double di = planeDistance(in, plane, !guardBand), dout = planeDistance(out, plane, !guardBand);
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

// Facing (docs/gpu-rdna.md section 12): det = ex fy - ey fx in float, e = v0 - v2, f = v1 - v2 in pixels (y down);
// counter-clockwise when det < 0; zero area: back.
bool modelFront(const std::array<double, 3>& fx, const std::array<double, 3>& fy, bool clockwise) {
    const float ex = static_cast<float>(fx[0]) - static_cast<float>(fx[2]), ey = static_cast<float>(fy[0]) - static_cast<float>(fy[2]);
    const float gx = static_cast<float>(fx[1]) - static_cast<float>(fx[2]), gy = static_cast<float>(fy[1]) - static_cast<float>(fy[2]);
    const float first = ex * gy, second = ey * gx;
    const float det = first - second;
    return clockwise ? det > 0.0F : det < 0.0F;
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
    bool cullFront = false, cullBack = false, clockwise = false;  // v0.14
    uint32_t targets = 1;                                         // v0.14: bound colour targets (bit k: target k)
};

// Options of the model. unsnappedDepth: the depth interpolated with barycentric coordinates computed from the
// float pixel positions of the vertices (before their rounding to 1/256 pixel), at the pixel centre, in double:
// not the reference's definition, used to explain the depth difference measured with Vulkan.
struct ModelOptions {
    bool unsnappedDepth = false;
    uint64_t* failedTests = nullptr;  // fragments hidden by the depth test
    uint64_t* nanDepths = nullptr;    // depths exported as NaN (mrtz), turned into 0
    uint64_t* clampedDepths = nullptr;  // depths exported outside [0, 1], clamped
};

struct Frame {
    std::vector<uint32_t> colour = std::vector<uint32_t>(std::size_t{kW} * kH, kBackground);  // target 0
    std::vector<uint32_t> depth = std::vector<uint32_t>(std::size_t{kW} * kH, kDepthFar);
    std::array<std::vector<uint32_t>, kRdnaMaxTargets - 1> more = [] {  // targets 1 to 7 (v0.14)
        std::array<std::vector<uint32_t>, kRdnaMaxTargets - 1> m;
        for (auto& v : m) v.assign(std::size_t{kW} * kH, kBackground);
        return m;
    }();
    std::vector<uint32_t>& target(unsigned k) { return k == 0 ? colour : more[k - 1]; }
};

// One draw of the list `ids` (vertex ids, 3 per triangle) with gfx_vs_transform and `ps`, into the targets of
// st.targets: each gets the shader's export to it (0 if none), blended if asked; the depth test before the shader,
// or after it with the depth the shader exports (mrtz: NaN -> 0, clamped to [0, 1]).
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
        // Guard band: no depth surface (bound iff the test is on) and one target.
        const std::vector<ModelVertex> poly = modelClip(polygon, clipped, !st.depthTest && std::popcount(st.targets) == 1);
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
                ok = ok && p[3] > 0.0F && std::fabs(x) < 8192.0F && std::fabs(y) < 8192.0F;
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
            if ((st.cullFront || st.cullBack) && (modelFront(fx, fy, st.clockwise) ? st.cullFront : st.cullBack)) {
                ++c.culled;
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
                const bool late = modelExportsDepth(ps);
                if (st.depthTest && !late && !modelCompare(st.compare, z, f(frame.depth[at]))) {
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
                const PixelExports e = modelPixelExports(ps, tri, fr, tex);
                if (e.depth) {
                    if (options.nanDepths && std::isnan(e.z)) ++*options.nanDepths;
                    if (options.clampedDepths && (e.z < 0.0F || e.z > 1.0F)) ++*options.clampedDepths;
                    z = std::isnan(e.z) ? 0.0F : std::clamp(e.z, 0.0F, 1.0F);
                }
                if (st.depthTest && late && !modelCompare(st.compare, z, f(frame.depth[at]))) {
                    if (options.failedTests) ++*options.failedTests;
                    return;
                }
                for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
                    if (!((st.targets >> k) & 1)) continue;
                    const uint32_t colour = (e.mask >> k) & 1 ? e.colour[k] : 0U;
                    std::vector<uint32_t>& target = frame.target(k);
                    target[at] = st.blend ? modelBlend(colour, target[at]) : colour;
                }
                if (st.depthTest && st.depthWrite) frame.depth[at] = u(z);
            }, 8);
        }
    }
    return c;
}

// --------------------------------------------------------------------------------------------------
// Executors: 0 = target (64 x 48), 1 = vertex pool, 2 = matrix, 3 = texture, 4 = depth (64 x 48),
// 5 = indices (16-bit opaque list at byte 6, 32-bit transparent list after it), 6 to 12 = targets 1 to 7.
// --------------------------------------------------------------------------------------------------

struct Executors3d {
    SoftwareGpu reference;
    std::unique_ptr<VulkanGpu> vulkan;
    uint32_t offset16 = 6, offset32 = 0;
    uint32_t width = kW, height = kH;  // targets and depth (other sizes: the throughput measure)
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
        surface(0, width, height, std::vector<uint32_t>(std::size_t{width} * height, kBackground));
        std::vector<uint32_t> vb(s.pool.vertices.size()), m(16);
        std::memcpy(vb.data(), s.pool.vertices.data(), vb.size() * 4);
        std::memcpy(m.data(), s.pool.matrix.data(), 64);
        surface(1, 12, s.pool.count(), vb);
        surface(2, 16, 1, m);
        surface(3, tex.w, tex.h, tex.texels);
        surface(4, width, height, std::vector<uint32_t>(std::size_t{width} * height, kDepthFar));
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
    // Surface of colour target k: 0, then 6 to 12 (v0.14).
    static uint32_t targetId(unsigned k) { return k == 0 ? 0 : 5 + k; }
    void setupTargets() {
        for (unsigned k = 1; k < kRdnaMaxTargets; ++k) {
            surface(targetId(k), width, height, std::vector<uint32_t>(std::size_t{width} * height, kBackground));
        }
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
        d.cullFront = st.cullFront;
        d.cullBack = st.cullBack;
        d.frontClockwise = st.clockwise;
        if (st.targets != 1) {  // DRAW_RDNA_MRT: the targets of the mask, `surface` the first one
            bool first = true;
            for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
                if (!((st.targets >> k) & 1)) continue;
                d.targets[k] = targetId(k);
                if (first) d.surface = targetId(k);
                first = false;
            }
        }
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
           a.rejected == b.rejected && a.dropped == b.dropped && a.culled == b.culled;
}
ClipStats minus(const ClipStats& a, const ClipStats& b) {
    return {a.triangles - b.triangles, a.inside - b.inside, a.clipped - b.clipped, a.produced - b.produced, a.rejected - b.rejected,
            a.dropped - b.dropped, a.culled - b.culled};
}
void add(ClipStats& a, const ClipStats& b) {
    a.triangles += b.triangles, a.inside += b.inside, a.clipped += b.clipped, a.produced += b.produced;
    a.rejected += b.rejected, a.dropped += b.dropped, a.culled += b.culled;
}
std::string describe(const ClipStats& c) {
    return std::format("{} triangles : {} entiers, {} decoupes (-> {}), {} rejetes, {} ecartes, {} elimines (faces)", c.triangles,
                       c.inside, c.clipped, c.produced, c.rejected, c.dropped, c.culled);
}

}  // namespace

// Clipping of random triangles spread around the view volume (x / w and y / w in [-1.25, 1.25] or [-2.5, 2.5],
// z / w in [-0.25, 1.25]), with the guard band and without it (planes of the view volume): a triangle outside
// one plane of the view volume is rejected; one inside the clipping planes is kept bit for bit; otherwise the
// polygon's vertices lie inside the clipping planes (rounded to float) and are the weighted sums of the corners
// their weights say.
TEST(Rdna3dTest, ClippingKeepsThePartInsideTheGuardBand) {
    std::mt19937 rng(13);
    struct Counts {
        uint64_t inside = 0, rejected = 0, clipped = 0, emptied = 0, maxVertices = 0;
    };
    std::array<Counts, 2> counts{};  // 0 guard band, 1 planes of the view volume
    auto value = [&](float range) { return range * (static_cast<float>(rng() % 2001) / 1000.0F - 1.0F); };
    auto dist = [](const std::array<float, 4>& v, int plane, bool view) {
        const double x = v[0], y = v[1], z = v[2], w = v[3], g = view ? w : 2.0 * w;
        const std::array<double, 6> d = {z, w - z, g - x, x + g, g - y, y + g};
        return d[static_cast<std::size_t>(plane)];
    };
    for (int round = 0; round < 20000; ++round) {
        const float range = round % 2 == 0 ? 1.25F : 2.5F;
        std::array<SoftwareGpu::ClipVertex, 3> tri{};
        for (std::size_t k = 0; k < 3; ++k) {
            const float w = 0.5F + static_cast<float>(rng() % 1000) / 100.0F;
            tri[k].pos = {w * value(range), w * value(range), w * (0.5F + value(0.75F)), w};
            tri[k].weights[k] = 1.0;
        }
        for (const bool view : {false, true}) {
            Counts& n = counts[view ? 1 : 0];
            SoftwareGpu::Clip outcome = SoftwareGpu::Clip::Inside;
            const auto poly = SoftwareGpu::clipTriangle(tri, outcome, !view);
            bool outsideOne = false, allIn = true;
            for (int plane = 0; plane < 6; ++plane) {
                bool allOut = true;
                for (const auto& v : tri) {
                    allOut = allOut && dist(v.pos, plane, true) < 0.0;
                    allIn = allIn && dist(v.pos, plane, view) >= 0.0;
                }
                outsideOne = outsideOne || allOut;
            }
            if (outsideOne) {
                ++n.rejected;
                EXPECT_EQ(outcome, SoftwareGpu::Clip::Rejected);
                EXPECT_TRUE(poly.empty());
                continue;
            }
            if (allIn) {
                ++n.inside;
                EXPECT_EQ(outcome, SoftwareGpu::Clip::Inside);
                ASSERT_EQ(poly.size(), 3U);
                for (std::size_t k = 0; k < 3; ++k) EXPECT_EQ(std::memcmp(poly[k].pos.data(), tri[k].pos.data(), 16), 0);
                continue;
            }
            if (poly.empty()) {  // crossing several planes, nothing of it inside the clipping planes
                ++n.emptied;
                EXPECT_EQ(outcome, SoftwareGpu::Clip::Rejected);
                continue;
            }
            EXPECT_EQ(outcome, SoftwareGpu::Clip::Clipped);
            ++n.clipped;
            n.maxVertices = std::max<uint64_t>(n.maxVertices, poly.size());
            EXPECT_LE(poly.size(), 9U);  // a triangle cut by six planes at most
            for (const auto& v : poly) {
                double sum = 0, x[4] = {0, 0, 0, 0};
                for (std::size_t k = 0; k < 3; ++k) {
                    EXPECT_GE(v.weights[k], -1e-12);
                    sum += v.weights[k];
                    for (std::size_t c = 0; c < 4; ++c) x[c] += v.weights[k] * static_cast<double>(tri[k].pos[c]);
                }
                EXPECT_NEAR(sum, 1.0, 1e-12);
                for (std::size_t c = 0; c < 4; ++c) EXPECT_NEAR(v.pos[c], x[c], 1e-5 * (1.0 + std::fabs(x[c])));
                const double scale = 1e-5 * (std::fabs(static_cast<double>(v.pos[0])) + std::fabs(static_cast<double>(v.pos[1])) +
                                             static_cast<double>(v.pos[3]));
                for (int plane = 0; plane < 6; ++plane) EXPECT_GE(dist(v.pos, plane, view), -scale) << "plan " << plane;
            }
        }
    }
    for (const bool view : {false, true}) {
        const Counts& n = counts[view ? 1 : 0];
        std::cout << std::format("[ rdna ] decoupage de 20000 triangles ({}) : {} entiers, {} decoupes (jusqu'a {} sommets), {} rejetes, "
                                 "{} sans reste\n",
                                 view ? "plans de la vue" : "bande de garde", n.inside, n.clipped, n.maxVertices, n.rejected, n.emptied);
        EXPECT_GT(n.inside, 300U);
        EXPECT_GT(n.clipped, 1000U);
        EXPECT_GT(n.rejected, 1000U);
        EXPECT_GE(n.maxVertices, 6U);
    }
    EXPECT_GT(counts[0].inside, counts[1].inside);  // the guard band keeps whole more triangles
}

// Two triangles sharing an edge that crosses a plane (near, far, a side of the guard band), the edge given in
// both orders: the clipped points on it are the same bits (computed from the inside vertex), so no crack opens.
TEST(Rdna3dTest, SharedEdgesAreClippedAtTheSamePoints) {
    std::mt19937 rng(5);
    for (int round = 0; round < 4000; ++round) {
        auto random = [&](float zw) {
            const float w = 1.0F + static_cast<float>(rng() % 1000) / 200.0F;
            return std::array<float, 4>{static_cast<float>(rng() % 2001) / 1000.0F - 1.0F, static_cast<float>(rng() % 2001) / 1000.0F - 1.0F, zw * w, w};
        };
        const int plane = round % 4;
        const auto in = random(0.5F), c = random(0.4F), d = random(0.6F);
        auto out = random(plane == 0 ? -0.5F : plane == 1 ? 1.5F : 0.5F);
        if (plane == 2) out[0] = 3.0F * out[3];   // beyond x = 2w
        if (plane == 3) out[1] = -3.0F * out[3];  // beyond y = -2w
        std::array<SoftwareGpu::ClipVertex, 3> t1{}, t2{};
        t1[0].pos = in;
        t1[1].pos = out;
        t1[2].pos = c;
        t2[0].pos = out;
        t2[1].pos = in;
        t2[2].pos = d;
        for (std::size_t k = 0; k < 3; ++k) t1[k].weights[k] = t2[k].weights[k] = 1.0;
        SoftwareGpu::Clip outcome = SoftwareGpu::Clip::Inside;
        const auto p1 = SoftwareGpu::clipTriangle(t1, outcome);
        const auto p2 = SoftwareGpu::clipTriangle(t2, outcome);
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

// Facing: the sign of the area in framebuffer coordinates (y down), as Vulkan; front = counter-clockwise by
// default, clockwise with frontClockwise; zero area: back either way (measured on llvmpipe); the same for
// every rotation of the vertices, and the sign of Vulkan's area formula (in double) whenever it is not tiny.
TEST(Rdna3dTest, FacingFollowsTheAreaInFramebufferCoordinates) {
    using Tri = std::array<std::array<float, 2>, 3>;
    const Tri cw = {{{32, 24}, {48, 24}, {32, 36}}}, ccw = {{{32, 24}, {32, 36}, {48, 24}}}, flat = {{{32, 24}, {40, 30}, {48, 36}}};
    EXPECT_FALSE(SoftwareGpu::frontFacing(cw, false));
    EXPECT_TRUE(SoftwareGpu::frontFacing(cw, true));
    EXPECT_TRUE(SoftwareGpu::frontFacing(ccw, false));
    EXPECT_FALSE(SoftwareGpu::frontFacing(ccw, true));
    EXPECT_FALSE(SoftwareGpu::frontFacing(flat, false));
    EXPECT_FALSE(SoftwareGpu::frontFacing(flat, true));
    std::mt19937 rng(17);
    uint64_t checked = 0;
    for (int round = 0; round < 100000; ++round) {
        Tri t{};
        for (auto& v : t) v = {static_cast<float>(rng() % 200001) / 100.0F - 1000.0F, static_cast<float>(rng() % 200001) / 100.0F - 1000.0F};
        double sum = 0;  // Vulkan: a = -1/2 sum (x_i y_i+1 - x_i+1 y_i), counter-clockwise when a > 0
        for (std::size_t i = 0; i < 3; ++i) {
            const auto& p = t[i];
            const auto& q = t[(i + 1) % 3];
            sum += static_cast<double>(p[0]) * static_cast<double>(q[1]) - static_cast<double>(q[0]) * static_cast<double>(p[1]);
        }
        const double area = -0.5 * sum;
        const bool front = SoftwareGpu::frontFacing(t, false);
        if (std::fabs(area) > 1.0) {
            EXPECT_EQ(front, SoftwareGpu::frontFacing({t[1], t[2], t[0]}, false));
            EXPECT_EQ(front, !SoftwareGpu::frontFacing({t[0], t[2], t[1]}, false));
            EXPECT_EQ(front, area > 0.0) << area;
            ++checked;
        }
    }
    EXPECT_GT(checked, 99000U);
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

// v0.17: the rounding without the C library (x + 2^23 in float) against std::nearbyint (rounding to nearest, ties
// to even): every float of [0.25, 256) (the products v x 255 of the conversion), one in 4099 below, one in 65537
// from 256 to 2^23, and the ties k + 0.5.
TEST(Rdna3dTest, NearestEvenEqualsNearbyintOverTheConvertedRange) {
    ASSERT_EQ(std::fegetround(), FE_TONEAREST);
    uint64_t checked = 0;
    auto check = [&](uint32_t bits) {
        const float x = std::bit_cast<float>(bits);
        const uint32_t want = static_cast<uint32_t>(std::nearbyint(x));
        if (SoftwareGpu::nearestEven(x) != want) {
            ADD_FAILURE() << std::format("{:a} (0x{:08X}) : {} au lieu de {}", x, bits, SoftwareGpu::nearestEven(x), want);
            return false;
        }
        ++checked;
        return true;
    };
    for (uint32_t b = std::bit_cast<uint32_t>(0.25F); b < std::bit_cast<uint32_t>(256.0F); ++b) {
        if (!check(b)) return;
    }
    for (uint32_t b = 0; b < std::bit_cast<uint32_t>(0.25F); b += 4099) check(b);
    for (uint32_t b = std::bit_cast<uint32_t>(256.0F); b <= std::bit_cast<uint32_t>(8388608.0F); b += 65537) check(b);
    for (uint32_t k = 0; k < 4096; ++k) check(std::bit_cast<uint32_t>(static_cast<float>(k) + 0.5F));
    check(std::bit_cast<uint32_t>(8388608.0F));
    EXPECT_GT(checked, 83000000U);
    EXPECT_EQ(SoftwareGpu::nearestEven(0.5F), 0U);
    EXPECT_EQ(SoftwareGpu::nearestEven(1.5F), 2U);
    EXPECT_EQ(SoftwareGpu::nearestEven(2.5F), 2U);
    EXPECT_EQ(SoftwareGpu::nearestEven(254.5F), 254U);
    EXPECT_EQ(SoftwareGpu::nearestEven(253.5F), 254U);
}

// The conversion of the exported colours (OUTF, v0.12) without branches: per channel, NaN (quiet, signalling, of
// either sign), negatives, -0 and the denormals give 0, 1 and above (+infinity included) 255, the rest
// nearbyint(v x 255); compared with that definition over one float in 61 of [0, 1] and the special values, each
// channel in its byte.
TEST(Rdna3dTest, ColourPackingFollowsTheDefinitionForEveryKindOfValue) {
    auto model = [](uint32_t bits) -> uint32_t {
        const float v = std::bit_cast<float>(bits);
        if (std::isnan(v) || v <= 0.0F) return 0;
        if (v >= 1.0F) return 255;
        return static_cast<uint32_t>(std::nearbyint(v * 255.0F));
    };
    std::vector<uint32_t> values = {0x7FC00000U, 0xFFC00000U, 0x7F800001U, 0xFF800001U, 0x7FFFFFFFU, 0x80000000U, 0x00000000U,
                                    0x00000001U, 0x007FFFFFU, 0x80000001U, 0xBF800000U, 0x3F800000U, 0x3F800001U, 0x7F800000U,
                                    0xFF800000U, 0x7F7FFFFFU, 0xC0000000U, std::bit_cast<uint32_t>(0.5F / 255.0F),
                                    std::bit_cast<uint32_t>(1.5F / 255.0F), std::bit_cast<uint32_t>(254.5F / 255.0F)};
    for (uint32_t k = 0; k < 256; ++k) {  // k / 255 and its neighbours, the ties (k + 0.5) / 255 and theirs
        for (const float x : {static_cast<float>(k) / 255.0F, (static_cast<float>(k) + 0.5F) / 255.0F}) {
            const uint32_t b = std::bit_cast<uint32_t>(x);
            values.insert(values.end(), {b - 1, b, b + 1});
        }
    }
    for (uint32_t b = 0; b <= std::bit_cast<uint32_t>(1.0F); b += 61) values.push_back(b);
    uint64_t checked = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const std::array<uint32_t, 4> ch = {values[i], values[(i + 7) % values.size()], values[(i + 131) % values.size()],
                                            values[(i + 4099) % values.size()]};
        const uint32_t want = model(ch[0]) | model(ch[1]) << 8 | model(ch[2]) << 16 | model(ch[3]) << 24;
        const uint32_t got = SoftwareGpu::packUnorm8(ch);
        if (got != want) {
            FAIL() << std::format("0x{:08X} 0x{:08X} 0x{:08X} 0x{:08X} : 0x{:08X} au lieu de 0x{:08X}", ch[0], ch[1], ch[2], ch[3], got, want);
        }
        ++checked;
    }
    EXPECT_GT(checked, 17000000U);
    EXPECT_EQ(SoftwareGpu::packUnorm8({0x7FC00000U, 0x80000000U, 0x3F800000U, 0x7F800000U}), 0xFFFF0000U);
    EXPECT_EQ(SoftwareGpu::packUnorm8({std::bit_cast<uint32_t>(0.5F), std::bit_cast<uint32_t>(-0.5F), std::bit_cast<uint32_t>(2.0F), 0}),
              0x00FF0080U);  // 127.5 -> 128 (tie, even)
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

// Closed cubes in the four cull modes and both front faces (v0.14): the reference renders them like the model,
// colours and depth bit for bit, with the same counts (culled sub-triangles included).
TEST(Rdna3dTest, ReferenceCubesMatchTheModelInEveryCullMode) {
    std::mt19937 rng(515);
    Executors3d ex(false);
    ClipStats total;
    uint64_t culledBack = 0, culledFront = 0;
    for (int round = 0; round < 3; ++round) {
        const Scene3d s = cubeScene(rng, 16);
        const Texture tex = randomTexture(rng);
        for (unsigned mode = 0; mode < 8; ++mode) {
            DrawState st = kOpaque;
            st.cullFront = (mode & 1) != 0;
            st.cullBack = (mode & 2) != 0;
            st.clockwise = (mode & 4) != 0;
            ex.setup(s, tex);
            ex.loadPrograms("gfx_ps_colour");
            Frame model;
            const ClipStats before = ex.reference.clipStats();
            const ClipStats want = modelDraw(s.pool, s.opaque, "gfx_ps_colour", tex, st, model);
            ex.run(Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, ex.offset16, st));
            const ClipStats got = minus(ex.reference.clipStats(), before);
            EXPECT_EQ(Executors3d::words(ex.reference.image(0)), model.colour) << "manche " << round << ", mode " << mode;
            EXPECT_EQ(Executors3d::words(ex.reference.image(4)), model.depth) << "manche " << round << ", mode " << mode;
            EXPECT_TRUE(sameStats(got, want)) << describe(got) << " / modele : " << describe(want);
            const uint64_t out = want.inside + want.produced;
            if (st.cullFront && st.cullBack) {
                EXPECT_EQ(want.culled, out);
            }
            if (!st.cullFront && !st.cullBack) {
                EXPECT_EQ(want.culled, 0U);
            }
            if (mode == 2) culledBack += want.culled;
            if (mode == 1) culledFront += want.culled;
            if (mode == 2) add(total, want);
        }
    }
    std::cout << std::format("[ rdna ] cubes fermes, faces arriere eliminees : {} ; faces avant eliminees : {}\n", describe(total), culledFront);
    // Back faces of closed cubes: about half of what leaves the clipping; front and back together: all of it.
    const uint64_t out = total.inside + total.produced;
    EXPECT_GT(total.clipped, 10U);
    EXPECT_GT(total.rejected, 10U);
    EXPECT_GT(culledBack, out / 3);
    EXPECT_LT(culledBack, 2 * out / 3);
    EXPECT_EQ(culledBack + culledFront, out);  // every sub-triangle is a front or a back face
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
    cases.push_back({"etat inconnu", draw3d(kNone, 3, kNone, 0, 1U << 12), "etat 0x1000 inconnu"});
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

// llvmpipe's count of the primitives leaving its clipping stage for one draw of at most 1365 triangles (measured
// on llvmpipe, docs/gpu-rdna.md section 12): what leaves the clipping (inside + produced) without culling; nothing
// when both faces are culled; with one face culled, the culled sub-triangles are left out of the count when a
// vertex of the draw is outside the view volume (the draw goes through llvmpipe's clipping pipeline, which also
// culls), and counted otherwise (culled after the count, by the rasterizer). Vulkan defines the count before the
// culling: the reference keeps both numbers.
uint64_t llvmpipePrimitives(const ClipStats& c, bool outside, const DrawState& st) {
    if (st.cullFront && st.cullBack) return 0;
    const uint64_t out = c.inside + c.produced;
    if (!st.cullFront && !st.cullBack) return out;
    return outside ? out - c.culled : out;
}
// A vertex of the list outside the view volume (strict comparisons, measured: a vertex on a plane is inside).
bool anyOutside(const Scene& pool, const std::vector<uint32_t>& ids) {
    for (uint32_t id : ids) {
        const RdnaExports v = modelVertex("gfx_vs_transform", pool, id);
        const float x = f(v.pos[0]), y = f(v.pos[1]), z = f(v.pos[2]), w = f(v.pos[3]);
        if (x > w || x < -w || y > w || y < -w || z < 0.0F || z > w) return true;
    }
    return false;
}

// Random triangles everywhere around the view volume: kind 0 flat (w = 1, z / w in [-0.5, 1.5]), kinds 1 and 2
// in perspective (w = z of either sign, kind 1 with the near and far planes of scene3d); vertices up to 3.6 w
// (kind 0: 6) from the centre, a third of the triangles small and inside the view volume.
Scene3d everywhereScene(std::mt19937& rng, unsigned kind, unsigned triangles) {
    Scene3d s = scene3d(rng, 2, 0, 0);
    s.pool.vertices.clear();
    s.opaque.clear();
    if (kind == 0) s.pool.matrix = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    if (kind == 2) s.pool.matrix = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0};
    std::uniform_real_distribution<float> big(-6.0F, 6.0F), zz(-0.5F, 1.5F), depth(-3.0F, 12.0F), small(-0.25F, 0.25F);
    auto unit = [&] { return static_cast<float>(rng() % 1001) / 1000.0F; };
    for (uint32_t k = 0; k < 3 * triangles; ++k) {
        const bool inside = (k / 3) % 3 == 0;
        float x = 0, y = 0, z = 0;
        if (inside) {  // small, inside the view volume whatever the kind
            const float zc = kind == 0 ? 0.5F : 4.0F;
            z = zc + small(rng) * (kind == 0 ? 1.0F : 4.0F);
            const float scale = kind == 0 ? 1.0F : std::fabs(z) * 0.5F;
            x = (0.4F + small(rng)) * scale;
            y = (-0.3F + small(rng)) * scale;
        } else if (kind == 0) {
            x = big(rng), y = big(rng), z = zz(rng);
        } else {
            z = depth(rng);
            x = big(rng) * std::fabs(z) * 0.6F, y = big(rng) * std::fabs(z) * 0.6F;
        }
        s.pool.vertices.insert(s.pool.vertices.end(), {x, y, z, 1.0F, unit(), unit(), unit(), 1.0F, unit(), unit(), 0.0F, 0.0F});
        s.opaque.push_back(k);
    }
    return s;
}

// Primitives leaving the clipping, Vulkan (pipeline statistics) against the reference, everywhere (beyond the
// guard band, outside the view, behind the camera) and in every cull mode: random triangles drawn one by one,
// then in batches of 10; and batches whose vertices are all inside the view volume, with and without one
// triangle outside. Without culling the reference's count is Vulkan's; with culling, llvmpipe's rule above.
TEST(Rdna3dVulkanTest, PrimitiveCountsEqualVulkanEverywhere) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    const bool llvmpipe = probe.value()->deviceName().find("llvmpipe") != std::string::npos;
    std::mt19937 rng(808);
    Executors3d ex(true);
    uint64_t probeIn = 0, probeOut = 0;
    if (!ex.vulkan->clippingStatistics(probeIn, probeOut)) GTEST_SKIP() << "statistiques du pipeline indisponibles";
    uint64_t draws = 0, same = 0, sameUnculled = 0, drawsUnculled = 0, shown = 0;
    ClipStats total;
    auto measure = [&](const Scene3d& s, uint32_t first, uint32_t triangles, const DrawState& st, const char* what) {
        const ClipStats before = ex.reference.clipStats();
        uint64_t in0 = 0, out0 = 0, in1 = 0, out1 = 0;
        (void)ex.vulkan->clippingStatistics(in0, out0);
        ex.run(Executors3d::draw(3 * triangles, false, ex.offset16 + 6 * first, st));
        (void)ex.vulkan->clippingStatistics(in1, out1);
        const ClipStats c = minus(ex.reference.clipStats(), before);
        const std::vector<uint32_t> ids(s.opaque.begin() + 3 * first, s.opaque.begin() + 3 * (first + triangles));
        const uint64_t want = llvmpipePrimitives(c, anyOutside(s.pool, ids), st);
        const bool equal = in1 - in0 == triangles && out1 - out0 == want;
        ++draws;
        same += equal ? 1U : 0U;
        if (!st.cullFront && !st.cullBack) {
            ++drawsUnculled;
            sameUnculled += equal ? 1U : 0U;
        }
        if (!equal && ++shown <= 8) {
            std::cout << std::format("[ rdna ] {} {} (faces {}{}{}) : reference {} ; attendu {} ; Vulkan {} -> {}\n", what, first,
                                     st.cullFront ? "avant " : "", st.cullBack ? "arriere " : "", st.clockwise ? "horaire" : "",
                                     describe(c), want, in1 - in0, out1 - out0);
        }
        add(total, c);
    };
    for (unsigned kind = 0; kind < 3; ++kind) {
        const Scene3d s = everywhereScene(rng, kind, 150);
        ex.setup(s, randomTexture(rng));
        ex.loadPrograms("gfx_ps_colour");
        for (uint32_t t = 0; t < 150; ++t) {
            measure(s, t, 1, DrawState{}, "triangle");
            DrawState st;
            st.cullFront = (t % 3) != 1;
            st.cullBack = (t % 3) != 0;
            st.clockwise = (t / 3) % 2 == 1;
            measure(s, t, 1, st, "triangle");
        }
        for (uint32_t b = 0; b < 15; ++b) {
            DrawState st;
            st.cullFront = (b & 1) != 0;
            st.cullBack = (b & 2) != 0;
            st.clockwise = (b & 4) != 0;
            measure(s, 10 * b, 10, st, "lot");
        }
    }
    // Batches inside the view volume (kind 0, every third triangle of everywhereScene is inside): culled after the
    // count; the same batch with a triangle outside: culled before it.
    {
        Scene3d s = everywhereScene(rng, 0, 120);
        std::vector<uint32_t> inside;
        for (uint32_t t = 0; t < 120; t += 3) inside.insert(inside.end(), {3 * t, 3 * t + 1, 3 * t + 2});
        inside.insert(inside.end(), {3 * 1, 3 * 1 + 1, 3 * 1 + 2});  // triangle 1: outside
        s.opaque = inside;
        ex.setup(s, randomTexture(rng));
        ex.loadPrograms("gfx_ps_colour");
        const uint32_t n = static_cast<uint32_t>(inside.size() / 3);
        for (unsigned mode = 0; mode < 8; ++mode) {
            DrawState st;
            st.cullFront = (mode & 1) != 0;
            st.cullBack = (mode & 2) != 0;
            st.clockwise = (mode & 4) != 0;
            EXPECT_FALSE(anyOutside(s.pool, std::vector<uint32_t>(inside.begin(), inside.end() - 3)));
            EXPECT_TRUE(anyOutside(s.pool, inside));
            measure(s, 0, n - 1, st, "lot interieur");
            measure(s, 0, n, st, "lot interieur + exterieur");
        }
    }
    std::cout << std::format("[ rdna ] primitives en sortie du decoupage, partout : {} ; Vulkan = reference sans elimination : {} sur {} "
                             "dessins ; avec elimination (regle de llvmpipe) : {} sur {}\n",
                             describe(total), sameUnculled, drawsUnculled, same - sameUnculled, draws - drawsUnculled);
    EXPECT_GT(total.clipped, 200U);
    EXPECT_GT(total.rejected, 200U);
    EXPECT_GT(total.culled, 100U);
    if (llvmpipe) {
        EXPECT_EQ(same, draws);
    }
}

// Closed cubes with face culling: Vulkan's colours and depth against the reference's (bounds measured on
// llvmpipe, as for the scenes of v0.13), and the primitives counted by both. The cubes intersect: on the line
// where two faces cross, the depths differ by less than the gap between the reference's depth (snapped
// positions) and llvmpipe's (unsnapped), so the depth test may keep another face; every pixel differing by more
// than 1 must be explained so: the model with the depth of the unsnapped positions gives Vulkan's colour there.
TEST(Rdna3dVulkanTest, CulledCubesAreCompared) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    const bool llvmpipe = probe.value()->deviceName().find("llvmpipe") != std::string::npos;
    std::mt19937 rng(9191);
    Executors3d ex(true);
    uint64_t pixels = 0, colourDiff = 0, colourOver1 = 0, depthCoverage = 0, countsEqual = 0, draws = 0, explained = 0;
    unsigned maxChannel = 0, maxUnexplained = 0;
    auto channelGap = [](uint32_t a, uint32_t b) {
        unsigned m = 0;
        for (unsigned ch = 0; ch < 4; ++ch) {
            const int x = static_cast<int>((a >> (8 * ch)) & 0xFF), y = static_cast<int>((b >> (8 * ch)) & 0xFF);
            m = std::max(m, static_cast<unsigned>(std::abs(x - y)));
        }
        return m;
    };
    for (int round = 0; round < 3; ++round) {
        const Scene3d s = cubeScene(rng, 16);
        const Texture tex = randomTexture(rng);
        for (unsigned mode : {2U, 5U, 3U, 0U}) {  // back faces; front faces with the clockwise front; both; none
            DrawState st = kOpaque;
            st.cullFront = (mode & 1) != 0;
            st.cullBack = (mode & 2) != 0;
            st.clockwise = (mode & 4) != 0;
            ex.setup(s, tex);
            ex.loadPrograms("gfx_ps_colour");
            const ClipStats before = ex.reference.clipStats();
            uint64_t in0 = 0, out0 = 0, in1 = 0, out1 = 0;
            const bool statistics = ex.vulkan->clippingStatistics(in0, out0);
            ex.run(Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, ex.offset16, st));
            (void)ex.vulkan->clippingStatistics(in1, out1);
            const ClipStats c = minus(ex.reference.clipStats(), before);
            if (statistics) {
                ++draws;
                countsEqual += out1 - out0 == llvmpipePrimitives(c, anyOutside(s.pool, s.opaque), st) ? 1U : 0U;
            }
            Frame unsnapped;
            modelDraw(s.pool, s.opaque, "gfx_ps_colour", tex, st, unsnapped, {true, nullptr});
            const auto refColour = Executors3d::words(ex.reference.image(0)), vkColour = Executors3d::words(ex.vulkan->image(0));
            const auto refDepth = Executors3d::words(ex.reference.image(4)), vkDepth = Executors3d::words(ex.vulkan->image(4));
            for (std::size_t k = 0; k < refColour.size(); ++k) {
                pixels += refColour[k] != kBackground ? 1U : 0U;
                if ((refDepth[k] != kDepthFar) != (vkDepth[k] != kDepthFar)) ++depthCoverage;
                if (refColour[k] == vkColour[k]) continue;
                ++colourDiff;
                const unsigned m = channelGap(refColour[k], vkColour[k]);
                maxChannel = std::max(maxChannel, m);
                if (m <= 1) continue;
                ++colourOver1;
                if (channelGap(unsnapped.colour[k], vkColour[k]) <= 1) {
                    ++explained;
                } else {
                    maxUnexplained = std::max(maxUnexplained, m);
                }
            }
            if (mode == 3) {
                EXPECT_EQ(Executors3d::words(ex.reference.image(0)), std::vector<uint32_t>(std::size_t{kW} * kH, kBackground));
            }
        }
    }
    std::cout << std::format("[ rdna ] cubes avec elimination des faces (Vulkan) : {} pixels dessines ; couleur : {} pixels differents ({} de "
                             "plus de 1, dont {} expliques par la profondeur des positions non arrondies), ecart max {} ({} hors de ces "
                             "pixels) ; profondeur ecrite d'un seul cote : {} ; comptes egaux : {} sur {} dessins\n",
                             pixels, colourDiff, colourOver1, explained, maxChannel, maxUnexplained, depthCoverage, countsEqual, draws);
    EXPECT_GT(pixels, 3000U);
    if (llvmpipe) {
        EXPECT_EQ(explained, colourOver1);
        EXPECT_LE(colourOver1, pixels / 200);
        EXPECT_LE(depthCoverage, pixels / 200);
        EXPECT_EQ(countsEqual, draws);
    }
}

// --------------------------------------------------------------------------------------------------
// v0.14: several colour targets (mrt0 to mrt7) and the depth written by the pixel shader (mrtz).
// --------------------------------------------------------------------------------------------------

namespace {

struct MrtCase {
    const char* what;
    const char* ps;
    uint32_t opaqueTargets, transparentTargets;
    bool depth;
};
// gfx_ps_mrt8: 8 targets, or targets 1, 2, 5 and 7 (holes, target 0 unbound) without depth surface;
// gfx_ps_gbuffer: mrt0 to mrt2 and mrtz (the depth test after the shader; NaN and values outside [0, 1] among the
// depths it exports), then mrt2 unbound (its export ignored);
// mrtz with one target.
const MrtCase kMrtCases[] = {{"8 cibles", "gfx_ps_mrt8", 0xFF, 0xFF, true},
                             {"cibles 1, 2, 5, 7 sans profondeur", "gfx_ps_mrt8", 0xA6, 0xA6, false},
                             {"G-buffer et mrtz", "gfx_ps_gbuffer", 0x07, 0x03, true},
                             {"mrtz, une cible", "gfx_ps_gbuffer", 0x01, 0x01, true}};

std::pair<DrawState, DrawState> mrtStates(const MrtCase& c) {
    DrawState opaque = c.depth ? kOpaque : DrawState{}, transparent = c.depth ? kTransparent : DrawState{false, false, true, 1};
    opaque.targets = c.opaqueTargets;
    transparent.targets = c.transparentTargets;
    return {opaque, transparent};
}

}  // namespace

// The reference against the model: every target (bound or not: an unbound target stays untouched), the depth
// and the clipping counts identical, for the cases above and for culled cubes drawn into 8 targets.
TEST(Rdna3dTest, MultipleTargetsAndShaderDepthMatchTheModel) {
    std::mt19937 rng(1414);
    Executors3d ex(false);
    uint64_t compared = 0, written = 0, nanDepths = 0, clampedDepths = 0;
    ModelOptions options;
    options.nanDepths = &nanDepths;
    options.clampedDepths = &clampedDepths;
    auto check = [&](const Frame& model, const char* what) {
        for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
            const auto got = Executors3d::words(ex.reference.image(Executors3d::targetId(k)));
            Frame& m = const_cast<Frame&>(model);
            EXPECT_EQ(got, m.target(k)) << what << " : cible " << k;
            for (uint32_t v : got) written += v != kBackground ? 1U : 0U;
            compared += got.size();
        }
        EXPECT_EQ(Executors3d::words(ex.reference.image(4)), model.depth) << what << " : profondeur";
    };
    for (int round = 0; round < 2; ++round) {
        const Scene3d s = scene3d(rng, 7, 24, 10);
        const Texture tex = randomTexture(rng);
        for (const MrtCase& c : kMrtCases) {
            ex.setup(s, tex);
            ex.setupTargets();
            ex.loadPrograms(c.ps);
            const auto [opaque, transparent] = mrtStates(c);
            Frame model;
            const ClipStats before = ex.reference.clipStats();
            ex.run(Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, ex.offset16, opaque));
            ex.run(Executors3d::draw(static_cast<uint32_t>(s.transparent.size()), true, ex.offset32, transparent));
            ClipStats want = modelDraw(s.pool, s.opaque, c.ps, tex, opaque, model, options);
            add(want, modelDraw(s.pool, s.transparent, c.ps, tex, transparent, model, options));
            const ClipStats got = minus(ex.reference.clipStats(), before);
            EXPECT_TRUE(sameStats(got, want)) << c.what << " : " << describe(got) << " ; modele " << describe(want);
            check(model, c.what);
        }
        const Scene3d cubes = cubeScene(rng, 12);
        for (unsigned mode : {2U, 5U}) {
            DrawState st = kOpaque;
            st.cullFront = (mode & 1) != 0;
            st.cullBack = (mode & 2) != 0;
            st.clockwise = (mode & 4) != 0;
            st.targets = 0xFF;
            ex.setup(cubes, tex);
            ex.setupTargets();
            ex.loadPrograms("gfx_ps_mrt8");
            Frame model;
            const ClipStats before = ex.reference.clipStats();
            ex.run(Executors3d::draw(static_cast<uint32_t>(cubes.opaque.size()), false, ex.offset16, st));
            const ClipStats want = modelDraw(cubes.pool, cubes.opaque, "gfx_ps_mrt8", tex, st, model);
            EXPECT_TRUE(sameStats(minus(ex.reference.clipStats(), before), want)) << "cubes";
            check(model, "cubes, 8 cibles");
        }
    }
    std::cout << std::format("[ rdna ] cibles multiples, reference = modele : {} pixels compares (8 cibles par dessin), {} ecrits ; "
                             "mrtz : {} profondeur(s) NaN, {} hors de [0, 1]\n",
                             compared, written, nanDepths, clampedDepths);
    EXPECT_GT(written, 30000U);
    EXPECT_GT(nanDepths, 100U);  // gfx_ps_gbuffer: NaN where alpha < 0.75 (transparent triangles), 1.5 u - 0.25 elsewhere
    EXPECT_GT(clampedDepths, 100U);
}

// Vulkan against the reference with several targets and mrtz: every target compared pixel by pixel, the depth in
// ulp, the primitives counted by both (llvmpipe: no guard band with several targets, as with a depth surface).
TEST(Rdna3dVulkanTest, MultipleTargetsAndShaderDepthAreCompared) {
    auto probe = VulkanGpu::create();
    if (!probe) GTEST_SKIP() << probe.error();
    const bool llvmpipe = probe.value()->deviceName().find("llvmpipe") != std::string::npos;
    std::mt19937 rng(2828);
    Executors3d ex(true);
    uint64_t probeIn = 0, probeOut = 0;
    const bool statistics = ex.vulkan->clippingStatistics(probeIn, probeOut);
    struct Measure {
        uint64_t pixels = 0, differing = 0, over1 = 0, depthPixels = 0, depthDiffering = 0, depthCoverage = 0, depthMaxUlp = 0;
        unsigned maxChannel = 0;
        double depthMaxAbsolute = 0.0;
        uint64_t draws = 0, countsEqual = 0;
    };
    std::map<std::string, Measure> measures;
    auto compare = [&](Measure& m, uint32_t targets) {
        for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
            const auto ref = Executors3d::words(ex.reference.image(Executors3d::targetId(k)));
            const auto vk = Executors3d::words(ex.vulkan->image(Executors3d::targetId(k)));
            if (!((targets >> k) & 1)) {
                EXPECT_EQ(vk, std::vector<uint32_t>(std::size_t{kW} * kH, kBackground)) << "cible " << k << " non liee";
                continue;
            }
            for (std::size_t p = 0; p < ref.size(); ++p) {
                m.pixels += ref[p] != kBackground ? 1U : 0U;
                if (ref[p] == vk[p]) continue;
                ++m.differing;
                unsigned gap = 0;
                for (unsigned ch = 0; ch < 4; ++ch) {
                    const int a = static_cast<int>((ref[p] >> (8 * ch)) & 0xFF), b = static_cast<int>((vk[p] >> (8 * ch)) & 0xFF);
                    gap = std::max(gap, static_cast<unsigned>(std::abs(a - b)));
                }
                m.maxChannel = std::max(m.maxChannel, gap);
                m.over1 += gap > 1 ? 1U : 0U;
            }
        }
        const auto refDepth = Executors3d::words(ex.reference.image(4)), vkDepth = Executors3d::words(ex.vulkan->image(4));
        for (std::size_t p = 0; p < refDepth.size(); ++p) {
            const bool a = refDepth[p] != kDepthFar, b = vkDepth[p] != kDepthFar;
            m.depthPixels += a ? 1U : 0U;
            if (a != b) {
                ++m.depthCoverage;
            } else if (refDepth[p] != vkDepth[p]) {
                ++m.depthDiffering;
                m.depthMaxUlp = std::max(m.depthMaxUlp, floatUlpDistance(refDepth[p], vkDepth[p]));
                m.depthMaxAbsolute = std::max(m.depthMaxAbsolute, std::fabs(static_cast<double>(f(refDepth[p])) - static_cast<double>(f(vkDepth[p]))));
            }
        }
    };
    auto drawCounted = [&](Measure& m, const Scene3d& s, const std::vector<uint32_t>& ids, bool indexed32, uint32_t offset, const DrawState& st) {
        const ClipStats before = ex.reference.clipStats();
        uint64_t in0 = 0, out0 = 0, in1 = 0, out1 = 0;
        (void)ex.vulkan->clippingStatistics(in0, out0);
        ex.run(Executors3d::draw(static_cast<uint32_t>(ids.size()), indexed32, offset, st));
        (void)ex.vulkan->clippingStatistics(in1, out1);
        if (!statistics) return;
        const ClipStats c = minus(ex.reference.clipStats(), before);
        ++m.draws;
        m.countsEqual += in1 - in0 == c.triangles && out1 - out0 == llvmpipePrimitives(c, anyOutside(s.pool, ids), st) ? 1U : 0U;
    };
    for (int round = 0; round < 3; ++round) {
        const Scene3d s = scene3d(rng, 7, 24, 10);
        const Texture tex = randomTexture(rng);
        for (const MrtCase& c : kMrtCases) {
            ex.setup(s, tex);
            ex.setupTargets();
            ex.loadPrograms(c.ps);
            const auto [opaque, transparent] = mrtStates(c);
            Measure& m = measures[c.what];
            drawCounted(m, s, s.opaque, false, ex.offset16, opaque);
            drawCounted(m, s, s.transparent, true, ex.offset32, transparent);
            compare(m, c.opaqueTargets | c.transparentTargets);
        }
        const Scene3d cubes = cubeScene(rng, 12);
        for (unsigned mode : {2U, 5U}) {
            DrawState st = kOpaque;
            st.cullFront = (mode & 1) != 0;
            st.cullBack = (mode & 2) != 0;
            st.clockwise = (mode & 4) != 0;
            st.targets = 0xFF;
            ex.setup(cubes, tex);
            ex.setupTargets();
            ex.loadPrograms("gfx_ps_mrt8");
            Measure& m = measures["cubes, 8 cibles, faces eliminees"];
            drawCounted(m, cubes, cubes.opaque, false, ex.offset16, st);
            compare(m, 0xFF);
        }
    }
    for (const auto& [what, m] : measures) {
        std::cout << std::format("[ rdna ] Vulkan, {} : {} pixels dessines (toutes cibles) ; {} differents ({} de plus de 1), ecart max {} ; "
                                 "profondeur : {} pixels ecrits, {} differents ({} ulp et {:.3g} en valeur absolue au plus), {} ecrits d'un "
                                 "seul cote ; comptes egaux : {} sur {} dessins\n",
                                 what, m.pixels, m.differing, m.over1, m.maxChannel, m.depthPixels, m.depthDiffering, m.depthMaxUlp,
                                 m.depthMaxAbsolute, m.depthCoverage, m.countsEqual, m.draws);
        EXPECT_GT(m.pixels, 1000U) << what;
        if (!llvmpipe) continue;
        // Bounds measured on llvmpipe, as for the scenes of v0.13 (the depth of the shader, 1.5 u - 0.25, comes
        // from the interpolated u: 1.5 times its rounding gap, the one of the colours; 0.0051 measured).
        EXPECT_EQ(m.countsEqual, m.draws) << what;
        EXPECT_LE(m.maxChannel, 3U) << what;
        EXPECT_LE(m.over1, m.pixels / 500) << what;
        EXPECT_LE(m.depthCoverage, m.depthPixels / 500) << what;
        EXPECT_LE(m.depthMaxAbsolute, 8e-3) << what;
    }
}

// DRAW_RDNA_MRT (0x11) through the processor: what it refuses, with the reason; valid draws counted.
TEST(Rdna3dCommandsTest, MultipleTargetRefusalsAreExplicit) {
    uint32_t vsFlags = 0, colourFlags = 0, mrtFlags = 0, gbufferFlags = 0;
    loadGraphics("gfx_vs_basic", &vsFlags);
    loadGraphics("gfx_ps_colour", &colourFlags);
    loadGraphics("gfx_ps_mrt8", &mrtFlags);
    loadGraphics("gfx_ps_gbuffer", &gbufferFlags);
    const std::vector<uint32_t> vs = readWords("gfx_vs_basic"), colour = readWords("gfx_ps_colour"), mrt8 = readWords("gfx_ps_mrt8"),
                                gbuffer = readWords("gfx_ps_gbuffer");
    auto base = [&] {
        Builder b;
        for (uint32_t id = 0; id < 8; ++id) b.create(id, 16, 16);
        b.create(8, 8, 8).create(9, 4, 1).create(10, 16, 16);
        auto load = [&](uint8_t opcode, uint32_t id, uint32_t flags, const std::vector<uint32_t>& code) {
            b.raw({header(opcode, static_cast<uint32_t>(2 + code.size())), id, flags & ~0xFFU});
            b.w.insert(b.w.end(), code.begin(), code.end());
        };
        load(op::LoadRdnaVs, 0, vsFlags, vs);
        load(op::LoadRdnaPs, 1, colourFlags, colour);
        load(op::LoadRdnaPs, 2, mrtFlags, mrt8);
        load(op::LoadRdnaPs, 3, gbufferFlags, gbuffer);
        return b;
    };
    using Targets = std::array<uint32_t, 8>;
    const Targets none = {kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone};
    auto drawMrt = [&](Builder& b, const Targets& t, uint32_t depth, uint32_t ps, uint32_t state, uint32_t indices = kNone,
                       uint32_t buffer0 = kNone, uint32_t words = 31) {
        std::vector<uint32_t> packet = {header(op::DrawRdnaMrt, words)};
        packet.insert(packet.end(), t.begin(), t.end());
        packet.insert(packet.end(), {depth, 0, ps, 3, indices, 0, state, buffer0, kNone, kNone, kNone, kNone, kNone, kNone, kNone});
        for (int k = 0; k < 8; ++k) packet.push_back(0);
        packet.resize(words + 1, 0);
        b.w.insert(b.w.end(), packet.begin(), packet.end());
    };
    auto with = [&](std::initializer_list<std::pair<unsigned, uint32_t>> bound) {
        Targets t = none;
        for (const auto& [k, id] : bound) t[k] = id;
        return t;
    };
    const uint32_t test = kDraw3dDepthTest, less = 1U << kDraw3dCompareShift;
    struct Case {
        const char* what;
        Targets t;
        uint32_t depth, ps, state, indices, buffer0, words;
        const char* message;
    };
    const Case cases[] = {
        {"paquet court", with({{0, 0}}), kNone, 2, 0, kNone, kNone, 30, "31 mots attendus, 30 recus"},
        {"aucune cible", none, kNone, 2, 0, kNone, kNone, 31, "aucune cible de couleur"},
        {"cible inexistante", with({{0, 0}, {3, 42}}), kNone, 2, 0, kNone, kNone, 31, "cible 3 : surface 42 inexistante"},
        {"meme surface deux fois", with({{1, 4}, {6, 4}}), kNone, 2, 0, kNone, kNone, 31, "la surface 4 serait les cibles 1 et 6"},
        {"tailles differentes", with({{0, 0}, {2, 8}}), kNone, 2, 0, kNone, kNone, 31, "cible 2 de 8x8, la premiere cible fait 16x16"},
        {"cible non exportee", with({{0, 0}, {1, 1}}), kNone, 1, 0, kNone, kNone, 31, "cible 1 liee, le shader de pixels 1 n'exporte pas mrt1"},
        {"G-buffer : mrt5", with({{0, 0}, {5, 5}}), kNone, 3, 0, kNone, kNone, 31, "cible 5 liee, le shader de pixels 3 n'exporte pas mrt5"},
        {"profondeur = une cible", with({{0, 0}, {4, 4}}), 4, 2, test | less, kNone, kNone, 31, "la surface 4 serait couleur et profondeur"},
        {"indices = une cible", with({{0, 0}, {7, 7}}), kNone, 2, 0, 7, kNone, 31, "la surface 7 serait lue (indices) et dessinee"},
        {"tampon = une cible", with({{2, 2}}), kNone, 2, 0, kNone, 2, 31, "la surface 2 serait lue (tampon 0) et dessinee"},
        {"etat inconnu", with({{0, 0}}), kNone, 2, 1U << 12, kNone, kNone, 31, "etat 0x1000 inconnu"},
    };
    for (const Case& c : cases) {
        auto p = CommandProcessor::create(Mode::Reference).value();
        FakeGuest guest;
        Builder b = base();
        drawMrt(b, c.t, c.depth, c.ps, c.state, c.indices, c.buffer0, c.words);
        EXPECT_EQ(submit(*p, guest, b), kErrInvalid) << c.what;
        const GpuReport r = p->report();
        ASSERT_EQ(r.errors.size(), 1U) << c.what;
        EXPECT_NE(r.errors[0].find(c.message), std::string::npos) << c.what << " : " << r.errors[0];
        EXPECT_EQ(r.rdnaDrawsMrt, 0U) << c.what;
    }
    // Valid: 8 targets with gfx_ps_mrt8, culled; the G-buffer with mrtz into targets 0 and 1 (mrt2 ignored) and a
    // depth surface; gfx_ps_colour as target 3 alone (no target 0); then a DRAW_RDNA_3D (not counted as MRT).
    auto p = CommandProcessor::create(Mode::Reference).value();
    FakeGuest guest;
    Builder ok = base();
    drawMrt(ok, Targets{0, 1, 2, 3, 4, 5, 6, 7}, kNone, 2, kDraw3dCullBack);
    drawMrt(ok, with({{0, 0}, {1, 1}}), 10, 3, test | kDraw3dDepthWrite | less);
    drawMrt(ok, with({{0, 3}}), kNone, 1, 0);
    ok.raw({header(op::DrawRdna3d, 24), 0, kNone, 0, 1, 3, kNone, 0, 0, kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone, 0, 0, 0, 0, 0, 0, 0, 0});
    EXPECT_EQ(submit(*p, guest, ok), 0);
    const GpuReport r = p->report();
    EXPECT_TRUE(r.errors.empty()) << (r.errors.empty() ? "" : r.errors[0]);
    EXPECT_EQ(r.rdnaDraws, 4U);
    EXPECT_EQ(r.rdnaDrawsMrt, 3U);
    EXPECT_EQ(r.rdnaCulledDraws, 1U);
}

// v0.15: the tiled reference renderer. Every target, the depth, the clipping counters and the fragments shaded
// are identical for 1 to 8 threads and tiles of 8 to 1024 pixels (a tile size that does not divide the
// surface included), compared with the reference drawn by one thread, on one tile, with waves of one lane (each
// fragment shaded and written alone, in the order of the draw: the definition before v0.15). Opaque then
// transparent draws (depth test, blending), without depth (guard band), culled cubes, a texture, 8 targets,
// mrtz (the depth test after the shader), sampled textures (image_sample_l and image_sample_lz, bilinear and
// nearest).
TEST(Rdna3dTest, TiledRenderingIsIdenticalForEveryThreadCountAndTileSize) {
    std::mt19937 rng(1515);
    const Scene3d scene = scene3d(rng, 24, 400, 200);
    const Scene3d cubes = cubeScene(rng, 60);
    // v0.17: 13 200 opaque and 1 500 transparent triangles, mostly smaller than a pixel: the first pass runs on the
    // threads (vertices, runs of triangles, binning by bands of tile rows).
    const Scene3d many = scene3d(rng, 60, 6000, 1500);
    const Texture tex = randomTexture(rng);
    struct Case {
        std::string what;
        const char* ps;
        DrawState opaque, transparent;
        bool cubes;
        bool sampled = false;  // gfx_ps_sample_uv: textures 1 and 2 with their samplers, constants
        bool many = false;
    };
    DrawState back = kOpaque, front = kOpaque;
    back.cullBack = true;
    front.cullFront = true;
    front.clockwise = true;
    std::vector<Case> cases = {
        {"couleur, profondeur, transparents", "gfx_ps_colour", kOpaque, kTransparent, false},
        {"texture", "gfx_ps_texture", kOpaque, kTransparent, false},
        {"textures echantillonnees (bilineaire, plus proche)", "gfx_ps_sample_uv", kOpaque, kTransparent, false, true},
        {"sans profondeur (bande de garde)", "gfx_ps_colour", DrawState{}, DrawState{false, false, true, 1}, false},
        {"cubes, faces arriere eliminees", "gfx_ps_colour", back, DrawState{}, true},
        {"cubes, faces avant (sens horaire) eliminees", "gfx_ps_colour", front, DrawState{}, true},
        {"petits triangles nombreux, profondeur, transparents", "gfx_ps_colour", kOpaque, kTransparent, false, false, true},
        {"petits triangles nombreux, textures echantillonnees", "gfx_ps_sample_uv", kOpaque, kTransparent, false, true, true},
    };
    for (const MrtCase& c : kMrtCases) {
        const auto [opaque, transparent] = mrtStates(c);
        cases.push_back({c.what, c.ps, opaque, transparent, false});
    }
    struct Config {
        unsigned lanes, threads, tile;
        bool gather = true;   // the waves gather several sub-triangles of a tile
        bool compact = true;  // v0.17: waves of shaded pixels alone (false: whole quads with their helper lanes)
    };
    const Config configs[] = {{1, 1, 1024}, {32, 1, 1024}, {32, 1, 8},  {32, 2, 16},  {32, 3, 64},         {32, 4, 8},
                              {32, 4, 37},  {32, 8, 64},   {7, 4, 16},  {32, 1, 64, false}, {32, 4, 64, false}, {32, 1, 64, true, false},
                              {32, 4, 16, true, false},    {13, 3, 37, true, false}, {32, 8, 64, false, false}};
    const uint32_t w = 160, h = 120;
    struct Result {
        std::array<std::vector<uint8_t>, kRdnaMaxTargets> targets;
        std::vector<uint8_t> depth;
        ClipStats clip;
        uint64_t fragments = 0, waves = 0;
    };
    auto render = [&](const Case& c, const Config& cfg) {
        Executors3d ex(false);
        ex.width = w;
        ex.height = h;
        ex.reference.setRdnaWaveLanes(cfg.lanes);
        ex.reference.setRdnaThreads(cfg.threads);
        ex.reference.setRdnaTileSize(cfg.tile);
        ex.reference.setRdnaGatherWaves(cfg.gather);
        ex.reference.setRdnaCompactWaves(cfg.compact);
        const Scene3d& s = c.cubes ? cubes : c.many ? many : scene;
        ex.loadPrograms(c.ps);
        ex.setup(s, tex);
        ex.setupTargets();
        auto sampled = [&](RdnaDraw d) {
            if (c.sampled) {  // s = 3 u - 1, t = 2.5 v - 0.75, LOD 1 (ignored)
                d.textures = {kNoTexture, 3, 3, kNoTexture};
                d.samplers = {0, samplerState(true, kAddressMirroredRepeat, kAddressRepeat),
                              samplerState(false, kAddressClampToEdge, kAddressMirroredRepeat), 0};
                d.constants = {u(3.0F), u(-1.0F), u(2.5F), u(-0.75F), u(1.0F), 0, 0, 0};
            }
            return d;
        };
        ex.run(sampled(Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, ex.offset16, c.opaque)));
        if (!s.transparent.empty() && !c.cubes) {
            ex.run(sampled(Executors3d::draw(static_cast<uint32_t>(s.transparent.size()), true, ex.offset32, c.transparent)));
        }
        Result r;
        for (unsigned k = 0; k < kRdnaMaxTargets; ++k) r.targets[k] = ex.reference.image(Executors3d::targetId(k));
        r.depth = ex.reference.image(4);
        r.clip = ex.reference.clipStats();
        r.fragments = ex.reference.rdnaFragments();
        r.waves = ex.reference.rdnaPixelWaves();
        return r;
    };
    uint64_t frames = 0;
    std::array<uint64_t, std::size(configs)> waves{}, fragments{};
    for (const Case& c : cases) {
        const Result base = render(c, configs[0]);
        // Something drawn: pixels of target 0 or of target 1 changed, fragments shaded.
        uint64_t changed = 0;
        for (unsigned k : {0U, 1U}) {
            for (std::size_t p = 0; p < base.targets[k].size(); p += 4) {
                uint32_t v = 0;
                std::memcpy(&v, base.targets[k].data() + p, 4);
                changed += v != kBackground;
            }
        }
        EXPECT_GT(changed, 4000U) << c.what;
        EXPECT_GT(base.fragments, 5000U) << c.what;
        for (std::size_t k = 1; k < std::size(configs); ++k) {
            const Config& cfg = configs[k];
            const Result r = render(c, cfg);
            const std::string where = std::format("{} : {} voie(s), {} thread(s), tuiles de {}{}{}", c.what, cfg.lanes, cfg.threads,
                                                  cfg.tile, cfg.gather ? "" : ", vagues par sous-triangle", cfg.compact ? "" : ", quads entiers");
            for (unsigned t = 0; t < kRdnaMaxTargets; ++t) EXPECT_TRUE(r.targets[t] == base.targets[t]) << where << ", cible " << t;
            EXPECT_TRUE(r.depth == base.depth) << where << ", profondeur";
            EXPECT_TRUE(sameStats(r.clip, base.clip)) << where << " : " << describe(r.clip) << " / " << describe(base.clip);
            EXPECT_EQ(r.fragments, base.fragments) << where;
            waves[k] += r.waves;
            fragments[k] += r.fragments;
            ++frames;
        }
        waves[0] += base.waves;
        fragments[0] += base.fragments;
    }
    EXPECT_EQ(frames, cases.size() * (std::size(configs) - 1));
    std::cout << std::format("[ rdna ] rendu par tuiles : {} images identiques a la reference d'un thread ({} cas x {} reglages)\n",
                             frames, cases.size(), std::size(configs) - 1);
    for (std::size_t k = 0; k < std::size(configs); ++k) {
        std::cout << std::format("[ rdna ]   {:>2} voie(s), {} thread(s), tuiles de {:>4}{:<24}{:<16} : {:>6} vagues pour {} fragments "
                                 "({:.1f} par vague)\n",
                                 configs[k].lanes, configs[k].threads, configs[k].tile, configs[k].gather ? "" : ", vagues par sous-triangle",
                                 configs[k].compact ? "" : ", quads entiers", waves[k], fragments[k],
                                 static_cast<double>(fragments[k]) / static_cast<double>(waves[k]));
    }
}

// v0.15: a wave stopped by an error (an endless loop: s_branch to itself in place of the first instruction of
// gfx_ps_colour, stopped after kRdnaMaxWaveSteps instructions) stops its tile. Whatever the threads and the
// tile size, the draw reports the error and writes nothing (every wave stops before its writes), and the same
// renderer then draws normally (the same image for every setting).
TEST(Rdna3dTest, TiledRenderingReportsWaveErrorsForEveryThreadCount) {
    std::mt19937 rng(1516);
    const Scene3d scene = scene3d(rng, 6, 40, 0);
    const Texture tex = randomTexture(rng);
    std::vector<uint32_t> words = readWords("gfx_ps_colour");
    ASSERT_EQ(words[0], 0xBEFC0328U);  // s_mov_b32 m0, s40
    words[0] = 0xBF82FFFFU;             // s_branch to itself
    uint32_t flags = 0;
    loadGraphics("gfx_ps_colour", &flags);
    RdnaProgram looping;
    ASSERT_EQ(buildRdnaProgram(words, flags, looping), "");
    struct Config {
        unsigned threads, tile;
    };
    std::vector<uint8_t> drawn;
    for (const Config cfg : {Config{1, 1024}, Config{4, 16}, Config{3, 37}}) {
        const std::string where = std::format("{} thread(s), tuiles de {}", cfg.threads, cfg.tile);
        Executors3d ex(false);
        ex.width = 48;
        ex.height = 32;
        ex.reference.setRdnaThreads(cfg.threads);
        ex.reference.setRdnaTileSize(cfg.tile);
        ex.loadPrograms("gfx_ps_colour");
        ex.reference.loadRdnaProgram(2, looping);
        ex.setup(scene, tex);
        const std::vector<uint8_t> colour = ex.reference.image(0), depth = ex.reference.image(4);
        RdnaDraw d = Executors3d::draw(static_cast<uint32_t>(scene.opaque.size()), false, ex.offset16, kOpaque);
        d.pixelProgram = 2;
        std::string error;
        try {
            ex.reference.drawRdnaPipeline(d);
        } catch (const std::exception& e) {
            error = e.what();
        }
        EXPECT_NE(error.find("vague arretee apres"), std::string::npos) << where << " : " << error;
        EXPECT_TRUE(ex.reference.image(0) == colour) << where;
        EXPECT_TRUE(ex.reference.image(4) == depth) << where;
        d.pixelProgram = 1;
        ex.reference.drawRdnaPipeline(d);
        const std::vector<uint8_t> after = ex.reference.image(0);
        EXPECT_TRUE(after != colour) << where;
        if (drawn.empty()) {
            drawn = after;
        } else {
            EXPECT_TRUE(after == drawn) << where;
        }
    }
}


// The draws measured since v0.14 (section 12.7 of docs/gpu-rdna.md) and v0.15 (section 13.7): the scenes of the
// tests (ground grid, free and transparent triangles; closed cubes) with the pixel shaders of the project.
struct BenchDraw {
    const char* what;
    const char* ps;
    DrawState st;
    bool transparent, cubes;
    bool sampled = false;  // gfx_ps_sample_uv: textures 1 and 2, bilinear and nearest
    bool mip = false;      // gfx_ps_mip: texture 0, the 16 x 16 surface read as 16 x 8 with 5 levels (v0.16)
};
std::vector<BenchDraw> benchDraws() {
    DrawState back = kOpaque, gbuffer = kOpaque, mrt8 = kOpaque;
    back.cullBack = true;
    gbuffer.targets = 7;
    mrt8.targets = 0xFF;
    return {
        {"couleur, profondeur", "gfx_ps_colour", kOpaque, false, false},
        {"couleur sans profondeur", "gfx_ps_colour", DrawState{}, false, false},
        {"texture x couleur, profondeur", "gfx_ps_texture", kOpaque, false, false},
        {"transparents (melange)", "gfx_ps_colour", kTransparent, true, false},
        {"cubes, faces arriere eliminees", "gfx_ps_colour", back, false, true},
        {"G-buffer (3 cibles, mrtz)", "gfx_ps_gbuffer", gbuffer, false, false},
        {"8 cibles", "gfx_ps_mrt8", mrt8, false, false},
        {"2 textures echantillonnees", "gfx_ps_sample_uv", kOpaque, false, false, true},
        {"texture a 5 niveaux, LOD implicite", "gfx_ps_mip", kOpaque, false, false, false, true},
    };
}
RdnaDraw benchDraw(const BenchDraw& b, const Scene3d& s, const Executors3d& ex) {
    RdnaDraw d = b.transparent ? Executors3d::draw(static_cast<uint32_t>(s.transparent.size()), true, ex.offset32, b.st)
                               : Executors3d::draw(static_cast<uint32_t>(s.opaque.size()), false, ex.offset16, b.st);
    if (b.sampled) {
        d.textures = {kNoTexture, 3, 3, kNoTexture};
        d.samplers = {0, samplerState(true, kAddressMirroredRepeat, kAddressRepeat),
                      samplerState(false, kAddressClampToEdge, kAddressMirroredRepeat), 0};
        d.constants = {u(3.0F), u(-1.0F), u(2.5F), u(-0.75F), u(1.0F), 0, 0, 0};
    }
    if (b.mip) {
        d.textures = {3, kNoTexture, kNoTexture, kNoTexture};
        d.samplers = {samplerState(true, kAddressRepeat, kAddressRepeat, 5, true), 0, 0, 0};
        d.constants = {u(3.0F), u(-1.0F), u(2.5F), u(-0.75F), 0, 0, 0, 0};
    }
    return d;
}
// v0.16: the programs without their pre-decoded table, in slots 2 (vertices) and 3 (pixels): every instruction then
// takes the generic path of the interpreter, as up to v0.15.
void loadGenericPrograms(Executors3d& ex, const std::string& ps) {
    RdnaProgram v = loadGraphics("gfx_vs_transform"), p = loadGraphics(ps);
    v.fast.clear();
    p.fast.clear();
    ex.reference.loadRdnaProgram(2, v);
    ex.reference.loadRdnaProgram(3, p);
}

// v0.16: the pre-decoded programs draw the images of the generic path, bit for bit: the 9 draws above on 64 x 48
// and 320 x 180 targets, on 1 and 4 threads; every colour target (mrt0..mrt7) and the depth compared.
TEST(Rdna3dTest, PredecodedProgramsDrawTheImagesOfTheGenericPath) {
    std::mt19937 rng(1616);
    const Scene3d scene = scene3d(rng, 24, 400, 200);
    const Scene3d cubes = cubeScene(rng, 60);
    const Texture tex = randomTexture(rng);
    uint64_t pixels = 0, fragments = 0;
    unsigned images = 0;
    for (const auto& [w, h] : {std::pair<uint32_t, uint32_t>{kW, kH}, {320, 180}}) {
        for (const unsigned threads : {1U, 4U}) {
            Executors3d ex(false);
            ex.width = w;
            ex.height = h;
            ex.reference.setRdnaThreads(threads);
            for (const BenchDraw& b : benchDraws()) {
                const Scene3d& s = b.cubes ? cubes : scene;
                ex.loadPrograms(b.ps);
                loadGenericPrograms(ex, b.ps);
                std::array<std::vector<std::vector<uint8_t>>, 2> got;
                for (unsigned generic = 0; generic < 2; ++generic) {
                    RdnaDraw d = benchDraw(b, s, ex);
                    if (generic) d.vertexProgram = 2, d.pixelProgram = 3;
                    ex.setup(s, tex);
                    ex.setupTargets();
                    const uint64_t before = ex.reference.rdnaFragments();
                    ex.run(d);
                    if (!generic) fragments += ex.reference.rdnaFragments() - before;
                    for (unsigned k = 0; k < kRdnaMaxTargets; ++k) got[generic].push_back(ex.reference.image(Executors3d::targetId(k)));
                    got[generic].push_back(ex.reference.image(4));
                }
                for (std::size_t k = 0; k < got[0].size(); ++k) {
                    EXPECT_TRUE(got[0][k] == got[1][k]) << std::format("{} ({}x{}, {} thread(s)), image {}", b.what, w, h, threads, k);
                    pixels += got[0][k].size() / 4;
                }
                ++images;
            }
        }
    }
    std::cout << std::format("[ rdna ] {} dessins pre-decodes / generiques : {} pixels de cibles et de profondeur identiques au bit "
                             "pres ({} pixels ombres)\n",
                             images, pixels, fragments);
}

// Throughput of the reference renderer (PS5V_SHADER_BENCH=1; skipped otherwise): vertex shader, clipping,
// rasterization, early depth test, pixel shader (RDNA 2 interpreter, waves of 32 fragments), late depth test,
// targets. The draws above on 64 x 48 and 1280 x 720 targets, the targets and the depth cleared before each draw
// (not timed); triangles per second (submitted, before clipping) and pixel shader invocations per second. Tiled
// renderer (tiles of 64 pixels, v0.15) on 1 and 4 threads; v0.16: with the programs pre-decoded, and without (the
// generic path of every instruction, as up to v0.15: "avant"). The best time per draw over 3 rounds of these
// settings in turn. Vulkan beside it (the best of 3 draws after the first, which builds the pipeline), when there
// is a device.
TEST(Rdna3dTest, ReferenceThroughput) {
    if (!std::getenv("PS5V_SHADER_BENCH")) GTEST_SKIP() << "mesure de debit : PS5V_SHADER_BENCH=1";
    using clock = std::chrono::steady_clock;
    std::mt19937 rng(77);
    const Scene3d scene = scene3d(rng, 24, 400, 200);
    const Scene3d cubes = cubeScene(rng, 60);
    const Texture tex = randomTexture(rng);
    struct Config {
        const char* what;
        unsigned threads;
        bool generic;
    };
    const Config configs[] = {{"1 thread, chemin generique", 1, true},
                              {"1 thread, pre-decode", 1, false},
                              {"4 threads, chemin generique", 4, true},
                              {"4 threads, pre-decode", 4, false}};
    const auto probe = VulkanGpu::create();
    const bool withVulkan = static_cast<bool>(probe);
    if (withVulkan) std::cout << std::format("[ rdna ] Vulkan : {}\n", probe.value()->deviceName());
    std::cout << std::format("[ rdna ] threads materiels : {}\n", std::thread::hardware_concurrency());
    for (const auto& [w, h] : {std::pair<uint32_t, uint32_t>{kW, kH}, {1280, 720}}) {
        Executors3d ex(withVulkan);
        ex.width = w;
        ex.height = h;
        double fewest = 1e9, most = 0, fewest4 = 1e9, most4 = 0;
        for (const BenchDraw& b : benchDraws()) {
            const Scene3d& s = b.cubes ? cubes : scene;
            ex.loadPrograms(b.ps);
            loadGenericPrograms(ex, b.ps);
            const RdnaDraw fast = benchDraw(b, s, ex);
            RdnaDraw generic = fast;
            generic.vertexProgram = 2;
            generic.pixelProgram = 3;
            // Best time per draw over 3 rounds of the 4 settings in turn (each at least 0.3 s and one draw per
            // round): the host is shared, a slower period then touches every setting alike.
            constexpr unsigned kRounds = 3;
            std::array<double, std::size(configs)> best{};
            best.fill(1e9);
            std::array<uint64_t, std::size(configs)> triangles{}, fragments{}, waves{}, helpers{};
            for (unsigned round = 0; round < kRounds; ++round) {
                for (std::size_t k = 0; k < std::size(configs); ++k) {
                    const Config& cfg = configs[k];
                    ex.reference.setRdnaThreads(cfg.threads);
                    ex.reference.setRdnaTileSize(64);
                    const RdnaDraw& d = cfg.generic ? generic : fast;
                    double seconds = 0;
                    for (unsigned draws = 0; (seconds < 0.3 || draws < 1) && draws < 400; ++draws) {
                        ex.setup(s, tex);
                        ex.setupTargets();
                        const ClipStats before = ex.reference.clipStats();
                        const uint64_t shadedBefore = ex.reference.rdnaFragments(), wavesBefore = ex.reference.rdnaPixelWaves();
                        const uint64_t helpersBefore = ex.reference.rdnaHelperLanes();
                        const auto t0 = clock::now();
                        ex.reference.drawRdnaPipeline(d);
                        const double t = std::chrono::duration<double>(clock::now() - t0).count();
                        seconds += t;
                        best[k] = std::min(best[k], t);
                        triangles[k] = ex.reference.clipStats().triangles - before.triangles;
                        fragments[k] = ex.reference.rdnaFragments() - shadedBefore;
                        waves[k] = ex.reference.rdnaPixelWaves() - wavesBefore;
                        helpers[k] = ex.reference.rdnaHelperLanes() - helpersBefore;
                    }
                }
            }
            for (std::size_t k = 0; k < std::size(configs); ++k) {
                EXPECT_GT(fragments[k], 0U) << b.what;
                std::cout << std::format("[ rdna ] reference {}x{}, {:<30} : {:<28} : {:>5} triangles, {:>7} pixels ombres, {:8.2f} ms "
                                         "par dessin ({:4.0f} k triangles/s, {:5.2f} M pixels/s, {:4.1f} fragments par vague, {:4.1f} % de "
                                         "voies auxiliaires){}\n",
                                         w, h, b.what, configs[k].what, triangles[k], fragments[k], 1e3 * best[k],
                                         static_cast<double>(triangles[k]) / best[k] / 1e3, static_cast<double>(fragments[k]) / best[k] / 1e6,
                                         static_cast<double>(fragments[k]) / static_cast<double>(waves[k]),
                                         100.0 * static_cast<double>(helpers[k]) / static_cast<double>(helpers[k] + fragments[k]),
                                         configs[k].generic ? std::string{} : std::format(" ; x{:.2f} / generique", best[k - 1] / best[k]));
            }
            const double one = best[0] / best[1], four = best[2] / best[3];
            fewest = std::min(fewest, one), most = std::max(most, one);
            fewest4 = std::min(fewest4, four), most4 = std::max(most4, four);
            std::string vulkan;
            if (ex.vulkan) {
                double vk = 1e9;  // the best of 3 draws after the first (which builds the pipeline)
                for (int k = 0; k < 4; ++k) {
                    ex.setup(s, tex);
                    ex.setupTargets();
                    ex.vulkan->finish();
                    const auto t0 = clock::now();
                    ex.vulkan->drawRdnaPipeline(fast);
                    ex.vulkan->finish();
                    if (k > 0) vk = std::min(vk, std::chrono::duration<double>(clock::now() - t0).count());
                }
                vulkan = std::format(" ; Vulkan {:.2f} ms", 1e3 * vk);
            }
            std::cout << std::format("[ rdna ] reference {}x{}, {:<30} : 1 thread {:.2f} -> {:.2f} ms (x{:.2f}), 4 threads {:.2f} -> {:.2f} ms "
                                     "(x{:.2f}){}\n",
                                     w, h, b.what, 1e3 * best[0], 1e3 * best[1], one, 1e3 * best[2], 1e3 * best[3], four, vulkan);
        }
        std::cout << std::format("[ rdna ] reference {}x{} : pre-decode / generique : x{:.2f} a x{:.2f} sur 1 thread, x{:.2f} a x{:.2f} "
                                 "sur 4 threads\n",
                                 w, h, fewest, most, fewest4, most4);
    }
}
