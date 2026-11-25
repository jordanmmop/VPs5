#pragma once

// PVX-1: the *pedagogical* instruction set of PS5 Virtual's experimental CPU.
//
// IMPORTANT: PVX-1 is an instruction set invented for this project. It is NOT
// the PlayStation 5 processor (an AMD Zen 2 x86-64 CPU). It exists to build and
// validate the emulator infrastructure (memory, interrupts, scheduling,
// tracing, debugging, rendering path) on a small, fully specified ISA before
// tackling real hardware. Full specification: docs/pvx1-isa.md.
//
// Encoding: fixed 32-bit little-endian words.
//   31..24 opcode | 23..20 A | 19..16 B | 15..0 imm16   (15..12 = C for 3-register forms)
//   Jump format: 31..24 opcode | 23..0 signed word offset.

#include <cstdint>
#include <span>
#include <string_view>

namespace ps5v::emu::pvx {

inline constexpr unsigned kRegisterCount = 16;
inline constexpr unsigned kStackPointer = 15;  // r15 doubles as SP
inline constexpr unsigned kControlRegisterCount = 8;
inline constexpr unsigned kVectorCount = 32;

// Control registers (MTCR / MFCR).
enum ControlRegister : uint8_t {
    CR_IVT = 0,         // interrupt vector table base (0 = no table)
    CR_STATUS = 1,      // bit 0: interrupts enabled (IE)
    CR_CAUSE = 2,       // last exception/interrupt vector
    CR_FAULT_ADDR = 3,  // faulting data address (memory faults)
    CR_EPC = 4,         // PC of the instruction that raised the last exception
    CR_CORE_ID = 5,     // read-only: index of the executing core (0 = boot core)
};
inline constexpr uint64_t kStatusIE = 1;

// Exception and interrupt vectors (index into the 8-byte IVT entries).
enum Vector : uint8_t {
    VEC_INVALID_OPCODE = 0,
    VEC_MEMORY_FAULT = 1,
    VEC_DIVIDE_BY_ZERO = 2,
    VEC_MISALIGNED_PC = 3,
    VEC_IRQ_BASE = 16,  // IRQ line n -> vector 16 + n
};
std::string_view vectorName(unsigned vector);

enum class Format : uint8_t {
    None,     // NOP
    Rd,       // POP rd
    Rs,       // PUSH rs / JR rs / CALLR rs       (A)
    RdRs,     // MOV rd, rs                       (A, B)
    RdRsRt,   // ADD rd, rs, rt                   (A, B, C)
    RdImm,    // LI rd, imm16                     (A, imm16)
    RdRsImm,  // ADDI rd, rs, imm16               (A, B, imm16)
    Load,     // LD64 rd, [rs + imm16]            (A, B, imm16)
    Store,    // ST64 rv, [rs + imm16]            (A = value, B = base, imm16)
    Branch,   // BEQ ra, rb, target               (A, B, imm16 word offset)
    Jump,     // JMP target                       (off24 word offset)
    Imm16,    // SYSCALL n
    CrWrite,  // MTCR crN, rs                     (A = cr, B = rs)
    CrRead,   // MFCR rd, crN                     (A = rd, B = cr)
    Atomic,   // AMOADD rd, rv, [rb]              (A = rd, B = base, C = value), 64-bit, aligned
};

namespace op {
inline constexpr uint8_t NOP = 0x00, HALT = 0x01, BRK = 0x02, WFI = 0x03, EI = 0x04, DI = 0x05,
                         IRET = 0x06, RET = 0x07, SYSCALL = 0x08;
inline constexpr uint8_t MOV = 0x10, LI = 0x11, LUI = 0x12, MTCR = 0x13, MFCR = 0x14;
inline constexpr uint8_t ADD = 0x20, SUB = 0x21, MUL = 0x22, DIVU = 0x23, REMU = 0x24, DIV = 0x25,
                         REM = 0x26, AND = 0x27, OR = 0x28, XOR = 0x29, SHL = 0x2A, SHR = 0x2B,
                         SAR = 0x2C, SLT = 0x2D, SLTU = 0x2E;
inline constexpr uint8_t ADDI = 0x30, ANDI = 0x31, ORI = 0x32, XORI = 0x33, SHLI = 0x34, SHRI = 0x35,
                         SARI = 0x36, SLTI = 0x37, NOT = 0x38, NEG = 0x39;
inline constexpr uint8_t LD8 = 0x40, LD16 = 0x41, LD32 = 0x42, LD64 = 0x43;
inline constexpr uint8_t ST8 = 0x48, ST16 = 0x49, ST32 = 0x4A, ST64 = 0x4B;
inline constexpr uint8_t BEQ = 0x50, BNE = 0x51, BLT = 0x52, BGE = 0x53, BLTU = 0x54, BGEU = 0x55;
inline constexpr uint8_t JMP = 0x58, CALL = 0x59, JR = 0x5A, CALLR = 0x5B;
inline constexpr uint8_t PUSH = 0x60, POP = 0x61;
// Multi-core synchronisation (aligned 64-bit, sequentially consistent).
inline constexpr uint8_t AMOADD = 0x62, AMOSWAP = 0x63, CAS = 0x64, FENCE = 0x65, PAUSE = 0x66;
}  // namespace op

struct OpInfo {
    uint8_t opcode;
    std::string_view mnemonic;
    Format format;
    uint8_t cycles;        // base cost in guest cycles (taken branches: +1)
    bool unsignedImm;      // imm16 is zero-extended (LUI, ANDI, ORI, XORI, shifts, SYSCALL)
};

// Every defined instruction, in opcode order.
std::span<const OpInfo> allOps();
// nullptr for undefined opcodes.
const OpInfo* opInfo(uint8_t opcode);
// Case-insensitive lookup; nullptr if unknown.
const OpInfo* opInfoByMnemonic(std::string_view mnemonic);

// --- Encoding helpers --------------------------------------------------------
constexpr uint32_t encode(uint8_t opcode, unsigned a = 0, unsigned b = 0, uint32_t imm16 = 0) {
    return (static_cast<uint32_t>(opcode) << 24) | ((a & 0xFU) << 20) | ((b & 0xFU) << 16) |
           (imm16 & 0xFFFFU);
}
constexpr uint32_t encodeR(uint8_t opcode, unsigned rd, unsigned rs, unsigned rt) {
    return encode(opcode, rd, rs, (rt & 0xFU) << 12);
}
constexpr uint32_t encodeJ(uint8_t opcode, int32_t wordOffset) {
    return (static_cast<uint32_t>(opcode) << 24) | (static_cast<uint32_t>(wordOffset) & 0xFFFFFFU);
}

constexpr uint8_t opcodeOf(uint32_t w) { return static_cast<uint8_t>(w >> 24); }
constexpr unsigned fieldA(uint32_t w) { return (w >> 20) & 0xFU; }
constexpr unsigned fieldB(uint32_t w) { return (w >> 16) & 0xFU; }
constexpr unsigned fieldC(uint32_t w) { return (w >> 12) & 0xFU; }
constexpr uint64_t uimm16(uint32_t w) { return w & 0xFFFFU; }
constexpr int64_t simm16(uint32_t w) { return static_cast<int16_t>(static_cast<uint16_t>(w & 0xFFFFU)); }
constexpr int64_t soff24(uint32_t w) {
    const uint32_t raw = w & 0xFFFFFFU;
    return (raw & 0x800000U) ? static_cast<int64_t>(raw) - 0x1000000 : static_cast<int64_t>(raw);
}

}  // namespace ps5v::emu::pvx
