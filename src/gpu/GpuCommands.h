#pragma once

// Experimental graphics command processor (v0.8): the "PVG" command format.
//
// A convention INVENTED for the project's x86-64 test programs. It is NOT the
// PS5 GPU interface: no AMD packet format, no GPU register, no PS5 data. It only
// follows public principles of GPUs (a buffer of command packets written by the
// processor and submitted, surfaces, triangles in fixed point).
//
// A command buffer is a sequence of 32-bit little-endian words. Each packet is
// a header word (bits 31..24: opcode, bits 23..0: number of payload words that
// follow) and its payload:
//   0x00 NOP            any payload (skipped)
//   0x01 CREATE_SURFACE id, width, height              RGBA8, filled with 0
//   0x02 CLEAR          id, x, y, w, h, rgba
//   0x03 COPY           src, x, y, w, h, dst, dx, dy   (no overlap inside a surface)
//   0x04 UPLOAD         id, x, y, w, h, addr_lo, addr_hi, stride   guest memory -> surface
//   0x05 DOWNLOAD       id, x, y, w, h, addr_lo, addr_hi, stride   surface -> guest memory
//   0x06 DRAW           id, shading, count, addr_lo, addr_hi       count / 3 triangles
//   0x07 LOAD_PROGRAM   id, then the program's words (2 per instruction)   pixel shader, ShaderIsa.h (v0.9)
//   0x08 DRAW_PROGRAM   id, program, tex0..tex3, c0..c7, count, addr_lo, addr_hi
//                       triangles shaded by a loaded program; texN = surface bound to slot N
//                       or 0xFFFFFFFF (none); c0..c7 = constants r10..r17 (v0.9)
//   0x09 PRESENT        id   shows the surface (window of the emulator, --gpu-frames) (v0.9)
//   0x0A LOAD_RDNA      id, flags, then RDNA 2 machine code (gfx1030 subset, rdna/RdnaShader.h);
//                       flags: bit 0 = colour packed in v0, bits 15..8 = FLOAT_MODE (v0.10)
//   0x0B LOAD_RDNA_CS   id, flags, then RDNA 2 machine code of a compute shader (v0.11);
//                       flags: bits 15..8 = FLOAT_MODE, bits 23..16 = LDS in 512-byte granules
//   0x0C DISPATCH_RDNA  program, groups x, y, z, threads per group x, y, z, buf0..buf3
//                       runs a loaded compute shader; bufN = surface whose bytes are buffer N, or
//                       0xFFFFFFFF (none); the conventions of rdna/RdnaShader.h (v0.11)
//   0x0D LOAD_RDNA_VS   id, flags (bits 15..8 = FLOAT_MODE), then RDNA 2 code of a vertex shader (v0.12)
//   0x0E LOAD_RDNA_PS   id, flags (bits 15..8 = FLOAT_MODE, bits 31..16 = SPI_PS_INPUT_ADDR: the inputs that have
//                       VGPRs, in hardware order), then RDNA 2 code
//                       of a pixel shader with interpolation and export (v0.12)
//   0x0F DRAW_RDNA      surface, vertex shader, pixel shader, count, buf0..buf3, tex0..tex3, c0..c7
//                       count / 3 triangles (vertex indices 0..count-1); bufN = buffer of the vertex shader,
//                       texN = texture of the pixel shader, cN = its constants (v0.12); triangles clipped against
//                       the near and far planes (0 <= z <= w) since v0.13
//   0x10 DRAW_RDNA_3D   surface, depth, vertex shader, pixel shader, count, indices, index offset, state,
//                       buf0..buf3, tex0..tex3, c0..c7 (24 words, v0.13): DRAW_RDNA with an index buffer
//                       (surface whose bytes are 16- or 32-bit indices, or 0xFFFFFFFF), a depth surface
//                       (one float32 per pixel, or 0xFFFFFFFF) and state bits: 0 = 32-bit indices,
//                       1 = depth test, 2 = depth write, 6..4 = depth comparison (VkCompareOp numbering),
//                       8 = blending (colour: source alpha / one minus source alpha; alpha: one / one minus
//                       source alpha, on the bytes)
// Pixels and colours are 4 bytes R, G, B, A (word 0xAABBGGRR). A vertex is
// 12 bytes: x, y (signed 28.4 fixed point pixels, y downwards, within
// [-2048, 2048)) and its colour. Shading 0 = flat (colour of the first vertex
// of each triangle), 1 = interpolated. No blending: pixels are replaced.
// Coverage: a pixel is drawn if its centre is inside the triangle; a centre
// exactly on an edge belongs to the triangle only for a top edge (horizontal,
// interior below) or a left edge (interior on its right) - the "top-left" rule.
// Commands execute in order; the first invalid packet stops the submission
// with an explicit error (the packets before it have executed).

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ps5v::gpu {

namespace op {
inline constexpr uint8_t Nop = 0x00, CreateSurface = 0x01, Clear = 0x02, Copy = 0x03, Upload = 0x04,
                         Download = 0x05, Draw = 0x06, LoadProgram = 0x07, DrawProgram = 0x08, Present = 0x09,
                         LoadRdna = 0x0A, LoadRdnaCs = 0x0B, DispatchRdna = 0x0C, LoadRdnaVs = 0x0D, LoadRdnaPs = 0x0E,
                         DrawRdna = 0x0F, DrawRdna3d = 0x10, DrawRdnaMrt = 0x11;
}

inline constexpr unsigned kMaxSurfaces = 16;              // ids 0..15
inline constexpr uint32_t kMaxDimension = 2048;           // pixels per side
inline constexpr uint64_t kMaxSurfaceBytes = 64ULL << 20; // all surfaces together
inline constexpr uint64_t kMaxSubmitBytes = 16ULL << 20;  // one command buffer
inline constexpr uint32_t kMaxDrawVertices = 3 * 100000;
inline constexpr uint32_t kMaxDispatchGroups = 65535;     // per dimension
inline constexpr uint64_t kMaxDispatchThreads = 1ULL << 24;
inline constexpr int32_t kCoordinateLimit = 2048 * 16;    // |x|, |y| < 2048 pixels (28.4)

struct Rect {
    uint32_t x = 0, y = 0, w = 0, h = 0;
};

struct Vertex {
    int32_t x = 0;  // 28.4 fixed point pixels
    int32_t y = 0;
    uint32_t rgba = 0;
};
static_assert(sizeof(Vertex) == 12);

enum class Shading : uint8_t { Flat = 0, Smooth = 1 };

struct ShaderProgram;
struct RdnaProgram;

// A triangle list drawn with a pixel shader (v0.9, ShaderIsa.h).
struct ProgramDraw {
    unsigned surface = 0;
    unsigned program = 0;
    std::array<uint32_t, 4> textures{};   // surface bound to each slot, or kNoTexture (0xFFFFFFFF)
    std::array<uint32_t, 8> constants{};  // r10..r17
};

// A compute dispatch of an RDNA 2 program (v0.11).
struct RdnaDispatch {
    unsigned program = 0;
    std::array<uint32_t, 3> groups{1, 1, 1};
    std::array<uint32_t, 3> size{1, 1, 1};   // threads per group
    std::array<uint32_t, 4> buffers{};       // surface of each buffer slot, or kNoBuffer
};
inline constexpr uint32_t kNoBuffer = 0xFFFFFFFFU;

// A draw of the RDNA 2 graphics pipeline (v0.12): vertex shader, rasterization, pixel shader with export.
struct RdnaDraw {
    unsigned surface = 0;
    unsigned vertexProgram = 0, pixelProgram = 0;
    uint32_t count = 0;                      // vertices: count / 3 triangles
    std::array<uint32_t, 4> buffers{};       // of the vertex shader (surfaces), or kNoBuffer
    std::array<uint32_t, 4> textures{};      // of the pixel shader, or kNoTexture
    std::array<uint32_t, 4> samplers{};      // v0.15: sampler of each slot (samplerState, ShaderIsa.h)
    std::array<uint32_t, 8> constants{};     // s32..s39 of the pixel shader
    // v0.13 (DRAW_RDNA_3D): index buffer, depth surface, depth test and blending.
    uint32_t indices = kNoBuffer;            // surface holding the indices, or kNoBuffer: vertices 0..count-1
    uint32_t indexOffset = 0;                // in bytes, aligned to the index size
    bool index32 = false;                    // 32-bit indices (otherwise 16-bit)
    uint32_t depth = kNoBuffer;              // depth surface (float32 per pixel), or kNoBuffer
    bool depthTest = false, depthWrite = false;
    uint8_t depthCompare = 0;                // VkCompareOp: never, <, ==, <=, >, !=, >=, always
    bool blend = false;
    // v0.14: face culling (VkCullModeFlags, VkFrontFace) and colour targets 0..7 (kNoBuffer: none; DRAW_RDNA and
    // DRAW_RDNA_3D bind `surface` as target 0 only).
    bool cullFront = false, cullBack = false, frontClockwise = false;
    std::array<uint32_t, 8> targets{kNoBuffer, kNoBuffer, kNoBuffer, kNoBuffer, kNoBuffer, kNoBuffer, kNoBuffer, kNoBuffer};
    // Surface bound as colour target k: `targets` (DRAW_RDNA_MRT, `surface` = the first one), or `surface` as
    // target 0 when no target is set (DRAW_RDNA, DRAW_RDNA_3D).
    [[nodiscard]] uint32_t target(unsigned k) const {
        bool any = false;
        for (uint32_t t : targets) any = any || t != kNoBuffer;
        return any ? targets[k] : (k == 0 ? surface : kNoBuffer);
    }
    [[nodiscard]] uint32_t targetMask() const {
        uint32_t m = 0;
        for (unsigned k = 0; k < targets.size(); ++k) m |= target(k) != kNoBuffer ? 1U << k : 0U;
        return m;
    }
};
// State bits of DRAW_RDNA_3D (v0.13) and DRAW_RDNA_MRT (v0.14).
inline constexpr uint32_t kDraw3dIndex32 = 1U << 0, kDraw3dDepthTest = 1U << 1, kDraw3dDepthWrite = 1U << 2,
                          kDraw3dCompareShift = 4, kDraw3dCompareMask = 7U << 4, kDraw3dBlend = 1U << 8,
                          kDraw3dCullFront = 1U << 9, kDraw3dCullBack = 1U << 10, kDraw3dFrontClockwise = 1U << 11;
inline constexpr uint32_t kDraw3dKnownBits = kDraw3dIndex32 | kDraw3dDepthTest | kDraw3dDepthWrite | kDraw3dCompareMask | kDraw3dBlend |
                                             kDraw3dCullFront | kDraw3dCullBack | kDraw3dFrontClockwise;

// Clipping counters of the RDNA 2 graphics pipeline (v0.13, v0.14): triangles drawn, those drawn whole (inside
// the guard band and the near and far planes), those clipped (and the triangles their polygons became), those
// rejected (outside one plane of the view volume, or nothing left after clipping), those left out (vertex
// without position, non-finite coordinate); and, among the triangles leaving the clipping (inside + produced),
// those eliminated by face culling (v0.14).
struct ClipStats {
    uint64_t triangles = 0, inside = 0, clipped = 0, produced = 0, rejected = 0, dropped = 0, culled = 0;
};

inline constexpr uint32_t header(uint8_t opcode, uint32_t payloadWords) {
    return (uint32_t{opcode} << 24) | (payloadWords & 0xFFFFFF);
}

std::string_view opcodeName(uint8_t opcode);

// Executes graphics commands on one surface store (CPU reference or Vulkan).
// The processor validates every command before handing it to a backend.
class Backend {
public:
    virtual ~Backend() = default;
    [[nodiscard]] virtual std::string name() const = 0;
    virtual void createSurface(unsigned id, uint32_t width, uint32_t height) = 0;
    virtual void clear(unsigned id, const Rect& r, uint32_t rgba) = 0;
    virtual void copy(unsigned src, const Rect& r, unsigned dst, uint32_t dx, uint32_t dy) = 0;
    virtual void upload(unsigned id, const Rect& r, std::span<const uint8_t> pixels) = 0;  // w*h*4 bytes
    virtual void download(unsigned id, const Rect& r, std::span<uint8_t> out) = 0;         // waits
    virtual void draw(unsigned id, std::span<const Vertex> vertices, Shading shading) = 0;
    virtual void loadProgram(unsigned id, const ShaderProgram& program) = 0;  // validated, unrolled
    virtual void loadRdnaProgram(unsigned id, const RdnaProgram& program) = 0;  // decoded, checked (v0.10)
    virtual void drawProgram(const ProgramDraw& draw, std::span<const Vertex> vertices) = 0;
    virtual void dispatchRdna(const RdnaDispatch& dispatch) = 0;  // validated (v0.11)
    virtual void drawRdnaPipeline(const RdnaDraw& draw) = 0;      // validated (v0.12)
    virtual void finish() = 0;  // everything recorded has executed
    [[nodiscard]] virtual std::vector<uint8_t> image(unsigned id) = 0;  // whole surface, rows packed
};

}  // namespace ps5v::gpu
