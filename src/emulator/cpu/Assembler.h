#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "emulator/system/ProgramImage.h"

namespace ps5v::emu::pvx {

struct AssemblyDiagnostic {
    std::size_t line = 0;  // 1-based source line
    std::string message;
};

struct AssemblyResult {
    ProgramImage image;
    std::vector<AssemblyDiagnostic> errors;
    std::map<std::string, uint64_t> symbols;  // labels and .equ constants defined by the source

    [[nodiscard]] bool ok() const { return errors.empty(); }
    // "<name>:<line>: <message>" per error, one per line.
    [[nodiscard]] std::string errorReport(std::string_view sourceName) const;
};

// Two-pass assembler for PVX-1 source (.pvxasm). Syntax summary:
//   label:        ; comments start with ';' or '//'
//   .text / .data             select section (.text = R+X, .data = R+W)
//   .org ADDR                 section base (before any content)
//   .equ NAME, EXPR           constant
//   .byte/.half/.word/.dword  integer data      .ascii/.asciz "text"
//   .space N[, FILL]  .align N  .entry LABEL  .title/.author/.description "text"
//   Instructions: see Isa.h. Pseudo-instructions: LA/LI32 rd, imm32 (2 words),
//   LI64 rd, imm64 (6 words).
// Expressions: + - * / % << >> & | ^ ~, parentheses, 'c' chars, 0x / 0b numbers,
// symbols, and '.' (address of the current instruction).
// The ABI constants of the experimental machine (Abi.h) are predefined.
AssemblyResult assemble(std::string_view source);

const std::map<std::string, int64_t>& predefinedSymbols();

}  // namespace ps5v::emu::pvx
