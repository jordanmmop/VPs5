#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "gpu/CommandProcessor.h"
#include "gpu/Png.h"
#include "gpu/SoftwareGpu.h"
#include "gpu/VulkanGpu.h"
#include "GpuTestSupport.h"

using namespace ps5v;
using namespace ps5v::gpu;
using namespace ps5v::gpu::test;

namespace {

std::unique_ptr<CommandProcessor> reference() { return CommandProcessor::create(Mode::Reference).value(); }

// PS5V_GPU_SCENES=N for a longer campaign (default 12 random scenes per test).
int sceneCount() {
    const char* env = std::getenv("PS5V_GPU_SCENES");
    return env ? std::max(1, std::atoi(env)) : 12;
}

std::string vulkanUnavailable() {
    auto v = VulkanGpu::create();
    return v ? std::string{} : v.error();
}

}  // namespace

// ---------------------------------------------------------------------------
// Format: every malformed packet is refused explicitly, the ones before it run.
// ---------------------------------------------------------------------------
TEST(GpuCommandsTest, MalformedPacketsAreRefusedExplicitly) {
    FakeGuest g;
    struct Case {
        const char* what;
        Builder b;
        int64_t code;
        const char* message;
    };
    std::vector<Case> cases;
    cases.push_back({"opcode inconnu", Builder{}.raw({header(0x42, 0)}), kErrInvalid, "opcode 0x42 inconnu"});
    cases.push_back({"paquet tronque", Builder{}.raw({header(op::Clear, 6), 0, 0}), kErrInvalid, "tronque"});
    cases.push_back({"surface hors limites", Builder{}.create(16, 8, 8), kErrInvalid, "surface 16 hors limites"});
    cases.push_back({"taille nulle", Builder{}.create(0, 0, 8), kErrInvalid, "taille de surface 0x8 invalide"});
    cases.push_back({"trop grande", Builder{}.create(0, 4096, 8), kErrInvalid, "invalide"});
    cases.push_back({"recreation", Builder{}.create(1, 8, 8).create(1, 8, 8), kErrInvalid, "surface 1 deja creee"});
    cases.push_back({"surface inexistante", Builder{}.clear(3, {0, 0, 1, 1}, 0), kErrInvalid, "surface 3 inexistante"});
    cases.push_back({"rectangle hors surface", Builder{}.create(0, 8, 8).clear(0, {4, 4, 5, 1}, 0), kErrInvalid,
                     "rectangle hors de la surface 0"});
    cases.push_back({"rectangle vide", Builder{}.create(0, 8, 8).clear(0, {0, 0, 0, 1}, 0), kErrInvalid, "rectangle"});
    cases.push_back({"copie chevauchante", Builder{}.create(0, 8, 8).copy(0, {0, 0, 4, 4}, 0, 2, 2), kErrInvalid,
                     "se chevauchent"});
    cases.push_back({"mauvais nombre de mots", Builder{}.raw({header(op::CreateSurface, 2), 0, 8}), kErrInvalid,
                     "3 mots attendus, 2 recus"});
    cases.push_back({"pas de ligne trop petit", Builder{}.create(0, 8, 8).transfer(op::Upload, 0, {0, 0, 4, 1}, kBase, 8),
                     kErrInvalid, "pas de ligne"});
    cases.push_back({"pixels illisibles", Builder{}.create(0, 8, 8).transfer(op::Upload, 0, {0, 0, 4, 1}, 0x10, 16),
                     kErrFault, "illisibles"});
    cases.push_back({"sommets pas multiple de 3", Builder{}.create(0, 8, 8).draw(0, 0, 4, kBase), kErrInvalid, "multiple de 3"});
    cases.push_back({"mode de couleur", Builder{}.create(0, 8, 8).draw(0, 2, 3, kBase), kErrInvalid, "mode de couleur 2"});
    for (Case& c : cases) {
        auto p = reference();
        FakeGuest guest;
        EXPECT_EQ(submit(*p, guest, c.b), c.code) << c.what;
        const GpuReport r = p->report();
        ASSERT_EQ(r.errors.size(), 1U) << c.what;
        EXPECT_NE(r.errors[0].find(c.message), std::string::npos) << c.what << " : " << r.errors[0];
        EXPECT_EQ(r.rejected, 1U);
    }
    // A vertex outside [-2048, 2048) pixels is refused (and named).
    auto p = reference();
    const Vertex bad[3] = {{0, 0, 0}, {2048 * 16, 0, 0}, {0, 16, 0}};
    const uint64_t at = g.put(bad, sizeof(bad));
    EXPECT_EQ(submit(*p, g, Builder{}.create(0, 8, 8).draw(0, 0, 3, at)), kErrInvalid);
    EXPECT_NE(p->report().errors.at(0).find("sommet 1 (32768/16, 0/16) hors de [-2048, 2048)"), std::string::npos);
    // Size of the buffer.
    EXPECT_EQ(p->submit(g.access(), kBase, 6), kErrInvalid);
    EXPECT_EQ(p->submit(g.access(), 0x10, 8), kErrFault);
}

