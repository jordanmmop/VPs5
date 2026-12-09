#include "gpu/SoftwareGpu.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>

namespace ps5v::gpu {

std::string_view opcodeName(uint8_t opcode) {
    switch (opcode) {
        case op::Nop: return "NOP";
        case op::CreateSurface: return "CREATE_SURFACE";
        case op::Clear: return "CLEAR";
        case op::Copy: return "COPY";
        case op::Upload: return "UPLOAD";
        case op::Download: return "DOWNLOAD";
        case op::Draw: return "DRAW";
        case op::LoadProgram: return "LOAD_PROGRAM";
        case op::DrawProgram: return "DRAW_PROGRAM";
        case op::Present: return "PRESENT";
        case op::LoadRdna: return "LOAD_RDNA";
        case op::LoadRdnaCs: return "LOAD_RDNA_CS";
        case op::DispatchRdna: return "DISPATCH_RDNA";
        case op::LoadRdnaVs: return "LOAD_RDNA_VS";
        case op::LoadRdnaPs: return "LOAD_RDNA_PS";
        case op::DrawRdna: return "DRAW_RDNA";
        case op::DrawRdna3d: return "DRAW_RDNA_3D";
        case op::DrawRdnaMrt: return "DRAW_RDNA_MRT";
        default: return "?";
    }
}

void SoftwareGpu::createSurface(unsigned id, uint32_t width, uint32_t height) {
    Surface& s = surfaces_[id];
    s.width = width;
    s.height = height;
    s.pixels.assign(std::size_t{width} * height * 4, 0);
}

void SoftwareGpu::clear(unsigned id, const Rect& r, uint32_t rgba) {
    Surface& s = surfaces_[id];
    uint8_t px[4];
    std::memcpy(px, &rgba, 4);
    for (uint32_t y = r.y; y < r.y + r.h; ++y) {
        uint8_t* row = s.pixels.data() + (std::size_t{y} * s.width + r.x) * 4;
        for (uint32_t x = 0; x < r.w; ++x) std::memcpy(row + 4 * x, px, 4);
    }
}

void SoftwareGpu::copy(unsigned src, const Rect& r, unsigned dst, uint32_t dx, uint32_t dy) {
    const Surface& a = surfaces_[src];
    Surface& b = surfaces_[dst];
    for (uint32_t y = 0; y < r.h; ++y) {
        std::memmove(b.pixels.data() + (std::size_t{dy + y} * b.width + dx) * 4,
                     a.pixels.data() + (std::size_t{r.y + y} * a.width + r.x) * 4, std::size_t{r.w} * 4);
    }
}

void SoftwareGpu::upload(unsigned id, const Rect& r, std::span<const uint8_t> pixels) {
    Surface& s = surfaces_[id];
    for (uint32_t y = 0; y < r.h; ++y) {
        std::memcpy(s.pixels.data() + (std::size_t{r.y + y} * s.width + r.x) * 4, pixels.data() + std::size_t{y} * r.w * 4,
                    std::size_t{r.w} * 4);
    }
}

void SoftwareGpu::download(unsigned id, const Rect& r, std::span<uint8_t> out) {
    const Surface& s = surfaces_[id];
    for (uint32_t y = 0; y < r.h; ++y) {
        std::memcpy(out.data() + std::size_t{y} * r.w * 4, s.pixels.data() + (std::size_t{r.y + y} * s.width + r.x) * 4,
                    std::size_t{r.w} * 4);
    }
}

void SoftwareGpu::draw(unsigned id, std::span<const Vertex> vertices, Shading shading) {
    Surface& s = surfaces_[id];
    for (std::size_t i = 0; i + 2 < vertices.size(); i += 3) {
        const Vertex &a = vertices[i], &b = vertices[i + 1], &c = vertices[i + 2];
        uint8_t ca[4], cb[4], cc[4];
        std::memcpy(ca, &a.rgba, 4);
        std::memcpy(cb, &b.rgba, 4);
        std::memcpy(cc, &c.rgba, 4);
        rasterize(a, b, c, s.width, s.height, [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
            uint8_t* p = s.pixels.data() + (std::size_t{y} * s.width + x) * 4;
            if (shading == Shading::Flat) {  // provoking vertex: the first one
                std::memcpy(p, ca, 4);
                return;
            }
            for (int k = 0; k < 4; ++k) {  // exact weighted mean, rounded to nearest (halves up)
                const int64_t num = wa * ca[k] + wb * cb[k] + wc * cc[k];
                p[k] = static_cast<uint8_t>((2 * num + area) / (2 * area));
            }
        });
    }
}

std::vector<uint8_t> SoftwareGpu::image(unsigned id) { return surfaces_[id].pixels; }

void SoftwareGpu::loadProgram(unsigned id, const ShaderProgram& program) {
    programs_[id] = program;
    isRdna_[id] = false;
}

void SoftwareGpu::loadRdnaProgram(unsigned id, const RdnaProgram& program) {
    rdna_[id] = program;
    isRdna_[id] = true;
}

// RDNA 2 program: the pixels of each triangle, in raster order, run in waves of up to 32 lanes.
void SoftwareGpu::drawRdna(const ProgramDraw& d, std::span<const Vertex> vertices) {
    Surface& s = surfaces_[d.surface];
    const RdnaProgram& program = rdna_[d.program];
    ShaderTextures textures;
    for (unsigned k = 0; k < kTextureSlots; ++k) {
        if (d.textures[k] == kNoTexture) continue;
        textures.width[k] = surfaces_[d.textures[k]].width;
        textures.height[k] = surfaces_[d.textures[k]].height;
    }
    textures.texel = [&](unsigned slot, uint32_t x, uint32_t y) {
        const Surface& t = surfaces_[d.textures[slot]];
        uint32_t v = 0;
        std::memcpy(&v, t.pixels.data() + (std::size_t{y} * t.width + x) * 4, 4);
        return v;
    };
    std::vector<ShaderPixel> pixels;
    std::vector<uint32_t> colours;
    for (std::size_t i = 0; i + 2 < vertices.size(); i += 3) {
        const Vertex &a = vertices[i], &b = vertices[i + 1], &c = vertices[i + 2];
        pixels.clear();
        rasterize(a, b, c, s.width, s.height, [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
            ShaderPixel in;
            in.x = x;
            in.y = y;
            in.triangle = static_cast<uint32_t>(i / 3);
            in.flat = a.rgba;
            in.constants = d.constants;
            for (unsigned k = 0; k < 4; ++k) {
                const double num = static_cast<double>(wa) * ((a.rgba >> (8 * k)) & 0xFF) +
                                   static_cast<double>(wb) * ((b.rgba >> (8 * k)) & 0xFF) +
                                   static_cast<double>(wc) * ((c.rgba >> (8 * k)) & 0xFF);
                in.smooth[k] = static_cast<float>(num / (static_cast<double>(area) * 255.0));
            }
            pixels.push_back(in);
        });
        colours.resize(pixels.size());
        for (std::size_t p = 0; p < pixels.size(); p += rdnaLanes_) {
            const std::size_t n = std::min<std::size_t>(rdnaLanes_, pixels.size() - p);
            const std::string why = runRdnaWave(program, std::span(pixels).subspan(p, n), textures, std::span(colours).subspan(p, n));
            if (!why.empty()) throw std::runtime_error("programme RDNA 2 " + std::to_string(d.program) + " : " + why);
        }
        for (std::size_t p = 0; p < pixels.size(); ++p) {
            std::memcpy(s.pixels.data() + (std::size_t{pixels[p].y} * s.width + pixels[p].x) * 4, &colours[p], 4);
        }
    }
}

void SoftwareGpu::drawProgram(const ProgramDraw& d, std::span<const Vertex> vertices) {
    if (isRdna_[d.program]) {
        drawRdna(d, vertices);
        return;
    }
    Surface& s = surfaces_[d.surface];
    const ShaderProgram& program = programs_[d.program];
    ShaderTextures textures;
    for (unsigned k = 0; k < kTextureSlots; ++k) {
        if (d.textures[k] == kNoTexture) continue;
        textures.width[k] = surfaces_[d.textures[k]].width;
        textures.height[k] = surfaces_[d.textures[k]].height;
    }
    textures.texel = [&](unsigned slot, uint32_t x, uint32_t y) {
        const Surface& t = surfaces_[d.textures[slot]];
        uint32_t v = 0;
        std::memcpy(&v, t.pixels.data() + (std::size_t{y} * t.width + x) * 4, 4);
        return v;
    };
    ShaderPixel in;
    in.constants = d.constants;
    for (std::size_t i = 0; i + 2 < vertices.size(); i += 3) {
        const Vertex &a = vertices[i], &b = vertices[i + 1], &c = vertices[i + 2];
        in.triangle = static_cast<uint32_t>(i / 3);
        in.flat = a.rgba;
        rasterize(a, b, c, s.width, s.height, [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
            in.x = x;
            in.y = y;
            if (program.usesFloat) {  // interpolated colour: exact mean, rounded once to float
                for (unsigned k = 0; k < 4; ++k) {
                    const double num = static_cast<double>(wa) * ((a.rgba >> (8 * k)) & 0xFF) +
                                       static_cast<double>(wb) * ((b.rgba >> (8 * k)) & 0xFF) +
                                       static_cast<double>(wc) * ((c.rgba >> (8 * k)) & 0xFF);
                    in.smooth[k] = static_cast<float>(num / (static_cast<double>(area) * 255.0));
                }
            }
            const ShaderResult r = runShader(program, in, textures);
            if (!r.discarded) std::memcpy(s.pixels.data() + (std::size_t{y} * s.width + x) * 4, &r.colour, 4);
        });
    }
}

// Compute dispatch (v0.11): the interpreter runs every group in order (x fastest) on the bytes of the
// bound surfaces.
void SoftwareGpu::dispatchRdna(const RdnaDispatch& d) {
    std::array<RdnaBuffer, kRdnaBufferSlots> buffers{};
    for (unsigned k = 0; k < kRdnaBufferSlots; ++k) {
        if (d.buffers[k] != kNoBuffer) buffers[k].bytes = std::span<uint8_t>(surfaces_[d.buffers[k]].pixels);
    }
    for (uint32_t z = 0; z < d.groups[2]; ++z) {
        for (uint32_t y = 0; y < d.groups[1]; ++y) {
            for (uint32_t x = 0; x < d.groups[0]; ++x) {
                const std::string why = runRdnaGroup(rdna_[d.program], {x, y, z}, d.size, buffers);
                if (!why.empty()) {
                    throw std::runtime_error(std::format("programme RDNA 2 {} (groupe {}, {}, {}) : {}", d.program, x, y, z, why));
                }
            }
        }
    }
}

namespace {
// Distance of a clip-space point to a clipping plane (0 z, 1 w - z, 2..5 the guard band 2w -+ x, 2w -+ y) and
// to a plane of the view volume (same order, x and y against w), in double.
double clipDistance(const std::array<float, 4>& p, int plane, bool guardBand) {
    const double x = p[0], y = p[1], z = p[2], w = p[3];
    const double g = guardBand ? 2.0 * w : w;
    switch (plane) {
        case 0: return z;
        case 1: return w - z;
        case 2: return g - x;
        case 3: return x + g;
        case 4: return g - y;
        default: return y + g;
    }
}
}  // namespace

std::vector<SoftwareGpu::ClipVertex> SoftwareGpu::clipTriangle(const std::array<ClipVertex, 3>& triangle, Clip& outcome, bool guardBand) {
    outcome = Clip::Rejected;
    for (int plane = 0; plane < 6; ++plane) {
        bool allOut = true;
        for (const ClipVertex& v : triangle) allOut = allOut && clipDistance(v.pos, plane, false) < 0.0;
        if (allOut) return {};
    }
    // Point of the edge inside -> outside where the distance is 0.
    auto intersect = [&](const ClipVertex& in, const ClipVertex& out, int plane) {
        const double di = clipDistance(in.pos, plane, guardBand), dout = clipDistance(out.pos, plane, guardBand);
        const double t = di / (di - dout);
        ClipVertex v;
        for (unsigned c = 0; c < 4; ++c) {
            const double a = in.pos[c], b = out.pos[c];
            const double diff = b - a;
            const double step = t * diff;
            v.pos[c] = static_cast<float>(a + step);
        }
        for (unsigned c = 0; c < 3; ++c) {
            const double diff = out.weights[c] - in.weights[c];
            const double step = t * diff;
            v.weights[c] = in.weights[c] + step;
        }
        return v;
    };
    std::vector<ClipVertex> poly(triangle.begin(), triangle.end());
    bool clipped = false;
    for (int plane = 0; plane < 6; ++plane) {
        auto inside = [&](const ClipVertex& v) { return clipDistance(v.pos, plane, guardBand) >= 0.0; };
        if (std::all_of(poly.begin(), poly.end(), inside)) continue;
        clipped = true;
        std::vector<ClipVertex> out;
        for (std::size_t i = 0; i < poly.size(); ++i) {
            const ClipVertex& a = poly[i];
            const ClipVertex& b = poly[(i + 1) % poly.size()];
            const bool aIn = inside(a), bIn = inside(b);
            if (aIn) out.push_back(a);
            if (aIn != bIn) out.push_back(aIn ? intersect(a, b, plane) : intersect(b, a, plane));
        }
        if (out.size() < 3) return {};
        poly = std::move(out);
    }
    outcome = clipped ? Clip::Clipped : Clip::Inside;
    return poly;
}

bool SoftwareGpu::usesGuardBand(const RdnaDraw& d) { return d.depth == kNoBuffer && std::popcount(d.targetMask()) == 1; }

bool SoftwareGpu::frontFacing(const std::array<std::array<float, 2>, 3>& xy, bool frontClockwise) {
    const float ex = xy[0][0] - xy[2][0], ey = xy[0][1] - xy[2][1];
    const float fx = xy[1][0] - xy[2][0], fy = xy[1][1] - xy[2][1];
    const float a = ex * fy;
    const float b = ey * fx;
    const float det = a - b;
    return frontClockwise ? det > 0.0F : det < 0.0F;
}

uint32_t SoftwareGpu::blendPixel(uint32_t source, uint32_t destination) {
    const uint32_t a = source >> 24;
    auto div255 = [](uint32_t n) { return (2 * n + 255) / 510; };  // nearest integer to n / 255 (no tie)
    uint32_t out = 0;
    for (unsigned k = 0; k < 3; ++k) {
        const uint32_t s = (source >> (8 * k)) & 0xFF, dst = (destination >> (8 * k)) & 0xFF;
        out |= div255(s * a + dst * (255 - a)) << (8 * k);
    }
    const uint32_t da = destination >> 24;
    return out | div255(a * 255 + da * (255 - a)) << 24;
}

unsigned SoftwareGpu::defaultThreads() {
    const unsigned n = std::thread::hardware_concurrency();
    return std::clamp(n == 0 ? 1U : n, 1U, 8U);
}

// Graphics pipeline (v0.12 to v0.15). Vertex shader by waves on the vertex ids (indices or positions); each
// triangle rejected or clipped (clipTriangle: view volume, near and far planes, guard band when usesGuardBand),
// its polygon drawn as a fan (0, k, k + 1); clip coordinates -> pixels (viewport 0, 0, width, height, as Vulkan: (width / 2) * x / w +
// width / 2, y down); facing from these float coordinates (frontFacing), culled sub-triangles counted and left
// out; then 1/256 pixel (to nearest, even); a sub-triangle with a non-finite coordinate or beyond +-8192 pixels
// is left out (cannot happen after the guard band, kept as a safeguard); rasterization with the top-left rule;
// barycentric coordinates at the pixel centre from the exact edge functions, perspective-correct with the w of
// the vertices (doubles), composed with the clipping weights, then float; depth = z / w (float per vertex)
// interpolated without perspective, float, clamped to [0, 1], tested before the pixel shader, or after it when
// the shader exports mrtz (v0.14: its x, NaN -> 0, clamped to [0, 1]; lanes without mrtz keep the interpolated
// depth); pixel shader by waves; a lane that exported nothing is discarded; each bound target k gets mrtk
// converted like OUTF (0 when the lane did not export it), blended on the bytes if asked; depth written for the
// pixels kept.
//
// v0.15: everything up to the facing runs first, in order (the counters); the sub-triangles are
// then sorted into square screen tiles (the ones their bounding box touches), and each tile is drawn on its own
// by one of rdnaThreads_ threads: its sub-triangles in the order of the draw, restricted to its pixels. A tile
// gathers the fragments of consecutive sub-triangles into the same waves until a pixel would come back; then it
// shades and writes what it has gathered first (in order), so every pixel sees the same sequence of depth tests,
// blends and writes as when the sub-triangles are drawn one after the other: the images do not depend on the
// threads nor on the tile size. Only the composition of the waves changes, which no instruction allowed in a
// pixel shader can see except v_readfirstlane (as on a GPU, where it is not fixed either). A wave stopped by an
// error stops its tile; the other tiles are drawn to the end, then the error of the first tile (in row order)
// is reported.
//
// v0.17: the first pass runs on the threads too when the draw is long enough: vertex waves (each writing its own
// vertices), runs of consecutive triangles (each with its own sub-triangles and counters, put back in the order
// of the draw) and binning by bands of tile rows; the lists, counters and errors are those of one thread. The
// quads of a row are bounded by the edge functions (integers) before they are visited; the pixel waves of a
// program that cannot see the other lanes of its quads (RdnaProgram::quadLanes false) hold the shaded pixels
// alone, without helper lanes (setRdnaCompactWaves); the barycentric weights are still computed pixel by pixel
// (each a correctly rounded quotient: an increment from the neighbour would not give the same bits), four
// lanes side by side, in the same order of operations (docs/gpu-rdna.md section 16).
void SoftwareGpu::drawRdnaPipeline(const RdnaDraw& d) {
    const RdnaProgram& vs = rdna_[d.vertexProgram];
    const RdnaProgram& ps = rdna_[d.pixelProgram];
    std::array<Surface*, kRdnaMaxTargets> targets{};
    const Surface* size = nullptr;
    for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
        const uint32_t id = d.target(k);
        if (id == kNoBuffer) continue;
        targets[k] = &surfaces_[id];
        if (!size) size = targets[k];
    }
    Surface* depth = d.depth != kNoBuffer ? &surfaces_[d.depth] : nullptr;
    if (!size) size = depth;
    std::array<RdnaBuffer, kRdnaBufferSlots> buffers{};
    for (unsigned k = 0; k < kRdnaBufferSlots; ++k) {
        if (d.buffers[k] != kNoBuffer) buffers[k].bytes = std::span<uint8_t>(surfaces_[d.buffers[k]].pixels);
    }
    // Vertex of each position of the list: its index (index buffer, little-endian) or the position.
    std::vector<uint32_t>& ids = rdnaIds_;
    ids.resize(d.count);
    for (uint32_t v = 0; v < d.count; ++v) {
        if (d.indices == kNoBuffer) {
            ids[v] = v;
            continue;
        }
        const uint8_t* at = surfaces_[d.indices].pixels.data() + d.indexOffset + std::size_t{v} * (d.index32 ? 4 : 2);
        ids[v] = d.index32 ? uint32_t{at[0]} | uint32_t{at[1]} << 8 | uint32_t{at[2]} << 16 | uint32_t{at[3]} << 24
                           : uint32_t{at[0]} | uint32_t{at[1]} << 8;
    }
    // v0.17: n independent jobs on up to `threads` threads, each taking the next job of a counter; job(i, thread)
    // does not throw. One thread: the jobs in order, on this thread.
    auto parallel = [](std::size_t n, unsigned threads, auto&& job) {
        threads = static_cast<unsigned>(std::min<std::size_t>(threads, std::max<std::size_t>(n, 1)));
        std::atomic<std::size_t> next{0};
        auto work = [&](unsigned thread) {
            for (std::size_t i = next++; i < n; i = next++) job(i, thread);
        };
        std::vector<std::jthread> pool;
        for (unsigned k = 1; k < threads; ++k) pool.emplace_back(work, k);
        work(0);
    };
    // The first pass on several threads only when it is long enough to pay for starting them (about 20 us each).
    auto firstPassThreads = [&](std::size_t items, std::size_t enough) { return items >= enough ? rdnaThreads_ : 1U; };
    std::vector<RdnaExports>& vertices = rdnaVertices_;
    vertices.assign(d.count, RdnaExports{});
    // Vertex shader waves (v0.17: in parallel, each writing its own vertices; the first error in order reported).
    const std::size_t vertexWaves = (std::size_t{d.count} + rdnaLanes_ - 1) / rdnaLanes_;
    std::vector<std::string>& vertexErrors = rdnaVertexErrors_;
    vertexErrors.assign(vertexWaves, std::string{});
    parallel(vertexWaves, firstPassThreads(d.count, 2048), [&](std::size_t k, unsigned) {
        const std::size_t v = k * rdnaLanes_, n = std::min<std::size_t>(rdnaLanes_, d.count - v);
        try {
            vertexErrors[k] = runRdnaVertexWave(vs, std::span(ids).subspan(v, n), buffers, std::span(vertices).subspan(v, n));
        } catch (const std::exception& e) {
            vertexErrors[k] = e.what();
        }
    });
    for (const std::string& why : vertexErrors) {
        if (!why.empty()) throw std::runtime_error(std::format("shader de sommets RDNA 2 {} : {}", d.vertexProgram, why));
    }
    ShaderTextures textures;
    for (unsigned k = 0; k < kTextureSlots; ++k) {
        // v0.15: the sampler of a slot whether or not a texture is bound there (a program can read the sampler of
        // another slot than its texture's: s[8j+4:8j+7]).
        textures.sampler[k] = d.samplers[k] & ((1U << kSamplerBits) - 1);
        if (d.textures[k] == kNoTexture) continue;
        // v0.16: the levels stacked in the surface (checked by the processor); the size given is level 0's.
        const uint32_t levels = samplerLevels(textures.sampler[k]);
        textures.width[k] = surfaces_[d.textures[k]].width;
        textures.height[k] = levels == 1 ? surfaces_[d.textures[k]].height : mipBaseHeight(surfaces_[d.textures[k]].height, levels);
        textures.levels[k] = textures.height[k] ? levels : 1;
        if (!textures.height[k]) textures.width[k] = 0;  // no such chain (refused by the processor): no texture
    }
    textures.texel = [&](unsigned slot, uint32_t x, uint32_t y) {
        const Surface& t = surfaces_[d.textures[slot]];
        uint32_t v = 0;
        std::memcpy(&v, t.pixels.data() + (std::size_t{y} * t.width + x) * 4, 4);
        return v;
    };
    const uint32_t width = size->width, height = size->height;
    const float halfW = 0.5F * static_cast<float>(width), halfH = 0.5F * static_cast<float>(height);
    const bool lateDepth = ps.exportsDepth;  // the depth test needs the shader's depth
    const bool guardBand = usesGuardBand(d);

