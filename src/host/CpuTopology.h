#pragma once

#include <string>
#include <vector>

namespace ps5v::host {

// One logical processor (hardware thread) of the host.
struct LogicalProcessor {
    unsigned index = 0;            // OS logical processor number (affinity bit on Windows group 0)
    unsigned coreIndex = 0;        // physical core it belongs to (0..physicalCores-1)
    unsigned efficiencyClass = 0;  // Windows semantics: higher = faster core (all 0 on non-hybrid CPUs)
    bool firstThreadOfCore = true; // false for the SMT sibling(s)
};

struct CpuTopology {
    unsigned logicalProcessors = 1;
    unsigned physicalCores = 1;
    unsigned performanceCores = 1;  // physical cores of the fastest class
    unsigned efficiencyCores = 0;   // physical cores of slower classes (Intel E-cores...)
    bool hybrid = false;
    bool smt = false;               // simultaneous multithreading (Hyper-Threading / SMT) active
    std::vector<LogicalProcessor> processors;
    std::string source;             // how it was obtained (API used)
};

// Windows: GetLogicalProcessorInformationEx (EfficiencyClass distinguishes P/E cores).
// Linux: /sys/devices/system/cpu topology (+ cpu_core / cpu_atom on Intel hybrid).
// Falls back to "N logical processors, unknown cores" if the OS does not tell.
CpuTopology queryCpuTopology();

// Logical processors to suggest for `threads` emulation threads, best first:
// one per physical performance core (first SMT thread), skipping the first
// core when there are enough so the UI/driver threads keep a core. May return
// fewer entries than requested when the CPU has fewer suitable cores.
std::vector<unsigned> preferredProcessors(const CpuTopology& topology, unsigned threads);

}  // namespace ps5v::host
