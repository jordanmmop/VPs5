#include <gtest/gtest.h>

#include "TestHelpers.h"
#include "emulator/diagnostics/MachineReport.h"
#include "emulator/system/Abi.h"

using namespace ps5v;
using namespace ps5v::emu;
using test::machineWith;

TEST(MachineTest, RunsProgramToExitWithConsoleOutput) {
    auto m = machineWith(R"(
    _start:
        LI r1, 'O'
        SYSCALL SYS_PUTCHAR
        LA r2, CONSOLE_DATA
        LI r1, 'K'
        ST8 r1, [r2]            ; MMIO console
        LI r1, 7
        SYSCALL SYS_EXIT
    )");
    const RunResult r = m->run(1000);
    EXPECT_EQ(r.reason, StopReason::Exited);
    EXPECT_EQ(m->cpu().exitCode(), 7);
    EXPECT_EQ(m->console().output(), "OK");
    EXPECT_EQ(r.instructions, 8U);
}

TEST(MachineTest, BudgetIsRespectedAndExecutionResumes) {
    auto m = machineWith("_start:\n loop: ADDI r1, r1, 1\n JMP loop\n");
    RunResult r = m->run(1000);
    EXPECT_EQ(r.reason, StopReason::BudgetExhausted);
    EXPECT_GE(r.cycles, 1000U);
    EXPECT_LE(r.cycles, 1002U);  // may overshoot by one instruction
    const uint64_t first = m->cpu().reg(1);
    m->run(1000);
    EXPECT_GT(m->cpu().reg(1), first);
}

TEST(MachineTest, VsyncPresentsTheFramebuffer) {
    MachineConfig cfg;
    cfg.cpuFrequencyHz = 60'000;  // 1000 cycles per frame at 60 Hz
    auto m = machineWith(R"(
    _start:
        LA r1, FB_BASE
        LI32 r2, 0xFF102030
        ST32 r2, [r1]
        LA r1, VIDEO_CTRL
        LI r2, VIDEO_DISPLAY
        ST64 r2, [r1]
    idle: WFI
        JMP idle
    )",
                         cfg);
    m->run(2500);
    EXPECT_EQ(m->video().vsyncCount(), 2U);
    EXPECT_EQ(m->video().presentedCount(), 2U);
    EXPECT_GT(m->cpu().idleCycles(), 2000U);  // WFI skipped idle time

    VideoFrame frame;
    ASSERT_TRUE(m->video().latestFrame(0, frame));
    EXPECT_EQ(frame.width, emu::abi::kFramebufferWidth);
    EXPECT_EQ(frame.height, emu::abi::kFramebufferHeight);
    ASSERT_EQ(frame.pixels.size(), emu::abi::kFramebufferBytes);
    // 0xFF102030 little-endian = B,G,R,A bytes.
    EXPECT_EQ(frame.pixels[0], 0x30);
    EXPECT_EQ(frame.pixels[1], 0x20);
    EXPECT_EQ(frame.pixels[2], 0x10);
    EXPECT_EQ(frame.pixels[3], 0xFF);
    EXPECT_FALSE(m->video().latestFrame(frame.sequence, frame));  // nothing newer
}

TEST(MachineTest, TimerOneShotAndPeriodic) {
    auto m = machineWith(R"(
    _start:
        LA r1, TIMER_PERIOD
        LI r2, 100
        ST64 r2, [r1]
        LA r1, TIMER_CTRL
        LI r2, TIMER_ENABLE      ; one-shot, no IRQ
        ST64 r2, [r1]
    spin: JMP spin
    )");
    m->run(1000);
    EXPECT_EQ(m->timer().expirations(), 1U);
    EXPECT_EQ(m->timer().control() & emu::abi::kTimerCtrlEnable, 0U);  // one-shot disarmed
    EXPECT_EQ(m->interrupts().pending(), 0U);                       // IRQ not requested

    auto p = machineWith(R"(
    _start:
        LA r1, TIMER_PERIOD
        LI r2, 100
        ST64 r2, [r1]
        LA r1, TIMER_CTRL
        LI r2, TIMER_ENABLE | TIMER_PERIODIC | TIMER_IRQ
        ST64 r2, [r1]
    spin: JMP spin
    )");
    p->run(1010);
    EXPECT_GE(p->timer().expirations(), 9U);
    EXPECT_LE(p->timer().expirations(), 10U);
    EXPECT_EQ(p->interrupts().pending() & 1U, 1U);  // raised (masked, so not delivered)
}