// ---------------------------------------------------------------------------
// Reference renderer: the fill rule
// ---------------------------------------------------------------------------
// A mesh of triangles that tiles a rectangle covers every pixel exactly once,
// whatever the vertex positions (shared edges and centres on edges included).
TEST(GpuSoftwareTest, TrianglesThatTileAnAreaCoverEachPixelExactlyOnce) {
    Rng rng(12345);
    for (int trial = 0; trial < 20; ++trial) {
        const int cols = 7, rows = 5, cell = 16 * 9;  // 9-pixel cells, 1/16 pixel grid
        std::vector<Vertex> grid;
        for (int y = 0; y <= rows; ++y) {
            for (int x = 0; x <= cols; ++x) {
                // Inner vertices move by up to +-3.5 pixels; some sit exactly on pixel centres.
                const bool inner = x > 0 && x < cols && y > 0 && y < rows;
                int jx = 0, jy = 0;
                if (inner) {
                    jx = static_cast<int>(rng() % 113) - 56;
                    jy = static_cast<int>(rng() % 113) - 56;
                    if (rng() % 3 == 0) {
                        jx = (jx / 16) * 16 + 8;
                        jy = (jy / 16) * 16 + 8;
                    }
                }
                grid.push_back({x * cell + jx + 16 * 4, y * cell + jy + 16 * 4, 0});
            }
        }
        std::vector<int> coverage(100 * 100, 0);
        auto at = [&](int x, int y) { return grid[static_cast<std::size_t>(y * (cols + 1) + x)]; };
        for (int y = 0; y < rows; ++y) {
            for (int x = 0; x < cols; ++x) {
                const bool flip = (x + y + trial) % 2;  // both diagonals, both windings
                const Vertex a = at(x, y), b = at(x + 1, y), c = at(x + 1, y + 1), d = at(x, y + 1);
                const Vertex t[2][3] = {{a, b, flip ? c : d}, {flip ? a : b, c, d}};
                for (const auto& tri : t) {
                    const bool reverse = (x * 3 + y) % 2;
                    SoftwareGpu::rasterize(tri[0], reverse ? tri[2] : tri[1], reverse ? tri[1] : tri[2], 100, 100,
                                           [&](uint32_t px, uint32_t py, int64_t, int64_t, int64_t, int64_t) {
                                               ++coverage[py * 100 + px];
                                           });
                }
            }
        }
        // Inside the mesh (away from its jittered border): exactly once.
        for (int py = 4 + 9; py < 4 + rows * 9 - 9; ++py) {
            for (int px = 4 + 9; px < 4 + cols * 9 - 9; ++px) {
                ASSERT_EQ(coverage[static_cast<std::size_t>(py * 100 + px)], 1) << "pixel " << px << "," << py << " essai " << trial;
            }
        }
        for (int v : coverage) ASSERT_LE(v, 1);
    }
}

