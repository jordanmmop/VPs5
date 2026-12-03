#pragma once

// Reference renderer of the PVG commands (GpuCommands.h), on the CPU, with
// exact integer arithmetic: it defines what the commands mean. The Vulkan
// backend is compared to it pixel by pixel.

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

#include "gpu/GpuCommands.h"
#include "gpu/ShaderIsa.h"
#include "gpu/rdna/RdnaShader.h"

namespace ps5v::gpu {

class SoftwareGpu final : public Backend {
public:
    [[nodiscard]] std::string name() const override { return "reference logicielle"; }
    void createSurface(unsigned id, uint32_t width, uint32_t height) override;
    void clear(unsigned id, const Rect& r, uint32_t rgba) override;
    void copy(unsigned src, const Rect& r, unsigned dst, uint32_t dx, uint32_t dy) override;
    void upload(unsigned id, const Rect& r, std::span<const uint8_t> pixels) override;
    void download(unsigned id, const Rect& r, std::span<uint8_t> out) override;
    void draw(unsigned id, std::span<const Vertex> vertices, Shading shading) override;
    void loadProgram(unsigned id, const ShaderProgram& program) override;
    void loadRdnaProgram(unsigned id, const RdnaProgram& program) override;
    // Lanes per wave of the RDNA 2 programs (32 by default; 1..32, for the tests).
    void setRdnaWaveLanes(unsigned lanes) { rdnaLanes_ = std::clamp(lanes, 1U, 32U); }
    void drawProgram(const ProgramDraw& draw, std::span<const Vertex> vertices) override;
    void dispatchRdna(const RdnaDispatch& dispatch) override;
    void drawRdnaPipeline(const RdnaDraw& draw) override;
    void finish() override {}
    [[nodiscard]] std::vector<uint8_t> image(unsigned id) override;

    // Clipping counters of the RDNA 2 pipeline since the creation (v0.13).
    [[nodiscard]] ClipStats clipStats() const { return clip_; }

    // A vertex of a clipped polygon: clip coordinates and weights of the triangle's three vertices.
    struct ClipVertex {
        std::array<float, 4> pos{};
        std::array<double, 3> weights{};
    };
    // Clips a triangle against the near (z >= 0) and far (w - z >= 0) planes, in that order
    // (Sutherland-Hodgman; distances and intersection parameters in double; an intersection is computed
    // from the inside vertex to the outside one, so that two triangles sharing an edge get the same point;
    // coordinates rounded to float, weights kept in double). Returns the polygon, empty when it is
    // entirely outside a plane; `clipped` tells whether a vertex was outside. Exposed for the tests.
    static std::vector<ClipVertex> clipNearFar(const std::array<ClipVertex, 3>& triangle, bool& clipped);
    // Blending of DRAW_RDNA_3D on the bytes (source A = alpha): colour (S A + D (255 - A)) / 255, alpha
    // (A 255 + D (255 - A)) / 255, rounded to nearest (never a tie: 255 is odd).
    static uint32_t blendPixel(uint32_t source, uint32_t destination);
    // Depth comparison (VkCompareOp numbering) of a fragment depth with the stored one.
    static bool depthPasses(uint8_t compare, float fragment, float stored);

