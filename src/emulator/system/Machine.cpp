#include "emulator/system/Machine.h"

#include <algorithm>
#include <format>
#include <stdexcept>

#include "core/Logger.h"
#include "emulator/cpu/Disassembler.h"
#include "emulator/system/Abi.h"

namespace ps5v::emu {

using namespace abi;

std::string_view toString(StopReason reason) {
    switch (reason) {
        case StopReason::BudgetExhausted: return "budget de cycles epuise";
        case StopReason::Halted: return "HALT";
        case StopReason::Breakpoint: return "point d'arret";
        case StopReason::Exited: return "programme termine";
        case StopReason::Faulted: return "faute";
        case StopReason::NoProgram: return "aucun programme";
    }
    return "?";
}

namespace {
uint64_t roundUpToPage(uint64_t v) { return (v + GuestMemory::kPageSize - 1) & ~(GuestMemory::kPageSize - 1); }
}  // namespace

Machine::Machine(const MachineConfig& config)
    : config_(config),
      cpu_(memory_, irq_),
      timer_(scheduler_, irq_),
      video_(scheduler_, irq_, memory_),
      input_(irq_) {
    if (config_.ramSize < 256 * 1024 || config_.ramSize % GuestMemory::kPageSize != 0 ||
        config_.ramSize > kFramebufferBase) {
        throw std::invalid_argument(std::format("taille de RAM invalide : {} octets", config_.ramSize));
    }
    if (config_.cpuFrequencyHz == 0) throw std::invalid_argument("frequence CPU nulle");
    if (config_.refreshRateHz == 0) throw std::invalid_argument("frequence de rafraichissement nulle");
    sysInfo_ = std::make_unique<SysInfoDevice>(config_.ramSize, config_.cpuFrequencyHz, config_.refreshRateHz,
                                               [this] { return cpu_.cycles(); });
    cpu_.setSyscallHandler(this);
    cpu_.setTraceDepth(config_.traceDepth);
    buildAddressSpace();
    reset();
}

Machine::~Machine() = default;

void Machine::buildAddressSpace() {
    memory_.mapRam("RAM", kRamBase, config_.ramSize, perm::RW);
    memory_.mapRam("Framebuffer", kFramebufferBase, roundUpToPage(kFramebufferBytes), perm::RW);
    memory_.mapMmio("Console", kConsoleBase, kDevicePageSize, &console_);
    memory_.mapMmio("Minuteur", kTimerBase, kDevicePageSize, &timer_);
    memory_.mapMmio("Interruptions", kIntcBase, kDevicePageSize, &irq_);
    memory_.mapMmio("Video", kVideoBase, kDevicePageSize, &video_);
    memory_.mapMmio("Manette", kInputBase, kDevicePageSize, &input_);
    memory_.mapMmio("SysInfo", kSysInfoBase, kDevicePageSize, sysInfo_.get());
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
    video_.reset(std::max<uint64_t>(1, config_.cpuFrequencyHz / config_.refreshRateHz));
    cpu_.reset(0, config_.ramSize);
    cpu_.forceState(CpuState::Halted);
    rngState_ = config_.randomSeed ? config_.randomSeed : 0x9E3779B97F4A7C15ULL;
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
    cpu_.reset(image.entryPoint, config_.ramSize);
    program_ = image;
    logInfo("Machine", "programme '{}' charge : {} segment(s), point d'entree 0x{:X}",
            image.title.empty() ? "(sans titre)" : image.title, image.segments.size(), image.entryPoint);
    return {};
}

std::string Machine::restart() {
    if (!program_) return "aucun programme charge";
    const ProgramImage copy = *program_;
    return load(copy);
}

double Machine::guestSeconds() const {
    return static_cast<double>(cpu_.cycles()) / static_cast<double>(config_.cpuFrequencyHz);
}

StopReason Machine::stopReasonFromCpu() const {
    switch (cpu_.state()) {
        case CpuState::Halted: return StopReason::Halted;
        case CpuState::Breakpoint: return StopReason::Breakpoint;
        case CpuState::Exited: return StopReason::Exited;
        case CpuState::Faulted: return StopReason::Faulted;
        default: return StopReason::BudgetExhausted;
    }
}

RunResult Machine::run(uint64_t cycles) {
    if (!program_) return {StopReason::NoProgram, 0, 0};
    const uint64_t startCycles = cpu_.cycles();
    const uint64_t startInstr = cpu_.instructionsRetired();
    const uint64_t target = startCycles + cycles;
    input_.pollHostChanges();

    while (true) {
        scheduler_.advanceTo(cpu_.cycles());  // fire everything that is due
        const uint64_t now = cpu_.cycles();
        if (now >= target) break;
        uint64_t limit = target;
        if (auto next = scheduler_.nextEventCycle()) limit = std::min(limit, *next);

        const CpuState state = cpu_.state();
        if (state == CpuState::WaitingForInterrupt) {
            if (irq_.hasDeliverable()) {
                cpu_.resume();
            } else {
                cpu_.addIdleCycles(limit - now);  // skip idle time straight to the next event
            }
            continue;
        }
        if (state != CpuState::Running) break;
        cpu_.run(limit - now);
    }

    RunResult result{stopReasonFromCpu(), cpu_.cycles() - startCycles, cpu_.instructionsRetired() - startInstr};
    if (result.reason == StopReason::Faulted && !loggedFault_) {
        loggedFault_ = true;
        const FaultInfo& f = cpu_.fault();
        logError("CPU", "{} | PC=0x{:X} instruction='{}' (cycle {})", f.description, f.pc,
                 pvx::disassemble(f.instruction, f.pc), cpu_.cycles());
    }
    return result;
}

RunResult Machine::stepInstruction() {
    if (!program_) return {StopReason::NoProgram, 0, 0};
    const uint64_t startCycles = cpu_.cycles();
    const uint64_t startInstr = cpu_.instructionsRetired();
    input_.pollHostChanges();
    scheduler_.advanceTo(cpu_.cycles());
    if (cpu_.state() == CpuState::Breakpoint) cpu_.resume();
    if (cpu_.state() == CpuState::WaitingForInterrupt) {
        if (irq_.hasDeliverable()) {
            cpu_.resume();
        } else if (auto next = scheduler_.nextEventCycle()) {
            cpu_.addIdleCycles(*next - cpu_.cycles());
            scheduler_.advanceTo(cpu_.cycles());
            if (irq_.hasDeliverable()) cpu_.resume();
        }
    }
    if (cpu_.state() == CpuState::Running) {
        cpu_.step();
        scheduler_.advanceTo(cpu_.cycles());
    }
    return {stopReasonFromCpu(), cpu_.cycles() - startCycles, cpu_.instructionsRetired() - startInstr};
}

uint32_t Machine::handleSyscall(Cpu& cpu, uint16_t number) {
    const uint64_t a1 = cpu.reg(1);
    switch (number) {
        case SYS_EXIT:
            cpu.requestExit(static_cast<int64_t>(a1));
            logInfo("Machine", "le programme s'est termine avec le code {}", static_cast<int64_t>(a1));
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
