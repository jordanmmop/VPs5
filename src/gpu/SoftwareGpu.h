#pragma once

// Reference renderer of the PVG commands (GpuCommands.h), on the CPU, with
// exact integer arithmetic: it defines what the commands mean. The Vulkan
// backend is compared to it pixel by pixel.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <string>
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
    // Lanes per wave of the RDNA 2 programs (32 by default; 1..32, for the tests). v0.16: the pixel waves of
    // drawRdnaPipeline hold whole 2 x 2 quads, so they take this number rounded down to a multiple of 4 (at least 4);
    // v0.17: only for the programs that see their quads (RdnaProgram::quadLanes), the others' waves hold this number
    // of shaded pixels (setRdnaCompactWaves).
    void setRdnaWaveLanes(unsigned lanes) { rdnaLanes_ = std::clamp(lanes, 1U, 32U); }
    [[nodiscard]] unsigned rdnaPixelLanes() const { return std::max(4U, rdnaLanes_ & ~3U); }
    // Tiled rendering of drawRdnaPipeline (v0.15): host threads (1..kMaxRdnaThreads; default: the host's hardware
    // threads, at most 8) and side of the square screen tiles in pixels (8..1024, default 64; v0.16: rounded down
    // to an even number, so the quads never straddle two tiles). The images, the counters and the errors do not
    // depend on either (docs/gpu-rdna.md section 13).
    static constexpr unsigned kMaxRdnaThreads = 64;
    void setRdnaThreads(unsigned threads) { rdnaThreads_ = std::clamp(threads, 1U, kMaxRdnaThreads); }
    void setRdnaTileSize(unsigned pixels) { rdnaTile_ = std::clamp(pixels, 8U, 1024U) & ~1U; }
    [[nodiscard]] unsigned rdnaThreads() const { return rdnaThreads_; }
    [[nodiscard]] unsigned rdnaTileSize() const { return rdnaTile_; }
    // Waves of pixel shader run by drawRdnaPipeline since the creation (v0.15: the lanes are filled with the
    // fragments of several sub-triangles of a tile when no pixel repeats; false: the waves of each sub-triangle
    // apart, as before v0.15, for the measures).
    [[nodiscard]] uint64_t rdnaPixelWaves() const { return pixelWaves_; }
    void setRdnaGatherWaves(bool gather) { gather_ = gather; }
    // v0.17: the waves of a pixel shader that cannot see the other lanes of its quads (RdnaProgram::quadLanes
    // false) hold only the shaded pixels, rdnaWaveLanes at a time, without helper lanes (default); false: whole
    // quads for every program, as in v0.16 (for the tests: the same images either way).
    void setRdnaCompactWaves(bool compact) { compact_ = compact; }
    void drawProgram(const ProgramDraw& draw, std::span<const Vertex> vertices) override;
    void dispatchRdna(const RdnaDispatch& dispatch) override;
    void drawRdnaPipeline(const RdnaDraw& draw) override;
    void finish() override {}
    [[nodiscard]] std::vector<uint8_t> image(unsigned id) override;

    // Clipping counters of the RDNA 2 pipeline since the creation (v0.13).
    [[nodiscard]] ClipStats clipStats() const { return clip_; }
    // Pixel shader invocations of the RDNA 2 pipeline since the creation (v0.14, for the throughput measures):
    // the pixels covered that passed the early depth test.
    [[nodiscard]] uint64_t rdnaFragments() const { return fragments_; }
    // Helper lanes of those waves since the creation (v0.16): the pixels of the 2 x 2 quads launched that are not
    // shaded for themselves (not covered, outside the target, or failing the early depth test); they run the
    // program only once it enters the whole quad mode (s_wqm), for the derivatives of their quad. v0.17: none for
    // the programs that cannot see them (compact waves, the default).
    [[nodiscard]] uint64_t rdnaHelperLanes() const { return helpers_; }

    // A vertex of a clipped polygon: clip coordinates and weights of the triangle's three vertices.
    struct ClipVertex {
        std::array<float, 4> pos{};
        std::array<double, 3> weights{};
    };
    // Clipping of a triangle (v0.14, measured on llvmpipe): rejected when its three vertices are outside the
    // same plane of the view volume (x > w, x < -w, y > w, y < -w, z < 0, z > w); otherwise clipped
    // (Sutherland-Hodgman) against the planes it crosses among z >= 0, w - z >= 0 and, with `guardBand`, the
    // guard band 2w - x >= 0, x + 2w >= 0, 2w - y >= 0, y + 2w >= 0 (without it, the planes of the view volume
    // w - x, x + w, w - y, y + w), in that order (a triangle inside these planes is drawn whole, the
    // rasterizer keeps the pixels of the surface). A vertex is inside a plane when its distance (in double) is
    // >= 0; the point of an edge on a plane is computed from the edge's inside vertex I towards its outside
    // vertex O: t = dI / (dI - dO), position = float(I + t (O - I)), weights (barycentric coordinates in the
    // drawn triangle) = I + t (O - I) in double; so two triangles sharing an edge get the same point. Returns
    // the polygon (empty: rejected, or fewer than 3 vertices left) and whether it was clipped. The draw uses the
    // guard band when it has no depth surface and a single colour target (usesGuardBand), as llvmpipe does.
    // Exposed for the tests.
    enum class Clip { Inside, Clipped, Rejected };
    static std::vector<ClipVertex> clipTriangle(const std::array<ClipVertex, 3>& triangle, Clip& outcome, bool guardBand = true);
    // Guard band of a draw (docs/gpu-rdna.md section 12): on real hardware the driver chooses it
    // (PA_CL_GB_*); the reference takes llvmpipe's choice (Mesa, check_linear_rasterizer: a guard band only
    // without depth / stencil surface and with one colour buffer), so the primitive counts can be compared.
    static bool usesGuardBand(const RdnaDraw& d);
    // Facing of a (sub-)triangle from its framebuffer coordinates (float, before the rounding to 1/256 pixel),
    // computed as llvmpipe does: det = ex fy - ey fx with e = v0 - v2, f = v1 - v2 (y down); counter-clockwise
    // (Vulkan: area > 0) when det < 0. Front: counter-clockwise, or clockwise with frontClockwise; a
    // zero-area triangle is a back face (measured on llvmpipe).
    static bool frontFacing(const std::array<std::array<float, 2>, 3>& xy, bool frontClockwise);
    // Blending of DRAW_RDNA_3D on the bytes (source A = alpha): colour (S A + D (255 - A)) / 255, alpha
    // (A 255 + D (255 - A)) / 255, rounded to nearest (never a tie: 255 is odd).
    static uint32_t blendPixel(uint32_t source, uint32_t destination);
    // Depth comparison (VkCompareOp numbering) of a fragment depth with the stored one (v0.17: in the header, so
    // the per-pixel tests inline it).
    static bool depthPasses(uint8_t compare, float fragment, float stored) {
        switch (compare & 7) {
            case 0: return false;
            case 1: return fragment < stored;
            case 2: return fragment == stored;
            case 3: return fragment <= stored;
            case 4: return fragment > stored;
            case 5: return fragment != stored;
            case 6: return fragment >= stored;
            default: return true;
        }
    }
    // x rounded to the nearest integer, ties to even, for 0 <= x <= 2^23 (v0.17): x + 2^23 in float has integer
    // spacing, so the addition rounds x as std::nearbyint does in the rounding mode of the project (to nearest),
    // without the call to the C library (several per pixel). Compared with std::nearbyint over [0.25, 256) (tests).
    static uint32_t nearestEven(float x) { return static_cast<uint32_t>(x + 8388608.0F) - 8388608U; }
    // An exported colour converted like OUTF (v0.12): per channel NaN and negative -> 0, above 1 -> 1, x 255 rounded
    // to the nearest even integer; channel k in byte k. The 4 channels side by side (v0.17: without branches, the
    // compiler takes them in one vector; -0 gives 0 as before).
    static uint32_t packUnorm8(const std::array<uint32_t, 4>& channels) {
        std::array<int32_t, 4> bytes{};
        for (unsigned ch = 0; ch < 4; ++ch) {
            float v = std::bit_cast<float>(channels[ch]);
            v = v > 0.0F ? v : 0.0F;  // NaN and negative -> 0
            v = v < 1.0F ? v : 1.0F;
            bytes[ch] = static_cast<int32_t>(v * 255.0F + 8388608.0F) - 8388608;  // nearestEven
        }
        return static_cast<uint32_t>(bytes[0] | bytes[1] << 8 | bytes[2] << 16 | bytes[3] << 24);
    }

    // Coverage of one triangle on a width x height grid: calls
    // covered(x, y, wa, wb, wc, area) for every pixel whose centre is inside
    // (top-left rule on the edges), with the barycentric weights of a, b, c
    // (wa + wb + wc == area > 0). Exposed for the tests of the fill rule.
    template <typename F>
    // Coordinates in 1/16 pixel (subpixelBits = 4, the vertices of the PVG format), or in 1/256 pixel
    // (subpixelBits = 8: the RDNA 2 graphics pipeline, v0.12, the precision of llvmpipe and of AMD GPUs).
    static void rasterize(const Vertex& a, const Vertex& b, const Vertex& c, uint32_t width, uint32_t height,
                          F&& covered, unsigned subpixelBits = 4) {
        rasterizeBox(a, b, c, Box{0, 0, width, height}, std::forward<F>(covered), subpixelBits);
    }
    // The same, restricted to the pixels x0 <= x < x1, y0 <= y < y1 (a screen tile, v0.15): the pixels and their
    // weights are those of rasterize, in the same order (rows, then columns).
    struct Box {
        uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    };
    template <typename F>
    static void rasterizeBox(const Vertex& a, const Vertex& b, const Vertex& c, const Box& box, F&& covered,
                             unsigned subpixelBits = 4);
    // Coverage by aligned 2 x 2 quads (v0.16, the pixel waves of the RDNA 2 pipeline): calls
    // quad(x, y, mask, w, area) for every quad (x and y even: its top-left pixel) with at least one pixel covered
    // in the box, in rows of quads, then columns. Bit k of mask (k = 0 top-left, 1 top-right, 2 bottom-left,
    // 3 bottom-right: pixel (x + (k & 1), y + (k >> 1))) is set when that pixel is in the box and covered; w[k] are
    // its weights of a, b, c, computed as in rasterizeBox (the same values for a covered pixel), extrapolated
    // (some negative) for the others.
    using QuadWeights = std::array<std::array<int64_t, 3>, 4>;
    template <typename F>
    static void rasterizeQuads(const Vertex& a, const Vertex& b, const Vertex& c, const Box& box, F&& quad,
                               unsigned subpixelBits = 4);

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
    unsigned rdnaThreads_ = defaultThreads();
    unsigned rdnaTile_ = 64;
    bool gather_ = true;
    bool compact_ = true;
    // Buffers of drawRdnaPipeline kept from one draw to the next (v0.15): reused instead of allocated, and their
    // pages touched for the first time, at every draw (which cost more than the drawing on a 64 x 48 target).
    struct RdnaSubTriangle {
        std::array<Vertex, 3> screen{};
        std::array<double, 3> w{}, zn{};
        std::array<std::array<double, 3>, 3> weights{};  // weights[k]: clipping weights of the sub-triangle's vertex k
        uint32_t triangle = 0;                            // in the tris of its chunk (v0.17)
        const std::array<RdnaExports, 3>* vertices = nullptr;  // the exports of its triangle's vertices
        int32_t x0 = 0, x1 = -1, y0 = 0, y1 = -1;          // pixels of its bounding box in the target (x0 > x1: none)
    };
    struct RdnaChunk {  // v0.17: the first pass of a run of consecutive triangles
        std::vector<std::array<RdnaExports, 3>> tris;   // its triangles with something to draw
        std::vector<RdnaSubTriangle> subs;
        ClipStats clip;
        std::string error;
    };
    struct RdnaTileScratch {  // one per thread
        std::vector<RdnaFragment> fragments;
        std::vector<float> depths;
        std::vector<RdnaExports> out;
        std::vector<uint8_t> pending;  // per pixel of the tile: a fragment gathered and not yet written
    };
    std::vector<uint32_t> rdnaIds_;
    std::vector<RdnaExports> rdnaVertices_;
    std::vector<std::string> rdnaVertexErrors_;  // per vertex wave
    std::vector<RdnaChunk> rdnaChunks_;
    std::vector<RdnaSubTriangle> rdnaSubs_;
    std::vector<std::vector<uint32_t>> rdnaBins_;  // per tile: its sub-triangles, in order
    std::vector<RdnaTileScratch> rdnaScratch_;
    ClipStats clip_;
    uint64_t fragments_ = 0;
    uint64_t helpers_ = 0;
    uint64_t pixelWaves_ = 0;
    static unsigned defaultThreads();
    void drawRdna(const ProgramDraw& d, std::span<const Vertex> vertices);
};

