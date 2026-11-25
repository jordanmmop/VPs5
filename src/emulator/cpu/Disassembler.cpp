#include "emulator/cpu/Disassembler.h"

#include <format>

#include "emulator/cpu/Isa.h"

namespace ps5v::emu::pvx {
namespace {

std::string reg(unsigned r) { return r == kStackPointer ? "sp" : std::format("r{}", r); }

std::string memOperand(unsigned base, int64_t offset) {
    if (offset == 0) return std::format("[{}]", reg(base));
    if (offset < 0) return std::format("[{}-{}]", reg(base), -offset);
    return std::format("[{}+{}]", reg(base), offset);
}

}  // namespace

std::string disassemble(uint32_t w, uint64_t pc) {
    const OpInfo* info = opInfo(opcodeOf(w));
    if (!info) return std::format(".word 0x{:08X}", w);
    const std::string m(info->mnemonic);
    const unsigned a = fieldA(w);
    const unsigned b = fieldB(w);
    const unsigned c = fieldC(w);
    const int64_t imm = info->unsignedImm ? static_cast<int64_t>(uimm16(w)) : simm16(w);

    switch (info->format) {
        case Format::None: return m;
        case Format::Rd:
        case Format::Rs: return std::format("{} {}", m, reg(a));
        case Format::RdRs: return std::format("{} {}, {}", m, reg(a), reg(b));
        case Format::RdRsRt: return std::format("{} {}, {}, {}", m, reg(a), reg(b), reg(c));
        case Format::RdImm:
            return info->unsignedImm ? std::format("{} {}, 0x{:X}", m, reg(a), imm)
                                     : std::format("{} {}, {}", m, reg(a), imm);
        case Format::RdRsImm:
            return info->unsignedImm ? std::format("{} {}, {}, 0x{:X}", m, reg(a), reg(b), imm)
                                     : std::format("{} {}, {}, {}", m, reg(a), reg(b), imm);
        case Format::Load:
        case Format::Store: return std::format("{} {}, {}", m, reg(a), memOperand(b, simm16(w)));
        case Format::Branch: {
            const uint64_t target = pc + 4 + static_cast<uint64_t>(simm16(w)) * 4;
            return std::format("{} {}, {}, 0x{:X}", m, reg(a), reg(b), target);
        }
        case Format::Jump: {
            const uint64_t target = pc + 4 + static_cast<uint64_t>(soff24(w)) * 4;
            return std::format("{} 0x{:X}", m, target);
        }
        case Format::Imm16: return std::format("{} {}", m, uimm16(w));
        case Format::CrWrite: return std::format("{} cr{}, {}", m, a, reg(b));
        case Format::CrRead: return std::format("{} {}, cr{}", m, reg(a), b);
        case Format::Atomic: return std::format("{} {}, {}, [{}]", m, reg(a), reg(c), reg(b));
    }
    return std::format(".word 0x{:08X}", w);
}

}  // namespace ps5v::emu::pvx
