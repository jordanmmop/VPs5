#pragma once

// Experimental dynamic recompiler for the x86-64 interpreter (v0.6, extended in v0.7).
//
// Guest and host are both x86-64, so a basic block is translated by
// re-encoding its instructions for the host (Zydis encoder):
//  * Guest general registers live in the host registers of the same number
//    while translated code runs (identity mapping), except RSP: the host
//    keeps its own stack and the guest RSP lives in the JIT context. Guest
//    status flags live in the host RFLAGS, guest ymm registers in the host
//    ymm registers (v0.7, when the host has AVX2 and FMA).
//  * Every guest memory access goes through a per-core software TLB built
//    into the translated code (guest page -> host page, read and write
//    tables). A miss, an access crossing a page or a misaligned atomic leaves
//    the translated code at that instruction: the interpreter executes it
//    (precise faults, MMIO, page crossings) and the TLB is then filled.
//  * Translated (whitelist): moves, arithmetic and logic, multiplications,
//    shifts, setcc / cmovcc, atomics with lock, push / pop / call / ret / jmp /
//    jcc; v0.7: the VEX vector subset of the interpreter (AVX, AVX2, FMA),
//    BMI1 / BMI2 / popcnt / lzcnt when the host has them, div / idiv (the
//    cases that fault are left to the interpreter), and a table of indirect
//    branch targets for ret / jmp / call through a register or memory. A
//    block is translated up to its first other instruction; the interpreter
//    runs the rest of the block. System calls, string instructions, AH..DH
//    and memory barriers always run in the interpreter.
//  * Blocks are chained: an exit to a constant address that has a translated
//    block is patched into a direct jump. Every block starts by charging its
//    length to the instruction budget and leaves if the budget does not cover
//    it, so instruction counts stay exact and execution returns to the
//    interpreter loop at the latest when the quantum is used up. Translated code is never
//    writable while it can run (W^X) and is only built from code pages that
//    are not writable (like the interpreter's block cache).
// Measured against the interpreter in docs/x86-performance.md; adopted (or
// not) only on those measurements.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "emulator/memory/GuestMemory.h"

namespace ps5v::x86 {

struct CpuState;

namespace jit {

// Empty if translation can run on this host, otherwise why it cannot.
std::string unavailableReason();

struct Block;

struct Exit {
    uint64_t rip = 0;          // next guest instruction (unless dynamic)
    uint32_t completed = 0;    // instructions of its block completed before this exit
    uint32_t refund = 0;       // instructions of its block charged to the budget but not executed
    bool dynamic = false;      // indirect branch / return: target in the context
    bool miss = false;         // memory access not served by the TLB
    bool linkable = false;     // constant target: can become a direct jump to its translated block
    bool linked = false;
    uint32_t patchOffset = 0;  // rel32 field of that jump, from Block::code
    const Block* block = nullptr;
};

struct Block {
    const uint8_t* code = nullptr;  // entry: charges `count` to the budget
    uint64_t address = 0;           // guest address
    uint32_t count = 0;             // translated guest instructions (prefix of the interpreter block)
};

struct ExitInfo {
    uint64_t executed = 0;          // guest instructions executed (every chained block)
    const Block* block = nullptr;   // block of the exit taken
    uint32_t completed = 0;         // instructions of that block completed
    bool miss = false;
};

struct Stats {
    uint64_t blocks = 0;            // translated blocks
    uint64_t instructions = 0;      // guest instructions in translated blocks
    uint64_t rejected = 0;          // interpreter blocks with no translatable prefix
    uint64_t entries = 0;           // entries from the interpreter loop
    uint64_t links = 0;             // exits patched into direct jumps (chaining)
    uint64_t executed = 0;          // guest instructions executed by translated code
    uint64_t misses = 0;            // exits on a TLB miss
    uint64_t flushes = 0;           // code cache flushes (full, mappings changed)
    uint64_t codeBytes = 0;         // host code currently in the cache
    double compileSeconds = 0;
};

class Engine {
public:
    explicit Engine(emu::GuestMemory& memory);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    [[nodiscard]] bool ready() const;
    // Translates at most `maxInstructions` instructions from `address` (bytes
    // read from guest memory). nullptr: nothing translatable at the start, or
    // the code cache is full (call flush(), which invalidates every Block).
    const Block* translate(uint64_t address, unsigned maxInstructions, bool& cacheFull);
    // Runs translated code from `block` on `state` with at most `budget`
    // instructions (budget >= block.count); RIP is set from the exit taken.
    ExitInfo execute(const Block& block, CpuState& state, uint64_t budget);
    // After a miss: fills the TLB entry of the faulting page when it is plain
    // RAM with the needed rights (otherwise the next run misses again).
    void fillTlb();
    void flushTlb();
    void flush();  // drops every translated block
    // Cleared when the guest memory map changed (GuestMemory::generation()).
    void syncGeneration(uint64_t generation);
    [[nodiscard]] const Stats& stats() const;

    struct Impl;  // implementation detail (X86Jit.cpp)

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace jit
}  // namespace ps5v::x86
