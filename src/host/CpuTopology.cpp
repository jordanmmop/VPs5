#include "host/CpuTopology.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace ps5v::host {
namespace {

void finalize(CpuTopology& t) {
    std::set<unsigned> cores;
    std::map<unsigned, unsigned> classOfCore;
    for (const auto& p : t.processors) {
        cores.insert(p.coreIndex);
        classOfCore[p.coreIndex] = p.efficiencyClass;
        if (!p.firstThreadOfCore) t.smt = true;
    }
    t.logicalProcessors = std::max<unsigned>(1, static_cast<unsigned>(t.processors.size()));
    t.physicalCores = std::max<unsigned>(1, static_cast<unsigned>(cores.size()));
    unsigned best = 0;
    for (const auto& [core, cls] : classOfCore) best = std::max(best, cls);
    t.performanceCores = 0;
    t.efficiencyCores = 0;
    for (const auto& [core, cls] : classOfCore) {
        if (cls == best) ++t.performanceCores;
        else ++t.efficiencyCores;
    }
    t.performanceCores = std::max(1U, t.performanceCores);
    t.hybrid = t.efficiencyCores > 0;
}

CpuTopology fallbackTopology() {
    CpuTopology t;
    const unsigned n = std::max(1U, std::thread::hardware_concurrency());
    for (unsigned i = 0; i < n; ++i) t.processors.push_back({i, i, 0, true});
    t.source = "std::thread::hardware_concurrency (topologie inconnue)";
    finalize(t);
    return t;
}

#if defined(_WIN32)
CpuTopology queryWindows() {
    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
    if (length == 0) return fallbackTopology();
    std::vector<uint8_t> buffer(length);
    auto* info = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data());
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, info, &length)) return fallbackTopology();

    CpuTopology t;
    unsigned coreIndex = 0;
    for (DWORD offset = 0; offset < length;) {
        auto* entry = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
        if (entry->Relationship == RelationProcessorCore) {
            const PROCESSOR_RELATIONSHIP& core = entry->Processor;
            // EfficiencyClass is the byte right after Flags (Windows 10+). Older SDK
            // headers name it Reserved[0], so read it by position; it is 0 on older OSes.
            const unsigned efficiencyClass = reinterpret_cast<const BYTE*>(&core)[1];
            bool first = true;
            for (WORD g = 0; g < core.GroupCount; ++g) {
                const KAFFINITY mask = core.GroupMask[g].Mask;
                for (unsigned bit = 0; bit < sizeof(KAFFINITY) * 8; ++bit) {
                    if (mask & (KAFFINITY{1} << bit)) {
                        t.processors.push_back({core.GroupMask[g].Group * 64U + bit, coreIndex, efficiencyClass, first});
                        first = false;
                    }
                }
            }
            ++coreIndex;
        }
        offset += entry->Size;
    }
    if (t.processors.empty()) return fallbackTopology();
    std::sort(t.processors.begin(), t.processors.end(), [](const auto& a, const auto& b) { return a.index < b.index; });
    t.source = "GetLogicalProcessorInformationEx";
    finalize(t);
    return t;
}
#else
std::vector<unsigned> parseCpuList(const std::string& text) {
    // "0-3,8,10-11"
    std::vector<unsigned> out;
    std::stringstream ss(text);
    for (std::string part; std::getline(ss, part, ',');) {
        const auto dash = part.find('-');
        try {
            if (dash == std::string::npos) {
                out.push_back(static_cast<unsigned>(std::stoul(part)));
            } else {
                const auto lo = std::stoul(part.substr(0, dash));
                const auto hi = std::stoul(part.substr(dash + 1));
                for (auto i = lo; i <= hi; ++i) out.push_back(static_cast<unsigned>(i));
            }
        } catch (...) {
        }
    }
    return out;
}

std::string readLine(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    return line;
}

CpuTopology queryLinux() {
    const std::vector<unsigned> online = parseCpuList(readLine("/sys/devices/system/cpu/online"));
    if (online.empty()) return fallbackTopology();
    // Intel hybrid CPUs expose the P-core and E-core PMUs separately.
    const std::vector<unsigned> atoms = parseCpuList(readLine("/sys/devices/cpu_atom/cpus"));
    const std::set<unsigned> atomSet(atoms.begin(), atoms.end());

    CpuTopology t;
    std::map<std::pair<long, long>, unsigned> coreIds;  // (package, core_id) -> core index
    for (unsigned cpu : online) {
        const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/topology/";
        long pkg = 0, core = static_cast<long>(cpu);
        try {
            pkg = std::stol(readLine(base + "physical_package_id"));
            core = std::stol(readLine(base + "core_id"));
        } catch (...) {
        }
        const auto key = std::make_pair(pkg, core);
        const bool first = !coreIds.count(key);
        if (first) coreIds[key] = static_cast<unsigned>(coreIds.size());
        t.processors.push_back({cpu, coreIds[key], atomSet.count(cpu) ? 0U : 1U, first});
    }
    if (atomSet.empty()) {
        for (auto& p : t.processors) p.efficiencyClass = 0;  // not hybrid: single class
    }
    t.source = atomSet.empty() ? "sysfs (topology)" : "sysfs (topology + cpu_core/cpu_atom)";
    finalize(t);
    return t;
}
#endif

}  // namespace

CpuTopology queryCpuTopology() {
#if defined(_WIN32)
    return queryWindows();
#else
    return queryLinux();
#endif
}

std::vector<unsigned> preferredProcessors(const CpuTopology& t, unsigned threads) {
    unsigned best = 0;
    for (const auto& p : t.processors) best = std::max(best, p.efficiencyClass);
    std::vector<unsigned> primary;    // first thread of each fastest core
    std::vector<unsigned> secondary;  // SMT siblings of the fastest cores
    for (const auto& p : t.processors) {
        if (p.efficiencyClass != best) continue;
        (p.firstThreadOfCore ? primary : secondary).push_back(p.index);
    }
    // Leave the first fast core to the UI / render / driver threads when possible.
    if (primary.size() > threads && !primary.empty()) primary.erase(primary.begin());
    std::vector<unsigned> out;
    for (unsigned idx : primary) {
        if (out.size() == threads) break;
        out.push_back(idx);
    }
    for (unsigned idx : secondary) {
        if (out.size() == threads) break;
        out.push_back(idx);
    }
    return out;
}

}  // namespace ps5v::host
