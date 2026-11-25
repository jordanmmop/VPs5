#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "TestHelpers.h"
#include "emulator/system/ExecutionController.h"

using namespace ps5v;
using namespace ps5v::emu;
using namespace std::chrono_literals;

namespace {

const char* kInfiniteLoop = "_start:\n loop: ADDI r1, r1, 1\n JMP loop\n";

template <typename Pred>
bool waitFor(Pred pred, std::chrono::milliseconds timeout = 5s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

}  // namespace

TEST(ExecutionControllerTest, StartPauseStop) {
    ExecutionController ec(MachineConfig{});
    ASSERT_EQ(ec.load(test::assembleOrFail(kInfiniteLoop)), "");
    EXPECT_EQ(ec.mode(), RunMode::Stopped);
    ec.start();
    EXPECT_EQ(ec.mode(), RunMode::Running);
    ASSERT_TRUE(waitFor([&] { return ec.snapshot().instructions > 1000; }));
    ec.pause();
    ASSERT_TRUE(waitFor([&] { return ec.mode() == RunMode::Paused; }));
    std::this_thread::sleep_for(20ms);  // let the current slice finish
    const uint64_t frozen = ec.snapshot().instructions;
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(ec.snapshot().instructions, frozen);
    ec.stop();
    EXPECT_EQ(ec.mode(), RunMode::Stopped);
    EXPECT_EQ(ec.snapshot().instructions, 0U);  // restarted from entry point
}

TEST(ExecutionControllerTest, PacesToTargetFrequency) {
    MachineConfig cfg;
    cfg.cpuFrequencyHz = 2'000'000;
    ExecutionController ec(cfg);
    ASSERT_EQ(ec.load(test::assembleOrFail(kInfiniteLoop)), "");
    const auto t0 = std::chrono::steady_clock::now();
    ec.start();
    std::this_thread::sleep_for(600ms);
    const MachineSnapshot s = ec.snapshot();
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    ec.pause();
    // Paced execution must never run (much) faster than the target clock.
    EXPECT_LE(static_cast<double>(s.cycles), 2'000'000.0 * elapsed * 1.10 + 10'000);
    // ...and should make real progress (loose bound for slow/loaded CI machines).
    EXPECT_GT(s.cycles, 200'000U);
    EXPECT_GT(s.measuredCyclesPerSecond, 0.0);
    EXPECT_LT(s.measuredCyclesPerSecond, 2'000'000.0 * 1.25);
    EXPECT_EQ(s.targetFrequencyHz, 2'000'000U);
}

TEST(ExecutionControllerTest, StopCallbackOnProgramExitAndRestartOnStart) {
    ExecutionController ec(MachineConfig{});
    std::atomic<int> stops{0};
    std::atomic<int> lastReason{-1};
    ec.setStopCallback([&](StopReason r) {
        lastReason = static_cast<int>(r);
        ++stops;
    });
    ASSERT_EQ(ec.load(test::assembleOrFail("_start:\n LI r1, 3\n SYSCALL SYS_EXIT\n")), "");
    ec.start();
    ASSERT_TRUE(waitFor([&] { return stops.load() == 1; }));
    EXPECT_EQ(lastReason.load(), static_cast<int>(StopReason::Exited));
    EXPECT_EQ(ec.snapshot().exitCode, 3);
    EXPECT_EQ(ec.mode(), RunMode::Paused);
    ec.start();  // finished program: start() runs it again from the beginning
    ASSERT_TRUE(waitFor([&] { return stops.load() == 2; }));
}

TEST(ExecutionControllerTest, StepWhilePausedAndFramesAndInput) {
    ExecutionController ec(MachineConfig{});
    ASSERT_EQ(ec.load(test::assembleOrFail(R"(
    _start:
        LA r1, VIDEO_CTRL
        LI r2, VIDEO_DISPLAY
        ST64 r2, [r1]
    idle: WFI
        JMP idle
    )")),
              "");
    ec.step();
    EXPECT_EQ(ec.mode(), RunMode::Paused);
    EXPECT_EQ(ec.snapshot().instructions, 1U);
    ec.start();
    VideoFrame frame;
    ASSERT_TRUE(waitFor([&] { return ec.latestFrame(0, frame); }));
    EXPECT_EQ(frame.pixels.size(), static_cast<std::size_t>(frame.width) * frame.height * 4);
    PadRegisters pad;
    pad.buttons = 3;
    ec.setPadState(pad);
    ec.withMachine([](Machine& m) { EXPECT_EQ(m.input().state().buttons, 3U); });
}

TEST(ExecutionControllerTest, ReconfigureKeepsProgramAndValidatesConfig) {
    ExecutionController ec(MachineConfig{});
    ASSERT_EQ(ec.load(test::assembleOrFail(kInfiniteLoop)), "");
    MachineConfig bigger;
    bigger.ramSize = 32ULL * 1024 * 1024;
    EXPECT_EQ(ec.reconfigure(bigger), "");
    EXPECT_TRUE(ec.snapshot().hasProgram);
    ec.withMachine([](Machine& m) { EXPECT_EQ(m.config().ramSize, 32ULL * 1024 * 1024); });
    MachineConfig invalid;
    invalid.ramSize = 123;
    EXPECT_FALSE(ec.reconfigure(invalid).empty());
    ec.withMachine([](Machine& m) { EXPECT_EQ(m.config().ramSize, 32ULL * 1024 * 1024); });  // unchanged
}
