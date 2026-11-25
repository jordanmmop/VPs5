#include "emulator/system/Machine.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <stdexcept>
#include <thread>

#include "core/Logger.h"
#include "emulator/cpu/Disassembler.h"
#include "emulator/system/Abi.h"
#include "emulator/system/SpinBarrier.h"

namespace ps5v::emu {

using namespace abi;

std::string_view toString(StopReason reason) {
    switch (reason) {
        case StopReason::BudgetExhausted: return "budget de cycles épuisé";
        case StopReason::Halted: return "HALT";
        case StopReason::Breakpoint: return "point d'arrêt";
        case StopReason::Exited: return "programme terminé";
        case StopReason::Faulted: return "faute";
        case StopReason::NoProgram: return "aucun programme";
    }
    return "?";
}

namespace {
uint64_t roundUpToPage(uint64_t v) { return (v + GuestMemory::kPageSize - 1) & ~(GuestMemory::kPageSize - 1); }
}  // namespace

// ============================================================================
// Parallel execution: cores 1..n-1 on worker threads, core 0 on the caller.
// Two barriers per quantum: "start" releases the workers, "end" waits for all
// (spin-then-block barriers, see SpinBarrier.h).
// ============================================================================
class Machine::ParallelRunner {
public:
    ParallelRunner(Machine& machine, unsigned workers)
        : machine_(machine), start_(workers + 1), end_(workers + 1) {
        reports_.resize(workers + 1);
        for (unsigned core = 1; core <= workers; ++core) threads_.emplace_back([this, core] { workerMain(core); });
    }

    ~ParallelRunner() {
        quit_.store(true);
        start_.arriveAndWait();  // workers observe quit_ and return
        for (auto& t : threads_) t.join();
    }

    ParallelRunner(const ParallelRunner&) = delete;
    ParallelRunner& operator=(const ParallelRunner&) = delete;

    void runQuantum(uint64_t limit) {
        limit_.store(limit);
        start_.arriveAndWait();
        machine_.runCoreUntil(0, limit);
        end_.arriveAndWait();
    }

    std::vector<std::string> reports() const {
        std::lock_guard lock(reportMutex_);
        return reports_;
    }

private:
    void workerMain(unsigned core) {
        std::string report = std::format("coeur {} : thread hote dedie", core);
        if (machine_.config_.workerThreadSetup) report = machine_.config_.workerThreadSetup(core);
        {
            std::lock_guard lock(reportMutex_);
            reports_[core] = report;
        }
        while (true) {
            start_.arriveAndWait();
            if (quit_.load()) return;
            machine_.runCoreUntil(core, limit_.load());
            end_.arriveAndWait();
        }
    }

