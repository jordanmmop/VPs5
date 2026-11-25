#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace ps5v::diag {

// Static description of the host machine (Windows or Linux).
struct HostSystemInfo {
    std::string osName;        // "Windows", "Linux", ...
    std::string osVersion;     // e.g. "10.0 build 22631" / kernel release
    std::string osPrettyName;  // e.g. "Windows 11" / "Ubuntu 24.04.5 LTS"
    std::string architecture;  // "x86-64", "arm64", ...
    std::string cpuVendor;
    std::string cpuBrand;
    unsigned logicalCores = 0;
    uint64_t totalPhysicalMemory = 0;
    uint64_t availablePhysicalMemory = 0;
    // x86 ISA extensions detected with CPUID (empty on other architectures).
    std::vector<std::string> cpuFeatures;
};

HostSystemInfo queryHostSystemInfo();
// True if the host CPU exposes every x86-64 extension of the AMD Zen 2
// microarchitecture that is publicly documented (SSE4.2, AVX, AVX2, FMA3,
// BMI1/2, F16C, AES, SHA...). Informational only: see docs/ps5-hardware-public-info.md.
bool hostHasZen2BaselineFeatures(const HostSystemInfo& info, std::vector<std::string>* missing = nullptr);

// Measures this process: CPU usage between two calls and memory footprint.
class ProcessMonitor {
public:
    struct Sample {
        bool valid = false;
        double cpuPercentOfMachine = 0.0;  // 100% = every logical core busy
        double cpuPercentOfOneCore = 0.0;  // 100% = one core busy
        uint64_t residentBytes = 0;        // working set / RSS
        uint64_t privateBytes = 0;         // commit charge (Windows) / data+stack (Linux)
    };

    ProcessMonitor();
    // CPU usage is computed since the previous call (the first call returns 0%).
    Sample sample();

private:
    std::chrono::steady_clock::time_point lastWall_;
    double lastCpuSeconds_ = 0.0;
    unsigned cores_ = 1;
};

std::string formatBytes(uint64_t bytes);  // "12.3 Mio"

}  // namespace ps5v::diag
