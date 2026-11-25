#include "host/ThreadTuning.h"

#include <cctype>
#include <format>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace ps5v::host {

std::string_view toString(ThreadPriority p) {
    switch (p) {
        case ThreadPriority::Normal: return "normal";
        case ThreadPriority::AboveNormal: return "above_normal";
        case ThreadPriority::High: return "high";
    }
    return "normal";
}

std::optional<ThreadPriority> parseThreadPriority(std::string_view text) {
    std::string v;
    for (char c : text) v.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (v == "normal") return ThreadPriority::Normal;
    if (v == "above_normal" || v == "haute") return ThreadPriority::AboveNormal;
    if (v == "high" || v == "tres_haute") return ThreadPriority::High;
    return std::nullopt;
}

#if defined(_WIN32)
namespace {
// Declared locally: these APIs are newer than some SDK / MinGW headers and are
// resolved at runtime so the program still starts on older Windows 10 builds.
struct PowerThrottlingState {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
};
constexpr int kThreadPowerThrottling = 3;           // THREAD_INFORMATION_CLASS value
constexpr ULONG kPowerThrottlingExecutionSpeed = 1;  // THREAD_POWER_THROTTLING_EXECUTION_SPEED

template <typename Fn>
Fn kernelFunction(const char* name) {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    return k32 ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(k32, name))) : nullptr;
}
}  // namespace

ThreadTuningReport tuneCurrentThread(const ThreadTuningRequest& req) {
    ThreadTuningReport r;
    HANDLE self = GetCurrentThread();

    using SetDescFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    if (auto setDesc = kernelFunction<SetDescFn>("SetThreadDescription"); setDesc && !req.name.empty()) {
        const std::wstring wide(req.name.begin(), req.name.end());  // names are ASCII
        r.named = SUCCEEDED(setDesc(self, wide.c_str()));
    }

    const int prio = req.priority == ThreadPriority::High          ? THREAD_PRIORITY_HIGHEST
                     : req.priority == ThreadPriority::AboveNormal ? THREAD_PRIORITY_ABOVE_NORMAL
                                                                   : THREAD_PRIORITY_NORMAL;
    r.prioritySet = SetThreadPriority(self, prio) != 0;

    if (req.disablePowerThrottling) {
        using SetInfoFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
        if (auto setInfo = kernelFunction<SetInfoFn>("SetThreadInformation")) {
            // ControlMask=EXECUTION_SPEED with StateMask=0 => "always run at full speed" (no EcoQoS).
            PowerThrottlingState state{1, kPowerThrottlingExecutionSpeed, 0};
            r.powerThrottlingDisabled = setInfo(self, kThreadPowerThrottling, &state, sizeof(state)) != 0;
        }
    }

    if (req.preferredProcessor >= 0 && req.preferredProcessor < 64) {
        if (req.hardAffinity) {
            r.processorApplied = SetThreadAffinityMask(self, DWORD_PTR{1} << req.preferredProcessor) != 0;
        } else {
            r.processorApplied = SetThreadIdealProcessor(self, static_cast<DWORD>(req.preferredProcessor)) != static_cast<DWORD>(-1);
        }
    }

    r.summary = std::format("priorite {} : {} | economie d'energie desactivee : {} | processeur {}{} : {}",
                            toString(req.priority), r.prioritySet ? "ok" : "refusee",
                            req.disablePowerThrottling ? (r.powerThrottlingDisabled ? "oui" : "non pris en charge") : "non demande",
                            req.preferredProcessor < 0 ? std::string("aucun") : std::to_string(req.preferredProcessor),
                            req.hardAffinity ? " (affinite stricte)" : " (indication)",
                            req.preferredProcessor < 0 ? "-" : (r.processorApplied ? "ok" : "refuse"));
    return r;
}
#else
ThreadTuningReport tuneCurrentThread(const ThreadTuningRequest& req) {
    ThreadTuningReport r;
    if (!req.name.empty()) {
        r.named = pthread_setname_np(pthread_self(), req.name.substr(0, 15).c_str()) == 0;
    }
    // Raising priority (negative nice) needs CAP_SYS_NICE; Normal is always accepted.
    const int nice = req.priority == ThreadPriority::High ? -10 : req.priority == ThreadPriority::AboveNormal ? -5 : 0;
    const auto tid = static_cast<id_t>(syscall(SYS_gettid));
    r.prioritySet = setpriority(PRIO_PROCESS, tid, nice) == 0;
    if (req.preferredProcessor >= 0 && req.preferredProcessor < CPU_SETSIZE && req.hardAffinity) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(static_cast<unsigned>(req.preferredProcessor), &set);
        r.processorApplied = pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
    }
    r.summary = std::format("priorite {} (nice {}) : {} | processeur {} : {}", toString(req.priority), nice,
                            r.prioritySet ? "ok" : "refusee (droits insuffisants)",
                            req.preferredProcessor < 0 ? std::string("aucun") : std::to_string(req.preferredProcessor),
                            req.preferredProcessor < 0 ? "-"
                            : req.hardAffinity       ? (r.processorApplied ? "ok" : "refuse")
                                                     : "indication non disponible sous Linux");
    return r;
}
#endif

std::string tuneEmulationThread(unsigned core, const EmulationThreadPolicy& policy) {
    ThreadTuningRequest req;
    req.name = std::format("PS5V-coeur{}", core);
    req.priority = policy.priority;
    req.disablePowerThrottling = policy.disablePowerThrottling;
    req.hardAffinity = policy.hardAffinity;
    if (core < policy.processors.size()) req.preferredProcessor = static_cast<int>(policy.processors[core]);
    const ThreadTuningReport r = tuneCurrentThread(req);
    return std::format("coeur invite {} -> thread « {} » : {}", core, req.name, r.summary);
}

}  // namespace ps5v::host
