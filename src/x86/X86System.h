#pragma once

// Minimal system layer for the project's x86-64 test programs (v0.5).
//
// Test ABI v2 - an extension of tests/x86/src/ps5v_test_abi.h invented for the
// project; it is NOT the PS5 system-call interface. `syscall`, number in RAX,
// arguments in RDI, RSI, RDX, result in RAX (negative value = error code,
// Linux numbering: -3 no such thread, -11 try again, -12 no memory,
// -14 bad address, -22 invalid argument, -35 deadlock).
//    0 exit(code)                          ends the whole process
//    1 putchar(c)        2 puts(string)
//    3 map(size, prot) -> address          prot: 1 read, 2 write, 4 execute
//    4 unmap(address, size)                a whole region returned by map
//    5 protect(address, size, prot)        pages inside one mapped region
//    6 clock() -> nanoseconds              monotonic, since the process started
//    7 set_fs_base(address)                thread-local storage register
//    8 thread_create(entry, a0, a1) -> id  the thread starts at entry with RDI=a0, RSI=a1
//    9 thread_exit(code)
//   10 thread_join(id) -> exit code of that thread
//   11 futex_wait(address, expected)       sleeps while the 32-bit word == expected
//   12 futex_wake(address, count) -> number of threads woken
//   13 yield()           14 thread_id()      15 core_count()
// Test ABI v3 (v0.8):
//   16 gpu_submit(address, bytes)          executes a buffer of graphics commands
//                                          (format of src/gpu/GpuCommands.h) and returns
//                                          0 or an error code; -38 without a command processor
//
// Execution model: M guest threads on N guest cores, each core an
// X86Interpreter on a shared GuestMemory.
//  * Sequential mode (deterministic): lock-step rounds; calls that change
//    shared state are handled between two rounds.
//  * Parallel mode (v0.6, measured in docs/x86-performance.md): free-running
//    cores on host threads. Synchronisation calls (futex, join, yield, thread
//    exit) are handled at once by the calling core under a kernel lock, which
//    then switches to another runnable thread; every core is stopped (at the
//    next basic block) only for calls that change the memory map (map, unmap,
//    protect, thread creation). The v0.5 lock-step parallel mode (QuantumRunner
//    rounds) remains available for comparison (SystemConfig::lockstep).
// A futex check-then-sleep cannot miss a wake-up (both under the kernel lock,
// or between rounds). More runnable threads than cores: round-robin per quantum. ELF thread-local
// storage (PT_TLS) is set up for every thread like a program loader does
// (variant II: FS base = thread pointer, fs:0 holds the thread pointer).

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"
#include "loader/ElfLoader.h"
#include "x86/X86Interpreter.h"
#include "x86/X86Program.h"

namespace ps5v::gpu {
class CommandProcessor;
}

