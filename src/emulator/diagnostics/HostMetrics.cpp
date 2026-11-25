#include "emulator/diagnostics/HostMetrics.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <sstream>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#define PS5V_X86_64 1
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

namespace ps5v::diag {
namespace {

#if defined(PS5V_X86_64)
struct CpuidRegs {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
};

CpuidRegs cpuid(uint32_t leaf, uint32_t subleaf = 0) {
    CpuidRegs r;
#if defined(_MSC_VER)
    int out[4];
    __cpuidex(out, static_cast<int>(leaf), static_cast<int>(subleaf));
    r = {static_cast<uint32_t>(out[0]), static_cast<uint32_t>(out[1]), static_cast<uint32_t>(out[2]),
         static_cast<uint32_t>(out[3])};
#else
    __cpuid_count(leaf, subleaf, r.eax, r.ebx, r.ecx, r.edx);
#endif
    return r;
}

std::string trimCopy(std::string s) {
    s.erase(std::find(s.begin(), s.end(), '\0'), s.end());
    const auto b = s.find_first_not_of(' ');
    const auto e = s.find_last_not_of(' ');
    return b == std::string::npos ? std::string{} : s.substr(b, e - b + 1);
}

void detectX86(HostSystemInfo& info) {
    const CpuidRegs v = cpuid(0);
    char vendor[13] = {};
    std::memcpy(vendor, &v.ebx, 4);
    std::memcpy(vendor + 4, &v.edx, 4);
    std::memcpy(vendor + 8, &v.ecx, 4);
    info.cpuVendor = vendor;

    if (cpuid(0x80000000).eax >= 0x80000004) {
        char brand[49] = {};
        for (uint32_t i = 0; i < 3; ++i) {
            const CpuidRegs b = cpuid(0x80000002 + i);
            std::memcpy(brand + i * 16, &b, 16);
        }
        info.cpuBrand = trimCopy(brand);
    }

    const CpuidRegs f1 = cpuid(1);
    const CpuidRegs f7 = v.eax >= 7 ? cpuid(7, 0) : CpuidRegs{};
    // OS support for AVX state (XSAVE enabled + XCR0 bits 1,2).
    bool osAvx = false;
    if ((f1.ecx & (1U << 27)) != 0) {
#if defined(_MSC_VER)
        const unsigned long long xcr0 = _xgetbv(0);
#else
        uint32_t lo = 0, hi = 0;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        const uint64_t xcr0 = (uint64_t{hi} << 32) | lo;
#endif
        osAvx = (xcr0 & 0x6) == 0x6;
    }
    struct Feat {
        const char* name;
        uint32_t present;  // non-zero when available
    };
    const Feat feats[] = {
        {"SSE2", (f1.edx >> 26) & 1},
        {"SSE3", (f1.ecx >> 0) & 1},
        {"SSSE3", (f1.ecx >> 9) & 1},
        {"SSE4.1", (f1.ecx >> 19) & 1},
        {"SSE4.2", (f1.ecx >> 20) & 1},
        {"POPCNT", (f1.ecx >> 23) & 1},
        {"AES", (f1.ecx >> 25) & 1},
        {"PCLMULQDQ", (f1.ecx >> 1) & 1},
        {"AVX", osAvx && ((f1.ecx >> 28) & 1)},
        {"F16C", (f1.ecx >> 29) & 1},
        {"FMA3", osAvx && ((f1.ecx >> 12) & 1)},
        {"MOVBE", (f1.ecx >> 22) & 1},
        {"AVX2", osAvx && ((f7.ebx >> 5) & 1)},
        {"BMI1", (f7.ebx >> 3) & 1},
        {"BMI2", (f7.ebx >> 8) & 1},
        {"SHA", (f7.ebx >> 29) & 1},
        {"AVX-512F", osAvx && ((f7.ebx >> 16) & 1)},
    };
    for (const Feat& f : feats) {
        if (f.present != 0) info.cpuFeatures.emplace_back(f.name);
    }
}
#endif

}  // namespace

HostSystemInfo queryHostSystemInfo() {
    HostSystemInfo info;
    info.logicalCores = std::max(1U, std::thread::hardware_concurrency());
#if defined(PS5V_X86_64)
    info.architecture = "x86-64";
    detectX86(info);
#elif defined(__aarch64__) || defined(_M_ARM64)
    info.architecture = "arm64";
#else
    info.architecture = "inconnue";
#endif

#if defined(_WIN32)
    info.osName = "Windows";
    // GetVersionEx is subject to manifest-based version lies; RtlGetVersion is not.
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        auto fn = reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
        RTL_OSVERSIONINFOW v{};
        v.dwOSVersionInfoSize = sizeof(v);
        if (fn && fn(&v) == 0) {
            info.osVersion = std::format("{}.{} build {}", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
            // Windows 11 still reports 10.0; builds >= 22000 are Windows 11.
            if (v.dwMajorVersion == 10) info.osPrettyName = v.dwBuildNumber >= 22000 ? "Windows 11" : "Windows 10";
        }
    }
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        info.totalPhysicalMemory = mem.ullTotalPhys;
        info.availablePhysicalMemory = mem.ullAvailPhys;
    }
#else
    utsname u{};
    if (uname(&u) == 0) {
        info.osName = u.sysname;
        info.osVersion = u.release;
    }
    std::ifstream osRelease("/etc/os-release");
    for (std::string line; std::getline(osRelease, line);) {
        if (line.rfind("PRETTY_NAME=", 0) == 0) {
            info.osPrettyName = line.substr(12);
            std::erase(info.osPrettyName, '"');
        }
    }
    struct sysinfo si{};
    if (sysinfo(&si) == 0) {
        info.totalPhysicalMemory = uint64_t{si.totalram} * si.mem_unit;
    }
    std::ifstream meminfo("/proc/meminfo");
    for (std::string line; std::getline(meminfo, line);) {
        if (line.rfind("MemAvailable:", 0) == 0) {
            std::istringstream is(line.substr(13));
            uint64_t kb = 0;
            is >> kb;
            info.availablePhysicalMemory = kb * 1024;
        }
    }
#endif
    if (info.osPrettyName.empty()) info.osPrettyName = info.osName;
    return info;
}

