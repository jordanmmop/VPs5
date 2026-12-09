#pragma once

// Vulkan backend of the PVG graphics commands (v0.8): headless (no window, no
// surface extension), one RGBA8 image per surface, the Vulkan loader opened at
// run time like the rest of PS5 Virtual. Prefers a hardware GPU; set
// PS5V_GPU_DEVICE=<index> to choose another device.
//
// Exactness: vertices keep their exact 1/16 pixel positions (viewport
// (-2048, -2048, 4096, 4096) and a power-of-two scale in the vertex shader),
// flat colours are passed unchanged, clears and copies are exact. Coverage
// then follows the implementation's rasterization rules (pixel centres, its
// tie-break on edges) and interpolated colours its arithmetic: both are
// compared to the reference renderer, not assumed.

#include <memory>
#include <string>

#include "core/Result.h"
#include "gpu/GpuCommands.h"
#include "gpu/ShaderIsa.h"

namespace ps5v::gpu {

class VulkanGpu final : public Backend {
public:
    static Result<std::unique_ptr<VulkanGpu>> create();
    ~VulkanGpu() override;
    VulkanGpu(const VulkanGpu&) = delete;
    VulkanGpu& operator=(const VulkanGpu&) = delete;

    [[nodiscard]] std::string name() const override { return "Vulkan"; }
    [[nodiscard]] std::string deviceName() const;
    void createSurface(unsigned id, uint32_t width, uint32_t height) override;
    void clear(unsigned id, const Rect& r, uint32_t rgba) override;
    void copy(unsigned src, const Rect& r, unsigned dst, uint32_t dx, uint32_t dy) override;
    void upload(unsigned id, const Rect& r, std::span<const uint8_t> pixels) override;
    void download(unsigned id, const Rect& r, std::span<uint8_t> out) override;
    void draw(unsigned id, std::span<const Vertex> vertices, Shading shading) override;
    void loadProgram(unsigned id, const ShaderProgram& program) override;
    void loadRdnaProgram(unsigned id, const RdnaProgram& program) override;
    void drawProgram(const ProgramDraw& draw, std::span<const Vertex> vertices) override;
    void dispatchRdna(const RdnaDispatch& dispatch) override;
    void drawRdnaPipeline(const RdnaDraw& draw) override;
    void finish() override;
    [[nodiscard]] double translationSeconds() const;  // PVS -> SPIR-V -> pipeline, all programs
    [[nodiscard]] bool exactFma() const;  // doubles available: RDNA 2 fused multiply-add translated exactly
    // v0.17: quad operations of subgroups in the fragment stage (Vulkan 1.1): the pixel shaders with quad exchanges
    // (DPP quad_perm, ds_swizzle_b32 in quad mode) are drawn only then (PS5V_GPU_NO_QUAD: as if absent).
    [[nodiscard]] bool quadOperations() const;
    // Pipeline statistics of the RDNA 2 draws (v0.13): primitives that reached the clipping stage and primitives
    // it produced, summed over every draw; false when the device has no pipeline statistics queries.
    [[nodiscard]] bool clippingStatistics(uint64_t& invocations, uint64_t& primitives) const;
    [[nodiscard]] std::vector<uint8_t> image(unsigned id) override;

    struct Impl;

private:
    VulkanGpu();
    std::unique_ptr<Impl> impl_;
};

}  // namespace ps5v::gpu
