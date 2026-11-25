#include "emulator/cpu/Isa.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace ps5v::emu::pvx {
namespace {

using F = Format;
constexpr std::array kOps = {
    OpInfo{op::NOP, "NOP", F::None, 1, false},
    OpInfo{op::HALT, "HALT", F::None, 1, false},
    OpInfo{op::BRK, "BRK", F::None, 1, false},
    OpInfo{op::WFI, "WFI", F::None, 1, false},
    OpInfo{op::EI, "EI", F::None, 1, false},
    OpInfo{op::DI, "DI", F::None, 1, false},
    OpInfo{op::IRET, "IRET", F::None, 3, false},
    OpInfo{op::RET, "RET", F::None, 2, false},
    OpInfo{op::SYSCALL, "SYSCALL", F::Imm16, 4, true},
    OpInfo{op::MOV, "MOV", F::RdRs, 1, false},
    OpInfo{op::LI, "LI", F::RdImm, 1, false},
    OpInfo{op::LUI, "LUI", F::RdImm, 1, true},
    OpInfo{op::MTCR, "MTCR", F::CrWrite, 2, false},
    OpInfo{op::MFCR, "MFCR", F::CrRead, 2, false},
    OpInfo{op::ADD, "ADD", F::RdRsRt, 1, false},
    OpInfo{op::SUB, "SUB", F::RdRsRt, 1, false},
    OpInfo{op::MUL, "MUL", F::RdRsRt, 3, false},
    OpInfo{op::DIVU, "DIVU", F::RdRsRt, 12, false},
    OpInfo{op::REMU, "REMU", F::RdRsRt, 12, false},
    OpInfo{op::DIV, "DIV", F::RdRsRt, 12, false},
    OpInfo{op::REM, "REM", F::RdRsRt, 12, false},
    OpInfo{op::AND, "AND", F::RdRsRt, 1, false},
    OpInfo{op::OR, "OR", F::RdRsRt, 1, false},
    OpInfo{op::XOR, "XOR", F::RdRsRt, 1, false},
    OpInfo{op::SHL, "SHL", F::RdRsRt, 1, false},
    OpInfo{op::SHR, "SHR", F::RdRsRt, 1, false},
    OpInfo{op::SAR, "SAR", F::RdRsRt, 1, false},
    OpInfo{op::SLT, "SLT", F::RdRsRt, 1, false},
    OpInfo{op::SLTU, "SLTU", F::RdRsRt, 1, false},
    OpInfo{op::ADDI, "ADDI", F::RdRsImm, 1, false},
    OpInfo{op::ANDI, "ANDI", F::RdRsImm, 1, true},
    OpInfo{op::ORI, "ORI", F::RdRsImm, 1, true},
    OpInfo{op::XORI, "XORI", F::RdRsImm, 1, true},
    OpInfo{op::SHLI, "SHLI", F::RdRsImm, 1, true},
    OpInfo{op::SHRI, "SHRI", F::RdRsImm, 1, true},
    OpInfo{op::SARI, "SARI", F::RdRsImm, 1, true},
    OpInfo{op::SLTI, "SLTI", F::RdRsImm, 1, false},
    OpInfo{op::NOT, "NOT", F::RdRs, 1, false},
    OpInfo{op::NEG, "NEG", F::RdRs, 1, false},
    OpInfo{op::LD8, "LD8", F::Load, 2, false},
    OpInfo{op::LD16, "LD16", F::Load, 2, false},
    OpInfo{op::LD32, "LD32", F::Load, 2, false},
    OpInfo{op::LD64, "LD64", F::Load, 2, false},
    OpInfo{op::ST8, "ST8", F::Store, 2, false},
    OpInfo{op::ST16, "ST16", F::Store, 2, false},
    OpInfo{op::ST32, "ST32", F::Store, 2, false},
    OpInfo{op::ST64, "ST64", F::Store, 2, false},
    OpInfo{op::BEQ, "BEQ", F::Branch, 1, false},
    OpInfo{op::BNE, "BNE", F::Branch, 1, false},
    OpInfo{op::BLT, "BLT", F::Branch, 1, false},
    OpInfo{op::BGE, "BGE", F::Branch, 1, false},
    OpInfo{op::BLTU, "BLTU", F::Branch, 1, false},
    OpInfo{op::BGEU, "BGEU", F::Branch, 1, false},
    OpInfo{op::JMP, "JMP", F::Jump, 2, false},
    OpInfo{op::CALL, "CALL", F::Jump, 2, false},
    OpInfo{op::JR, "JR", F::Rs, 2, false},
    OpInfo{op::CALLR, "CALLR", F::Rs, 2, false},
    OpInfo{op::PUSH, "PUSH", F::Rs, 2, false},
    OpInfo{op::POP, "POP", F::Rd, 2, false},
    OpInfo{op::AMOADD, "AMOADD", F::Atomic, 4, false},
    OpInfo{op::AMOSWAP, "AMOSWAP", F::Atomic, 4, false},
    OpInfo{op::CAS, "CAS", F::Atomic, 4, false},
    OpInfo{op::FENCE, "FENCE", F::None, 2, false},
    OpInfo{op::PAUSE, "PAUSE", F::None, 1, false},
};

struct OpTable {
    std::array<const OpInfo*, 256> byOpcode{};
    OpTable() {
        for (const OpInfo& info : kOps) byOpcode[info.opcode] = &info;
    }
};

const OpTable& table() {
    static const OpTable t;
    return t;
}

}  // namespace

std::span<const OpInfo> allOps() { return kOps; }

const OpInfo* opInfo(uint8_t opcode) { return table().byOpcode[opcode]; }

const OpInfo* opInfoByMnemonic(std::string_view mnemonic) {
    for (const OpInfo& info : kOps) {
        if (info.mnemonic.size() != mnemonic.size()) continue;
        bool equal = true;
        for (std::size_t i = 0; i < mnemonic.size(); ++i) {
            if (std::toupper(static_cast<unsigned char>(mnemonic[i])) != info.mnemonic[i]) {
                equal = false;
                break;
            }
        }
        if (equal) return &info;
    }
    return nullptr;
}

std::string_view vectorName(unsigned vector) {
    switch (vector) {
        case VEC_INVALID_OPCODE: return "opcode invalide";
        case VEC_MEMORY_FAULT: return "faute memoire";
        case VEC_DIVIDE_BY_ZERO: return "division par zero";
        case VEC_MISALIGNED_PC: return "PC non aligne";
        default: break;
    }
    if (vector >= VEC_IRQ_BASE && vector < kVectorCount) return "interruption materielle";
    return "vecteur reserve";
}

}  // namespace ps5v::emu::pvx
