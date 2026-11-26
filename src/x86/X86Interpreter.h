#pragma once

// x86-64 interpreter for a subset of the instruction set (v0.4).
//
// * Decoding is done by Zydis (the same decoder as the disassembler); decoded
//   instructions are kept per basic block in a cache (only for code pages that
//   are not writable, so that self-modifying code cannot run stale blocks).
// * User-mode, 64-bit mode only. Integer instructions used by compiled C
//   code, BMI1/BMI2, AVX/AVX2/FMA (VEX encoding), FS/GS segment bases, and
//   locked (atomic) read-modify-write instructions. Several interpreters can
//   share one GuestMemory and run on different host threads (one per guest
//   core): `lock`-prefixed instructions and xchg with memory are then truly
//   atomic (std::atomic_ref on the guest RAM).
// * Anything outside the supported subset stops execution with an explicit
//   error (address, bytes, instruction text); nothing is approximated.
//   Invalid opcodes, memory faults, misaligned aligned-vector accesses and
//   division errors are reported as faults.
// * `syscall` is handed to a host callback (the PS5 Virtual test ABI for the
//   project's test programs; it is NOT the PS5 system-call interface).

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "emulator/memory/GuestMemory.h"
#include "x86/X86Jit.h"

namespace ps5v::x86 {

namespace reg {
inline constexpr unsigned RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8,
                          R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15;
}  // namespace reg

namespace flags {
inline constexpr uint64_t CF = 1ULL << 0, PF = 1ULL << 2, AF = 1ULL << 4, ZF = 1ULL << 6, SF = 1ULL << 7,
                          DF = 1ULL << 10, OF = 1ULL << 11;
inline constexpr uint64_t Status = CF | PF | AF | ZF | SF | OF;
}  // namespace flags

struct alignas(32) VectorRegister {
    std::array<uint8_t, 32> bytes{};
};

struct CpuState {
    std::array<uint64_t, 16> gpr{};
    uint64_t rip = 0;
    uint64_t rflags = 0x202;  // IF + reserved bit 1
    std::array<VectorRegister, 16> ymm{};
    uint32_t mxcsr = 0x1F80;  // default: round to nearest, exceptions masked
    uint64_t fsBase = 0;      // FS / GS segment bases (thread-local storage)
    uint64_t gsBase = 0;
};

enum class StopReason : uint8_t {
    None,
    Exited,            // the program asked to exit (syscall handler)
    Fault,             // memory fault, #UD, #DE, #GP, int3, error raised by the syscall handler
    Unsupported,       // valid instruction outside the implemented subset
    InstructionLimit,  // instruction budget exhausted
    Paused,            // the syscall handler asked to stop after the current syscall (system layer)
    Interrupted,       // the interrupt flag was raised (checked between basic blocks)
};
std::string_view toString(StopReason reason);

struct StopInfo {
    StopReason reason = StopReason::None;
    int64_t exitCode = 0;   // StopReason::Exited
    uint64_t address = 0;   // RIP of the instruction that stopped execution
    std::string message;    // explicit description (empty for Exited / InstructionLimit)
};

// Dynamic recompilation of basic blocks (v0.6, experimental, X86Jit.h).
struct JitOptions {
    bool enabled = false;
    unsigned threshold = 2;               // a block is translated at its n-th execution
    unsigned maxBlockInstructions = 64;   // 1..64 (1: one instruction per translated block, tests)
};

class X86Interpreter;
// Called for every `syscall` (RIP already points after it; RCX/R11 are set as
// the CPU does). The handler uses state(), memory(), requestExit() and fail().
using SyscallHandler = std::function<void(X86Interpreter&)>;

class X86Interpreter {
public:
    explicit X86Interpreter(emu::GuestMemory& memory);
    ~X86Interpreter();
    X86Interpreter(const X86Interpreter&) = delete;
    X86Interpreter& operator=(const X86Interpreter&) = delete;

    CpuState& state() { return state_; }
    [[nodiscard]] const CpuState& state() const { return state_; }
    emu::GuestMemory& memory() { return memory_; }
    void setSyscallHandler(SyscallHandler handler) { syscall_ = std::move(handler); }

    // Executes at most `maxInstructions` instructions from state().rip.
    // On a fault, state().rip is the address of the faulting instruction and
    // the guest state is the one before it (precise faults).
    StopInfo run(uint64_t maxInstructions);

    // For the syscall handler.
    void requestExit(int64_t code);
    // Stops run() right after the current syscall (RIP after it) with StopReason::Paused.
    void requestPause();
    // When *flag becomes true, run() stops at the next basic-block boundary
    // (StopReason::Interrupted, precise state). nullptr = never.
    void setInterruptFlag(const std::atomic<bool>* flag);
    [[noreturn]] void fail(std::string message);

    [[nodiscard]] uint64_t instructionsExecuted() const { return executed_; }
    [[nodiscard]] std::size_t cachedBlocks() const;
    // Discards decoded code (needed only if code memory or permissions change).
    void flushCodeCache();

    // Turns dynamic recompilation on or off. False if it was asked for but is
    // unavailable on this host (jit::unavailableReason()); the interpreter alone then runs.
    // Translated code is not used while instruction tracing is on.
    bool setJit(const JitOptions& options);
    [[nodiscard]] bool jitEnabled() const;
    [[nodiscard]] jit::Stats jitStats() const;

    // Keeps the addresses of the last `depth` executed instructions (0 = off).
    void setTraceDepth(std::size_t depth);
    [[nodiscard]] std::vector<uint64_t> recentInstructions() const;

    // Mnemonics of the implemented subset (documentation, tests).
    static std::vector<std::string> supportedMnemonics();

private:
    struct Engine;
    friend struct Engine;
    emu::GuestMemory& memory_;
    CpuState state_;
    SyscallHandler syscall_;
    uint64_t executed_ = 0;
    std::unique_ptr<Engine> engine_;
};

}  // namespace ps5v::x86