template <typename F>
void SoftwareGpu::rasterizeBox(const Vertex& a, const Vertex& b0, const Vertex& c0, const Box& box, F&& covered,
                               unsigned subpixelBits) {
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
    const int64_t x0 = std::max<int64_t>(box.x0, firstPixel(minX)), x1 = std::min<int64_t>(int64_t{box.x1} - 1, lastPixel(maxX));
    const int64_t y0 = std::max<int64_t>(box.y0, firstPixel(minY)), y1 = std::min<int64_t>(int64_t{box.y1} - 1, lastPixel(maxY));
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

template <typename F>
void SoftwareGpu::rasterizeQuads(const Vertex& a, const Vertex& b0, const Vertex& c0, const Box& box, F&& quad,
                                 unsigned subpixelBits) {
    // The same edge functions, bias and pixel range as rasterizeBox.
    auto edge = [](int64_t px, int64_t py, int64_t qx, int64_t qy, int64_t x, int64_t y) {
        return (qx - px) * (y - py) - (qy - py) * (x - px);
    };
    const Vertex* b = &b0;
    const Vertex* c = &c0;
    int64_t area = edge(a.x, a.y, b->x, b->y, c->x, c->y);
    if (area == 0) return;
    bool swapped = false;
    if (area < 0) {
        std::swap(b, c);
        area = -area;
        swapped = true;
    }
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
    const int64_t one = int64_t{1} << subpixelBits, half = one / 2;
    auto firstPixel = [&](int64_t v) { return v - half >= 0 ? (v - half + one - 1) / one : -((half - v) / one); };
    auto lastPixel = [&](int64_t v) { return v - half >= 0 ? (v - half) / one : -((half - v + one - 1) / one); };
    const int64_t x0 = std::max<int64_t>(box.x0, firstPixel(minX)), x1 = std::min<int64_t>(int64_t{box.x1} - 1, lastPixel(maxX));
    const int64_t y0 = std::max<int64_t>(box.y0, firstPixel(minY)), y1 = std::min<int64_t>(int64_t{box.y1} - 1, lastPixel(maxY));
    if (x0 > x1 || y0 > y1) return;
    // The edge functions at the pixel centres, stepped from the first quad (v0.16): E(x, y) = (qx - px)(cy - py) -
    // (qy - py)(cx - px) changes by -(qy - py) one per pixel in x and by (qx - px) one per pixel in y. In int64, the
    // steps give the values of the direct evaluation exactly (the same integers as rasterizeBox).
    const int64_t qx0 = x0 & ~int64_t{1}, qy0 = y0 & ~int64_t{1};
    struct Stepped {
        int64_t first, dx, dy;
    };
    auto stepped = [&](const Vertex& p, const Vertex& q) {
        return Stepped{edge(p.x, p.y, q.x, q.y, one * qx0 + half, one * qy0 + half), -(int64_t{q.y} - p.y) * one,
                       (int64_t{q.x} - p.x) * one};
    };
    const Stepped ea = stepped(*b, *c), eb = stepped(*c, a), ec = stepped(a, *b);  // opposite to a, b, c
    auto inside = [](int64_t v, uint32_t lo, uint32_t hi) { return v >= int64_t{lo} && v < int64_t{hi}; };
    // v0.17: the quads of a row that can hold a covered pixel. An edge function is affine: over quad j of the row
    // (qx = qx0 + 2 j) its largest value among the 4 centres is row + 2 j dx + max(0, dx) + max(0, dy); a quad
    // whose largest value is below the bias of an edge has no pixel inside that edge, its mask is 0 and it was
    // skipped anyway. Exact integer bounds on j (floor / ceiling of int64 quotients), the same quads drawn.
    auto floorDiv = [](int64_t n, int64_t d) { return n >= 0 ? n / d : -((-n + d - 1) / d); };  // d > 0
    const int64_t lastQuad = (x1 - qx0) / 2;
    auto span = [&](int64_t row, const Stepped& e, int64_t edgeBias, int64_t& lo, int64_t& hi) {
        const int64_t need = edgeBias - (row + std::max<int64_t>(0, e.dx) + std::max<int64_t>(0, e.dy));  // 2 j dx >= need
        if (e.dx > 0) {
            lo = std::max(lo, -floorDiv(-need, 2 * e.dx));  // j >= ceil(need / 2dx)
        } else if (e.dx < 0) {
            hi = std::min(hi, floorDiv(-need, -2 * e.dx));  // j <= floor(-need / -2dx)
        } else if (need > 0) {
            hi = -1;  // no quad of the row
        }
    };
    QuadWeights w{};
    int64_t rowA = ea.first, rowB = eb.first, rowC = ec.first;
    for (int64_t qy = qy0; qy <= y1; qy += 2, rowA += 2 * ea.dy, rowB += 2 * eb.dy, rowC += 2 * ec.dy) {
        const unsigned rows = (inside(qy, box.y0, box.y1) ? 3U : 0U) | (inside(qy + 1, box.y0, box.y1) ? 12U : 0U);
        int64_t jLo = 0, jHi = lastQuad;
        span(rowA, ea, biasBC, jLo, jHi);
        span(rowB, eb, biasCA, jLo, jHi);
        span(rowC, ec, biasAB, jLo, jHi);
        if (jLo > jHi) continue;
        int64_t wa = rowA + 2 * jLo * ea.dx, wb = rowB + 2 * jLo * eb.dx, wc = rowC + 2 * jLo * ec.dx;
        const int64_t qxEnd = qx0 + 2 * jHi;
        for (int64_t qx = qx0 + 2 * jLo; qx <= qxEnd; qx += 2, wa += 2 * ea.dx, wb += 2 * eb.dx, wc += 2 * ec.dx) {
            const unsigned inBox = rows & ((inside(qx, box.x0, box.x1) ? 5U : 0U) | (inside(qx + 1, box.x0, box.x1) ? 10U : 0U));
            // Pixel k of the quad: (qx + (k & 1), qy + (k >> 1)).
            const std::array<int64_t, 4> qa = {wa, wa + ea.dx, wa + ea.dy, wa + ea.dx + ea.dy};
            const std::array<int64_t, 4> qb = {wb, wb + eb.dx, wb + eb.dy, wb + eb.dx + eb.dy};
            const std::array<int64_t, 4> qc = {wc, wc + ec.dx, wc + ec.dy, wc + ec.dx + ec.dy};
            unsigned mask = 0;
            for (unsigned k = 0; k < 4; ++k) {
                if (qa[k] - biasBC >= 0 && qb[k] - biasCA >= 0 && qc[k] - biasAB >= 0) mask |= 1U << k;
            }
            mask &= inBox;
            if (!mask) continue;
            for (unsigned k = 0; k < 4; ++k) {
                w[k] = swapped ? std::array<int64_t, 3>{qa[k], qc[k], qb[k]} : std::array<int64_t, 3>{qa[k], qb[k], qc[k]};
            }
            quad(static_cast<uint32_t>(qx), static_cast<uint32_t>(qy), mask, std::as_const(w), area);
        }
    }
}

}  // namespace ps5v::gpu
