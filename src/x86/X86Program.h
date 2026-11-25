#pragma once

// Runs one of the project's x86-64 test programs in the interpreter.
//
// System calls follow the PS5 Virtual *test ABI* (tests/x86/src/ps5v_test_abi.h):
//   syscall, number in RAX, argument in RDI, result in RAX
//   0 = exit(code)   1 = putchar(c)   2 = puts(NUL-terminated string)
// This is a convention invented for the project, NOT the PS5 system-call
// interface (which is not publicly documented).

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"
#include "loader/ElfLoader.h"
#include "x86/X86Interpreter.h"

namespace ps5v::x86 {

namespace testabi {
inline constexpr uint64_t Exit = 0, PutChar = 1, Puts = 2;
}  // namespace testabi

// Guest stack: 1 MiB below the top of the 47-bit user space. At the entry
// point RSP = top - 8 and [RSP] = 0, as right after a `call` (the SysV ABI
// alignment C code expects); returning from the entry point faults at 0.
inline constexpr uint64_t kStackTop = 0x0000'7FFF'FFFF'0000ULL;
inline constexpr uint64_t kDefaultStackSize = 1ULL << 20;
inline constexpr std::size_t kMaxOutput = 1ULL << 20;  // console output limit (bytes)

struct ProgramRunOptions {
    uint64_t maxInstructions = 10'000'000'000ULL;
    uint64_t pieBase = loader::kDefaultPieBase;
    uint64_t stackSize = kDefaultStackSize;
    std::size_t traceDepth = 0;
    std::function<void(std::string_view)> onOutput;  // optional live console output
};

struct ProgramRunResult {
    StopInfo stop;
    std::string output;
    uint64_t instructions = 0;
    uint64_t syscalls = 0;
    double seconds = 0;
    uint64_t base = 0;
    uint64_t entry = 0;
    std::size_t blocks = 0;          // decoded basic blocks kept in the cache
    std::vector<uint64_t> trace;     // last executed instruction addresses (traceDepth)
    CpuState finalState;
};

// Executes the test-ABI system call pending in `cpu` (used by runProgram and tests).
void handleTestAbiSyscall(X86Interpreter& cpu, std::string& output, const std::function<void(std::string_view)>& live);

// Loading problems (refused file, collision) are failures; everything that
// happens in the guest is reported in ProgramRunResult::stop.
Result<ProgramRunResult> runProgram(const loader::ElfImage& image, const ProgramRunOptions& options = {});

}  // namespace ps5v::x86
