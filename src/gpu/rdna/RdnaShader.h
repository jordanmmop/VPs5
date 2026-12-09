#pragma once

// Pixel shaders (v0.10) and compute shaders (v0.11) in RDNA 2 machine code
// (gfx1030 subset, RdnaIsa.h): loading, reference execution by waves of 32
// lanes, translation to SPIR-V.
//
// Inputs (convention of the project, see RdnaIsa.h): s[8k..8k+7] = descriptor of
// texture slot k, whose contents are OUR convention (not the real T# layout of
// RDNA 2): word 0 = slot, word 1 = width, word 2 = height (0 x 0: no texture),
// words 3..7 = 0; s32..s39 = constants; v0..v7 = x, y, triangle, flat colour,
// interpolated colour R, G, B, A. image_load reads RGBA8 texels converted to
// floats c / 255, 0 outside the texture. Output: v0..v3 converted like OUTF of
// the PVS set (clamped, x 255, rounded to even), or v0 as a packed RGBA8 colour.
//
// Compute shaders (v0.11), convention of the project: a dispatch binds up to 4
// buffers, each the bytes of a surface (rows packed, 32-bit words little
// endian). s[4k..4k+3] = descriptor of buffer slot k, again OUR convention:
// word 0 = slot, word 2 = size in bytes (num_records, as in a real raw buffer
// descriptor), words 1 and 3 = 0. s16..s18 = workgroup id x, y, z; per lane
// v0..v2 = local id x, y, z. Waves of 32 lanes take the threads of a group in
// order (x fastest); s_barrier waits for the waves of the group that have not
// ended. Buffers: dword accesses at soffset + offset + vaddr, 4-byte aligned
// (an unaligned access stops the dispatch), outside num_records or the surface:
// load 0, store / atomic ignored (atomic returns 0). s_buffer_load ignores the
// address's 2 low bits, as the hardware does. LDS: zero at the start of each
// group, out of range: load 0, store ignored. Atomics of the lanes of a wave
// execute in lane order (the order of their returned values is not fixed on a
// GPU).

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "gpu/ShaderIsa.h"
#include "gpu/rdna/RdnaIsa.h"

