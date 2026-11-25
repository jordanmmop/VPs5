#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "TestHelpers.h"
#include "emulator/cpu/Isa.h"
#include "emulator/system/Abi.h"

using namespace ps5v;
using namespace ps5v::emu;
using test::machineWith;

namespace {

// Runs until the CPU stops (bounded) and returns the stop reason.
StopReason runToStop(Machine& m, uint64_t budget = 1'000'000) { return m.run(budget).reason; }

// Assembles "<body>\n HALT\n<data>" and runs it; returns the machine for inspection.
std::unique_ptr<Machine> exec(const std::string& body, const std::string& data = "") {
    auto m = machineWith("_start:\n" + body + "\n HALT\n" + data);
    EXPECT_EQ(runToStop(*m), StopReason::Halted) << m->cpu().fault().description;
    return m;
}

int64_t s(uint64_t v) { return static_cast<int64_t>(v); }

}  // namespace

TEST(CpuTest, ArithmeticAndLogic) {
    auto m = exec(R"(
        LI r1, 100
        LI r2, -7
        ADD r3, r1, r2
        SUB r4, r2, r1
        MUL r5, r1, r2
        DIV r6, r1, r2
        REM r7, r1, r2
        DIVU r8, r1, r1
        AND r9, r1, r2
        OR r10, r1, r2
        XOR r11, r1, r2
        NOT r12, r1
        NEG r13, r1
    )");
    const Cpu& c = m->cpu();
    EXPECT_EQ(s(c.reg(3)), 93);
    EXPECT_EQ(s(c.reg(4)), -107);
    EXPECT_EQ(s(c.reg(5)), -700);
    EXPECT_EQ(s(c.reg(6)), -14);
    EXPECT_EQ(s(c.reg(7)), 2);
    EXPECT_EQ(c.reg(8), 1U);
    EXPECT_EQ(c.reg(9), 100U & static_cast<uint64_t>(-7));
    EXPECT_EQ(c.reg(10), 100U | static_cast<uint64_t>(-7));
    EXPECT_EQ(c.reg(11), 100U ^ static_cast<uint64_t>(-7));
    EXPECT_EQ(c.reg(12), ~uint64_t{100});
    EXPECT_EQ(s(c.reg(13)), -100);
}

TEST(CpuTest, ShiftsAndComparisons) {
    auto m = exec(R"(
        LI r1, -16
        LI r2, 2
        SHL r3, r1, r2
        SHR r4, r1, r2
        SAR r5, r1, r2
        SHLI r6, r2, 62
        SARI r7, r1, 63
        SLT r8, r1, r2
        SLTU r9, r1, r2
        SLTI r10, r1, -15
        LI r11, 70
        SHL r12, r2, r11      ; shift amount is taken modulo 64
    )");
    const Cpu& c = m->cpu();
    EXPECT_EQ(s(c.reg(3)), -64);
    EXPECT_EQ(c.reg(4), static_cast<uint64_t>(-16) >> 2);
    EXPECT_EQ(s(c.reg(5)), -4);
    EXPECT_EQ(c.reg(6), uint64_t{2} << 62);
    EXPECT_EQ(s(c.reg(7)), -1);
    EXPECT_EQ(c.reg(8), 1U);
    EXPECT_EQ(c.reg(9), 0U);
    EXPECT_EQ(c.reg(10), 1U);
    EXPECT_EQ(c.reg(12), uint64_t{2} << 6);
}

TEST(CpuTest, ImmediateLoadingForms) {
    auto m = exec(R"(
        LI r1, -1
        LUI r2, 0xABCD
        ORI r2, r2, 0x1234
        LA r3, 0xF0001008
        LI64 r4, 0x123456789ABCDEF0
        ANDI r5, r1, 0xFFFF      ; zero-extended immediate
        ADDI r6, r1, -32768
    )");
    const Cpu& c = m->cpu();
    EXPECT_EQ(c.reg(1), ~uint64_t{0});
    EXPECT_EQ(c.reg(2), 0xABCD1234U);
    EXPECT_EQ(c.reg(3), 0xF0001008U);
    EXPECT_EQ(c.reg(4), 0x123456789ABCDEF0ULL);
    EXPECT_EQ(c.reg(5), 0xFFFFU);
    EXPECT_EQ(s(c.reg(6)), -32769);
}