// v0.15: the pixels of a triangle drawn tile by tile (rasterizeBox) are those of the whole surface, with the same
// weights, for tiles of every size and position (random triangles in 1/256 pixel, partly outside the surface).
TEST(GpuSoftwareTest, TilesCoverTheSamePixelsWithTheSameWeights) {
    using Pixel = std::array<int64_t, 6>;
    std::mt19937 rng(2015);
    const uint32_t w = 61, h = 47;
    uint64_t pixels = 0;
    for (int t = 0; t < 300; ++t) {
        auto coord = [&](uint32_t size) { return static_cast<int32_t>(rng() % ((size + 20) * 256)) - 10 * 256; };
        const Vertex a{coord(w), coord(h), 0}, b{coord(w), coord(h), 0}, c{coord(w), coord(h), 0};
        std::vector<Pixel> whole;
        SoftwareGpu::rasterize(a, b, c, w, h, [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
            whole.push_back({x, y, wa, wb, wc, area});
        }, 8);
        for (uint32_t tile : {1U, 5U, 8U, 16U, 64U}) {
            std::vector<Pixel> tiled;
            for (uint32_t y0 = 0; y0 < h; y0 += tile) {
                for (uint32_t x0 = 0; x0 < w; x0 += tile) {
                    const SoftwareGpu::Box box{x0, y0, std::min(w, x0 + tile), std::min(h, y0 + tile)};
                    std::vector<Pixel> in;
                    SoftwareGpu::rasterizeBox(a, b, c, box, [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
                        EXPECT_TRUE(x >= box.x0 && x < box.x1 && y >= box.y0 && y < box.y1);
                        in.push_back({x, y, wa, wb, wc, area});
                    }, 8);
                    // Inside a tile: rows, then columns, as on the whole surface.
                    EXPECT_TRUE(std::is_sorted(in.begin(), in.end(), [](const Pixel& p, const Pixel& q) {
                        return std::pair(p[1], p[0]) < std::pair(q[1], q[0]);
                    }));
                    tiled.insert(tiled.end(), in.begin(), in.end());
                }
            }
            std::sort(tiled.begin(), tiled.end(), [](const Pixel& p, const Pixel& q) { return std::pair(p[1], p[0]) < std::pair(q[1], q[0]); });
            EXPECT_EQ(tiled, whole) << "triangle " << t << ", tuiles de " << tile;
        }
        pixels += whole.size();
    }
    EXPECT_GT(pixels, 50000U);
}

// Centres exactly on an edge: top and left edges are inside, bottom and right are not.
TEST(GpuSoftwareTest, TopLeftRuleDecidesCentresOnEdges) {
    auto covered = [](Vertex a, Vertex b, Vertex c) {
        std::vector<std::pair<uint32_t, uint32_t>> out;
        SoftwareGpu::rasterize(a, b, c, 16, 16, [&](uint32_t x, uint32_t y, int64_t, int64_t, int64_t, int64_t) {
            out.emplace_back(x, y);
        });
        return out;
    };
    // Square [0.5, 4.5] x [0.5, 4.5] as two triangles: centres of pixels 0..4 lie on its border.
    // Pixels (0..3, 0..3) are inside: top row and left column (on the edges) included, row 4 and column 4 not.
    const int lo = 8, hi = 4 * 16 + 8;
    auto a = covered({lo, lo, 0}, {hi, lo, 0}, {hi, hi, 0});
    auto b = covered({lo, lo, 0}, {hi, hi, 0}, {lo, hi, 0});
    std::map<std::pair<uint32_t, uint32_t>, int> count;
    for (auto p : a) ++count[p];
    for (auto p : b) ++count[p];
    EXPECT_EQ(count.size(), 16U);
    for (uint32_t y = 0; y < 4; ++y) {
        for (uint32_t x = 0; x < 4; ++x) EXPECT_EQ(count[std::make_pair(x, y)], 1) << x << "," << y;
    }
    EXPECT_EQ(count.count({4, 0}), 0U);
    EXPECT_EQ(count.count({0, 4}), 0U);
    // Degenerate triangles draw nothing.
    EXPECT_TRUE(covered({0, 0, 0}, {64, 64, 0}, {128, 128, 0}).empty());
}

