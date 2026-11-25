#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "emulator/cpu/Isa.h"
#include "emulator/interrupts/InterruptController.h"
#include "emulator/memory/GuestMemory.h"

namespace ps5v::emu {

class Cpu;

enum class CpuState : uint8_t {
    Running,
    WaitingForInterrupt,  // WFI: idle until an enabled IRQ is pending
    Halted,               // HALT executed
    Breakpoint,           // BRK executed (resumable)
    Exited,               // guest called the EXIT syscall
    Faulted,              // unhandled exception (details in fault())
    Parked,               // secondary core not started yet (see the SMP device)
};
std::string_view toString(CpuState state);

struct FaultInfo {
    unsigned vector = 0;
    uint64_t pc = 0;
    uint64_t address = 0;
    uint32_t instruction = 0;
    std::string description;
};

struct TraceEntry {
    uint64_t pc = 0;
    uint32_t instruction = 0;
    uint64_t cycle = 0;
};

// Host-side services reachable with SYSCALL n (see system/Machine).
class SyscallHandler {
public:
    virtual ~SyscallHandler() = default;
    // Returns extra cycles charged for the call. May change CPU state (exit).
    virtual uint32_t handleSyscall(Cpu& cpu, uint16_t number) = 0;
};

// Interpreter for the PVX-1 pedagogical ISA (see Isa.h; this is not a PS5 CPU).
class Cpu {
public:
    Cpu(GuestMemory& memory, InterruptController& interrupts, unsigned coreId = 0);

    void reset(uint64_t entryPoint, uint64_t stackTop);
    // Starts a parked secondary core at `pc` with stack `sp`; its cycle counter
    // is aligned on the machine time `cycleNow`.
    void startAt(uint64_t pc, uint64_t sp, uint64_t cycleNow);
    [[nodiscard]] unsigned coreId() const { return coreId_; }
    void setSyscallHandler(SyscallHandler* handler) { syscalls_ = handler; }

    // Executes instructions until at least `cycleBudget` cycles have elapsed or
    // the CPU leaves the Running state. Returns the cycles actually consumed
    // (may exceed the budget by the cost of the last instruction).
    uint64_t run(uint64_t cycleBudget);
    // Executes exactly one instruction (or interrupt entry) if Running.
    uint64_t step();

    // Wakes from WFI / resumes after BRK.
    void resume();
    void requestExit(int64_t code);
    // Used by the machine to park the CPU (e.g. no program loaded).
    void forceState(CpuState state) { state_ = state; }
    void addIdleCycles(uint64_t cycles) { cycles_ += cycles; idleCycles_ += cycles; }

    // --- State access (debugger, syscalls, tests) ---------------------------
    [[nodiscard]] CpuState state() const { return state_; }
    [[nodiscard]] uint64_t reg(unsigned index) const { return regs_[index & 15]; }
    void setReg(unsigned index, uint64_t value) { regs_[index & 15] = value; }
    [[nodiscard]] const std::array<uint64_t, pvx::kRegisterCount>& registers() const { return regs_; }
    [[nodiscard]] uint64_t pc() const { return pc_; }
    void setPc(uint64_t pc) { pc_ = pc; }
    [[nodiscard]] uint64_t controlRegister(unsigned index) const {
        return index < pvx::kControlRegisterCount ? cr_[index] : 0;
    }
    [[nodiscard]] const std::array<uint64_t, pvx::kControlRegisterCount>& controlRegisters() const { return cr_; }
    [[nodiscard]] bool interruptsEnabled() const { return (cr_[pvx::CR_STATUS] & pvx::kStatusIE) != 0; }

    [[nodiscard]] uint64_t cycles() const { return cycles_; }
    [[nodiscard]] uint64_t idleCycles() const { return idleCycles_; }
    [[nodiscard]] uint64_t instructionsRetired() const { return retired_; }
    [[nodiscard]] uint64_t interruptsTaken() const { return interruptsTaken_; }
    [[nodiscard]] uint64_t exceptionsTaken() const { return exceptionsTaken_; }
    [[nodiscard]] const FaultInfo& fault() const { return fault_; }
    [[nodiscard]] int64_t exitCode() const { return exitCode_; }

    // --- Instruction trace ----------------------------------------------------
    void setTraceDepth(std::size_t depth);  // 0 disables tracing
    [[nodiscard]] bool tracing() const { return !trace_.empty(); }
    // Oldest first.
    [[nodiscard]] std::vector<TraceEntry> traceSnapshot() const;

private:
    void executeOne();
    void takeInterrupt();
    // Vectors through the IVT if a handler exists, otherwise faults the CPU.
    void raiseException(unsigned vector, uint64_t instrPc, uint32_t instruction, uint64_t faultAddress,
                        std::string description);
    void memoryFault(uint64_t instrPc, uint32_t instruction);
    bool enterHandler(uint64_t handler, uint64_t returnPc);
    bool push(uint64_t value);
    bool pop(uint64_t& value);
    void enterFaultedState(unsigned vector, uint64_t instrPc, uint32_t instruction, uint64_t address,
                           std::string description);

    bool atomicOp(uint8_t opc, uint64_t pc, uint32_t w, unsigned rd, unsigned base, unsigned value);

    GuestMemory& mem_;
    InterruptController& irq_;
    unsigned coreId_ = 0;
    SyscallHandler* syscalls_ = nullptr;

    std::array<uint64_t, pvx::kRegisterCount> regs_{};
    std::array<uint64_t, pvx::kControlRegisterCount> cr_{};
    uint64_t pc_ = 0;
    CpuState state_ = CpuState::Halted;

    uint64_t cycles_ = 0;
    uint64_t idleCycles_ = 0;
    uint64_t retired_ = 0;
    uint64_t interruptsTaken_ = 0;
    uint64_t exceptionsTaken_ = 0;
    int64_t exitCode_ = 0;
    FaultInfo fault_;

    std::vector<TraceEntry> trace_;
    std::size_t traceNext_ = 0;
    bool traceWrapped_ = false;
};

}  // namespace ps5v::emu
