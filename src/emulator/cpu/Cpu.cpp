#include "emulator/cpu/Cpu.h"

#include <atomic>
#include <format>
#include <limits>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace ps5v::emu {

using namespace pvx;

std::string_view toString(CpuState state) {
    switch (state) {
        case CpuState::Running: return "en exécution";
        case CpuState::WaitingForInterrupt: return "attente d'interruption (WFI)";
        case CpuState::Halted: return "arrêté (HALT)";
        case CpuState::Breakpoint: return "point d'arrêt (BRK)";
        case CpuState::Exited: return "terminé (EXIT)";
        case CpuState::Faulted: return "en faute";
        case CpuState::Parked: return "en attente de démarrage (SMP)";
    }
    return "?";
}

namespace {
// Base cycle cost per opcode, built from the ISA table. Undefined opcodes cost 1.
struct CycleTable {
    std::array<uint8_t, 256> cost{};
    CycleTable() {
        cost.fill(1);
        for (const OpInfo& info : allOps()) cost[info.opcode] = info.cycles;
    }
};
const CycleTable kCycles;

constexpr uint64_t kExceptionEntryCycles = 6;
}  // namespace

Cpu::Cpu(GuestMemory& memory, InterruptController& interrupts, unsigned coreId)
    : mem_(memory), irq_(interrupts), coreId_(coreId) {}

void Cpu::startAt(uint64_t pc, uint64_t sp, uint64_t cycleNow) {
    reset(pc, sp);
    cycles_ = cycleNow;
}

bool Cpu::atomicOp(uint8_t opc, uint64_t pc, uint32_t w, unsigned rd, unsigned base, unsigned value) {
    uint64_t* host = mem_.atomicPointer64(regs_[base]);
    if (!host) {
        const MemoryFault& f = mem_.lastFault();
        raiseException(VEC_MEMORY_FAULT, pc, w, f.address,
                       (f.address & 7) ? std::format("acces atomique non aligne sur 8 octets a 0x{:X}", f.address)
                                       : describe(f));
        return false;
    }
    std::atomic_ref<uint64_t> cell(*host);
    switch (opc) {
        case op::AMOADD: regs_[rd] = cell.fetch_add(regs_[value]); break;
        case op::AMOSWAP: regs_[rd] = cell.exchange(regs_[value]); break;
        default: {  // CAS: rd holds the expected value and receives the old one
            uint64_t expected = regs_[rd];
            cell.compare_exchange_strong(expected, regs_[value]);
            regs_[rd] = expected;
            break;
        }
    }
    return true;
}

void Cpu::reset(uint64_t entryPoint, uint64_t stackTop) {
    regs_.fill(0);
    cr_.fill(0);
    regs_[kStackPointer] = stackTop;
    cr_[CR_CORE_ID] = coreId_;
    pc_ = entryPoint;
    state_ = CpuState::Running;
    cycles_ = idleCycles_ = retired_ = interruptsTaken_ = exceptionsTaken_ = 0;
    exitCode_ = 0;
    fault_ = {};
    traceNext_ = 0;
    traceWrapped_ = false;
}

void Cpu::resume() {
    if (state_ == CpuState::WaitingForInterrupt || state_ == CpuState::Breakpoint) state_ = CpuState::Running;
}

void Cpu::requestExit(int64_t code) {
    exitCode_ = code;
    state_ = CpuState::Exited;
}

void Cpu::setTraceDepth(std::size_t depth) {
    trace_.assign(depth, TraceEntry{});
    traceNext_ = 0;
    traceWrapped_ = false;
}

std::vector<TraceEntry> Cpu::traceSnapshot() const {
    std::vector<TraceEntry> out;
    if (trace_.empty()) return out;
    if (traceWrapped_) {
        out.insert(out.end(), trace_.begin() + static_cast<std::ptrdiff_t>(traceNext_), trace_.end());
    }
    out.insert(out.end(), trace_.begin(), trace_.begin() + static_cast<std::ptrdiff_t>(traceNext_));
    return out;
}

uint64_t Cpu::run(uint64_t cycleBudget) {
    const uint64_t start = cycles_;
    const uint64_t end = start + cycleBudget;
    while (state_ == CpuState::Running && cycles_ < end) executeOne();
    return cycles_ - start;
}

uint64_t Cpu::step() {
    const uint64_t start = cycles_;
    if (state_ == CpuState::Running) executeOne();
    return cycles_ - start;
}