    Machine& machine_;
    SpinBarrier start_;
    SpinBarrier end_;
    std::atomic<uint64_t> limit_{0};
    std::atomic<bool> quit_{false};
    std::vector<std::thread> threads_;
    mutable std::mutex reportMutex_;
    std::vector<std::string> reports_;
};

// ============================================================================
Machine::Machine(const MachineConfig& config) : config_(config), timer_(scheduler_, irq_), video_(scheduler_, irq_, memory_), input_(irq_) {
    if (config_.ramSize < 256 * 1024 || config_.ramSize % GuestMemory::kPageSize != 0 ||
        config_.ramSize > kFramebufferBase) {
        throw std::invalid_argument(std::format("taille de RAM invalide : {} octets", config_.ramSize));
    }
    if (config_.cpuFrequencyHz == 0) throw std::invalid_argument("frequence CPU nulle");
    if (config_.refreshRateHz == 0) throw std::invalid_argument("frequence de rafraichissement nulle");
    if (config_.cores == 0 || config_.cores > kMaxCores) {
        throw std::invalid_argument(std::format("nombre de coeurs invalide : {} (1..{})", config_.cores, kMaxCores));
    }
    config_.smpQuantum = std::max<uint64_t>(config_.smpQuantum, 100);

    for (unsigned i = 0; i < config_.cores; ++i) {
        cores_.push_back(std::make_unique<Cpu>(memory_, i == 0 ? irq_ : noIrq_, i));
        cores_.back()->setSyscallHandler(this);
        cores_.back()->setTraceDepth(config_.traceDepth);
    }
    busyNanos_.assign(config_.cores, 0);
    sysInfo_ = std::make_unique<SysInfoDevice>(config_.ramSize, config_.cpuFrequencyHz, config_.refreshRateHz,
                                               config_.cores, [this] { return cores_[0]->cycles(); });
    smp_ = std::make_unique<SmpDevice>(config_.cores);
    memory_.setHostAllocationOptions(config_.hostMemory);
    buildAddressSpace();
    reset();
    if (config_.parallel && config_.cores > 1) runner_ = std::make_unique<ParallelRunner>(*this, config_.cores - 1);
}

Machine::~Machine() { runner_.reset(); }

void Machine::buildAddressSpace() {
    memory_.mapRam("RAM", kRamBase, config_.ramSize, perm::RW);
    memory_.mapRam("Framebuffer", kFramebufferBase, roundUpToPage(kFramebufferBytes), perm::RW);
    memory_.mapMmio("Console", kConsoleBase, kDevicePageSize, &console_);
    memory_.mapMmio("Minuteur", kTimerBase, kDevicePageSize, &timer_);
    memory_.mapMmio("Interruptions", kIntcBase, kDevicePageSize, &irq_);
    memory_.mapMmio("Video", kVideoBase, kDevicePageSize, &video_);
    memory_.mapMmio("Manette", kInputBase, kDevicePageSize, &input_);
    memory_.mapMmio("SysInfo", kSysInfoBase, kDevicePageSize, sysInfo_.get());
    memory_.mapMmio("SMP", kSmpBase, kDevicePageSize, smp_.get());
}

void Machine::reset() {
    memory_.clearRam();
    memory_.setPermissions(kRamBase, config_.ramSize, perm::RW);
    memory_.setPermissions(kRamBase, GuestMemory::kPageSize, perm::None);  // null-pointer trap
    scheduler_.reset();
    irq_.reset();
    console_.reset();
    timer_.reset();
    input_.reset();
    smp_->reset();
    video_.reset(std::max<uint64_t>(1, config_.cpuFrequencyHz / config_.refreshRateHz));
    for (auto& core : cores_) {
        core->reset(0, config_.ramSize);
        core->forceState(core->coreId() == 0 ? CpuState::Halted : CpuState::Parked);
    }
    std::fill(busyNanos_.begin(), busyNanos_.end(), 0);
    rngState_ = config_.randomSeed ? config_.randomSeed : 0x9E3779B97F4A7C15ULL;
    stopCore_ = 0;
    loggedFault_ = false;
}

std::string Machine::load(const ProgramImage& image) {
    if (std::string err = validateProgram(image); !err.empty()) return err;
    for (const ProgramSegment& s : image.segments) {
        if (s.address + s.memorySize > config_.ramSize) {
            return std::format("segment 0x{:X}+0x{:X} hors de la RAM ({} Mio)", s.address, s.memorySize,
                               config_.ramSize >> 20);
        }
    }
    reset();
    for (const ProgramSegment& s : image.segments) {
        if (!memory_.poke(s.address, s.data)) return std::format("ecriture du segment 0x{:X} impossible", s.address);
        memory_.setPermissions(s.address, s.memorySize, s.permissions);
    }
    cores_[0]->reset(image.entryPoint, config_.ramSize);
    program_ = image;
    logInfo("Machine", "programme '{}' charge : {} segment(s), point d'entree 0x{:X}, {} coeur(s){}",
            image.title.empty() ? "(sans titre)" : image.title, image.segments.size(), image.entryPoint,
            config_.cores, runner_ ? " en parallele" : "");
    return {};
}

std::string Machine::restart() {
    if (!program_) return "aucun programme charge";
    const ProgramImage copy = *program_;
    return load(copy);
}

double Machine::guestSeconds() const {
    return static_cast<double>(cycles()) / static_cast<double>(config_.cpuFrequencyHz);
}

void Machine::resumeFromBreakpoint() {
    for (auto& core : cores_) {
        if (core->state() == CpuState::Breakpoint) core->resume();
    }
}

uint64_t Machine::totalInstructions() const {
    uint64_t n = 0;
    for (const auto& core : cores_) n += core->instructionsRetired();
    return n;
}

std::vector<CoreStats> Machine::coreStats() const {
    std::vector<CoreStats> out;
    for (std::size_t i = 0; i < cores_.size(); ++i) {
        const Cpu& c = *cores_[i];
        out.push_back({c.state(), c.pc(), c.cycles(), c.idleCycles(), c.instructionsRetired(), busyNanos_[i]});
    }
    return out;
}

std::vector<std::string> Machine::workerReports() const {
    return runner_ ? runner_->reports() : std::vector<std::string>{};
}

std::optional<StopReason> Machine::checkStop() {
    for (const auto& core : cores_) {
        if (core->state() == CpuState::Faulted) {
            stopCore_ = core->coreId();
            return StopReason::Faulted;
        }
    }
    for (const auto& core : cores_) {
        if (core->state() == CpuState::Exited) {
            stopCore_ = core->coreId();
            return StopReason::Exited;
        }
    }
    for (const auto& core : cores_) {
        if (core->state() == CpuState::Breakpoint) {
            stopCore_ = core->coreId();
            return StopReason::Breakpoint;
        }
    }
    if (cores_[0]->state() == CpuState::Halted) {
        stopCore_ = 0;
        return StopReason::Halted;
    }
    return std::nullopt;
}

void Machine::logFaultOnce(StopReason reason) {
    if (reason != StopReason::Faulted || loggedFault_) return;
    loggedFault_ = true;
    const Cpu& c = *cores_[stopCore_];
    const FaultInfo& f = c.fault();
    logError("CPU", "coeur {} : {} | PC=0x{:X} instruction='{}' (cycle {})", stopCore_, f.description, f.pc,
             pvx::disassemble(f.instruction, f.pc), c.cycles());
}

void Machine::applySmpRequests() {
    for (const SmpDevice::StartRequest& req : smp_->takeStartRequests()) {
        cores_[req.core]->startAt(req.pc, req.sp, cores_[0]->cycles());
        smp_->markStarted(req.core);
        logDebug("SMP", "coeur {} demarre a PC=0x{:X} SP=0x{:X}", req.core, req.pc, req.sp);
    }
    const uint32_t wake = smp_->takeWakeMask();
    for (unsigned i = 0; i < cores_.size(); ++i) {
        if ((wake & (1U << i)) && cores_[i]->state() == CpuState::WaitingForInterrupt) cores_[i]->resume();
    }
}

void Machine::runCoreUntil(unsigned index, uint64_t limit) {
    Cpu& c = *cores_[index];
    const auto t0 = std::chrono::steady_clock::now();
    while (c.cycles() < limit) {
        if (c.state() == CpuState::Running) {
            c.run(limit - c.cycles());
        } else {
            c.addIdleCycles(limit - c.cycles());  // WFI, parked, halted...: time still passes
        }
    }
    busyNanos_[index] += static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
}

RunResult Machine::run(uint64_t cycles) {
    if (!program_) return {StopReason::NoProgram, 0, 0};
    return cores_.size() == 1 ? runSingle(cycles) : runMulti(cycles);
}

RunResult Machine::runSingle(uint64_t cycles) {
    Cpu& cpu = *cores_[0];
    const uint64_t startCycles = cpu.cycles();
    const uint64_t startInstr = cpu.instructionsRetired();
    const uint64_t target = startCycles + cycles;
    input_.pollHostChanges();
    const auto t0 = std::chrono::steady_clock::now();

    while (true) {
        scheduler_.advanceTo(cpu.cycles());  // fire everything that is due
        const uint64_t now = cpu.cycles();
        if (now >= target) break;
        uint64_t limit = target;
        if (auto next = scheduler_.nextEventCycle()) limit = std::min(limit, *next);

        const CpuState state = cpu.state();
        if (state == CpuState::WaitingForInterrupt) {
            if (irq_.hasDeliverable()) {
                cpu.resume();
            } else {
                cpu.addIdleCycles(limit - now);  // skip idle time straight to the next event
            }
            continue;
        }
        if (state != CpuState::Running) break;
        cpu.run(limit - now);
    }
    busyNanos_[0] += static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());

