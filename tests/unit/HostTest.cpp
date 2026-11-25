#include <gtest/gtest.h>

#include <algorithm>
#include <thread>

#include "host/CpuTopology.h"
#include "host/HostMemory.h"
#include "host/ThreadTuning.h"

using namespace ps5v::host;

TEST(CpuTopologyTest, HostTopologyIsConsistent) {
    const CpuTopology t = queryCpuTopology();
    EXPECT_GE(t.logicalProcessors, t.physicalCores);
    EXPECT_GE(t.physicalCores, 1U);
    EXPECT_EQ(t.performanceCores + t.efficiencyCores, t.physicalCores);
    EXPECT_EQ(t.processors.size(), t.logicalProcessors);
    EXPECT_EQ(t.hybrid, t.efficiencyCores > 0);
    EXPECT_FALSE(t.source.empty());
}

TEST(CpuTopologyTest, PreferredProcessorsUseFastCoresFirst) {
    // Synthetic hybrid CPU: 4 P-cores with SMT (LP 0..7) + 4 E-cores (LP 8..11).
    CpuTopology t;
    for (unsigned core = 0; core < 4; ++core) {
        t.processors.push_back({core * 2, core, 1, true});
        t.processors.push_back({core * 2 + 1, core, 1, false});
    }
    for (unsigned core = 4; core < 8; ++core) t.processors.push_back({core + 4, core, 0, true});

    // 3 threads: one per P-core, leaving P-core 0 to the UI / OS.
    EXPECT_EQ(preferredProcessors(t, 3), (std::vector<unsigned>{2, 4, 6}));
    // 8 threads: the 4 P-cores, then their SMT siblings - never an E-core.
    const auto eight = preferredProcessors(t, 8);
    ASSERT_EQ(eight.size(), 8U);
    for (unsigned lp : eight) EXPECT_LT(lp, 8U);
    EXPECT_EQ(eight.front(), 0U);
}

TEST(HostMemoryTest, AllocationIsZeroedWritableAndMovable) {
    HostAllocation a = HostAllocation::allocate(3 * 4096 + 17, {});
    ASSERT_NE(a.data(), nullptr);
    EXPECT_EQ(a.size(), 3U * 4096 + 17);
    EXPECT_TRUE(std::all_of(a.data(), a.data() + a.size(), [](uint8_t b) { return b == 0; }));
    a.data()[a.size() - 1] = 0xAB;
    HostAllocation b = std::move(a);
    EXPECT_EQ(a.data(), nullptr);  // NOLINT(bugprone-use-after-move): moved-from state is specified
    EXPECT_EQ(b.data()[b.size() - 1], 0xAB);
    EXPECT_FALSE(b.notes().empty());
}

TEST(HostMemoryTest, LargePagesAndLockingFallBackGracefully) {
    const LargePageSupport support = queryLargePageSupport();
    EXPECT_FALSE(support.reason.empty());
    HostAllocation a = HostAllocation::allocate(4 * 1024 * 1024, {true, true});
    ASSERT_NE(a.data(), nullptr);  // whatever the privileges, memory is obtained
    a.data()[0] = 1;
    a.data()[a.size() - 1] = 2;
    EXPECT_FALSE(a.notes().empty());
    if (!support.available) {
        EXPECT_FALSE(a.usesLargePages());
    }
}

TEST(ThreadTuningTest, TuningReportsWhatWasApplied) {
    ThreadTuningReport report;
    std::thread t([&] {
        ThreadTuningRequest req;
        req.name = "PS5V-test";
        req.priority = ThreadPriority::Normal;
        req.preferredProcessor = 0;
        req.hardAffinity = true;
        report = tuneCurrentThread(req);
    });
    t.join();
    EXPECT_TRUE(report.prioritySet);  // "normal" is always allowed
    EXPECT_FALSE(report.summary.empty());

    std::string line;
    std::thread t2([&] {
        EmulationThreadPolicy policy;
        policy.priority = ThreadPriority::Normal;
        policy.processors = {0, 0, 0};
        line = tuneEmulationThread(2, policy);
    });
    t2.join();
    EXPECT_NE(line.find("PS5V-coeur2"), std::string::npos);
}

TEST(ThreadTuningTest, ParsesPriorities) {
    EXPECT_EQ(parseThreadPriority("HIGH"), ThreadPriority::High);
    EXPECT_EQ(parseThreadPriority("above_normal"), ThreadPriority::AboveNormal);
    EXPECT_FALSE(parseThreadPriority("temps-reel").has_value());
    EXPECT_EQ(toString(ThreadPriority::Normal), "normal");
}

TEST(HostMemoryTest, ZeroClearsWithoutLosingTheMapping) {
    HostAllocation a = HostAllocation::allocate(64 * 1024, {});
    uint8_t* before = a.data();
    for (std::size_t i = 0; i < a.size(); i += 4096) a.data()[i] = 0x5A;
    a.zero();
    EXPECT_EQ(a.data(), before);
    EXPECT_TRUE(std::all_of(a.data(), a.data() + a.size(), [](uint8_t b) { return b == 0; }));
    a.data()[100] = 1;  // still writable
    EXPECT_EQ(a.data()[100], 1);
}
