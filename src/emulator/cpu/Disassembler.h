#pragma once

#include <cstdint>
#include <string>

namespace ps5v::emu::pvx {

// Formats one PVX-1 instruction. `pc` is the address of the instruction and is
// used to print absolute branch/jump targets. Undefined opcodes print as ".word".
std::string disassemble(uint32_t word, uint64_t pc);

}  // namespace ps5v::emu::pvx
