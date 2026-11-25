#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "emulator/system/Machine.h"

namespace ps5v::emu {

enum class RunMode : uint8_t { Stopped, Running, Paused };
std::string_view toString(RunMode mode);

// Per guest core, measured over the last ~0.5 s.
struct CoreSnapshot {
    CpuState state = CpuState::Parked;
    uint64_t pc = 0;
    uint64_t instructions = 0;
    double instructionsPerSecond = 0.0;
    double hostLoad = 0.0;  // fraction of wall time its host thread spent executing guest code
};

// Copy of the machine state for the UI (taken under the machine lock).
struct MachineSnapshot {
    RunMode mode = RunMode::Stopped;
    bool hasProgram = false;
    std::string programTitle;
    CpuState cpuState = CpuState::Halted;
    std::array<uint64_t, pvx::kRegisterCount> registers{};
    std::array<uint64_t, pvx::kControlRegisterCount> controlRegisters{};
    uint64_t pc = 0;
    uint64_t cycles = 0;
    uint64_t idleCycles = 0;
    uint64_t instructions = 0;
    uint64_t interruptsTaken = 0;
    uint64_t exceptionsTaken = 0;
    uint32_t irqPending = 0;
    uint32_t irqMask = 0;
    uint64_t vsyncs = 0;
    uint64_t framesPresented = 0;
    uint64_t timerExpirations = 0;
    int64_t exitCode = 0;
    FaultInfo fault;
    // Measured over the last ~0.5 s of host time (0 when not running).
    double measuredCyclesPerSecond = 0.0;
    double measuredInstructionsPerSecond = 0.0;
    uint64_t targetFrequencyHz = 0;  // 0 = unthrottled
    // Fraction of host time the emulation thread spent executing guest code.
    double emulationLoad = 0.0;
    std::vector<CoreSnapshot> cores;            // one entry per guest core
    bool parallel = false;                      // cores run on separate host threads
    std::vector<std::string> threadReports;     // how each emulation thread was tuned
};

// Runs a Machine on a dedicated thread, paced to a target guest frequency.
//
// Pacing: the thread runs 1 ms of guest time per slice and sleeps whenever the
// guest is ahead of host time. If the host cannot keep up, the guest simply
// runs slower (no catch-up storm: the time reference is reset after 100 ms of lag).
class ExecutionController {
public:
    // `coordinatorSetup` runs on the emulation thread (core 0) when it starts
    // and after each reconfigure(); its return value is the core-0 report line.
    explicit ExecutionController(const MachineConfig& config,
                                 std::function<std::string()> coordinatorSetup = nullptr);
    ~ExecutionController();
    ExecutionController(const ExecutionController&) = delete;
    ExecutionController& operator=(const ExecutionController&) = delete;

    // Loads a program (stops execution first). Returns an error message on failure.
    std::string load(const ProgramImage& image);
    void start();   // run (or resume)
    void pause();
    void stop();    // pause and restart the program from its entry point
    void step();    // one instruction, only while paused/stopped
    // Rebuilds the machine with a new configuration (RAM size, clock, ...).
    // The current program, if any, is reloaded.
    std::string reconfigure(const MachineConfig& config);

    void setTargetFrequency(uint64_t hz);  // 0 = as fast as possible
    [[nodiscard]] uint64_t targetFrequency() const { return targetHz_.load(); }
    [[nodiscard]] RunMode mode() const { return mode_.load(); }

    [[nodiscard]] MachineSnapshot snapshot() const;
    [[nodiscard]] std::string consoleOutput() const;
    bool latestFrame(uint64_t lastSequence, VideoFrame& out) const;
    void setPadState(const PadRegisters& state);

    // Runs `fn` with exclusive access to the machine (debugger views).
    void withMachine(const std::function<void(Machine&)>& fn);

    // Invoked on the emulation thread when the CPU stops by itself (exit, fault, ...).
    void setStopCallback(std::function<void(StopReason)> callback);

private:
    void threadMain();
    void resetMeasurements();

    mutable std::mutex machineMutex_;
    std::unique_ptr<Machine> machine_;

    std::thread thread_;
    std::mutex stateMutex_;
    std::condition_variable stateCv_;
    std::atomic<RunMode> mode_{RunMode::Stopped};
    std::atomic<bool> quit_{false};
    std::atomic<uint64_t> targetHz_{20'000'000};
    std::function<void(StopReason)> stopCallback_;
    std::function<std::string()> coordinatorSetup_;
    std::atomic<bool> retune_{true};
    std::string coordinatorReport_;  // guarded by machineMutex_

    // Measurements (written by the emulation thread, read under machineMutex_).
    double measuredCps_ = 0.0;
    double measuredIps_ = 0.0;
    double load_ = 0.0;
    std::vector<double> coreIps_;
    std::vector<double> coreLoad_;
};

}  // namespace ps5v::emu
