#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>

#include "emulator/diagnostics/HostMetrics.h"
#include "graphics/FrameStats.h"
#include "graphics/VulkanProbe.h"

using namespace ps5v;

TEST(HostMetricsTest, SystemInfoIsPlausible) {
    const diag::HostSystemInfo info = diag::queryHostSystemInfo();
    EXPECT_GE(info.logicalCores, 1U);
    EXPECT_GT(info.totalPhysicalMemory, 64ULL * 1024 * 1024);
    EXPECT_LE(info.availablePhysicalMemory, info.totalPhysicalMemory);
    EXPECT_FALSE(info.osName.empty());
    if (info.architecture == "x86-64") {
        EXPECT_FALSE(info.cpuVendor.empty());
        // SSE2 is architecturally guaranteed on x86-64.
        EXPECT_NE(std::find(info.cpuFeatures.begin(), info.cpuFeatures.end(), "SSE2"), info.cpuFeatures.end());
    }
}

TEST(HostMetricsTest, ProcessMonitorMeasuresRealWork) {
    diag::ProcessMonitor monitor;
    // Burn ~150 ms of CPU on this thread.
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    volatile double x = 0.0;
    while (std::chrono::steady_clock::now() < end) x = x + std::sqrt(static_cast<double>(x) + 1.0);
    const auto s = monitor.sample();
    ASSERT_TRUE(s.valid);
    EXPECT_GT(s.residentBytes, 0U);
    EXPECT_GT(s.cpuPercentOfOneCore, 10.0);   // busy loop on one core (loose: CI machines may be loaded)
    EXPECT_LE(s.cpuPercentOfMachine, s.cpuPercentOfOneCore + 1e-9);
}

TEST(HostMetricsTest, FormatsBytes) {
    EXPECT_EQ(diag::formatBytes(512), "512 o");
    EXPECT_EQ(diag::formatBytes(1536), "1.5 Kio");
    EXPECT_EQ(diag::formatBytes(3ULL << 20), "3.0 Mio");
    EXPECT_EQ(diag::formatBytes(5ULL << 30), "5.00 Gio");
}

TEST(HostMetricsTest, Zen2FeatureCheckReportsMissingExtensions) {
    diag::HostSystemInfo fake;
    fake.cpuFeatures = {"SSE2", "AVX"};
    std::vector<std::string> missing;
    EXPECT_FALSE(diag::hostHasZen2BaselineFeatures(fake, &missing));
    EXPECT_NE(std::find(missing.begin(), missing.end(), "AVX2"), missing.end());
}

TEST(FrameStatsTest, ComputesWindowedStatistics) {
    gfx::FrameStats s(4);
    EXPECT_EQ(s.average(), 0.0);
    for (double v : {10.0, 20.0, 30.0, 40.0, 50.0}) s.add(v);  // 10 drops out
    EXPECT_EQ(s.count(), 4U);
    EXPECT_DOUBLE_EQ(s.average(), 35.0);
    EXPECT_DOUBLE_EQ(s.minimum(), 20.0);
    EXPECT_DOUBLE_EQ(s.maximum(), 50.0);
    EXPECT_DOUBLE_EQ(s.last(), 50.0);
    EXPECT_DOUBLE_EQ(s.percentile(0.5), 30.0);
    EXPECT_DOUBLE_EQ(s.percentile(1.0), 50.0);
    s.add(-1.0);  // ignored
    s.add(std::nan(""));
    EXPECT_EQ(s.count(), 4U);
}

TEST(VulkanProbeTest, ResultIsInternallyConsistent) {
    const gfx::VulkanProbeResult r = gfx::probeVulkan();
    if (!r.compiledWithVulkan) {
        EXPECT_FALSE(r.error.empty());
        return;
    }
    if (!r.loaderFound || !r.instanceCreated) {
        EXPECT_FALSE(r.error.empty()) << "un echec doit etre explique";
        return;
    }
    EXPECT_FALSE(r.instanceVersion.empty());
    for (const auto& d : r.devices) {
        EXPECT_FALSE(d.name.empty());
        EXPECT_FALSE(d.apiVersion.empty());
    }
}