    const StopReason reason = checkStop().value_or(StopReason::BudgetExhausted);
    logFaultOnce(reason);
    return {reason, cpu.cycles() - startCycles, cpu.instructionsRetired() - startInstr};
}

RunResult Machine::runMulti(uint64_t cycles) {
    Cpu& boot = *cores_[0];
    const uint64_t startCycles = boot.cycles();
    const uint64_t startInstr = totalInstructions();
    const uint64_t target = startCycles + cycles;
    input_.pollHostChanges();

    std::optional<StopReason> stop;
    while (true) {
        applySmpRequests();
        scheduler_.advanceTo(boot.cycles());
        if ((stop = checkStop())) break;
        const uint64_t now = boot.cycles();
        if (now >= target) break;
        uint64_t limit = std::min(target, now + config_.smpQuantum);
        if (auto next = scheduler_.nextEventCycle()) limit = std::min(limit, *next);

        if (boot.state() == CpuState::WaitingForInterrupt && irq_.hasDeliverable()) boot.resume();
        const bool anyRunning = std::any_of(cores_.begin(), cores_.end(),
                                            [](const auto& c) { return c->state() == CpuState::Running; });
        if (!anyRunning) {
            // Every core is idle: skip straight to the next event, no thread wake-up needed.
            for (auto& c : cores_) {
                if (c->cycles() < limit) c->addIdleCycles(limit - c->cycles());
            }
            continue;
        }
        if (runner_) {
            runner_->runQuantum(limit);
        } else {
            for (unsigned i = 0; i < cores_.size(); ++i) runCoreUntil(i, limit);
        }
    }
    const StopReason reason = stop.value_or(StopReason::BudgetExhausted);
    logFaultOnce(reason);
    return {reason, boot.cycles() - startCycles, totalInstructions() - startInstr};
}