    // 1. Clipping, fan, facing, 1/256 pixel. v0.17: in runs of consecutive triangles (chunks) on the threads, each
    // with its own triangles, sub-triangles and counters, put back in the order of the draw: the same lists and
    // counters as one triangle after the other.
    using SubTriangle = RdnaSubTriangle;
    const std::size_t triangles = d.count / 3;
    const unsigned passThreads = firstPassThreads(triangles, 1024);
    const std::size_t chunkSize = std::max<std::size_t>(256, (triangles + 4 * passThreads - 1) / (4 * passThreads));
    const std::size_t chunks = (triangles + chunkSize - 1) / chunkSize;
    if (rdnaChunks_.size() < chunks) rdnaChunks_.resize(chunks);
    parallel(chunks, passThreads, [&](std::size_t c, unsigned) {
        RdnaChunk& chunk = rdnaChunks_[c];
        chunk.tris.clear();
        chunk.subs.clear();
        chunk.clip = ClipStats{};
        chunk.error.clear();
        ClipStats& clip = chunk.clip;
        try {
            const std::size_t last = std::min(triangles, (c + 1) * chunkSize);
            for (std::size_t t = 3 * c * chunkSize; t < 3 * last; t += 3) {
                ++clip.triangles;
                const RdnaExports* const tri = &vertices[t];
                std::array<ClipVertex, 3> corners{};
                bool usable = true;
                for (unsigned k = 0; k < 3; ++k) {
                    std::memcpy(corners[k].pos.data(), tri[k].pos.data(), 16);
                    corners[k].weights[k] = 1.0;
                    usable = usable && tri[k].position;
                    for (float v : corners[k].pos) usable = usable && std::isfinite(v);
                }
                if (!usable) {
                    ++clip.dropped;
                    continue;
                }
                Clip outcome = Clip::Rejected;
                const std::vector<ClipVertex> poly = clipTriangle(corners, outcome, guardBand);
                if (outcome == Clip::Rejected) {
                    ++clip.rejected;
                    continue;
                }
                if (outcome == Clip::Clipped) {
                    ++clip.clipped;
                    clip.produced += poly.size() - 2;
                } else {
                    ++clip.inside;
                }
                bool stored = false;
                // Fan of the polygon (the triangle itself when nothing was clipped).
                for (std::size_t f = 1; f + 1 < poly.size(); ++f) {
                    const std::array<const ClipVertex*, 3> sub = {&poly[0], &poly[f], &poly[f + 1]};
                    std::array<std::array<float, 2>, 3> xy{};
                    SubTriangle st;
                    bool visible = true;
                    for (unsigned k = 0; k < 3 && visible; ++k) {
                        const std::array<float, 4>& p = sub[k]->pos;
                        xy[k] = {halfW * (p[0] / p[3]) + halfW, halfH * (p[1] / p[3]) + halfH};
                        visible = p[3] > 0.0F && std::isfinite(xy[k][0]) && std::isfinite(xy[k][1]);
                        const float sx = std::nearbyint(xy[k][0] * 256.0F), sy = std::nearbyint(xy[k][1] * 256.0F);
                        const float limit = 8192.0F * 256.0F;  // +-8192 pixels (the guard band keeps them in [-1024, 3072])
                        visible = visible && std::fabs(sx) < limit && std::fabs(sy) < limit;
                        if (!visible) break;
                        st.screen[k] = {static_cast<int32_t>(sx), static_cast<int32_t>(sy), 0};
                        st.w[k] = p[3];
                        st.zn[k] = p[2] / p[3];  // depth of the vertex: z / w in float
                        st.weights[k] = sub[k]->weights;
                    }
                    if (!visible) {
                        ++clip.dropped;
                        continue;
                    }
                    if (d.cullFront || d.cullBack) {
                        const bool front = frontFacing(xy, d.frontClockwise);
                        if (front ? d.cullFront : d.cullBack) {
                            ++clip.culled;
                            continue;
                        }
                    }
                    if (!stored) {
                        chunk.tris.push_back({tri[0], tri[1], tri[2]});
                        stored = true;
                    }
                    st.triangle = static_cast<uint32_t>(chunk.tris.size() - 1);  // in the chunk, until put back in order
                    // The pixels of its bounding box in the target (conservative: pixel x is covered only if its
                    // centre 256 x + 128 is in [min, max]), for the tiles.
                    const std::array<Vertex, 3>& v = st.screen;
                    const int64_t minX = (int64_t{std::min({v[0].x, v[1].x, v[2].x})} - 128) >> 8;
                    const int64_t maxX = (int64_t{std::max({v[0].x, v[1].x, v[2].x})} - 128) >> 8;
                    const int64_t minY = (int64_t{std::min({v[0].y, v[1].y, v[2].y})} - 128) >> 8;
                    const int64_t maxY = (int64_t{std::max({v[0].y, v[1].y, v[2].y})} - 128) >> 8;
                    st.x0 = static_cast<int32_t>(std::max<int64_t>(minX, 0));
                    st.x1 = static_cast<int32_t>(std::min<int64_t>(maxX, int64_t{width} - 1));
                    st.y0 = static_cast<int32_t>(std::max<int64_t>(minY, 0));
                    st.y1 = static_cast<int32_t>(std::min<int64_t>(maxY, int64_t{height} - 1));
                    chunk.subs.push_back(st);
                }
            }
        } catch (const std::exception& e) {
            chunk.error = e.what();
        }
    });
    std::vector<SubTriangle>& subs = rdnaSubs_;
    subs.clear();
    for (std::size_t c = 0; c < chunks; ++c) {
        const RdnaChunk& chunk = rdnaChunks_[c];
        if (!chunk.error.empty()) throw std::runtime_error(chunk.error);
        clip_.triangles += chunk.clip.triangles;
        clip_.inside += chunk.clip.inside;
        clip_.clipped += chunk.clip.clipped;
        clip_.produced += chunk.clip.produced;
        clip_.rejected += chunk.clip.rejected;
        clip_.dropped += chunk.clip.dropped;
        clip_.culled += chunk.clip.culled;
        for (SubTriangle st : chunk.subs) {
            st.vertices = &chunk.tris[st.triangle];
            subs.push_back(st);
        }
    }

