#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "emulator/cpu/Cpu.h"
#include "emulator/interrupts/InterruptController.h"
#include "emulator/memory/GuestMemory.h"
#include "emulator/scheduler/Scheduler.h"
#include "emulator/system/Devices.h"
#include "emulator/system/ProgramImage.h"
#include "host/HostMemory.h"

namespace ps5v::emu {

class QuantumRunner;

struct MachineConfig {
    uint64_t ramSize = 16ULL * 1024 * 1024;  // bytes, multiple of 4 KiB
    uint64_t cpuFrequencyHz = 20'000'000;     // guest clock used for VSync/time (not host pacing)
    uint32_t refreshRateHz = 60;
    std::size_t traceDepth = 0;               // 0 = no instruction trace
    uint64_t randomSeed = 0x5EED;
    // --- Multi-core guest ---------------------------------------------------------------
    unsigned cores = 1;              // guest cores, 1..abi::kMaxCores
    bool parallel = false;           // run cores 1..n-1 on their own host threads
    uint64_t smpQuantum = 10'000;    // cycles every core runs between two synchronisations
    // Called once on each worker host thread (core >= 1) in parallel mode; the
    // returned line is kept for diagnostics (thread naming, priority, affinity...).
    std::function<std::string(unsigned core)> workerThreadSetup;
    // --- Host resources ------------------------------------------------------------------
    host::HostAllocationOptions hostMemory;  // large pages / locking for guest RAM
};

enum class StopReason : uint8_t {
    BudgetExhausted,  // ran the requested number of cycles
    Halted,
    Breakpoint,
    Exited,
    Faulted,
    NoProgram,
};
std::string_view toString(StopReason reason);

struct RunResult {
    StopReason reason = StopReason::BudgetExhausted;
    uint64_t cycles = 0;        // guest cycles elapsed on core 0 (including idle WFI time)
    uint64_t instructions = 0;  // instructions retired by all cores
};

struct CoreStats {
    CpuState state = CpuState::Parked;
    uint64_t pc = 0;
    uint64_t cycles = 0;
    uint64_t idleCycles = 0;
    uint64_t instructions = 0;
    uint64_t hostBusyNanos = 0;  // host time spent executing this core
};

// The complete experimental machine: 1..8 PVX-1 cores + guest memory +
// interrupt controller + event scheduler + devices.
//
// Single-core: the CPU runs exactly up to the next scheduler event (cycle-exact
// device timing). Multi-core: every core runs `smpQuantum` cycles (or up to the
// next event), then all cores synchronise; events, SMP requests and stop
// conditions are handled at these points. Interrupts are delivered to core 0.
// With `parallel`, cores 1..n-1 run on dedicated host threads while the calling
// thread runs core 0; otherwise cores run one after the other (deterministic).
//
// Public methods must be called from one thread (the "coordinator").
class Machine final : private SyscallHandler {
public:
    explicit Machine(const MachineConfig& config);
    ~Machine() override;

    // Clears RAM, devices and CPU state. Keeps the loaded program image so
    // that restart() can reload it.
    void reset();
    // Validates and loads a program (implies reset). Returns an error message on failure.
    std::string load(const ProgramImage& image);
    // Reloads the last program from scratch.
    std::string restart();
    [[nodiscard]] bool hasProgram() const { return program_.has_value(); }
    [[nodiscard]] const ProgramImage* program() const { return program_ ? &*program_ : nullptr; }

    // Runs for `cycles` guest cycles (or until the machine stops).
    RunResult run(uint64_t cycles);
    // Executes a single instruction on core 0 (debugger).
    RunResult stepInstruction();
    // Clears breakpoint stops so execution can continue.
    void resumeFromBreakpoint();

    [[nodiscard]] const MachineConfig& config() const { return config_; }
    [[nodiscard]] uint64_t cycles() const { return cores_[0]->cycles(); }
    [[nodiscard]] double guestSeconds() const;
    [[nodiscard]] unsigned coreCount() const { return static_cast<unsigned>(cores_.size()); }
    // Core that caused the last Faulted / Exited / Breakpoint stop.
    [[nodiscard]] unsigned stopCore() const { return stopCore_; }
    [[nodiscard]] std::vector<CoreStats> coreStats() const;
    [[nodiscard]] std::vector<std::string> workerReports() const;

    Cpu& cpu(unsigned core = 0) { return *cores_.at(core); }
    [[nodiscard]] const Cpu& cpu(unsigned core = 0) const { return *cores_.at(core); }
    GuestMemory& memory() { return memory_; }
    InterruptController& interrupts() { return irq_; }
    Scheduler& scheduler() { return scheduler_; }
    DebugConsole& console() { return console_; }
    TimerDevice& timer() { return timer_; }
    VideoDevice& video() { return video_; }
    InputDevice& input() { return input_; }
    SmpDevice& smp() { return *smp_; }
    [[nodiscard]] const GuestMemory& memory() const { return memory_; }
    [[nodiscard]] const InterruptController& interrupts() const { return irq_; }
    [[nodiscard]] const Scheduler& scheduler() const { return scheduler_; }
    [[nodiscard]] const DebugConsole& console() const { return console_; }
    [[nodiscard]] const TimerDevice& timer() const { return timer_; }
    [[nodiscard]] const VideoDevice& video() const { return video_; }

private:

    uint32_t handleSyscall(Cpu& cpu, uint16_t number) override;
    void buildAddressSpace();
    RunResult runSingle(uint64_t cycles);
    RunResult runMulti(uint64_t cycles);
    // Executes (or idles) core `core` until its cycle counter reaches `limit`.
    void runCoreUntil(unsigned core, uint64_t limit);
    void applySmpRequests();
    std::optional<StopReason> checkStop();
    uint64_t totalInstructions() const;
    void logFaultOnce(StopReason reason);

    MachineConfig config_;
    GuestMemory memory_;
    InterruptController irq_;
    InterruptController noIrq_;  // secondary cores never receive interrupts
    Scheduler scheduler_;
    std::vector<std::unique_ptr<Cpu>> cores_;
    std::vector<uint64_t> busyNanos_;
    DebugConsole console_;
    TimerDevice timer_;
    VideoDevice video_;
    InputDevice input_;
    std::unique_ptr<SysInfoDevice> sysInfo_;
    std::unique_ptr<SmpDevice> smp_;
    std::unique_ptr<QuantumRunner> runner_;
    uint64_t quantumLimit_ = 0;  // limit of the current parallel quantum
    std::optional<ProgramImage> program_;
    std::mutex rngMutex_;
    uint64_t rngState_ = 0;
    unsigned stopCore_ = 0;
    bool loggedFault_ = false;
};

}  // namespace ps5v::emu