TEST(GpuSoftwareTest, CommandsGiveTheExpectedPixels) {
    FakeGuest g;
    auto p = reference();
    // 4x2 pattern uploaded, copied, read back; a clear in the middle.
    const uint32_t pattern[8] = {0xFF0000FF, 0xFF00FF00, 0xFFFF0000, 0xFFFFFFFF,
                                 0x80000000, 0x01020304, 0xA0B0C0D0, 0x00000000};
    const uint64_t src = g.put(pattern, sizeof(pattern));
    const uint64_t dst = g.put(std::vector<uint8_t>(16 * 8 * 4).data(), 16 * 8 * 4);
    Builder b;
    b.create(2, 16, 8).transfer(op::Upload, 2, {0, 0, 4, 2}, src, 16).copy(2, {0, 0, 4, 2}, 2, 10, 5)
        .clear(2, {5, 0, 2, 8}, 0x11223344).transfer(op::Download, 2, {0, 0, 16, 8}, dst, 64);
    ASSERT_EQ(submit(*p, g, b), 0);
    uint32_t img[16 * 8];
    std::memcpy(img, g.bytes.data() + (dst - kBase), sizeof(img));
    EXPECT_EQ(img[0], 0xFF0000FFU);
    EXPECT_EQ(img[16 + 1], 0x01020304U);
    EXPECT_EQ(img[5 * 16 + 10], 0xFF0000FFU);   // copy
    EXPECT_EQ(img[6 * 16 + 12], 0xA0B0C0D0U);
    EXPECT_EQ(img[3 * 16 + 6], 0x11223344U);    // clear
    EXPECT_EQ(img[3 * 16 + 7], 0U);             // untouched: zero
    const GpuReport r = p->report();
    EXPECT_EQ(r.packets, 5U);
    EXPECT_EQ(r.uploadedBytes, 32U);
    EXPECT_EQ(r.downloadedBytes, 512U);
}

// Interpolated colours: the exact mean of the vertices, rounded to nearest.
TEST(GpuSoftwareTest, InterpolatedColoursAreExactMeans) {
    SoftwareGpu s;
    s.createSurface(0, 8, 8);
    // Right triangle with red 0 at (0,0) and 255 at (8,0), (0,8): along the
    // diagonal centres the weights are exact fractions.
    const Vertex v[3] = {{0, 0, 0xFF000000}, {8 * 16, 0, 0xFF0000FF}, {0, 8 * 16, 0xFF0000FF}};
    s.draw(0, v, Shading::Smooth);
    const auto img = s.image(0);
    // Pixel (0,0): centre (0.5, 0.5): weights b = 0.5/8, c = 0.5/8 -> 255 * 1/8 = 31.875 -> 32.
    EXPECT_EQ(img[0], 32);
    // Pixel (3,0): centre (3.5, 0.5): b = 3.5/8, c = 0.5/8 -> 255 * 0.5 = 127.5 -> 128 (halves up).
    EXPECT_EQ(img[3 * 4], 128);
    EXPECT_EQ(img[3], 255);  // alpha
}

TEST(GpuSoftwareTest, PngFilesAreWellFormed) {
    const std::vector<uint8_t> px(3 * 2 * 4, 0x7F);
    const auto png = encodePng(3, 2, px);
    ASSERT_GT(png.size(), 60U);
    EXPECT_EQ(std::memcmp(png.data(), "\x89PNG\r\n\x1a\n", 8), 0);
    EXPECT_EQ(std::memcmp(png.data() + 12, "IHDR", 4), 0);
    EXPECT_EQ(std::memcmp(png.data() + png.size() - 8, "IEND", 4), 0);
}