TEST(MachineTest, InputRegistersAndInterrupt) {
    auto m = machineWith(R"(
    _start:
        LA r1, INPUT_BUTTONS
    poll:
        LD64 r2, [r1]
        BEQ r2, r0, poll
        LA r1, INPUT_LX
        LD64 r3, [r1]
        LA r1, INPUT_CONNECTED
        LD64 r4, [r1]
        HALT
    )");
    m->run(500);
    EXPECT_EQ(m->cpu().state(), CpuState::Running);  // still polling
    PadRegisters pad;
    pad.buttons = 1U << emu::abi::BTN_SOUTH;
    pad.leftX = -1234;
    pad.connected = true;
    m->input().setState(pad);
    EXPECT_EQ(m->run(500).reason, StopReason::Halted);
    EXPECT_EQ(m->cpu().reg(2), 1U);
    EXPECT_EQ(static_cast<int64_t>(m->cpu().reg(3)), -1234);  // sign-extended
    EXPECT_EQ(m->cpu().reg(4), 1U);
    EXPECT_EQ(m->interrupts().pending() & (1U << 2), 1U << 2);  // IRQ_INPUT raised on change
}

TEST(MachineTest, SysInfoAndTimeSyscalls) {
    MachineConfig cfg;
    cfg.cpuFrequencyHz = 1'000'000;
    auto m = machineWith(R"(
    _start:
        LA r1, SYSINFO_CPU_HZ
        LD64 r2, [r1]
        LA r1, SYSINFO_RAM_SIZE
        LD64 r3, [r1]
        SYSCALL SYS_GET_TIME_US
        MOV r4, r0
        HALT
    )",
                         cfg);
    m->run(10'000);
    EXPECT_EQ(m->cpu().reg(2), 1'000'000U);
    EXPECT_EQ(m->cpu().reg(3), 1024U * 1024U);
    EXPECT_GT(m->cpu().reg(4), 0U);  // a few cycles -> a few microseconds at 1 MHz
    EXPECT_LT(m->cpu().reg(4), 100U);
}

TEST(MachineTest, RestartReloadsPristineState) {
    auto m = machineWith(R"(
    _start:
        LA r1, counter
        LD64 r2, [r1]
        ADDI r2, r2, 1
        ST64 r2, [r1]
        SYSCALL SYS_EXIT
    .data
    counter: .dword 41
    )");
    m->run(100);
    EXPECT_EQ(m->cpu().reg(2), 42U);
    ASSERT_EQ(m->restart(), "");
    EXPECT_EQ(m->cycles(), 0U);
    m->run(100);
    EXPECT_EQ(m->cpu().reg(2), 42U);  // data segment was restored, not 43
}

TEST(MachineTest, RejectsProgramsThatDoNotFitInRam) {
    MachineConfig small;
    small.ramSize = 256 * 1024;
    Machine m(small);
    const auto img = test::assembleOrFail(".org 0x80000\n_start: HALT\n");
    EXPECT_NE(m.load(img).find("hors de la RAM"), std::string::npos);
    EXPECT_FALSE(m.hasProgram());
    EXPECT_EQ(m.run(10).reason, StopReason::NoProgram);
    MachineConfig bad;
    bad.ramSize = 1000;
    EXPECT_THROW(Machine{bad}, std::invalid_argument);
    MachineConfig tooManyCores;
    tooManyCores.cores = 9;
    EXPECT_THROW(Machine{tooManyCores}, std::invalid_argument);
}

TEST(MachineTest, SingleStepAndReport) {
    MachineConfig cfg;
    cfg.traceDepth = 8;
    auto m = machineWith("_start:\n LI r1, 1\n LI r2, 2\n HALT\n", cfg);
    m->stepInstruction();
    EXPECT_EQ(m->cpu().reg(1), 1U);
    EXPECT_EQ(m->cpu().reg(2), 0U);
    EXPECT_EQ(m->cpu().pc(), emu::abi::kDefaultLoadAddress + 4);
    const std::string report = diag::describeMachine(*m);
    EXPECT_NE(report.find("=> 00010004  11200002  LI r2, 2"), std::string::npos) << report;
    const std::string dump = diag::hexDump(*m, emu::abi::kDefaultLoadAddress, 16);
    EXPECT_NE(dump.find("00010000  01 00 10 11"), std::string::npos) << dump;
    EXPECT_NE(diag::hexDump(*m, 0xE000'0000ULL, 4).find("??"), std::string::npos);
}