bool Cpu::push(uint64_t value) {
    const uint64_t sp = regs_[kStackPointer] - 8;
    if (!mem_.write<uint64_t>(sp, value)) return false;
    regs_[kStackPointer] = sp;
    return true;
}

bool Cpu::pop(uint64_t& value) {
    const uint64_t sp = regs_[kStackPointer];
    if (!mem_.read<uint64_t>(sp, value)) return false;
    regs_[kStackPointer] = sp + 8;
    return true;
}

void Cpu::enterFaultedState(unsigned vector, uint64_t instrPc, uint32_t instruction, uint64_t address,
                            std::string description) {
    state_ = CpuState::Faulted;
    fault_ = FaultInfo{vector, instrPc, address, instruction, std::move(description)};
}

bool Cpu::enterHandler(uint64_t handler, uint64_t returnPc) {
    const uint64_t savedSp = regs_[kStackPointer];
    if (!push(returnPc) || !push(cr_[CR_STATUS])) {
        regs_[kStackPointer] = savedSp;
        return false;
    }
    cr_[CR_STATUS] &= ~kStatusIE;
    pc_ = handler;
    return true;
}

void Cpu::raiseException(unsigned vector, uint64_t instrPc, uint32_t instruction, uint64_t faultAddress,
                         std::string description) {
    ++exceptionsTaken_;
    cycles_ += kExceptionEntryCycles;
    cr_[CR_CAUSE] = vector;
    cr_[CR_FAULT_ADDR] = faultAddress;
    cr_[CR_EPC] = instrPc;

    uint64_t handler = 0;
    if (cr_[CR_IVT] != 0) {
        if (!mem_.read<uint64_t>(cr_[CR_IVT] + uint64_t{vector} * 8, handler)) handler = 0;
    }
    if (handler == 0) {
        enterFaultedState(vector, instrPc, instruction, faultAddress,
                          std::format("{} (aucun gestionnaire) : {}", vectorName(vector), description));
        return;
    }
    if (!enterHandler(handler, instrPc)) {
        enterFaultedState(vector, instrPc, instruction, faultAddress,
                          std::format("double faute : pile invalide en entrant dans le gestionnaire de '{}' "
                                      "(SP=0x{:X}) ; cause initiale : {}",
                                      vectorName(vector), regs_[kStackPointer], description));
    }
}

void Cpu::memoryFault(uint64_t instrPc, uint32_t instruction) {
    const MemoryFault& f = mem_.lastFault();
    raiseException(VEC_MEMORY_FAULT, instrPc, instruction, f.address, describe(f));
}

void Cpu::takeInterrupt() {
    const int line = irq_.nextLine();
    if (line < 0) return;
    const unsigned vector = VEC_IRQ_BASE + static_cast<unsigned>(line);
    uint64_t handler = 0;
    if (cr_[CR_IVT] == 0 || !mem_.read<uint64_t>(cr_[CR_IVT] + uint64_t{vector} * 8, handler) || handler == 0) {
        enterFaultedState(vector, pc_, 0, 0,
                          std::format("IRQ {} active et non masquee mais aucun gestionnaire dans l'IVT", line));
        return;
    }
    cr_[CR_CAUSE] = vector;
    ++interruptsTaken_;
    cycles_ += kExceptionEntryCycles;
    if (!enterHandler(handler, pc_)) {
        enterFaultedState(vector, pc_, 0, 0,
                          std::format("double faute : pile invalide en entrant dans l'IRQ {} (SP=0x{:X})",
                                      line, regs_[kStackPointer]));
    }
}

