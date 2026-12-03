#include "gpu/SoftwareGpu.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string>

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

// Clipping against the near (z = 0) and far (z = w) planes (v0.13), Sutherland-Hodgman: a vertex is inside a
// plane when its distance (z, then w - z, in double) is >= 0; the point of an edge on the plane is computed
// from the edge's inside vertex I towards its outside vertex O: t = dI / (dI - dO), position = float(I + t (O - I))
// and weights (barycentric coordinates in the drawn triangle) = I + t (O - I), in double. Computed from the
// inside vertex, the point of an edge shared by two triangles is the same in both. Fewer than 3 vertices
// left: the triangle is rejected.
std::vector<SoftwareGpu::ClipVertex> SoftwareGpu::clipNearFar(const std::array<ClipVertex, 3>& triangle, bool& clipped) {
    auto distance = [](const ClipVertex& v, int plane) {
        return plane == 0 ? static_cast<double>(v.pos[2]) : static_cast<double>(v.pos[3]) - static_cast<double>(v.pos[2]);
    };
    // Point of the edge inside -> outside where the distance is 0.
    auto intersect = [&](const ClipVertex& in, const ClipVertex& out, int plane) {
        const double di = distance(in, plane), dout = distance(out, plane);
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
    clipped = false;
    for (int plane = 0; plane < 2; ++plane) {
        bool anyOut = false;
        for (const ClipVertex& v : poly) anyOut = anyOut || !(distance(v, plane) >= 0.0);
        if (!anyOut) continue;
        clipped = true;
        std::vector<ClipVertex> out;
        for (std::size_t i = 0; i < poly.size(); ++i) {
            const ClipVertex& a = poly[i];
            const ClipVertex& b = poly[(i + 1) % poly.size()];
            const bool aIn = distance(a, plane) >= 0.0, bIn = distance(b, plane) >= 0.0;
            if (aIn) out.push_back(a);
            if (aIn != bIn) out.push_back(aIn ? intersect(a, b, plane) : intersect(b, a, plane));
        }
        if (out.size() < 3) return {};
        poly = std::move(out);
    }
    return poly;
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

bool SoftwareGpu::depthPasses(uint8_t compare, float fragment, float stored) {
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

// Graphics pipeline (v0.12, v0.13). Vertex shader by waves on the vertex ids (indices or positions); each
// triangle clipped against the near and far planes, its polygon drawn as a fan (0, k, k + 1); clip coordinates
// -> pixels (viewport 0, 0, width, height, as Vulkan: (width / 2) * x / w + width / 2, y down) -> 1/256 pixel (to
// nearest, even); a sub-triangle with a non-finite coordinate or beyond the fixed-point range is left out
// (x and y are not clipped); rasterization with the top-left rule; barycentric coordinates at the pixel centre
// from the exact edge functions, perspective-correct with the w of the vertices (doubles), composed with the
// clipping weights, then float; depth = z / w (float per vertex) interpolated without perspective, float,
// clamped to [0, 1], tested before the pixel shader; pixel shader by waves of the pixels of each sub-triangle;
// mrt0 converted like OUTF, blended on the bytes if asked; depth written for the pixels exporting mrt0.
void SoftwareGpu::drawRdnaPipeline(const RdnaDraw& d) {
    const RdnaProgram& vs = rdna_[d.vertexProgram];
    const RdnaProgram& ps = rdna_[d.pixelProgram];
    Surface& s = surfaces_[d.surface];
    Surface* depth = d.depth != kNoBuffer ? &surfaces_[d.depth] : nullptr;
    std::array<RdnaBuffer, kRdnaBufferSlots> buffers{};
    for (unsigned k = 0; k < kRdnaBufferSlots; ++k) {
        if (d.buffers[k] != kNoBuffer) buffers[k].bytes = std::span<uint8_t>(surfaces_[d.buffers[k]].pixels);
    }
    // Vertex of each position of the list: its index (index buffer, little-endian) or the position.
    std::vector<uint32_t> ids(d.count);
    for (uint32_t v = 0; v < d.count; ++v) {
        if (d.indices == kNoBuffer) {
            ids[v] = v;
            continue;
        }
        const uint8_t* at = surfaces_[d.indices].pixels.data() + d.indexOffset + std::size_t{v} * (d.index32 ? 4 : 2);
        ids[v] = d.index32 ? uint32_t{at[0]} | uint32_t{at[1]} << 8 | uint32_t{at[2]} << 16 | uint32_t{at[3]} << 24
                           : uint32_t{at[0]} | uint32_t{at[1]} << 8;
    }
    std::vector<RdnaExports> vertices(d.count);
    for (uint32_t v = 0; v < d.count; v += rdnaLanes_) {
        const std::size_t n = std::min<std::size_t>(rdnaLanes_, d.count - v);
        const std::string why = runRdnaVertexWave(vs, std::span(ids).subspan(v, n), buffers, std::span(vertices).subspan(v, n));
        if (!why.empty()) throw std::runtime_error(std::format("shader de sommets RDNA 2 {} : {}", d.vertexProgram, why));
    }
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
    const float halfW = 0.5F * static_cast<float>(s.width), halfH = 0.5F * static_cast<float>(s.height);
    std::vector<RdnaFragment> fragments;
    std::vector<float> fragmentDepth;
    std::vector<RdnaExports> out;
    for (uint32_t t = 0; t + 2 < d.count; t += 3) {
        ++clip_.triangles;
        const std::array<RdnaExports, 3> tri = {vertices[t], vertices[t + 1], vertices[t + 2]};
        std::array<ClipVertex, 3> corners{};
        bool usable = true;
        for (unsigned k = 0; k < 3; ++k) {
            std::memcpy(corners[k].pos.data(), tri[k].pos.data(), 16);
            corners[k].weights[k] = 1.0;
            usable = usable && tri[k].position;
            for (float c : corners[k].pos) usable = usable && std::isfinite(c);
        }
        if (!usable) {
            ++clip_.dropped;
            continue;
        }
        bool clipped = false;
        const std::vector<ClipVertex> poly = clipNearFar(corners, clipped);
        if (poly.empty()) {
            ++clip_.rejected;
            continue;
        }
        if (clipped) {
            ++clip_.clipped;
            clip_.produced += poly.size() - 2;
        } else {
            ++clip_.inside;
        }
        // Fan of the polygon (the triangle itself when nothing was clipped).
        for (std::size_t f = 1; f + 1 < poly.size(); ++f) {
            const std::array<const ClipVertex*, 3> sub = {&poly[0], &poly[f], &poly[f + 1]};
            std::array<Vertex, 3> screen{};
            std::array<double, 3> w{};
            std::array<double, 3> zn{};
            bool visible = true;
            for (unsigned k = 0; k < 3 && visible; ++k) {
                const std::array<float, 4>& p = sub[k]->pos;
                const float fx = halfW * (p[0] / p[3]) + halfW, fy = halfH * (p[1] / p[3]) + halfH;
                visible = p[3] > 0.0F && std::isfinite(fx) && std::isfinite(fy);
                const float sx = std::nearbyint(fx * 256.0F), sy = std::nearbyint(fy * 256.0F);
                const float limit = static_cast<float>(kCoordinateLimit) * 16.0F;  // [-2048, 2048) pixels
                visible = visible && std::fabs(sx) < limit && std::fabs(sy) < limit;
                if (!visible) break;
                screen[k] = {static_cast<int32_t>(sx), static_cast<int32_t>(sy), 0};
                w[k] = p[3];
                zn[k] = p[2] / p[3];  // depth of the vertex: z / w in float
            }
            if (!visible) {
                ++clip_.dropped;
                continue;
            }
            fragments.clear();
            fragmentDepth.clear();
            rasterize(screen[0], screen[1], screen[2], s.width, s.height,
                      [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
                          const double a = static_cast<double>(area);
                          const std::array<double, 3> l = {static_cast<double>(wa) / a, static_cast<double>(wb) / a,
                                                           static_cast<double>(wc) / a};
                          // Depth: z / w interpolated without perspective, clamped to [0, 1].
                          float z = static_cast<float>(l[0] * zn[0] + l[1] * zn[1] + l[2] * zn[2]);
                          z = std::clamp(z, 0.0F, 1.0F);
                          if (depth && d.depthTest) {
                              float stored = 0;
                              std::memcpy(&stored, depth->pixels.data() + (std::size_t{y} * depth->width + x) * 4, 4);
                              if (!depthPasses(d.depthCompare, z, stored)) return;
                          }
                          // Perspective-correct weights of the sub-triangle, then of the drawn triangle.
                          const std::array<double, 3> q = {l[0] / w[0], l[1] / w[1], l[2] / w[2]};
                          const double sum = q[0] + q[1] + q[2];
                          const std::array<double, 3> beta = {q[0] / sum, q[1] / sum, q[2] / sum};
                          auto compose = [&](const std::array<double, 3>& c, unsigned corner) {
                              return c[0] * sub[0]->weights[corner] + c[1] * sub[1]->weights[corner] + c[2] * sub[2]->weights[corner];
                          };
                          RdnaFragment frag;
                          frag.i = static_cast<float>(compose(beta, 1));
                          frag.j = static_cast<float>(compose(beta, 2));
                          frag.li = static_cast<float>(compose(l, 1));
                          frag.lj = static_cast<float>(compose(l, 2));
                          frag.x = x;
                          frag.y = y;
                          frag.vertices = &tri;
                          fragments.push_back(frag);
                          fragmentDepth.push_back(z);
                      },
                      8);
            out.resize(fragments.size());
            for (std::size_t p = 0; p < fragments.size(); p += rdnaLanes_) {
                const std::size_t n = std::min<std::size_t>(rdnaLanes_, fragments.size() - p);
                const std::string why = runRdnaPixelWave(ps, std::span(fragments).subspan(p, n), textures, d.constants,
                                                         std::span(out).subspan(p, n));
                if (!why.empty()) throw std::runtime_error(std::format("shader de pixels RDNA 2 {} : {}", d.pixelProgram, why));
            }
            for (std::size_t p = 0; p < fragments.size(); ++p) {
                if (!out[p].coloured) continue;  // no mrt0 export: the pixel stays (and its depth)
                uint32_t c = 0;
                for (unsigned k = 0; k < 4; ++k) {
                    float v = 0;
                    std::memcpy(&v, &out[p].colour[k], 4);
                    if (std::isnan(v) || v < 0.0F) v = 0.0F;
                    if (v > 1.0F) v = 1.0F;
                    c |= static_cast<uint32_t>(std::nearbyint(v * 255.0F)) << (8 * k);
                }
                const std::size_t at = (std::size_t{fragments[p].y} * s.width + fragments[p].x) * 4;
                if (d.blend) {
                    uint32_t dst = 0;
                    std::memcpy(&dst, s.pixels.data() + at, 4);
                    c = blendPixel(c, dst);
                }
                std::memcpy(s.pixels.data() + at, &c, 4);
                if (depth && d.depthTest && d.depthWrite) std::memcpy(depth->pixels.data() + at, &fragmentDepth[p], 4);
            }
        }
    }
}

}  // namespace ps5v::gpu