TEST(CpuTest, SignedDivisionOverflowIsDefined) {
    auto m = exec(R"(
        LI64 r1, 0x8000000000000000
        LI r2, -1
        DIV r3, r1, r2
        REM r4, r1, r2
    )");
    EXPECT_EQ(s(m->cpu().reg(3)), std::numeric_limits<int64_t>::min());
    EXPECT_EQ(m->cpu().reg(4), 0U);
}

TEST(CpuTest, LoadsZeroExtendAndStoresTruncate) {
    auto m = exec(R"(
        LA r1, buf
        LI r2, -1
        ST64 r2, [r1]
        LI r3, 0x12
        ST8 r3, [r1+1]
        LD8 r4, [r1]
        LD16 r5, [r1]
        LD32 r6, [r1+4]
        LD64 r7, [r1]
        ST16 r3, [r1+8]
        LD16 r8, [r1+8]
    )",
                  ".data\n buf: .space 16\n");
    const Cpu& c = m->cpu();
    EXPECT_EQ(c.reg(4), 0xFFU);
    EXPECT_EQ(c.reg(5), 0x12FFU);
    EXPECT_EQ(c.reg(6), 0xFFFFFFFFU);
    EXPECT_EQ(c.reg(7), 0xFFFFFFFFFFFF12FFULL);
    EXPECT_EQ(c.reg(8), 0x12U);
}

TEST(CpuTest, BranchesSignedAndUnsigned) {
    auto m = exec(R"(
        LI r1, -1
        LI r2, 1
        LI r10, 0
        BLT r1, r2, t1        ; signed: taken
        ORI r10, r10, 1
    t1: BLTU r1, r2, t2       ; unsigned: 0xFFFF... > 1, not taken
        ORI r10, r10, 2
    t2: BGE r2, r1, t3        ; taken
        ORI r10, r10, 4
    t3: BGEU r2, r1, t4       ; not taken
        ORI r10, r10, 8
    t4: BEQ r1, r1, t5        ; taken
        ORI r10, r10, 16
    t5: BNE r1, r1, t6        ; not taken
        ORI r10, r10, 32
    t6:
    )");
    EXPECT_EQ(m->cpu().reg(10), 2U | 8U | 32U);
}

TEST(CpuTest, CallReturnAndStack) {
    auto m = exec(R"(
        LI r1, 5
        PUSH r1
        CALL double_it
        POP r3
        LA r4, triple_it
        CALLR r4
        JMP done
    double_it:
        ADD r1, r1, r1
        RET
    triple_it:
        LI r5, 3
        MUL r1, r1, r5
        RET
    done:
    )");
    const Cpu& c = m->cpu();
    EXPECT_EQ(c.reg(1), 30U);
    EXPECT_EQ(c.reg(3), 5U);
    EXPECT_EQ(c.reg(pvx::kStackPointer), 1024U * 1024U);  // balanced
}

TEST(CpuTest, CountsCyclesAccordingToCostTable) {
    auto m = exec(R"(
        NOP
        MUL r1, r1, r1
        LD64 r2, [sp-8]
        BEQ r0, r0, next     ; taken: 1 + 1
    next:
    )");
    // NOP 1 + MUL 3 + LD64 2 + taken BEQ 2 + HALT 1
    EXPECT_EQ(m->cpu().cycles(), 9U);
    EXPECT_EQ(m->cpu().instructionsRetired(), 5U);
}

TEST(CpuTest, UndefinedOpcodeFaultsWithDescription) {
    auto m = machineWith("_start:\n .word 0xFF000000\n HALT\n");
    EXPECT_EQ(runToStop(*m), StopReason::Faulted);
    EXPECT_EQ(m->cpu().fault().vector, pvx::VEC_INVALID_OPCODE);
    EXPECT_EQ(m->cpu().fault().pc, emu::abi::kDefaultLoadAddress);
    EXPECT_NE(m->cpu().fault().description.find("0xFF"), std::string::npos);
}