namespace ps5v::x86 {

namespace sys {
inline constexpr uint64_t Exit = 0, PutChar = 1, Puts = 2, Map = 3, Unmap = 4, Protect = 5, Clock = 6, SetFsBase = 7,
                          ThreadCreate = 8, ThreadExit = 9, ThreadJoin = 10, FutexWait = 11, FutexWake = 12,
                          Yield = 13, ThreadId = 14, CoreCount = 15, GpuSubmit = 16;
inline constexpr uint64_t kCallCount = 17;
inline constexpr int64_t ErrNoThread = -3, ErrAgain = -11, ErrNoMemory = -12, ErrFault = -14, ErrInvalid = -22,
                         ErrDeadlock = -35, ErrNoSys = -38;
}  // namespace sys

// Guest address areas (inside the 47-bit user space).
inline constexpr uint64_t kHeapAreaBase = 0x0000'1000'0000'0000ULL;    // map()
inline constexpr uint64_t kHeapAreaEnd = 0x0000'2000'0000'0000ULL;
inline constexpr uint64_t kSystemAreaBase = 0x0000'7000'0000'0000ULL;  // thread stacks, TLS blocks
inline constexpr uint64_t kSystemAreaEnd = 0x0000'7FFF'0000'0000ULL;   // below the main stack

struct SystemConfig {
    unsigned cores = 1;               // guest cores (1..8)
    bool parallel = true;             // one host thread per core; false = sequential, deterministic
    // Parallel mode only: true = v0.5 lock-step rounds (two barriers per quantum);
    // false (default, v0.6) = free-running cores, synchronisation calls handled at
    // once under a kernel lock, all cores stopped only for memory-map changes.
    bool lockstep = false;
    uint64_t quantum = 20'000;        // instructions per core between two scheduling points
    uint64_t maxInstructions = 10'000'000'000ULL;  // all threads together
    uint64_t pieBase = loader::kDefaultPieBase;
    uint64_t mainStackSize = kDefaultStackSize;
    uint64_t threadStackSize = 256 * 1024;
    unsigned maxThreads = 64;
    uint64_t maxMappedBytes = 1ULL << 30;  // budget of map()
    std::size_t traceDepth = 0;            // per core
    // Dynamic recompilation (v0.6): on by default, adopted on the measurements of
    // docs/x86-performance.md; ignored (interpreter alone) where the host cannot run it.
    JitOptions jit{true};
    bool hashMemory = false;               // SystemRunResult::memoryHash (translation checks)
    gpu::CommandProcessor* gpu = nullptr;  // graphics commands (call 16); not owned
    std::function<void(std::string_view)> onOutput;              // live console output
    std::function<std::string(unsigned core)> workerThreadSetup;  // host thread tuning (cores 1..n-1)
};

struct ThreadReport {
    uint32_t id = 0;
    std::string state;  // "termine", "bloque (join 2)", ...
    int64_t exitCode = 0;
    uint64_t instructions = 0;
};

// Where the time goes (ps5v-cli x86run --profile). Measured, not estimated.
struct SystemProfile {
    uint64_t rounds = 0;
    uint64_t quanta = 0;            // (core, round) pairs that ran a thread
    uint64_t pausedQuanta = 0;      // quanta cut short by a call handled between quanta
    uint64_t idleCoreQuanta = 0;    // (core, round) pairs without a runnable thread
    uint64_t threadSwitches = 0;    // a core started running another thread
    uint64_t deferredCalls = 0;     // calls handled between quanta (cores stopped)
    uint64_t immediateCalls = 0;    // calls handled on the calling core
    double roundSeconds = 0;        // wall time inside the rounds
    double coordinatorSeconds = 0;  // wall time between rounds (scheduling, deferred calls)
    double coreBusySeconds = 0;     // sum over cores of the time spent executing guest code
    double coreWaitSeconds = 0;     // lock-step: barrier waits; free-running: idle + stopped-by-others time
    uint64_t worldStops = 0;        // free-running: all cores stopped for a memory-map change / thread creation
    double worldStopSeconds = 0;    // time to stop every core and perform those operations
    std::array<uint64_t, sys::kCallCount> callsByNumber{};
};

struct SystemRunResult {
    StopInfo stop;            // process level (Exited: code of exit() or of thread 1)
    uint32_t stopThread = 0;  // thread that ended the process (exit, fault...)
    std::string output;
    uint64_t instructions = 0;  // all threads
    uint64_t syscalls = 0;
    uint64_t rounds = 0;        // scheduling rounds (quanta)
    double seconds = 0;
    uint64_t base = 0;
    uint64_t entry = 0;
    unsigned cores = 1;
    bool parallel = false;
    std::vector<uint64_t> coreInstructions;
    std::vector<ThreadReport> threads;
    uint32_t peakThreads = 0;       // simultaneously alive
    uint64_t peakMappedBytes = 0;   // map() regions
    bool tls = false;               // the program has a PT_TLS segment
    std::size_t blocks = 0;         // decoded blocks kept by all cores
    std::vector<uint64_t> trace;    // last instructions of the core that stopped the process
    CpuState finalState;            // thread that stopped the process
    std::vector<std::string> workerReports;
    SystemProfile profile;
    uint64_t memoryHash = 0;  // FNV-1a of every RAM region (addresses, sizes, contents) if asked
    bool jitActive = false;  // translated code was allowed on every core
    jit::Stats jit;          // summed over the cores
};

Result<SystemRunResult> runSystem(const loader::ElfImage& image, const SystemConfig& config = {});

}  // namespace ps5v::x86
