#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "emulator/cpu/Cpu.h"
#include "emulator/interrupts/InterruptController.h"
#include "emulator/memory/GuestMemory.h"
#include "emulator/scheduler/Scheduler.h"
#include "emulator/system/Devices.h"
#include "emulator/system/ProgramImage.h"

namespace ps5v::emu {

struct MachineConfig {
    uint64_t ramSize = 16ULL * 1024 * 1024;  // bytes, multiple of 4 KiB
    uint64_t cpuFrequencyHz = 20'000'000;     // guest clock used for VSync/time (not host pacing)
    uint32_t refreshRateHz = 60;
    std::size_t traceDepth = 0;               // 0 = no instruction trace
    uint64_t randomSeed = 0x5EED;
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
    uint64_t cycles = 0;        // guest cycles elapsed (including idle WFI time)
    uint64_t instructions = 0;  // instructions retired
};

// The complete experimental machine: PVX-1 CPU + guest memory + interrupt
// controller + event scheduler + devices. Single-threaded: all methods must be
// called from the same thread (except the thread-safe device accessors noted
// in Devices.h). See ExecutionController for threaded execution.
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

    // Runs for `cycles` guest cycles (or until the CPU stops).
    RunResult run(uint64_t cycles);
    // Executes a single instruction (debugger).
    RunResult stepInstruction();
    // Clears a breakpoint stop so execution can continue.
    void resumeFromBreakpoint() { cpu_.resume(); }

    [[nodiscard]] const MachineConfig& config() const { return config_; }
    [[nodiscard]] uint64_t cycles() const { return cpu_.cycles(); }
    [[nodiscard]] double guestSeconds() const;

    Cpu& cpu() { return cpu_; }
    [[nodiscard]] const Cpu& cpu() const { return cpu_; }
    GuestMemory& memory() { return memory_; }
    InterruptController& interrupts() { return irq_; }
    Scheduler& scheduler() { return scheduler_; }
    DebugConsole& console() { return console_; }
    TimerDevice& timer() { return timer_; }
    VideoDevice& video() { return video_; }
    InputDevice& input() { return input_; }
    [[nodiscard]] const GuestMemory& memory() const { return memory_; }
    [[nodiscard]] const InterruptController& interrupts() const { return irq_; }
    [[nodiscard]] const Scheduler& scheduler() const { return scheduler_; }
    [[nodiscard]] const DebugConsole& console() const { return console_; }
    [[nodiscard]] const TimerDevice& timer() const { return timer_; }
    [[nodiscard]] const VideoDevice& video() const { return video_; }

private:
    uint32_t handleSyscall(Cpu& cpu, uint16_t number) override;
    void buildAddressSpace();
    StopReason stopReasonFromCpu() const;

    MachineConfig config_;
    GuestMemory memory_;
    InterruptController irq_;
    Scheduler scheduler_;
    Cpu cpu_;
    DebugConsole console_;
    TimerDevice timer_;
    VideoDevice video_;
    InputDevice input_;
    std::unique_ptr<SysInfoDevice> sysInfo_;
    std::optional<ProgramImage> program_;
    uint64_t rngState_ = 0;
    bool loggedFault_ = false;
};

}  // namespace ps5v::emu