    // 2. Tiles: the sub-triangles whose bounding box touches each one, in order. v0.17: bands of tile rows on the
    // threads, each band filling its own tiles from all the sub-triangles in order.
    const uint32_t tile = rdnaTile_;
    const uint32_t tilesX = (width + tile - 1) / tile, tilesY = (height + tile - 1) / tile;
    std::vector<std::vector<uint32_t>>& bins = rdnaBins_;
    bins.resize(std::size_t{tilesX} * tilesY);
    const unsigned bands = std::min(firstPassThreads(subs.size(), 2048), tilesY);
    parallel(bands, bands, [&](std::size_t band, unsigned) {
        const uint32_t rowFirst = static_cast<uint32_t>(band * tilesY / bands), rowEnd = static_cast<uint32_t>((band + 1) * tilesY / bands);
        for (uint32_t ty = rowFirst; ty < rowEnd; ++ty) {
            for (uint32_t tx = 0; tx < tilesX; ++tx) bins[std::size_t{ty} * tilesX + tx].clear();
        }
        for (uint32_t si = 0; si < subs.size(); ++si) {
            const SubTriangle& st = subs[si];
            if (st.x0 > st.x1 || st.y0 > st.y1) continue;
            const uint32_t ty0 = std::max(static_cast<uint32_t>(st.y0) / tile, rowFirst);
            const uint32_t ty1 = std::min(static_cast<uint32_t>(st.y1) / tile + 1, rowEnd);
            for (uint32_t ty = ty0; ty < ty1; ++ty) {
                for (uint32_t tx = static_cast<uint32_t>(st.x0) / tile; tx <= static_cast<uint32_t>(st.x1) / tile; ++tx) {
                    bins[std::size_t{ty} * tilesX + tx].push_back(si);
                }
            }
        }
    });

