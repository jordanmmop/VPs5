#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ps5v::emu {
class Machine;
}

namespace ps5v::diag {

struct DisassemblyLine {
    uint64_t address = 0;
    uint32_t word = 0;
    bool readable = false;
    bool isPc = false;
    std::string text;
};

// Disassembles `before` instructions before and `after` after `center`
// (debugger access: permissions ignored, unmapped words marked unreadable).
std::vector<DisassemblyLine> disassembleAround(const emu::Machine& machine, uint64_t center, unsigned before,
                                               unsigned after);

// Classic 16-bytes-per-line hex dump; "??" for unmapped bytes.
std::string hexDump(const emu::Machine& machine, uint64_t address, std::size_t length);

// Human-readable state report (CPU state, registers, fault, code around PC,
// recent instruction trace). Written to the log and printed by ps5v-cli on faults.
std::string describeMachine(const emu::Machine& machine);

}  // namespace ps5v::diag
