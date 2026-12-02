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

// Graphics pipeline (v0.12). Vertex shader by waves; clip coordinates -> pixels (viewport 0, 0, width,
// height, as Vulkan: (width / 2) * x / w + width / 2, y down) -> 1/256 pixel (to nearest, even); the
// triangles with a vertex of w <= 0, z outside [0, w], or beyond the fixed-point range are skipped (the
// clipping is not emulated); rasterization with the top-left rule; barycentric coordinates at the pixel
// centre from the exact edge functions, perspective-correct with the w of the vertices (doubles, then
// float); pixel shader by waves of the pixels of each triangle; mrt0 converted like OUTF.
void SoftwareGpu::drawRdnaPipeline(const RdnaDraw& d) {
    const RdnaProgram& vs = rdna_[d.vertexProgram];
    const RdnaProgram& ps = rdna_[d.pixelProgram];
    Surface& s = surfaces_[d.surface];
    std::array<RdnaBuffer, kRdnaBufferSlots> buffers{};
    for (unsigned k = 0; k < kRdnaBufferSlots; ++k) {
        if (d.buffers[k] != kNoBuffer) buffers[k].bytes = std::span<uint8_t>(surfaces_[d.buffers[k]].pixels);
    }
    std::vector<RdnaExports> vertices(d.count);
    std::vector<uint32_t> ids(d.count);
    for (uint32_t v = 0; v < d.count; ++v) ids[v] = v;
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
    std::vector<RdnaExports> out;
    for (uint32_t t = 0; t + 2 < d.count; t += 3) {
        const std::array<RdnaExports, 3> tri = {vertices[t], vertices[t + 1], vertices[t + 2]};
        std::array<Vertex, 3> screen{};
        std::array<double, 3> w{};
        bool visible = true;
        for (unsigned k = 0; k < 3 && visible; ++k) {
            float p[4];
            std::memcpy(p, tri[k].pos.data(), sizeof(p));
            const float fx = halfW * (p[0] / p[3]) + halfW, fy = halfH * (p[1] / p[3]) + halfH;
            visible = tri[k].position && p[3] > 0.0F && p[2] >= 0.0F && p[2] <= p[3] && std::isfinite(fx) && std::isfinite(fy);
            const float sx = std::nearbyint(fx * 256.0F), sy = std::nearbyint(fy * 256.0F);
            const float limit = static_cast<float>(kCoordinateLimit) * 16.0F;  // [-2048, 2048) pixels
            visible = visible && std::fabs(sx) < limit && std::fabs(sy) < limit;
            if (!visible) break;
            screen[k] = {static_cast<int32_t>(sx), static_cast<int32_t>(sy), 0};
            w[k] = p[3];
        }
        if (!visible) continue;
        fragments.clear();
        rasterize(screen[0], screen[1], screen[2], s.width, s.height,
                  [&](uint32_t x, uint32_t y, int64_t wa, int64_t wb, int64_t wc, int64_t area) {
                      const double a = static_cast<double>(area);
                      const double la = static_cast<double>(wa) / a, lb = static_cast<double>(wb) / a, lc = static_cast<double>(wc) / a;
                      const double qa = la / w[0], qb = lb / w[1], qc = lc / w[2], sum = qa + qb + qc;
                      RdnaFragment f;
                      f.i = static_cast<float>(qb / sum);
                      f.j = static_cast<float>(qc / sum);
                      f.li = static_cast<float>(lb);
                      f.lj = static_cast<float>(lc);
                      f.x = x;
                      f.y = y;
                      f.vertices = &tri;
                      fragments.push_back(f);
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
            if (!out[p].coloured) continue;  // no mrt0 export: the pixel stays
            uint32_t c = 0;
            for (unsigned k = 0; k < 4; ++k) {
                float v = 0;
                std::memcpy(&v, &out[p].colour[k], 4);
                if (std::isnan(v) || v < 0.0F) v = 0.0F;
                if (v > 1.0F) v = 1.0F;
                c |= static_cast<uint32_t>(std::nearbyint(v * 255.0F)) << (8 * k);
            }
            std::memcpy(s.pixels.data() + (std::size_t{fragments[p].y} * s.width + fragments[p].x) * 4, &c, 4);
        }
    }
}

}  // namespace ps5v::gpu
