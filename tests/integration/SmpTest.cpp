#include <gtest/gtest.h>

#include <filesystem>
#include <mutex>
#include <set>

#include "TestHelpers.h"
#include "emulator/system/Abi.h"
#include "storage/ProgramLibrary.h"

using namespace ps5v;
using namespace ps5v::emu;

namespace {

MachineConfig smpConfig(unsigned cores, bool parallel) {
    MachineConfig c;
    c.cores = cores;
    c.parallel = parallel;
    c.smpQuantum = 2'000;
    return c;
}

std::unique_ptr<Machine> smpMachine(std::string_view source, unsigned cores, bool parallel) {
    auto m = std::make_unique<Machine>(smpConfig(cores, parallel));
    const std::string err = m->load(test::assembleOrFail(source));
    EXPECT_TRUE(err.empty()) << err;
    return m;
}

// Core 0 starts core 1 at `worker` (stack 64 KiB below the top of RAM).
const char* kStartCore1 = R"(
        LA r3, SMP_START_PC
        LA r4, worker
        ST64 r4, [r3]
        LA r4, SYSINFO_RAM_SIZE
        LD64 r4, [r4]
        LUI r5, 1
        SUB r4, r4, r5
        LA r3, SMP_START_SP
        ST64 r4, [r3]
        LA r3, SMP_START
        LI r4, 1
        ST64 r4, [r3]
)";

}  // namespace

TEST(SmpTest, SecondaryCoresStartParked) {
    auto m = smpMachine("_start: HALT\n", 4, false);
    EXPECT_EQ(m->coreCount(), 4U);
    const auto stats = m->coreStats();
    EXPECT_EQ(stats[0].state, CpuState::Running);
    for (unsigned i = 1; i < 4; ++i) EXPECT_EQ(stats[i].state, CpuState::Parked);
    EXPECT_EQ(m->run(1000).reason, StopReason::Halted);
    EXPECT_EQ(m->smp().startedMask(), 1U);
}

TEST(SmpTest, CoreZeroStartsCoreOneWhichWritesSharedMemory) {
    for (bool parallel : {false, true}) {
        auto m = smpMachine(std::string("_start:\n") + kStartCore1 + R"(
            LA r1, shared
        wait: LD64 r2, [r1]
            BEQ r2, r0, wait
            MOV r1, r2
            SYSCALL SYS_EXIT
        worker:
            MFCR r6, cr5             ; core id (1)
            LA r1, shared
            LI r2, 41
            ADD r2, r2, r6
            ST64 r2, [r1]
            HALT
        .data
        .align 8
        shared: .dword 0
        )",
                            2, parallel);
        const RunResult r = m->run(1'000'000);
        ASSERT_EQ(r.reason, StopReason::Exited) << "parallele=" << parallel;
        EXPECT_EQ(m->cpu(0).exitCode(), 42);
        EXPECT_EQ(m->cpu(1).state(), CpuState::Halted);
        EXPECT_EQ(m->smp().startedMask(), 0b11U);
        EXPECT_EQ(m->cpu(1).controlRegister(pvx::CR_CORE_ID), 1U);
        EXPECT_GT(m->coreStats()[1].instructions, 0U);
    }
}

TEST(SmpTest, ParallelAndSequentialGiveTheSameResult) {
    const auto image = storage::loadProgramFile(std::filesystem::path(PS5V_HOMEBREW_DIR) / "smp_parallel_sum.pvxasm");
    ASSERT_TRUE(image) << image.error();
    std::string outputs[2];
    for (int i = 0; i < 2; ++i) {
        Machine m(smpConfig(4, i == 1));
        ASSERT_EQ(m.load(image.value()), "");
        ASSERT_EQ(m.run(50'000'000).reason, StopReason::Exited);
        outputs[i] = m.console().output();
        // Every core did a share of the work.
        for (const CoreStats& s : m.coreStats()) EXPECT_GT(s.instructions, 1'000'000U);
    }
    EXPECT_EQ(outputs[0], "somme parallele = 137438429184\n");
    EXPECT_EQ(outputs[0], outputs[1]);
}

