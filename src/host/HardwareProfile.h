#pragma once

#include <string>
#include <vector>

#include "core/Config.h"
#include "emulator/diagnostics/HostMetrics.h"
#include "graphics/VulkanProbe.h"
#include "host/CpuTopology.h"

namespace ps5v::host {

struct HardwareRecommendation {
    EmulatorConfig config;             // input config with the recommended fields applied
    std::vector<std::string> reasons;  // one sentence per decision, shown to the user
    double measuredCyclesPerSecond = 0.0;
    std::string gpu;                   // chosen Vulkan device ("" = none usable)
};

// Runs the PVX-1 interpreter on one core of this CPU for about `seconds` and
// returns the guest cycles executed per second (a real measurement).
double measureInterpreterCyclesPerSecond(double seconds);

// Best Vulkan device for rendering: discrete > integrated > virtual > CPU, then
// most device-local memory. Empty if no device.
std::string bestVulkanDevice(const gfx::VulkanProbeResult& probe);

// Derives settings that use this PC's resources: guest cores from the physical
// performance cores, guest clock from the measured interpreter speed, guest RAM
// from the available memory, the best GPU, thread priority and power settings.
HardwareRecommendation recommendConfig(const EmulatorConfig& base, const diag::HostSystemInfo& host,
                                       const CpuTopology& topology, const gfx::VulkanProbeResult& vulkan,
                                       double measuredCyclesPerSecond);

}  // namespace ps5v::host
