#pragma once

// Native execution of the project's x86-64 test programs, used as the
// reference (expected output) and for the measured comparison with the
// interpreter.
//
// How it works: the program is mapped at its guest addresses inside the host
// process with the same page rights, every `syscall` (0F 05) found by the
// linear disassembly of the code sections is replaced by `ud2` (0F 0B, same
// length), and the resulting trap (SIGILL on Linux, vectored exception on
// Windows) is handled by PS5 Virtual, which implements the test ABI
// (exit / putchar / puts) and resumes the program after the instruction.
//
// THERE IS NO ISOLATION: the code runs with the rights of PS5 Virtual. This
// mode is meant for the project's own test programs and must be requested
// explicitly (`ps5v-cli x86run --native`). It is refused when the host is not
// x86-64, lacks an extension the programs are compiled for (AVX2, FMA, BMI),
// or when the code sections cannot be fully disassembled.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "core/Result.h"
#include "loader/ElfLoader.h"
#include "x86/X86Interpreter.h"

namespace ps5v::x86 {

// Empty when native execution is possible on this host, otherwise the reason.
std::string nativeExecutionUnavailableReason();

struct NativeRunOptions {
    uint64_t pieBase = loader::kDefaultPieBase;  // other free address used if this one is taken
    double timeoutSeconds = 60.0;                // the guest is stopped after this delay
};

struct NativeRunResult {
    StopInfo stop;  // Exited, Fault (signal / exception), InstructionLimit (= timeout)
    std::string output;
    uint64_t syscalls = 0;
    double seconds = 0;  // from the jump to the entry point to the exit trap
    uint64_t base = 0;
    uint64_t entry = 0;
    std::size_t patchedSyscalls = 0;
};

Result<NativeRunResult> runNative(const loader::ElfImage& image, const NativeRunOptions& options = {});

// Host memory holding machine code that can be called (tests, entry stub).
class ExecutableBuffer {
public:
    explicit ExecutableBuffer(std::span<const uint8_t> code);
    ~ExecutableBuffer();
    ExecutableBuffer(const ExecutableBuffer&) = delete;
    ExecutableBuffer& operator=(const ExecutableBuffer&) = delete;
    [[nodiscard]] bool valid() const { return memory_ != nullptr; }
    [[nodiscard]] void* data() const { return memory_; }

private:
    void* memory_ = nullptr;
    std::size_t size_ = 0;
};

}  // namespace ps5v::x86