void Cpu::executeOne() {
    if ((cr_[CR_STATUS] & kStatusIE) && irq_.hasDeliverable()) {
        takeInterrupt();
        return;
    }

    const uint64_t pc = pc_;
    if (pc & 3) {
        raiseException(VEC_MISALIGNED_PC, pc, 0, pc, std::format("PC=0x{:X} n'est pas aligne sur 4 octets", pc));
        return;
    }
    uint32_t w = 0;
    if (!mem_.read<uint32_t>(pc, w, Access::Execute)) {
        memoryFault(pc, 0);
        return;
    }
    if (!trace_.empty()) {
        trace_[traceNext_] = TraceEntry{pc, w, cycles_};
        if (++traceNext_ == trace_.size()) {
            traceNext_ = 0;
            traceWrapped_ = true;
        }
    }

    const uint8_t opc = opcodeOf(w);
    const unsigned a = fieldA(w);
    const unsigned b = fieldB(w);
    const unsigned c = fieldC(w);
    const uint64_t uimm = uimm16(w);
    const uint64_t simm = static_cast<uint64_t>(simm16(w));
    uint64_t next = pc + 4;
    uint64_t cost = kCycles.cost[opc];
    auto& r = regs_;

    switch (opc) {
        case op::NOP: break;
        case op::HALT: state_ = CpuState::Halted; break;
        case op::BRK: state_ = CpuState::Breakpoint; break;
        case op::WFI:
            if (!irq_.hasDeliverable()) state_ = CpuState::WaitingForInterrupt;
            break;
        case op::EI: cr_[CR_STATUS] |= kStatusIE; break;
        case op::DI: cr_[CR_STATUS] &= ~kStatusIE; break;
        case op::IRET: {
            uint64_t status = 0;
            uint64_t ret = 0;
            const uint64_t savedSp = r[kStackPointer];
            if (!pop(status) || !pop(ret)) {
                r[kStackPointer] = savedSp;
                return memoryFault(pc, w);
            }
            cr_[CR_STATUS] = status;
            next = ret;
            break;
        }
        case op::RET: {
            uint64_t ret = 0;
            if (!pop(ret)) return memoryFault(pc, w);
            next = ret;
            break;
        }
        case op::SYSCALL:
            pc_ = next;  // the handler observes the post-call PC
            if (syscalls_) {
                cost += syscalls_->handleSyscall(*this, static_cast<uint16_t>(uimm));
            } else {
                return raiseException(VEC_INVALID_OPCODE, pc, w, 0, "SYSCALL sans gestionnaire systeme");
            }
            break;

        case op::MOV: r[a] = r[b]; break;
        case op::LI: r[a] = simm; break;
        case op::LUI: r[a] = uimm << 16; break;
        case op::MTCR:
            if (a >= kControlRegisterCount) {
                return raiseException(VEC_INVALID_OPCODE, pc, w, 0, std::format("registre de controle cr{} inexistant", a));
            }
            if (a != CR_CORE_ID) cr_[a] = r[b];  // CR_CORE_ID is read-only
            break;
        case op::MFCR:
            if (b >= kControlRegisterCount) {
                return raiseException(VEC_INVALID_OPCODE, pc, w, 0, std::format("registre de controle cr{} inexistant", b));
            }
            r[a] = cr_[b];
            break;

        case op::ADD: r[a] = r[b] + r[c]; break;
        case op::SUB: r[a] = r[b] - r[c]; break;
        case op::MUL: r[a] = r[b] * r[c]; break;
        case op::DIVU:
        case op::REMU:
            if (r[c] == 0) return raiseException(VEC_DIVIDE_BY_ZERO, pc, w, 0, "division non signee par zero");
            r[a] = (opc == op::DIVU) ? r[b] / r[c] : r[b] % r[c];
            break;
        case op::DIV:
        case op::REM: {
            const auto lhs = static_cast<int64_t>(r[b]);
            const auto rhs = static_cast<int64_t>(r[c]);
            if (rhs == 0) return raiseException(VEC_DIVIDE_BY_ZERO, pc, w, 0, "division signee par zero");
            int64_t q = 0;
            int64_t m = 0;
            if (lhs == std::numeric_limits<int64_t>::min() && rhs == -1) {
                q = lhs;  // defined overflow result (like RISC-V)
            } else {
                q = lhs / rhs;
                m = lhs % rhs;
            }
            r[a] = static_cast<uint64_t>(opc == op::DIV ? q : m);
            break;
        }
        case op::AND: r[a] = r[b] & r[c]; break;
        case op::OR: r[a] = r[b] | r[c]; break;
        case op::XOR: r[a] = r[b] ^ r[c]; break;
        case op::SHL: r[a] = r[b] << (r[c] & 63); break;
        case op::SHR: r[a] = r[b] >> (r[c] & 63); break;
        case op::SAR: r[a] = static_cast<uint64_t>(static_cast<int64_t>(r[b]) >> (r[c] & 63)); break;
        case op::SLT: r[a] = static_cast<int64_t>(r[b]) < static_cast<int64_t>(r[c]) ? 1 : 0; break;
        case op::SLTU: r[a] = r[b] < r[c] ? 1 : 0; break;

        case op::ADDI: r[a] = r[b] + simm; break;
        case op::ANDI: r[a] = r[b] & uimm; break;
        case op::ORI: r[a] = r[b] | uimm; break;
        case op::XORI: r[a] = r[b] ^ uimm; break;
        case op::SHLI: r[a] = r[b] << (uimm & 63); break;
        case op::SHRI: r[a] = r[b] >> (uimm & 63); break;
        case op::SARI: r[a] = static_cast<uint64_t>(static_cast<int64_t>(r[b]) >> (uimm & 63)); break;
        case op::SLTI: r[a] = static_cast<int64_t>(r[b]) < static_cast<int64_t>(simm) ? 1 : 0; break;
        case op::NOT: r[a] = ~r[b]; break;
        case op::NEG: r[a] = 0 - r[b]; break;

        case op::LD8: {
            uint8_t v = 0;
            if (!mem_.read<uint8_t>(r[b] + simm, v)) return memoryFault(pc, w);
            r[a] = v;
            break;
        }
        case op::LD16: {
            uint16_t v = 0;
            if (!mem_.read<uint16_t>(r[b] + simm, v)) return memoryFault(pc, w);
            r[a] = v;
            break;
        }
        case op::LD32: {
            uint32_t v = 0;
            if (!mem_.read<uint32_t>(r[b] + simm, v)) return memoryFault(pc, w);
            r[a] = v;
            break;
        }
        case op::LD64: {
            uint64_t v = 0;
            if (!mem_.read<uint64_t>(r[b] + simm, v)) return memoryFault(pc, w);
            r[a] = v;
            break;
        }
        case op::ST8:
            if (!mem_.write<uint8_t>(r[b] + simm, static_cast<uint8_t>(r[a]))) return memoryFault(pc, w);
            break;
        case op::ST16:
            if (!mem_.write<uint16_t>(r[b] + simm, static_cast<uint16_t>(r[a]))) return memoryFault(pc, w);
            break;
        case op::ST32:
            if (!mem_.write<uint32_t>(r[b] + simm, static_cast<uint32_t>(r[a]))) return memoryFault(pc, w);
            break;
        case op::ST64:
            if (!mem_.write<uint64_t>(r[b] + simm, r[a])) return memoryFault(pc, w);
            break;

        case op::BEQ:
        case op::BNE:
        case op::BLT:
        case op::BGE:
        case op::BLTU:
        case op::BGEU: {
            const uint64_t x = r[a];
            const uint64_t y = r[b];
            bool taken = false;
            switch (opc) {
                case op::BEQ: taken = x == y; break;
                case op::BNE: taken = x != y; break;
                case op::BLT: taken = static_cast<int64_t>(x) < static_cast<int64_t>(y); break;
                case op::BGE: taken = static_cast<int64_t>(x) >= static_cast<int64_t>(y); break;
                case op::BLTU: taken = x < y; break;
                default: taken = x >= y; break;  // BGEU
            }
            if (taken) {
                next = pc + 4 + simm * 4;
                ++cost;
            }
            break;
        }
        case op::JMP: next = pc + 4 + static_cast<uint64_t>(soff24(w)) * 4; break;
        case op::CALL:
            if (!push(pc + 4)) return memoryFault(pc, w);
            next = pc + 4 + static_cast<uint64_t>(soff24(w)) * 4;
            break;
        case op::JR: next = r[a]; break;
        case op::CALLR: {
            const uint64_t target = r[a];  // read before push in case a == SP
            if (!push(pc + 4)) return memoryFault(pc, w);
            next = target;
            break;
        }
        case op::PUSH:
            if (!push(r[a])) return memoryFault(pc, w);
            break;
        case op::AMOADD:
        case op::AMOSWAP:
        case op::CAS:
            if (!atomicOp(opc, pc, w, a, b, c)) return;
            break;
        case op::FENCE: std::atomic_thread_fence(std::memory_order_seq_cst); break;
        case op::PAUSE:
#if defined(__x86_64__) || defined(_M_X64)
            // Spin-wait hint to the host core (lets an SMT sibling run).
#if defined(_MSC_VER)
            _mm_pause();
#else
            __builtin_ia32_pause();
#endif
#endif
            break;
        case op::POP: {
            uint64_t v = 0;
            if (!pop(v)) return memoryFault(pc, w);
            r[a] = v;
            break;
        }
        default:
            return raiseException(VEC_INVALID_OPCODE, pc, w, 0,
                                  std::format("opcode 0x{:02X} non defini (mot 0x{:08X})", opc, w));
    }

    pc_ = next;
    cycles_ += cost;
    ++retired_;
}

}  // namespace ps5v::emu
