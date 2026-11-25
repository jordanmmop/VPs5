#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ps5v::host {

enum class ThreadPriority { Normal, AboveNormal, High };
std::string_view toString(ThreadPriority priority);
std::optional<ThreadPriority> parseThreadPriority(std::string_view text);

struct ThreadTuningRequest {
    std::string name;                     // visible in debuggers / profilers
    ThreadPriority priority = ThreadPriority::AboveNormal;
    bool disablePowerThrottling = true;   // Windows 10 1709+: opt out of EcoQoS / efficiency-core scheduling
    int preferredProcessor = -1;          // logical processor, -1 = no preference
    bool hardAffinity = false;            // true: pin to it; false: scheduler hint only (ideal processor)
};

// What was actually applied (each step can be refused by the OS).
struct ThreadTuningReport {
    bool named = false;
    bool prioritySet = false;
    bool powerThrottlingDisabled = false;
    bool processorApplied = false;
    std::string summary;  // human-readable, one line
};

// Applies the request to the calling thread. Never throws; failures are reported.
ThreadTuningReport tuneCurrentThread(const ThreadTuningRequest& request);

// Policy shared by all emulation threads (one per guest core).
struct EmulationThreadPolicy {
    ThreadPriority priority = ThreadPriority::AboveNormal;
    bool disablePowerThrottling = true;
    bool hardAffinity = false;           // pin instead of hinting
    std::vector<unsigned> processors;    // preferred logical processor per guest core (may be shorter)
};

// Names the calling thread "PS5V-coeur<core>" and applies the policy for that
// core. Returns the one-line report shown in the Hardware page.
std::string tuneEmulationThread(unsigned core, const EmulationThreadPolicy& policy);

}  // namespace ps5v::host
