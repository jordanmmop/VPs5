#include "emulator/diagnostics/MachineReport.h"

#include <algorithm>
#include <array>
#include <format>

#include "emulator/cpu/Disassembler.h"
#include "emulator/system/Machine.h"

namespace ps5v::diag {

using emu::Machine;

std::vector<DisassemblyLine> disassembleAround(const Machine& machine, uint64_t center, unsigned before,
                                               unsigned after) {
    std::vector<DisassemblyLine> out;
    center &= ~uint64_t{3};
    const uint64_t start = center >= uint64_t{before} * 4 ? center - uint64_t{before} * 4 : 0;
    const uint64_t pc = machine.cpu().pc();
    for (uint64_t a = start; a <= center + uint64_t{after} * 4; a += 4) {
        DisassemblyLine line;
        line.address = a;
        line.isPc = a == pc;
        std::array<uint8_t, 4> b{};
        line.readable = machine.memory().peek(a, b);
        if (line.readable) {
            line.word = uint32_t{b[0]} | (uint32_t{b[1]} << 8) | (uint32_t{b[2]} << 16) | (uint32_t{b[3]} << 24);
            line.text = emu::pvx::disassemble(line.word, a);
        } else {
            line.text = "<non mappe>";
        }
        out.push_back(std::move(line));
    }
    return out;
}

std::string hexDump(const Machine& machine, uint64_t address, std::size_t length) {
    std::string out;
    for (std::size_t off = 0; off < length; off += 16) {
        out += std::format("{:08X}  ", address + off);
        std::string ascii;
        for (std::size_t i = 0; i < 16 && off + i < length; ++i) {
            std::array<uint8_t, 1> b{};
            if (machine.memory().peek(address + off + i, b)) {
                out += std::format("{:02X} ", b[0]);
                ascii.push_back(b[0] >= 32 && b[0] < 127 ? static_cast<char>(b[0]) : '.');
            } else {
                out += "?? ";
                ascii.push_back(' ');
            }
            if (i == 7) out += ' ';
        }
        out += ' ' + ascii + '\n';
    }
    return out;
}

std::string describeMachine(const Machine& machine) {
    const emu::Cpu& cpu = machine.cpu();
    std::string out;
    out += std::format("Etat CPU : {}\n", emu::toString(cpu.state()));
    out += std::format("PC = 0x{:08X}   cycles = {}   instructions = {}\n", cpu.pc(), cpu.cycles(),
                       cpu.instructionsRetired());
    for (unsigned i = 0; i < emu::pvx::kRegisterCount; ++i) {
        out += std::format("{:>4} = 0x{:016X}{}", i == emu::pvx::kStackPointer ? "sp" : std::format("r{}", i),
                           cpu.reg(i), (i % 4 == 3) ? "\n" : "   ");
    }
    out += std::format("cr0(IVT)=0x{:X} cr1(STATUS)=0x{:X} cr2(CAUSE)={} cr3(FAULT_ADDR)=0x{:X} cr4(EPC)=0x{:X}\n",
                       cpu.controlRegister(0), cpu.controlRegister(1), cpu.controlRegister(2),
                       cpu.controlRegister(3), cpu.controlRegister(4));
    if (cpu.state() == emu::CpuState::Faulted) {
        const emu::FaultInfo& f = cpu.fault();
        out += std::format("FAUTE vecteur {} a PC=0x{:X} : {}\n", f.vector, f.pc, f.description);
    }
    const uint64_t where = cpu.state() == emu::CpuState::Faulted ? cpu.fault().pc : cpu.pc();
    out += "Code autour du PC :\n";
    for (const DisassemblyLine& l : disassembleAround(machine, where, 4, 4)) {
        out += std::format("{} {:08X}  {}  {}\n", l.address == where ? "=>" : "  ", l.address,
                           l.readable ? std::format("{:08X}", l.word) : std::string("--------"), l.text);
    }
    const auto trace = cpu.traceSnapshot();
    if (!trace.empty()) {
        out += std::format("Dernieres instructions executees ({}) :\n", std::min<std::size_t>(trace.size(), 16));
        const std::size_t first = trace.size() > 16 ? trace.size() - 16 : 0;
        for (std::size_t i = first; i < trace.size(); ++i) {
            out += std::format("  [{:>10}] {:08X}  {}\n", trace[i].cycle, trace[i].pc,
                               emu::pvx::disassemble(trace[i].instruction, trace[i].pc));
        }
    }
    return out;
}

}  // namespace ps5v::diag
