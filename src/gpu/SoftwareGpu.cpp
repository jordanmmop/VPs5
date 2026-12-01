#include "gpu/SoftwareGpu.h"

#include <algorithm>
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

}  // namespace ps5v::gpu