    // Coverage of one triangle on a width x height grid: calls
    // covered(x, y, wa, wb, wc, area) for every pixel whose centre is inside
    // (top-left rule on the edges), with the barycentric weights of a, b, c
    // (wa + wb + wc == area > 0). Exposed for the tests of the fill rule.
    template <typename F>
    // Coordinates in 1/16 pixel (subpixelBits = 4, the vertices of the PVG format), or in 1/256 pixel
    // (subpixelBits = 8: the RDNA 2 graphics pipeline, v0.12, the precision of llvmpipe and of AMD GPUs).
    static void rasterize(const Vertex& a, const Vertex& b, const Vertex& c, uint32_t width, uint32_t height,
                          F&& covered, unsigned subpixelBits = 4);

private:
    struct Surface {
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> pixels;
    };
    std::array<Surface, kMaxSurfaces> surfaces_;
    std::array<ShaderProgram, kMaxPrograms> programs_;
    std::array<RdnaProgram, kMaxPrograms> rdna_;
    std::array<bool, kMaxPrograms> isRdna_{};
    unsigned rdnaLanes_ = 32;
    ClipStats clip_;
    void drawRdna(const ProgramDraw& d, std::span<const Vertex> vertices);
};

template <typename F>
void SoftwareGpu::rasterize(const Vertex& a, const Vertex& b0, const Vertex& c0, uint32_t width, uint32_t height,
                            F&& covered, unsigned subpixelBits) {
    // Edge function of p -> q at point (x, y), all in 1/16 pixel:
    // E = (qx - px) * (y - py) - (qy - py) * (x - px).
    auto edge = [](int64_t px, int64_t py, int64_t qx, int64_t qy, int64_t x, int64_t y) {
        return (qx - px) * (y - py) - (qy - py) * (x - px);
    };
    const Vertex* b = &b0;
    const Vertex* c = &c0;
    int64_t area = edge(a.x, a.y, b->x, b->y, c->x, c->y);
    if (area == 0) return;  // degenerate: no pixel
    bool swapped = false;
    if (area < 0) {  // same orientation for every triangle: interior on the positive side
        std::swap(b, c);
        area = -area;
        swapped = true;
    }
    // A centre exactly on an edge is covered for a top edge (horizontal,
    // interior below: dx > 0) or a left edge (interior on its right: dy < 0).
    auto bias = [](int64_t px, int64_t py, int64_t qx, int64_t qy) {
        const int64_t dx = qx - px, dy = qy - py;
        return (dy < 0 || (dy == 0 && dx > 0)) ? 0 : 1;
    };
    const int64_t biasBC = bias(b->x, b->y, c->x, c->y), biasCA = bias(c->x, c->y, a.x, a.y),
                  biasAB = bias(a.x, a.y, b->x, b->y);
    const int64_t minX = std::min({int64_t{a.x}, int64_t{b->x}, int64_t{c->x}});
    const int64_t maxX = std::max({int64_t{a.x}, int64_t{b->x}, int64_t{c->x}});
    const int64_t minY = std::min({int64_t{a.y}, int64_t{b->y}, int64_t{c->y}});
    const int64_t maxY = std::max({int64_t{a.y}, int64_t{b->y}, int64_t{c->y}});
    // Pixel x has its centre at one * x + half (one = 16 or 256).
    const int64_t one = int64_t{1} << subpixelBits, half = one / 2;
    auto firstPixel = [&](int64_t v) { return v - half >= 0 ? (v - half + one - 1) / one : -((half - v) / one); };
    auto lastPixel = [&](int64_t v) { return v - half >= 0 ? (v - half) / one : -((half - v + one - 1) / one); };
    const int64_t x0 = std::max<int64_t>(0, firstPixel(minX)), x1 = std::min<int64_t>(int64_t{width} - 1, lastPixel(maxX));
    const int64_t y0 = std::max<int64_t>(0, firstPixel(minY)), y1 = std::min<int64_t>(int64_t{height} - 1, lastPixel(maxY));
    for (int64_t y = y0; y <= y1; ++y) {
        const int64_t cy = one * y + half;
        for (int64_t x = x0; x <= x1; ++x) {
            const int64_t cx = one * x + half;
            const int64_t wa = edge(b->x, b->y, c->x, c->y, cx, cy);  // opposite to a
            const int64_t wb = edge(c->x, c->y, a.x, a.y, cx, cy);    // opposite to b
            const int64_t wc = edge(a.x, a.y, b->x, b->y, cx, cy);    // opposite to c
            if (wa - biasBC < 0 || wb - biasCA < 0 || wc - biasAB < 0) continue;
            // Weights of the vertices as given (b and c swapped back).
            if (swapped) {
                covered(static_cast<uint32_t>(x), static_cast<uint32_t>(y), wa, wc, wb, area);
            } else {
                covered(static_cast<uint32_t>(x), static_cast<uint32_t>(y), wa, wb, wc, area);
            }
        }
    }
}

}  // namespace ps5v::gpu
