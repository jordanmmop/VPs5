#pragma once

// x86-64 disassembly (decoding only - nothing is executed) built on Zydis.
// Intel syntax, formatted to be comparable with `llvm-objdump -d -M intel`.

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "loader/ElfLoader.h"

namespace ps5v::x86 {

struct Instruction {
    uint64_t address = 0;
    uint8_t length = 0;
    std::array<uint8_t, 15> bytes{};
    bool valid = false;       // false: undecodable byte, shown as ".byte 0x.."
    std::string mnemonic;     // e.g. "vfmadd231ps"
    std::string text;         // full instruction, e.g. "mov qword ptr [rbp-0x8], rax"
};

struct CodeRange {
    std::string name;  // section name (".text") or "segment N"
    uint64_t start = 0;
    std::vector<Instruction> instructions;
};

// Decodes `code` located at guest address `address` (at most `maxInstructions`).
std::vector<Instruction> disassemble(std::span<const uint8_t> code, uint64_t address,
                                     std::size_t maxInstructions = SIZE_MAX);

// Disassembles the executable sections of an ELF image (SHF_EXECINSTR), or its
// executable PT_LOAD segments when the file has no section table. `bias` is
// added to every address (load base of a position-independent program).
std::vector<CodeRange> disassembleExecutable(const loader::ElfImage& image, uint64_t bias = 0);

std::string bytesToHex(const Instruction& instruction);  // "48 89 e5"
const char* decoderVersion();                              // "Zydis 4.1.x"

}  // namespace ps5v::x86