TEST(SmpTest, MoreCoresFinishInFewerGuestCycles) {
    const auto image = storage::loadProgramFile(std::filesystem::path(PS5V_HOMEBREW_DIR) / "smp_parallel_sum.pvxasm");
    ASSERT_TRUE(image);
    uint64_t guestCycles[2] = {0, 0};
    const unsigned counts[2] = {1, 4};
    for (int i = 0; i < 2; ++i) {
        Machine m(smpConfig(counts[i], false));
        ASSERT_EQ(m.load(image.value()), "");
        ASSERT_EQ(m.run(50'000'000).reason, StopReason::Exited);
        guestCycles[i] = m.cycles();
    }
    EXPECT_LT(guestCycles[1] * 3, guestCycles[0]);  // ~4x less guest time with 4 cores
}

TEST(SmpTest, FaultOnSecondaryCoreStopsTheMachine) {
    test::LogCapture logs;
    auto m = smpMachine(std::string("_start:\n") + kStartCore1 + R"(
        spin: JMP spin
        worker:
            LI r1, 0
            LD64 r2, [r1]           ; null pointer on core 1
            HALT
    )",
                        2, true);
    EXPECT_EQ(m->run(1'000'000).reason, StopReason::Faulted);
    EXPECT_EQ(m->stopCore(), 1U);
    EXPECT_EQ(m->cpu(1).fault().vector, pvx::VEC_MEMORY_FAULT);
    EXPECT_TRUE(logs.contains("coeur 1"));
}

TEST(SmpTest, WakeBringsASecondaryCoreOutOfWfi) {
    auto m = smpMachine(std::string("_start:\n") + kStartCore1 + R"(
            LI32 r7, 20000
        delay: ADDI r7, r7, -1
            BNE r7, r0, delay
            LA r3, SMP_WAKE
            LI r4, 2
            ST64 r4, [r3]
            LA r1, shared
        wait: LD64 r2, [r1]
            BEQ r2, r0, wait
            MOV r1, r2
            SYSCALL SYS_EXIT
        worker:
            WFI
            LA r1, shared
            LI r2, 7
            ST64 r2, [r1]
            HALT
        .data
        .align 8
        shared: .dword 0
    )",
                        2, false);
    m->run(10'000);
    EXPECT_EQ(m->cpu(1).state(), CpuState::WaitingForInterrupt);
    EXPECT_EQ(m->run(1'000'000).reason, StopReason::Exited);
    EXPECT_EQ(m->cpu(0).exitCode(), 7);
}

TEST(SmpTest, InvalidStartRequestsAreRefused) {
    test::LogCapture logs;
    auto m = smpMachine(R"(
    _start:
        LA r3, SMP_START
        LI r4, 9
        ST64 r4, [r3]          ; core 9 does not exist
        LI r4, 0
        ST64 r4, [r3]          ; core 0 is the boot core
        LA r3, SMP_CORE_COUNT
        LD64 r1, [r3]
        SYSCALL SYS_EXIT
    )",
                        2, false);
    EXPECT_EQ(m->run(10'000).reason, StopReason::Exited);
    EXPECT_EQ(m->cpu(0).exitCode(), 2);
    EXPECT_EQ(m->smp().startedMask(), 1U);
    EXPECT_TRUE(logs.contains("refuse"));
}

TEST(SmpTest, WorkerThreadSetupRunsOncePerWorker) {
    std::mutex mutex;
    std::set<unsigned> seen;
    MachineConfig cfg = smpConfig(3, true);
    cfg.workerThreadSetup = [&](unsigned core) {
        std::lock_guard lock(mutex);
        seen.insert(core);
        return "reglage coeur " + std::to_string(core);
    };
    Machine m(cfg);
    ASSERT_EQ(m.load(test::assembleOrFail("_start: HALT\n")), "");
    m.run(100);  // the setup has run by the first quantum barrier at the latest
    // A HALT on core 0 stops before any quantum: force one quantum with a loop.
    ASSERT_EQ(m.load(test::assembleOrFail("_start:\n loop: JMP loop\n")), "");
    m.run(5'000);
    const auto reports = m.workerReports();
    ASSERT_EQ(reports.size(), 3U);
    EXPECT_EQ(reports[1], "reglage coeur 1");
    EXPECT_EQ(reports[2], "reglage coeur 2");
    std::lock_guard lock(mutex);
    EXPECT_EQ(seen, (std::set<unsigned>{1, 2}));
}