RunResult Machine::stepInstruction() {
    if (!program_) return {StopReason::NoProgram, 0, 0};
    Cpu& cpu = *cores_[0];
    const uint64_t startCycles = cpu.cycles();
    const uint64_t startInstr = cpu.instructionsRetired();
    input_.pollHostChanges();
    applySmpRequests();
    scheduler_.advanceTo(cpu.cycles());
    if (cpu.state() == CpuState::Breakpoint) cpu.resume();
    if (cpu.state() == CpuState::WaitingForInterrupt) {
        if (irq_.hasDeliverable()) {
            cpu.resume();
        } else if (auto next = scheduler_.nextEventCycle()) {
            cpu.addIdleCycles(*next - cpu.cycles());
            scheduler_.advanceTo(cpu.cycles());
            if (irq_.hasDeliverable()) cpu.resume();
        }
    }
    if (cpu.state() == CpuState::Running) {
        cpu.step();
        scheduler_.advanceTo(cpu.cycles());
    }
    return {checkStop().value_or(StopReason::BudgetExhausted), cpu.cycles() - startCycles,
            cpu.instructionsRetired() - startInstr};
}

// Called from any core's host thread: shared state is either thread-safe
// (console, logger) or protected here (random generator).
uint32_t Machine::handleSyscall(Cpu& cpu, uint16_t number) {
    const uint64_t a1 = cpu.reg(1);
    switch (number) {
        case SYS_EXIT:
            cpu.requestExit(static_cast<int64_t>(a1));
            logInfo("Machine", "le programme s'est termine avec le code {} (coeur {})", static_cast<int64_t>(a1),
                    cpu.coreId());
            return 0;
        case SYS_PUTCHAR:
            console_.putChar(static_cast<uint8_t>(a1));
            return 0;
        case SYS_PUTS: {
            std::string text;
            for (uint64_t i = 0; i < 4096; ++i) {
                uint8_t c = 0;
                if (!memory_.read<uint8_t>(a1 + i, c)) {
                    logWarning("Machine", "SYS_PUTS : {}", describe(memory_.lastFault()));
                    cpu.setReg(0, ~uint64_t{0});
                    return 4;
                }
                if (c == 0) break;
                text.push_back(static_cast<char>(c));
            }
            console_.putString(text);
            cpu.setReg(0, text.size());
            return static_cast<uint32_t>(text.size() / 4);
        }
        case SYS_PRINT_INT:
            console_.putString(std::to_string(static_cast<int64_t>(a1)));
            return 8;
        case SYS_PRINT_HEX:
            console_.putString(std::format("0x{:X}", a1));
            return 8;
        case SYS_GET_CYCLES:
            cpu.setReg(0, cpu.cycles());
            return 0;
        case SYS_GET_TIME_US: {
            const uint64_t c = cpu.cycles();
            const uint64_t hz = config_.cpuFrequencyHz;
            cpu.setReg(0, (c / hz) * 1'000'000 + (c % hz) * 1'000'000 / hz);
            return 0;
        }
        case SYS_RANDOM: {
            std::lock_guard lock(rngMutex_);
            uint64_t x = rngState_;
            x ^= x >> 12;
            x ^= x << 25;
            x ^= x >> 27;
            rngState_ = x;
            cpu.setReg(0, x * 0x2545F4914F6CDD1DULL);
            return 0;
        }
        default:
            logWarning("Machine", "SYSCALL {} inconnu (PC=0x{:X}) : r0 = -1", number, cpu.pc() - 4);
            cpu.setReg(0, ~uint64_t{0});
            return 0;
    }
}

}  // namespace ps5v::emu
