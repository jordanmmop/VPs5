#include <gtest/gtest.h>

#include "host/HardwareProfile.h"

using namespace ps5v;
using namespace ps5v::host;

namespace {

CpuTopology topology(unsigned pCores, unsigned eCores, bool smt) {
    CpuTopology t;
    unsigned lp = 0;
    for (unsigned c = 0; c < pCores; ++c) {
        t.processors.push_back({lp++, c, 1, true});
        if (smt) t.processors.push_back({lp++, c, 1, false});
    }
    for (unsigned c = 0; c < eCores; ++c) t.processors.push_back({lp++, pCores + c, 0, true});
    t.logicalProcessors = lp;
    t.physicalCores = pCores + eCores;
    t.performanceCores = pCores;
    t.efficiencyCores = eCores;
    t.hybrid = eCores > 0;
    t.smt = smt;
    return t;
}

diag::HostSystemInfo hostWithFreeMemory(uint64_t gib) {
    diag::HostSystemInfo h;
    h.totalPhysicalMemory = (gib + 4) << 30;
    h.availablePhysicalMemory = gib << 30;
    return h;
}

gfx::VulkanDeviceInfo device(const char* name, int rank, uint64_t vramGib) {
    gfx::VulkanDeviceInfo d;
    d.name = name;
    d.rank = rank;
    d.type = rank == 3 ? "GPU dedie" : rank == 2 ? "GPU integre" : "CPU (rendu logiciel)";
    d.deviceLocalMemory = vramGib << 30;
    return d;
}

}  // namespace

TEST(HardwareProfileTest, GuestCoresFollowFastPhysicalCores) {
    const auto hybrid = recommendConfig({}, hostWithFreeMemory(16), topology(8, 16, true), {}, 100e6);
    EXPECT_EQ(hybrid.config.guestCores, 7U);  // 8 P-cores, one left free, E-cores unused
    EXPECT_NE(hybrid.reasons.front().find("économes"), std::string::npos);

    EXPECT_EQ(recommendConfig({}, hostWithFreeMemory(16), topology(16, 0, true), {}, 100e6).config.guestCores, 8U);
    EXPECT_EQ(recommendConfig({}, hostWithFreeMemory(16), topology(2, 0, false), {}, 100e6).config.guestCores, 1U);
    EXPECT_EQ(recommendConfig({}, hostWithFreeMemory(16), topology(1, 0, false), {}, 100e6).config.guestCores, 1U);
}

TEST(HardwareProfileTest, GuestClockComesFromTheMeasuredSpeed) {
    EXPECT_EQ(recommendConfig({}, hostWithFreeMemory(8), topology(4, 0, false), {}, 100e6).config.cpuFrequencyHz,
              60'000'000U);
    EXPECT_EQ(recommendConfig({}, hostWithFreeMemory(8), topology(4, 0, false), {}, 1e6).config.cpuFrequencyHz,
              10'000'000U);  // lower bound
    EmulatorConfig base;
    base.cpuFrequencyHz = 33'000'000;
    EXPECT_EQ(recommendConfig(base, hostWithFreeMemory(8), topology(4, 0, false), {}, 0.0).config.cpuFrequencyHz,
              33'000'000U);  // no measurement: unchanged
}

TEST(HardwareProfileTest, GuestMemoryScalesWithFreeMemory) {
    EXPECT_EQ(recommendConfig({}, hostWithFreeMemory(32), topology(4, 0, false), {}, 50e6).config.ramSizeMiB, 1024U);
    const auto mid = recommendConfig({}, hostWithFreeMemory(6), topology(4, 0, false), {}, 50e6).config;
    EXPECT_EQ(mid.ramSizeMiB, 256U);
    EXPECT_TRUE(mid.largePages);
    EXPECT_EQ(recommendConfig({}, hostWithFreeMemory(2), topology(4, 0, false), {}, 50e6).config.ramSizeMiB, 64U);
}

TEST(HardwareProfileTest, PrefersTheDiscreteGpu) {
    gfx::VulkanProbeResult vk;
    vk.devices = {device("Intel(R) UHD Graphics", 2, 2), device("NVIDIA GeForce RTX", 3, 8), device("llvmpipe", 0, 16)};
    const auto r = recommendConfig({}, hostWithFreeMemory(16), topology(8, 0, true), vk, 80e6);
    EXPECT_EQ(r.gpu, "NVIDIA GeForce RTX");
    EXPECT_EQ(r.config.gpuDevice, "NVIDIA GeForce RTX");
    EXPECT_EQ(r.config.renderBackend, RenderBackendChoice::Vulkan);

    const auto none = recommendConfig({}, hostWithFreeMemory(16), topology(8, 0, true), {}, 80e6);
    EXPECT_EQ(none.config.renderBackend, RenderBackendChoice::Software);
    EXPECT_EQ(bestVulkanDevice({}), "");
}

TEST(HardwareProfileTest, RecommendationIsAlwaysValid) {
    const auto r = recommendConfig({}, hostWithFreeMemory(64), topology(32, 0, true), {}, 5e9);
    EmulatorConfig copy = r.config;
    EXPECT_TRUE(validateConfig(copy).empty());
    EXPECT_LE(r.config.cpuFrequencyHz, 1'000'000'000U);
}

TEST(HardwareProfileTest, MeasuresTheInterpreterOnThisMachine) {
    const double cps = measureInterpreterCyclesPerSecond(0.05);
    EXPECT_GT(cps, 1e6);  // any machine able to build the project runs > 1 M guest cycles/s
}
