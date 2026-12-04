#pragma once

// Command processor of the experimental graphics commands (v0.8, format in
// GpuCommands.h). It reads a command buffer from guest memory, validates each
// packet (explicit refusal of anything outside the format) and executes it on
//  * the CPU reference renderer (SoftwareGpu),
//  * Vulkan (VulkanGpu, headless),
//  * or both, comparing every surface pixel by pixel after each submission.
// Submissions are serialised (one mutex): several guest threads may submit.

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "core/Result.h"
#include "gpu/GpuCommands.h"
#include "gpu/ShaderIsa.h"
#include "gpu/rdna/RdnaShader.h"

namespace ps5v::gpu {

enum class Mode : uint8_t { Reference, Vulkan, Compare };
std::string_view toString(Mode mode);

// Guest memory access with the guest's rights (read needs R, write needs W).
struct GuestAccess {
    std::function<bool(uint64_t address, std::span<uint8_t> out)> read;
    std::function<bool(uint64_t address, std::span<const uint8_t> in)> write;
};

// Error codes returned to the guest (Linux numbering, like the rest of the test ABI).
inline constexpr int64_t kErrIo = -5, kErrNoMemory = -12, kErrFault = -14, kErrInvalid = -22;

struct SurfaceComparison {
    unsigned id = 0;
    uint32_t width = 0, height = 0;
    uint64_t differing = 0;     // pixels with at least one different channel
    unsigned maxDifference = 0; // largest channel difference
    bool smooth = false;        // holds interpolated colours (directly or copied)
    bool floats = false;        // holds results of float pixel shaders (directly, copied or sampled)
    bool depth = false;         // depth surface (v0.13): compared as float32, in ulp (maxUlp)
    uint64_t maxUlp = 0;
    double maxAbsolute = 0;  // depth surface: largest |a - b|
    [[nodiscard]] bool exact() const { return !smooth && !floats && !depth; }
};

// Distance in ulp between two float32 bit patterns (0 for -0 and +0).
uint64_t floatUlpDistance(uint32_t a, uint32_t b);

struct GpuReport {
    Mode mode = Mode::Reference;
    std::string device;            // Vulkan device used (empty: none)
    uint64_t submissions = 0, rejected = 0, packets = 0, triangles = 0, uploadedBytes = 0, downloadedBytes = 0;
    uint64_t programsLoaded = 0, programDraws = 0, shadedTriangles = 0, frames = 0;  // v0.9
    uint64_t rdnaProgramsLoaded = 0, rdnaInstructions = 0;                          // v0.10 (included above)
    uint64_t rdnaComputeLoaded = 0, rdnaDispatches = 0, rdnaGroups = 0;              // v0.11
    uint64_t rdnaGraphicsLoaded = 0, rdnaDraws = 0, rdnaTriangles = 0;               // v0.12
    uint64_t rdnaDraws3d = 0, rdnaIndexedDraws = 0;                                  // v0.13
    uint64_t rdnaDrawsMrt = 0, rdnaCulledDraws = 0;                                  // v0.14
    ClipStats clipReference;  // clipping of the reference renderer (v0.13)
    // Vulkan pipeline statistics (v0.13), when the device has them: primitives that reached the clipping
    // stage and primitives it produced (implementation-defined counts).
    bool vulkanStatistics = false;
    uint64_t vulkanClippingInvocations = 0, vulkanClippingPrimitives = 0;
    bool exactFma = false;  // Vulkan: RDNA 2 multiply-add translated exactly (doubles)
    double referenceSeconds = 0, vulkanSeconds = 0;
    double translationSeconds = 0;  // PVS -> SPIR-V -> Vulkan pipeline (included in vulkanSeconds)
    // Compare mode: every surface after every submission.
    // differingPixelsExact: on surfaces that must be identical (no interpolated colour, no float shader).
    uint64_t comparisons = 0, comparedPixels = 0, differingPixels = 0, differingPixelsExact = 0;
    unsigned maxDifference = 0;
    unsigned maxDifferenceFloat = 0;  // on surfaces with float shader results
    uint64_t depthDifferingPixels = 0, depthMaxUlp = 0;  // depth surfaces (v0.13), not counted above
    double depthMaxAbsolute = 0;                         // largest |Vulkan - reference| of a depth
    std::vector<SurfaceComparison> surfaces;  // last comparison (or the surfaces, without comparison)
    // Compare mode (v0.12): each comparison (one per submission), all surfaces together; the first 4096.
    struct ComparisonStep {
        uint64_t differing = 0;
        unsigned maxDifference = 0;
        uint64_t depthDiffering = 0, depthMaxUlp = 0;  // depth surfaces (v0.13)
    };
    std::vector<ComparisonStep> history;
    std::vector<std::string> errors;          // first refusals, with the packet offset
};

struct SurfaceImages {
    unsigned id = 0;
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> reference;  // empty if the backend was not used
    std::vector<uint8_t> vulkan;
};

// A surface shown by PRESENT (the reference image, or Vulkan's when it is alone).
struct PresentedFrame {
    uint64_t number = 0;  // 1, 2, 3...
    unsigned surface = 0;
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;  // rows packed
};
using PresentHandler = std::function<void(const PresentedFrame&)>;

class VulkanGpu;

class CommandProcessor {
public:
    // Vulkan and Compare need a Vulkan device: refused with the reason otherwise.
    static Result<std::unique_ptr<CommandProcessor>> create(Mode mode);
    ~CommandProcessor();
    CommandProcessor(const CommandProcessor&) = delete;
    CommandProcessor& operator=(const CommandProcessor&) = delete;

    // Executes the command buffer [address, address + bytes). 0 or a negative error code.
    int64_t submit(const GuestAccess& guest, uint64_t address, uint64_t bytes);
    [[nodiscard]] GpuReport report();
    [[nodiscard]] std::vector<SurfaceImages> images();
    // Called (on the submitting thread) for PRESENT. everyFrame = false: at most one
    // image every minInterval seconds is read back and delivered, the others are counted only.
    void setPresentHandler(PresentHandler handler, bool everyFrame, double minInterval = 1.0 / 60.0);
    // PRESENT waits until `seconds` have passed since the previous one (0: no wait), like a
    // display refresh: the submitting guest thread is held, an animation keeps its pace.
    void setPresentPacing(double seconds);

private:
    explicit CommandProcessor(Mode mode);
    int64_t execute(const GuestAccess& guest, std::span<const uint32_t> words, std::string& error, std::size_t& at);
    void compareAll();
    template <typename F>
    void onBackends(F&& f);

    struct SurfaceState {
        bool exists = false;
        bool smooth = false;
        uint32_t width = 0, height = 0;
        bool floats = false;
        bool depth = false;  // used as a depth surface (v0.13)
    };
    void present(unsigned id);
    Mode mode_;
    std::mutex mutex_;
    std::unique_ptr<Backend> reference_;
    std::unique_ptr<VulkanGpu> vulkan_;
    std::vector<SurfaceState> surfaces_;
    uint64_t surfaceBytes_ = 0;
    GpuReport report_;
    std::array<ShaderProgram, kMaxPrograms> programs_;
    std::array<RdnaProgram, kMaxPrograms> rdnaPrograms_;
    std::array<bool, kMaxPrograms> programLoaded_{};
    std::array<bool, kMaxPrograms> programRdna_{};
    PresentHandler presentHandler_;
    bool presentEveryFrame_ = true;
    double presentInterval_ = 0;
    std::chrono::steady_clock::time_point lastPresent_{};
    double pacing_ = 0;
    std::chrono::steady_clock::time_point lastPaced_{};
};

}  // namespace ps5v::gpu