    // 3. The tiles, each on its own (in any order, on any thread).
    struct TileResult {
        uint64_t fragments = 0, helpers = 0, waves = 0;
        std::string error;
    };
    // v0.17: whole quads with their helper lanes for a program that can see them (RdnaProgram::quadLanes), the
    // shaded pixels alone otherwise; the same images either way (docs/gpu-rdna.md section 16).
    const bool quads = ps.quadLanes || !compact_;
    const unsigned waveLanes = quads ? rdnaPixelLanes() : rdnaLanes_;
    std::array<unsigned, kRdnaMaxTargets> bound{};  // the colour targets bound, in order
    unsigned boundCount = 0;
    for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
        if (targets[k]) bound[boundCount++] = k;
    }
    const bool earlyTest = depth && d.depthTest && !lateDepth, lateTest = depth && d.depthTest && lateDepth;
    const bool writeDepth = depth && d.depthTest && d.depthWrite;
    std::vector<TileResult> results(bins.size());
    using Scratch = RdnaTileScratch;
    auto drawTile = [&](std::size_t index, Scratch& s) {
        const uint32_t tx = static_cast<uint32_t>(index % tilesX), ty = static_cast<uint32_t>(index / tilesX);
        const Box box{tx * tile, ty * tile, std::min(width, (tx + 1) * tile), std::min(height, (ty + 1) * tile)};
        const uint32_t boxW = box.x1 - box.x0;
        s.pending.assign(std::size_t{boxW} * (box.y1 - box.y0), 0);
        s.fragments.clear();
        s.depths.clear();
        TileResult& r = results[index];
        // Shades and writes the fragments gathered, in order. False: stopped by an error.
        auto flush = [&]() {
            if (s.fragments.empty()) return true;
            // Grown only: each wave resets the exports of its lanes (runRdnaPixelWave), nothing to clear here.
            if (s.out.size() < s.fragments.size()) s.out.resize(s.fragments.size());
            for (std::size_t p = 0; p < s.fragments.size(); p += waveLanes) {
                const std::size_t n = std::min<std::size_t>(waveLanes, s.fragments.size() - p);
                ++r.waves;
                const std::string why = runRdnaPixelWave(ps, std::span(s.fragments).subspan(p, n), textures, d.constants,
                                                         std::span(s.out).subspan(p, n));
                if (!why.empty()) {
                    r.error = std::format("shader de pixels RDNA 2 {} : {}", d.pixelProgram, why);
                    return false;
                }
            }
            for (std::size_t p = 0; p < s.fragments.size(); ++p) {
                const RdnaFragment& frag = s.fragments[p];
                if (!frag.live) continue;  // a helper lane: its exports are not written
                s.pending[std::size_t{frag.y - box.y0} * boxW + (frag.x - box.x0)] = 0;
                const RdnaExports& o = s.out[p];
                if (!o.exported()) continue;  // nothing exported: the pixel stays (and its depth)
                const std::size_t at = (std::size_t{frag.y} * width + frag.x) * 4;
                float z = s.depths[p];
                if (o.depthExported) {
                    std::memcpy(&z, &o.depth, 4);
                    z = std::isnan(z) ? 0.0F : std::clamp(z, 0.0F, 1.0F);
                }
                if (lateTest) {
                    float stored = 0;
                    std::memcpy(&stored, depth->pixels.data() + at, 4);
                    if (!depthPasses(d.depthCompare, z, stored)) continue;
                }
                for (unsigned t = 0; t < boundCount; ++t) {
                    const unsigned k = bound[t];
                    // A target the lane did not export gets 0 (the conversion of 4 zeros).
                    uint32_t c = ((o.colourMask >> k) & 1) ? packUnorm8(o.colours[k]) : 0;
                    if (d.blend) {
                        uint32_t dst = 0;
                        std::memcpy(&dst, targets[k]->pixels.data() + at, 4);
                        c = blendPixel(c, dst);
                    }
                    std::memcpy(targets[k]->pixels.data() + at, &c, 4);
                }
                if (writeDepth) std::memcpy(depth->pixels.data() + at, &z, 4);
            }
            s.fragments.clear();
            s.depths.clear();
            return true;
        };
        bool stopped = false;
        for (uint32_t si : bins[index]) {
            const SubTriangle& st = subs[si];
            rasterizeQuads(
                st.screen[0], st.screen[1], st.screen[2], box,
                [&](uint32_t qx, uint32_t qy, unsigned mask, const QuadWeights& wq, int64_t area) {
                    if (stopped) return;
                    // A covered pixel of the quad comes back: the earlier fragments first.
                    for (unsigned k = 0; k < 4; ++k) {
                        if (!((mask >> k) & 1)) continue;
                        if (s.pending[std::size_t{qy + (k >> 1) - box.y0} * boxW + (qx + (k & 1) - box.x0)]) {
                            if (!flush()) {
                                stopped = true;
                                return;
                            }
                            break;
                        }
                    }
                    // Barycentrics, depth and early depth test of the covered pixels first: a quad without a pixel
                    // to shade is not launched (its weights are not computed). v0.17: the 4 lanes in columns (l0,
                    // l1, l2), each computed by the same operations in the same order as one pixel at a time (the
                    // compiler may take two lanes per instruction: the same bits).
                    const double a = static_cast<double>(area);
                    std::array<double, 4> l0{}, l1{}, l2{};
                    auto barycentrics = [&](unsigned k) {
                        l0[k] = static_cast<double>(wq[k][0]) / a;
                        l1[k] = static_cast<double>(wq[k][1]) / a;
                        l2[k] = static_cast<double>(wq[k][2]) / a;
                    };
                    std::array<float, 4> zq{};
                    unsigned live = 0;
                    for (unsigned k = 0; k < 4; ++k) {
                        if (!((mask >> k) & 1)) continue;
                        barycentrics(k);
                        // Depth: z / w interpolated without perspective, clamped to [0, 1].
                        float z = static_cast<float>(l0[k] * st.zn[0] + l1[k] * st.zn[1] + l2[k] * st.zn[2]);
                        z = std::clamp(z, 0.0F, 1.0F);
                        bool shaded = true;
                        if (earlyTest) {
                            float stored = 0;
                            const uint32_t x = qx + (k & 1), y = qy + (k >> 1);
                            std::memcpy(&stored, depth->pixels.data() + (std::size_t{y} * depth->width + x) * 4, 4);
                            shaded = depthPasses(d.depthCompare, z, stored);
                        }
                        zq[k] = z;
                        live |= shaded ? 1U << k : 0U;
                    }
                    if (!live) return;  // no pixel to shade: the quad is not launched
                    // The lanes launched: the whole quad (its other pixels as helper lanes, their barycentrics
                    // extrapolated), or the shaded pixels alone.
                    const unsigned lanes = quads ? 0xFU : live;
                    for (unsigned k = 0; k < 4; ++k) {
                        if (((lanes & ~mask) >> k) & 1) barycentrics(k);
                    }
                    // Perspective-correct weights of the sub-triangle, then of the drawn triangle.
                    std::array<double, 4> b0{}, b1{}, b2{};
                    for (unsigned k = 0; k < 4; ++k) {
                        const double q0 = l0[k] / st.w[0], q1 = l1[k] / st.w[1], q2 = l2[k] / st.w[2];
                        const double sum = q0 + q1 + q2;
                        b0[k] = q0 / sum;
                        b1[k] = q1 / sum;
                        b2[k] = q2 / sum;
                    }
                    std::array<float, 4> fi{}, fj{}, fli{}, flj{};
                    for (unsigned k = 0; k < 4; ++k) {
                        const auto& v = st.weights;
                        fi[k] = static_cast<float>(b0[k] * v[0][1] + b1[k] * v[1][1] + b2[k] * v[2][1]);
                        fj[k] = static_cast<float>(b0[k] * v[0][2] + b1[k] * v[1][2] + b2[k] * v[2][2]);
                        fli[k] = static_cast<float>(l0[k] * v[0][1] + l1[k] * v[1][1] + l2[k] * v[2][1]);
                        flj[k] = static_cast<float>(l0[k] * v[0][2] + l1[k] * v[1][2] + l2[k] * v[2][2]);
                    }
                    for (unsigned k = 0; k < 4; ++k) {
                        if (!((lanes >> k) & 1)) continue;
                        RdnaFragment& frag = s.fragments.emplace_back();
                        frag.i = fi[k];
                        frag.j = fj[k];
                        frag.li = fli[k];
                        frag.lj = flj[k];
                        frag.x = qx + (k & 1);
                        frag.y = qy + (k >> 1);
                        frag.vertices = st.vertices;
                        frag.live = (live >> k) & 1;
                        s.depths.push_back(zq[k]);  // a helper lane's depth is never read
                        if (frag.live) {
                            s.pending[std::size_t{frag.y - box.y0} * boxW + (frag.x - box.x0)] = 1;
                            ++r.fragments;
                        } else {
                            ++r.helpers;
                        }
                    }
                },
                8);
            if (stopped || (!gather_ && !flush())) return;
        }
        flush();
    };
    std::atomic<std::size_t> next{0};
    auto work = [&](Scratch& s) {
        for (std::size_t i = next++; i < bins.size(); i = next++) {
            if (bins[i].empty()) continue;
            try {
                drawTile(i, s);
            } catch (const std::exception& e) {
                results[i].error = e.what();
            }
        }
    };
    const std::size_t busy = static_cast<std::size_t>(std::count_if(bins.begin(), bins.end(), [](const auto& b) { return !b.empty(); }));
    const unsigned threads = static_cast<unsigned>(std::min<std::size_t>(rdnaThreads_, std::max<std::size_t>(busy, 1)));
    if (rdnaScratch_.size() < threads) rdnaScratch_.resize(threads);
    {
        std::vector<std::jthread> pool;
        for (unsigned k = 1; k < threads; ++k) pool.emplace_back(work, std::ref(rdnaScratch_[k]));
        work(rdnaScratch_[0]);
    }
    for (const TileResult& r : results) {
        fragments_ += r.fragments;
        helpers_ += r.helpers;
        pixelWaves_ += r.waves;
    }
    for (const TileResult& r : results) {
        if (!r.error.empty()) throw std::runtime_error(r.error);
    }
}

}  // namespace ps5v::gpu