namespace ps5v::gpu {

inline constexpr uint32_t kRdnaPackedOutput = 1;       // flags bit 0: colour packed in v0
inline constexpr uint32_t kRdnaCompute = 2;            // flags bit 1: compute shader (v0.11); bits 23..16:
                                                       // LDS in 512-byte granules (COMPUTE_PGM_RSRC2.LDS_SIZE)
inline constexpr uint32_t kRdnaVertex = 4;             // flags bit 2: vertex shader (v0.12)
inline constexpr uint32_t kRdnaPixelExport = 8;        // flags bit 3: pixel shader with interpolation and export
                                                       // (v0.12); bits 31..16: SPI_PS_INPUT_ADDR
inline constexpr uint32_t kRdnaPsInputs = (1U << 1) | (1U << 5) | (1U << 8) | (1U << 9);  // PERSP_CENTER,
                                                       // LINEAR_CENTER, POS_X_FLOAT, POS_Y_FLOAT
inline constexpr unsigned kRdnaMaxParams = 8;          // param0..param7
inline constexpr uint32_t kRdnaMaxWaveSteps = 1U << 22;  // executed instructions per wave, at most
inline constexpr unsigned kRdnaMaxLdsBytes = 32768;      // LDS of a group, at most (limit of the project)
inline constexpr unsigned kRdnaMaxGroupThreads = 1024;   // threads of a group, at most
inline constexpr unsigned kRdnaBufferSlots = 4;
inline constexpr unsigned kRdnaMaxTargets = 8;           // colour targets of a pixel shader: mrt0..mrt7 (v0.14)

// v0.16: an instruction pre-decoded when the program is loaded, for the interpreter's fast path. The frequent
// vector instructions without DPP (v_interp_*, f32 arithmetic, v_cndmask, comparisons, some integer operations)
// get a kind and their sources resolved once (VGPR row, SGPR-space register, constant); the interpreter then
// runs them over the 32 lanes at once. kind 0: the generic path (every other instruction). The results are those
// of the generic path, bit for bit (same operations in the same order; tests compare whole images).
struct RdnaFastSource {
    uint8_t kind = 0;  // 0 constant (value), 1 VGPR (reg), 2 SGPR-space register read when executed (reg)
    bool abs = false, neg = false;
    uint16_t reg = 0;
    uint32_t value = 0;
};
struct RdnaFastOp {
    uint16_t kind = 0;   // 0: generic path; other values: RdnaInterpreter.cpp
    uint8_t cond = 0;    // comparisons: condition
    uint8_t omod = 0;
    bool clamp = false;
    bool cmpx = false;   // v_cmpx_*: the mask goes to EXEC
    uint16_t vd = 0;     // destination VGPR (comparisons: SGPR-space code)
    uint32_t literal = 0;  // v_fmamk / v_fmaak: K; v_interp_*: attribute | channel << 8 | v_interp_mov source << 16
    std::array<RdnaFastSource, 3> src{};
};

struct RdnaProgram {
    std::vector<rdna::Instruction> code;
    std::vector<RdnaFastOp> fast;  // v0.16: one per instruction of code; empty: generic interpretation only
    std::vector<uint32_t> words;  // as loaded
    bool packedOutput = false;
    uint8_t floatMode = 0;        // MODE.FP_ROUND / FP_DENORM of the program (SPI_SHADER_PGM_RSRC1.FLOAT_MODE)
    bool usesFloat = false;       // float instructions, interpolated inputs or texture reads
    unsigned vgprs = 8;           // VGPRs used (inputs included)
    uint64_t hash = 0;
    bool compute = false;         // compute shader (v0.11)
    uint32_t ldsBytes = 0;        // LDS of a group
    bool crossLane = false;       // DPP, v_readlane, v_readfirstlane, v_permlane, v_mbcnt, ds_bpermute, ds_swizzle
    // v0.17: a pixel shader that can see the other lanes of its 2 x 2 quads (s_wqm_b32, image_sample / _b and their
    // implicit level of detail, an operation between lanes): its waves keep whole quads with their helper lanes.
    // Otherwise the reference packs only the shaded pixels into its waves (docs/gpu-rdna.md section 16).
    bool quadLanes = false;
    // v0.17: a pixel shader that exchanges values between the lanes of its quads (DPP quad_perm, ds_swizzle_b32 in
    // quad mode): the SPIR-V translation reads the other invocations of the quad (quad operations), the helper
    // invocations start outside EXEC as in the reference, and s_wqm_b32 takes the whole quad.
    bool quadExchange = false;
    bool barrier = false;         // s_barrier
    // graphics pipeline (v0.12)
    bool vertex = false;          // vertex shader: exports pos0 and param0..7
    bool pixelExport = false;     // pixel shader: v_interp_* of the parameters, exp mrt0..mrt7, mrtz
    uint8_t exportMask = 0;       // pixel shader: colour targets exported somewhere in the code (bit k: mrtk, v0.14)
    bool exportsDepth = false;    // pixel shader: exp mrtz (depth in x) somewhere in the code (v0.14)
    uint32_t psInputs = 0;        // SPI_PS_INPUT_ADDR of a pixel shader with export
    unsigned params = 0;          // vertex shader: parameters exported (1 + highest); pixel: attributes read
    [[nodiscard]] bool flushInputs() const { return ((floatMode >> 4) & 3) == 0 || ((floatMode >> 4) & 3) == 2; }
    [[nodiscard]] bool flushOutputs() const { return ((floatMode >> 4) & 3) == 0 || ((floatMode >> 4) & 3) == 1; }
    [[nodiscard]] std::size_t indexOf(uint32_t offset) const;  // instruction at a byte offset (code.size() if none)
};

// Decodes and checks a program for execution (branch targets, semantics implemented, float mode).
// Empty string on success, else the reason.
std::string buildRdnaProgram(std::span<const uint32_t> words, uint32_t flags, RdnaProgram& out);

// Executes one wave of 1..32 pixels (lane k = pixels[k], EXEC = all of them). Writes the packed
// colour of each lane. Empty string, or the reason the wave was stopped (budget exceeded).
std::string runRdnaWave(const RdnaProgram& p, std::span<const ShaderPixel> pixels, const ShaderTextures& textures,
                        std::span<uint32_t> colours);

// A buffer slot of a dispatch: the bytes of a surface, or none (empty).
struct RdnaBuffer {
    std::span<uint8_t> bytes;
};

// Executes one workgroup of a compute program (groupSize threads, at most kRdnaMaxGroupThreads) on the
// buffers. Empty string, or the reason the dispatch was stopped.
std::string runRdnaGroup(const RdnaProgram& p, const std::array<uint32_t, 3>& groupId,
                         const std::array<uint32_t, 3>& groupSize, std::span<const RdnaBuffer> buffers);

// Graphics pipeline (v0.12), conventions of the project. Vertex shader: s[4k..4k+3] = descriptor of buffer
// slot k (as for the compute shaders), v0 = vertex index; it exports pos0 (clip coordinates x, y, z, w) and
// param0..7. Pixel shader with export: s[8k..8k+7] = texture slot k, s32..s39 = constants (as in v0.10),
// s40 = primitive mask (copied to M0 by the code, otherwise unused); VGPRs = the inputs enabled by
// SPI_PS_INPUT_ADDR in hardware order: PERSP_CENTER (i, j), LINEAR_CENTER (i, j), POS_X_FLOAT, POS_Y_FLOAT
// (pixel centre). v_interp_p1_f32: D = fma(P10, i, P0), v_interp_p2_f32: D = fma(P20, j, D), with P0 the
// parameter at the triangle's first vertex, P10 = P1 - P0, P20 = P2 - P0 (float32); one rounding chosen for
// the interpolation (not verified on hardware). exp mrt0..mrt7: the colour of target k (converted like OUTF;
// channels not exported: 0); exp mrtz: the depth (x channel only, v0.14). A lane that has exported neither a
// colour nor the depth leaves its pixel unchanged (discarded).
struct RdnaExports {
    std::array<uint32_t, 4> pos{};
    std::array<std::array<uint32_t, 4>, kRdnaMaxParams> params{};
    bool position = false;
    uint32_t paramMask = 0;
    // Pixel shader (v0.14): mrt0..mrt7 (bit k of colourMask: the lane executed exp mrtk) and mrtz (x channel).
    std::array<std::array<uint32_t, 4>, kRdnaMaxTargets> colours{};
    uint32_t colourMask = 0;
    uint32_t depth = 0;
    bool depthExported = false;
    [[nodiscard]] bool exported() const { return colourMask != 0 || depthExported; }
};
// A pixel of a triangle: barycentric coordinates of its 2nd and 3rd vertices (perspective-correct i, j and
// linear), centre, and the exports of the triangle's vertices. v0.16: live = shaded for itself; false: a helper
// lane of a 2 x 2 quad (its coordinates extrapolated), inactive in EXEC at the start (the program activates it
// with s_wqm_b32 for the derivatives), its exports ignored.
struct RdnaFragment {
    float i = 0, j = 0, li = 0, lj = 0;
    uint32_t x = 0, y = 0;
    const std::array<RdnaExports, 3>* vertices = nullptr;
    bool live = true;
};

// A wave of 1..32 vertices of a vertex shader; out[k] = exports of vertex vertexIds[k].
std::string runRdnaVertexWave(const RdnaProgram& p, std::span<const uint32_t> vertexIds, std::span<const RdnaBuffer> buffers,
                              std::span<RdnaExports> out);
// A wave of 1..32 pixels of a pixel shader with export; out[k] = exports of fragment k. EXEC starts with the
// live fragments; the lanes 4q..4q+3 form a quad (top-left, top-right, bottom-left, bottom-right) for s_wqm_b32
// and the implicit level of detail of image_sample (v0.16). v0.17: only colourMask and depthExported are reset
// for each lane; colours[k] (its channels not exported: 0) is set where bit k of colourMask is, depth where
// depthExported is.
std::string runRdnaPixelWave(const RdnaProgram& p, std::span<const RdnaFragment> fragments, const ShaderTextures& textures,
                             const std::array<uint32_t, 8>& constants, std::span<RdnaExports> out);

// Translation to a SPIR-V fragment shader with the interface of translateToSpirv (SpirvShader.h).
// float64Fma: fused multiply-add computed exactly with doubles (Float64 capability, shaderFloat64);
// otherwise GLSL Fma, which Vulkan allows to round twice.
std::vector<uint32_t> translateRdnaToSpirv(const RdnaProgram& p, bool float64Fma = false);

// Translation of a compute program to a SPIR-V compute shader for groups of groupSize threads (v0.11):
// set 0 binding 0 = the 4 buffers as R32ui storage images (word i at (i % width, i / width)), push
// constants 0..3 = width of each buffer's surface, 4..7 = its size in bytes. Empty when the program
// cannot be translated: cross-lane operations need a group of at most 32 threads (one wave).
std::vector<uint32_t> translateRdnaComputeToSpirv(const RdnaProgram& p, const std::array<uint32_t, 3>& groupSize,
                                                  bool float64Fma = false);

// Translation of a vertex shader (SPIR-V vertex shader) or of a pixel shader with export (fragment shader)
// of the graphics pipeline (v0.12); they work together: the vertex shader evaluates the three vertices of
// its triangle and passes their parameters (flat) and barycentric coordinates (locations 0, 1: with and
// without perspective; 2 + 3k + c: parameter k of vertex c). Vertex shader: set 1 binding 0 = the 4 buffers
// (R32ui storage images), push constants 16..19 = widths, 20..23 = sizes. Pixel shader: the interface of
// translateRdnaToSpirv (textures set 0, constants 0..7, texture sizes 8..15). Empty if not such a program.
std::vector<uint32_t> translateRdnaGraphicsToSpirv(const RdnaProgram& p, bool float64Fma = false);

}  // namespace ps5v::gpu