bool hostHasZen2BaselineFeatures(const HostSystemInfo& info, std::vector<std::string>* missing) {
    static const char* kRequired[] = {"SSE2",  "SSE3", "SSSE3", "SSE4.1", "SSE4.2", "POPCNT", "AES", "PCLMULQDQ",
                                      "AVX",   "F16C", "FMA3",  "MOVBE",  "AVX2",   "BMI1",   "BMI2", "SHA"};
    bool ok = true;
    for (const char* f : kRequired) {
        if (std::find(info.cpuFeatures.begin(), info.cpuFeatures.end(), f) == info.cpuFeatures.end()) {
            ok = false;
            if (missing) missing->emplace_back(f);
        }
    }
    return ok;
}

ProcessMonitor::ProcessMonitor() : lastWall_(std::chrono::steady_clock::now()) {
    cores_ = std::max(1U, std::thread::hardware_concurrency());
    sample();  // establish the CPU-time baseline
}

ProcessMonitor::Sample ProcessMonitor::sample() {
    Sample s;
    double cpuSeconds = 0.0;
#if defined(_WIN32)
    FILETIME creation, exitTime, kernel, user;
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernel, &user)) {
        auto toSeconds = [](const FILETIME& ft) {
            const uint64_t ticks = (uint64_t{ft.dwHighDateTime} << 32) | ft.dwLowDateTime;
            return static_cast<double>(ticks) * 1e-7;  // 100 ns units
        };
        cpuSeconds = toSeconds(kernel) + toSeconds(user);
        s.valid = true;
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        s.residentBytes = pmc.WorkingSetSize;
        s.privateBytes = pmc.PrivateUsage;
    }
#else
    rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        cpuSeconds = static_cast<double>(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) +
                     static_cast<double>(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1e-6;
        s.valid = true;
    }
    std::ifstream statm("/proc/self/statm");
    uint64_t sizePages = 0, residentPages = 0, sharedPages = 0, textPages = 0, libPages = 0, dataPages = 0;
    if (statm >> sizePages >> residentPages >> sharedPages >> textPages >> libPages >> dataPages) {
        const auto page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
        s.residentBytes = residentPages * page;
        s.privateBytes = dataPages * page;
    }
#endif
    const auto now = std::chrono::steady_clock::now();
    const double wall = std::chrono::duration<double>(now - lastWall_).count();
    if (wall > 0.0 && lastCpuSeconds_ > 0.0) {
        const double busy = std::max(0.0, cpuSeconds - lastCpuSeconds_);
        s.cpuPercentOfOneCore = 100.0 * busy / wall;
        s.cpuPercentOfMachine = s.cpuPercentOfOneCore / static_cast<double>(cores_);
    }
    lastWall_ = now;
    lastCpuSeconds_ = cpuSeconds;
    return s;
}

std::string formatBytes(uint64_t bytes) {
    const double b = static_cast<double>(bytes);
    if (bytes >= (1ULL << 30)) return std::format("{:.2f} Gio", b / static_cast<double>(1ULL << 30));
    if (bytes >= (1ULL << 20)) return std::format("{:.1f} Mio", b / static_cast<double>(1ULL << 20));
    if (bytes >= (1ULL << 10)) return std::format("{:.1f} Kio", b / 1024.0);
    return std::format("{} o", bytes);
}

}  // namespace ps5v::diag