TEST(CpuTest, DivideByZeroFaultsWithoutHandler) {
    auto m = machineWith("_start:\n LI r1, 1\n LI r2, 0\n DIVU r3, r1, r2\n HALT\n");
    EXPECT_EQ(runToStop(*m), StopReason::Faulted);
    EXPECT_EQ(m->cpu().fault().vector, pvx::VEC_DIVIDE_BY_ZERO);
    EXPECT_EQ(m->cpu().controlRegister(pvx::CR_EPC), emu::abi::kDefaultLoadAddress + 8);
}

TEST(CpuTest, MisalignedJumpFaults) {
    auto m = machineWith("_start:\n LA r1, 0x10002\n JR r1\n");
    EXPECT_EQ(runToStop(*m), StopReason::Faulted);
    EXPECT_EQ(m->cpu().fault().vector, pvx::VEC_MISALIGNED_PC);
}

TEST(CpuTest, ExecutingDataFaults) {
    auto m = machineWith("_start:\n LA r1, data\n JR r1\n .data\n data: .word 0\n");
    EXPECT_EQ(runToStop(*m), StopReason::Faulted);
    EXPECT_EQ(m->cpu().fault().vector, pvx::VEC_MEMORY_FAULT);
    EXPECT_NE(m->cpu().fault().description.find("execution"), std::string::npos);
}

TEST(CpuTest, InvalidControlRegisterFaults) {
    auto m = machineWith("_start:\n .word 0x13900000\n HALT\n");  // MTCR cr9, r0
    EXPECT_EQ(runToStop(*m), StopReason::Faulted);
    EXPECT_EQ(m->cpu().fault().vector, pvx::VEC_INVALID_OPCODE);
}

TEST(CpuTest, StackOverflowIntoNullPageIsDoubleFaultSafe) {
    // SP points into page 0: the exception entry itself cannot push -> faulted, not crashed.
    auto m = machineWith(R"(
    _start:
        LA r1, ivt
        MTCR cr0, r1
        LA r2, handler
        ST64 r2, [r1 + VEC_DIVIDE_BY_ZERO * 8]
        LI sp, 16
        LI r3, 0
        DIVU r4, r3, r3
    handler:
        HALT
        .data
        ivt: .space 256
    )");
    EXPECT_EQ(runToStop(*m), StopReason::Faulted);
    EXPECT_NE(m->cpu().fault().description.find("double faute"), std::string::npos);
}

TEST(CpuTest, InterruptsRespectIeFlagAndIret) {
    auto m = machineWith(R"(
    _start:
        LA r1, ivt
        MTCR cr0, r1
        LA r2, handler
        ST64 r2, [r1 + (VEC_IRQ_BASE + 3) * 8]
        LI r5, 0
        BRK                 ; host raises IRQ 3 here
        LI r5, 1            ; IE=0: interrupt must not be taken yet
        EI
        LI r5, 2            ; interrupt taken before this instruction
        HALT
    handler:
        MOV r6, r5          ; records r5 at interrupt time
        MFCR r7, cr2        ; cause
        LA r1, INTC_ACK
        LI r2, 8
        ST64 r2, [r1]
        IRET
        .data
        ivt: .space 256
    )");
    EXPECT_EQ(runToStop(*m), StopReason::Breakpoint);
    m->interrupts().setMask(1U << 3);
    m->interrupts().raise(3);
    m->resumeFromBreakpoint();
    EXPECT_EQ(runToStop(*m), StopReason::Halted);
    EXPECT_EQ(m->cpu().reg(6), 1U);
    EXPECT_EQ(m->cpu().reg(7), pvx::VEC_IRQ_BASE + 3U);
    EXPECT_EQ(m->cpu().reg(5), 2U);
    EXPECT_EQ(m->cpu().interruptsTaken(), 1U);
    EXPECT_TRUE(m->cpu().interruptsEnabled());  // IRET restored IE=1
}

TEST(CpuTest, EnabledInterruptWithoutHandlerFaults) {
    auto m = machineWith("_start:\n EI\n BRK\n NOP\n HALT\n");
    EXPECT_EQ(runToStop(*m), StopReason::Breakpoint);
    m->interrupts().setMask(1);
    m->interrupts().raise(0);
    m->resumeFromBreakpoint();
    EXPECT_EQ(runToStop(*m), StopReason::Faulted);
    EXPECT_EQ(m->cpu().fault().vector, pvx::VEC_IRQ_BASE);
}