// ---------------------------------------------------------------------------
// Vulkan against the reference, pixel by pixel
// ---------------------------------------------------------------------------
namespace {

// Random scene: clears, uploads, copies and triangles (1/16 pixel positions,
// many on pixel centres and shared edges), on several surfaces.
Builder randomScene(FakeGuest& g, Rng& rng, uint32_t shadingMask) {
    Builder b;
    const uint32_t sizes[3][2] = {{256, 256}, {320, 180}, {67, 131}};
    for (uint32_t id = 0; id < 3; ++id) b.create(id, sizes[id][0], sizes[id][1]);
    for (int step = 0; step < 40; ++step) {
        const uint32_t id = rng() % 3, w = sizes[id][0], h = sizes[id][1];
        switch (rng() % 5) {
            case 0: {
                const uint32_t x = rng() % w, y = rng() % h;
                b.clear(id, {x, y, 1 + rng() % (w - x), 1 + rng() % (h - y)}, static_cast<uint32_t>(rng()));
                break;
            }
            case 1: {
                const uint32_t rw = 1 + rng() % 40, rh = 1 + rng() % 40;
                std::vector<uint32_t> px(rw * rh);
                for (auto& v : px) v = static_cast<uint32_t>(rng());
                const uint64_t at = g.put(px.data(), px.size() * 4);
                const uint32_t x = rng() % (w - std::min(w, rw) + 1), y = rng() % (h - std::min(h, rh) + 1);
                if (rw <= w && rh <= h) b.transfer(op::Upload, id, {x, y, rw, rh}, at, rw * 4);
                break;
            }
            case 2: {
                const uint32_t dst = (id + 1) % 3, rw = 1 + rng() % std::min(w, sizes[dst][0]),
                               rh = 1 + rng() % std::min(h, sizes[dst][1]);
                b.copy(id, {rng() % (w - rw + 1), rng() % (h - rh + 1), rw, rh}, dst, rng() % (sizes[dst][0] - rw + 1),
                       rng() % (sizes[dst][1] - rh + 1));
                break;
            }
            default: {
                const uint32_t n = 3 * (1 + rng() % 12);
                std::vector<Vertex> v(n);
                for (auto& x : v) {
                    // Coordinates in 1/16 pixel around (and beyond) the surface, often on centres or integers.
                    auto coord = [&](uint32_t extent) {
                        int c = static_cast<int>(rng() % ((extent + 40) * 16)) - 20 * 16;
                        switch (rng() % 3) {
                            case 0: c = (c / 16) * 16 + 8; break;  // pixel centre
                            case 1: c = (c / 16) * 16; break;      // pixel corner
                            default: break;
                        }
                        return c;
                    };
                    x = {coord(w), coord(h), static_cast<uint32_t>(rng())};
                }
                const uint64_t at = g.put(v.data(), v.size() * sizeof(Vertex));
                b.draw(id, (shadingMask >> (rng() % 2)) & 1, n, at);
                break;
            }
        }
    }
    return b;
}

}  // namespace

TEST(GpuVulkanTest, FlatScenesAreIdenticalPixelByPixel) {
    if (const std::string why = vulkanUnavailable(); !why.empty()) GTEST_SKIP() << why;
    Rng rng(2026);
    uint64_t compared = 0;
    const int scenes = sceneCount();
    for (int scene = 0; scene < scenes; ++scene) {
        FakeGuest g;
        auto p = CommandProcessor::create(Mode::Compare).value();
        ASSERT_EQ(submit(*p, g, randomScene(g, rng, 0)), 0);
        const GpuReport r = p->report();
        EXPECT_EQ(r.differingPixels, 0U) << "scene " << scene;
        for (const auto& s : r.surfaces) EXPECT_EQ(s.differing, 0U) << "scene " << scene << " surface " << s.id;
        compared += r.comparedPixels;
    }
    std::cout << std::format("[ gpu ] {} scenes aleatoires (aplats) : {} pixels compares, tous identiques\n", scenes, compared);
}

TEST(GpuVulkanTest, InterpolatedColoursDifferByAtMostOneStep) {
    if (const std::string why = vulkanUnavailable(); !why.empty()) GTEST_SKIP() << why;
    Rng rng(77);
    uint64_t compared = 0, differing = 0;
    unsigned worst = 0;
    const int scenes = sceneCount();
    for (int scene = 0; scene < scenes; ++scene) {
        FakeGuest g;
        auto p = CommandProcessor::create(Mode::Compare).value();
        ASSERT_EQ(submit(*p, g, randomScene(g, rng, 3)), 0);
        const GpuReport r = p->report();
        EXPECT_EQ(r.differingPixelsExact, 0U) << "scene " << scene << " : ecart hors des couleurs interpolees";
        EXPECT_LE(r.maxDifference, 1U) << "scene " << scene;
        compared += r.comparedPixels;
        differing += r.differingPixels;
        worst = std::max(worst, r.maxDifference);
    }
    std::cout << std::format("[ gpu ] {} scenes aleatoires (interpolees) : {} pixels compares, {} differents, ecart max {}\n",
                             scenes, compared, differing, worst);
}
