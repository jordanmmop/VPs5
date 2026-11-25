#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ps5v::gfx {

struct VulkanDeviceInfo {
    std::string name;
    std::string type;  // "GPU dedie", "GPU integre", "CPU (logiciel)", ...
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    std::string apiVersion;
    std::string driverVersion;
    uint64_t deviceLocalMemory = 0;  // sum of DEVICE_LOCAL heaps
    bool supportsTimestamps = false;
};

struct VulkanProbeResult {
    bool compiledWithVulkan = false;
    bool loaderFound = false;
    bool instanceCreated = false;
    std::string instanceVersion;
    std::vector<VulkanDeviceInfo> devices;
    std::string error;
};

// Loads the Vulkan loader at runtime (vulkan-1.dll / libvulkan.so.1), creates
// a throw-away instance and lists physical devices. Never links against the
// Vulkan SDK, so a missing driver is reported instead of crashing.
VulkanProbeResult probeVulkan();

}  // namespace ps5v::gfx