TEST(CpuTest, TraceBufferKeepsLastInstructions) {
    MachineConfig cfg;
    cfg.traceDepth = 4;
    auto m = machineWith("_start:\n LI r1, 1\n LI r2, 2\n LI r3, 3\n LI r4, 4\n LI r5, 5\n HALT\n", cfg);
    runToStop(*m);
    const auto trace = m->cpu().traceSnapshot();
    ASSERT_EQ(trace.size(), 4U);
    EXPECT_EQ(trace.front().pc, emu::abi::kDefaultLoadAddress + 8);   // LI r3
    EXPECT_EQ(trace.back().pc, emu::abi::kDefaultLoadAddress + 20);   // HALT
    EXPECT_EQ(pvx::opcodeOf(trace.back().instruction), pvx::op::HALT);
}

TEST(CpuTest, RandomSyscallIsDeterministicPerSeed) {
    const char* src = "_start:\n SYSCALL SYS_RANDOM\n MOV r1, r0\n SYSCALL SYS_RANDOM\n HALT\n";
    auto a = machineWith(src);
    auto b = machineWith(src);
    runToStop(*a);
    runToStop(*b);
    EXPECT_EQ(a->cpu().reg(1), b->cpu().reg(1));
    EXPECT_NE(a->cpu().reg(0), a->cpu().reg(1));
    MachineConfig other;
    other.randomSeed = 42;
    auto c = machineWith(src, other);
    runToStop(*c);
    EXPECT_NE(c->cpu().reg(1), a->cpu().reg(1));
}

TEST(CpuTest, UnknownSyscallReturnsMinusOne) {
    test::LogCapture logs;
    auto m = exec("SYSCALL 999");
    EXPECT_EQ(m->cpu().reg(0), ~uint64_t{0});
    EXPECT_TRUE(logs.contains("SYSCALL 999 inconnu"));
}

TEST(CpuTest, AtomicInstructionsAndCoreId) {
    auto m = exec(R"(
        LA r1, cell
        LI r2, 5
        AMOADD r3, r2, [r1]     ; r3 = 10, cell = 15
        LI r4, 100
        AMOSWAP r5, r4, [r1]    ; r5 = 15, cell = 100
        LI r6, 100
        LI r7, 7
        CAS r6, r7, [r1]        ; succeeds: r6 = 100 (old), cell = 7
        LI r8, 100
        CAS r8, r2, [r1]        ; fails: r8 = 7 (old), cell unchanged
        LD64 r9, [r1]
        FENCE
        PAUSE
        MFCR r10, cr5
        LI r11, 3
        MTCR cr5, r11           ; CR_CORE_ID is read-only
        MFCR r12, cr5
    )",
                  ".data\n.align 8\ncell: .dword 10\n");
    const Cpu& c = m->cpu();
    EXPECT_EQ(c.reg(3), 10U);
    EXPECT_EQ(c.reg(5), 15U);
    EXPECT_EQ(c.reg(6), 100U);
    EXPECT_EQ(c.reg(8), 7U);
    EXPECT_EQ(c.reg(9), 7U);
    EXPECT_EQ(c.reg(10), 0U);
    EXPECT_EQ(c.reg(12), 0U);
}

TEST(CpuTest, MisalignedOrReadOnlyAtomicsFault) {
    auto misaligned = machineWith("_start:\n LA r1, cell\n ADDI r1, r1, 4\n AMOADD r2, r2, [r1]\n HALT\n"
                                  ".data\n.align 8\ncell: .dword 0, 0\n");
    EXPECT_EQ(runToStop(*misaligned), StopReason::Faulted);
    EXPECT_NE(misaligned->cpu().fault().description.find("non aligne"), std::string::npos);

    auto readOnly = machineWith("_start:\n LA r1, _start\n AMOSWAP r2, r2, [r1]\n HALT\n");
    EXPECT_EQ(runToStop(*readOnly), StopReason::Faulted);
    EXPECT_EQ(readOnly->cpu().fault().vector, pvx::VEC_MEMORY_FAULT);
    EXPECT_NE(readOnly->cpu().fault().description.find("protection"), std::string::npos);
}
