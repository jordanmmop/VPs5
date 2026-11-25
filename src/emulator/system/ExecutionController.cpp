#include "emulator/system/ExecutionController.h"

#include <algorithm>

#include "core/Logger.h"

#if defined(_WIN32)
#include <windows.h>
#include <timeapi.h>
#endif

namespace ps5v::emu {

using Clock = std::chrono::steady_clock;

std::string_view toString(RunMode mode) {
    switch (mode) {
        case RunMode::Stopped: return "arrêté";
        case RunMode::Running: return "en cours";
        case RunMode::Paused: return "en pause";
    }
    return "?";
}

ExecutionController::ExecutionController(const MachineConfig& config)
    : machine_(std::make_unique<Machine>(config)) {
    targetHz_ = config.cpuFrequencyHz;
    thread_ = std::thread([this] { threadMain(); });
}

ExecutionController::~ExecutionController() {
    {
        std::lock_guard lock(stateMutex_);
        quit_ = true;
    }
    stateCv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void ExecutionController::resetMeasurements() {
    measuredCps_ = 0.0;
    measuredIps_ = 0.0;
    load_ = 0.0;
}

std::string ExecutionController::load(const ProgramImage& image) {
    mode_ = RunMode::Stopped;
    std::lock_guard lock(machineMutex_);
    resetMeasurements();
    return machine_->load(image);
}

void ExecutionController::start() {
    {
        std::lock_guard lock(machineMutex_);
        if (!machine_->hasProgram()) {
            logWarning("Execution", "aucun programme charge : demarrage ignore");
            return;
        }
        const CpuState s = machine_->cpu().state();
        if (s == CpuState::Exited || s == CpuState::Faulted || s == CpuState::Halted) {
            // The program finished: start again from its entry point.
            machine_->restart();
        } else if (s == CpuState::Breakpoint) {
            machine_->resumeFromBreakpoint();
        }
    }
    {
        std::lock_guard lock(stateMutex_);
        mode_ = RunMode::Running;
    }
    stateCv_.notify_all();
}

void ExecutionController::pause() {
    if (mode_ == RunMode::Running) mode_ = RunMode::Paused;
    stateCv_.notify_all();
}

void ExecutionController::stop() {
    mode_ = RunMode::Stopped;
    stateCv_.notify_all();
    std::lock_guard lock(machineMutex_);
    resetMeasurements();
    if (machine_->hasProgram()) machine_->restart();
}

void ExecutionController::step() {
    if (mode_ == RunMode::Running) return;
    std::lock_guard lock(machineMutex_);
    machine_->stepInstruction();
    mode_ = RunMode::Paused;
}

std::string ExecutionController::reconfigure(const MachineConfig& config) {
    mode_ = RunMode::Stopped;
    stateCv_.notify_all();
    std::lock_guard lock(machineMutex_);
    std::unique_ptr<Machine> fresh;
    try {
        fresh = std::make_unique<Machine>(config);
    } catch (const std::exception& e) {
        return e.what();
    }
    std::string error;
    if (const ProgramImage* program = machine_->program()) error = fresh->load(*program);
    machine_ = std::move(fresh);
    targetHz_ = config.cpuFrequencyHz;
    resetMeasurements();
    return error;
}

void ExecutionController::setTargetFrequency(uint64_t hz) {
    targetHz_ = hz;
    stateCv_.notify_all();
}

MachineSnapshot ExecutionController::snapshot() const {
    std::lock_guard lock(machineMutex_);
    const Machine& m = *machine_;
    const Cpu& cpu = m.cpu();
    MachineSnapshot s;
    s.mode = mode_.load();
    s.hasProgram = m.hasProgram();
    if (const ProgramImage* p = m.program()) s.programTitle = p->title;
    s.cpuState = cpu.state();
    s.registers = cpu.registers();
    s.controlRegisters = cpu.controlRegisters();
    s.pc = cpu.pc();
    s.cycles = cpu.cycles();
    s.idleCycles = cpu.idleCycles();
    s.instructions = cpu.instructionsRetired();
    s.interruptsTaken = cpu.interruptsTaken();
    s.exceptionsTaken = cpu.exceptionsTaken();
    s.irqPending = m.interrupts().pending();
    s.irqMask = m.interrupts().mask();
    s.vsyncs = m.video().vsyncCount();
    s.framesPresented = m.video().presentedCount();
    s.timerExpirations = m.timer().expirations();
    s.exitCode = cpu.exitCode();
    s.fault = cpu.fault();
    s.measuredCyclesPerSecond = measuredCps_;
    s.measuredInstructionsPerSecond = measuredIps_;
    s.emulationLoad = load_;
    s.targetFrequencyHz = targetHz_.load();
    return s;
}

std::string ExecutionController::consoleOutput() const {
    std::lock_guard lock(machineMutex_);
    return machine_->console().output();
}

bool ExecutionController::latestFrame(uint64_t lastSequence, VideoFrame& out) const {
    std::lock_guard lock(machineMutex_);
    return machine_->video().latestFrame(lastSequence, out);
}

void ExecutionController::setPadState(const PadRegisters& state) {
    std::lock_guard lock(machineMutex_);
    machine_->input().setState(state);
}

void ExecutionController::withMachine(const std::function<void(Machine&)>& fn) {
    std::lock_guard lock(machineMutex_);
    fn(*machine_);
}

void ExecutionController::setStopCallback(std::function<void(StopReason)> callback) {
    std::lock_guard lock(stateMutex_);
    stopCallback_ = std::move(callback);
}

void ExecutionController::threadMain() {
#if defined(_WIN32)
    // Default Windows timer granularity is ~15.6 ms; pacing sleeps are ~1 ms.
    timeBeginPeriod(1);
    struct TimerPeriodGuard {
        ~TimerPeriodGuard() { timeEndPeriod(1); }
    } timerGuard;
#endif
    while (true) {
        {
            std::unique_lock lock(stateMutex_);
            stateCv_.wait(lock, [this] { return quit_.load() || mode_.load() == RunMode::Running; });
            if (quit_) return;
        }

        // Pacing reference (re-established whenever we fall behind or the target changes).
        uint64_t hz = targetHz_.load();
        auto refTime = Clock::now();
        uint64_t refCycles = 0;
        uint64_t winCycles = 0;
        uint64_t winInstr = 0;
        {
            std::lock_guard lock(machineMutex_);
            refCycles = winCycles = machine_->cycles();
            winInstr = machine_->cpu().instructionsRetired();
        }
        auto winStart = refTime;
        Clock::duration busy{};

        while (mode_.load() == RunMode::Running && !quit_.load()) {
            if (targetHz_.load() != hz) {
                hz = targetHz_.load();
                refTime = Clock::now();
                std::lock_guard lock(machineMutex_);
                refCycles = machine_->cycles();
            }
            const uint64_t slice = hz ? std::max<uint64_t>(hz / 1000, 1000) : 250'000;

            const auto t0 = Clock::now();
            RunResult result;
            uint64_t cycles = 0;
            uint64_t instr = 0;
            {
                std::lock_guard lock(machineMutex_);
                result = machine_->run(slice);
                cycles = machine_->cycles();
                instr = machine_->cpu().instructionsRetired();
            }
            const auto t1 = Clock::now();
            busy += t1 - t0;

            if (t1 - winStart >= std::chrono::milliseconds(500)) {
                const double dt = std::chrono::duration<double>(t1 - winStart).count();
                std::lock_guard lock(machineMutex_);
                measuredCps_ = static_cast<double>(cycles - winCycles) / dt;
                measuredIps_ = static_cast<double>(instr - winInstr) / dt;
                load_ = std::chrono::duration<double>(busy).count() / dt;
                winStart = t1;
                winCycles = cycles;
                winInstr = instr;
                busy = {};
            }

            if (result.reason != StopReason::BudgetExhausted) {
                mode_ = RunMode::Paused;
                {
                    std::lock_guard lock(machineMutex_);
                    resetMeasurements();
                }
                logInfo("Execution", "execution interrompue : {}", toString(result.reason));
                std::function<void(StopReason)> cb;
                {
                    std::lock_guard lock(stateMutex_);
                    cb = stopCallback_;
                }
                if (cb) cb(result.reason);
                break;
            }

            if (hz) {
                const double guestAhead = static_cast<double>(cycles - refCycles) / static_cast<double>(hz) -
                                          std::chrono::duration<double>(Clock::now() - refTime).count();
                if (guestAhead > 0) {
                    std::unique_lock lock(stateMutex_);
                    stateCv_.wait_for(lock, std::chrono::duration<double>(guestAhead), [this, hz] {
                        return quit_.load() || mode_.load() != RunMode::Running || targetHz_.load() != hz;
                    });
                } else if (guestAhead < -0.1) {
                    refTime = Clock::now();  // host too slow: accept running behind, do not catch up
                    refCycles = cycles;
                }
            }
        }
        if (mode_.load() != RunMode::Running) {
            std::lock_guard lock(machineMutex_);
            resetMeasurements();
        }
    }
}

}  // namespace ps5v::emu
