#include <gtest/gtest.h>

#include <array>
#include <string_view>
#include <stdexcept>

#include "emulator/memory/GuestMemory.h"

using namespace ps5v::emu;

namespace {

class RecordingDevice final : public MmioDevice {
public:
    std::string_view name() const override { return "test"; }
    uint64_t mmioRead(uint64_t offset, unsigned size) override {
        lastReadOffset = offset;
        lastReadSize = size;
        return 0x1122334455667788ULL;
    }
    void mmioWrite(uint64_t offset, uint64_t value, unsigned size) override {
        lastWriteOffset = offset;
        lastWriteValue = value;
        lastWriteSize = size;
    }
    uint64_t lastReadOffset = 0, lastWriteOffset = 0, lastWriteValue = 0;
    unsigned lastReadSize = 0, lastWriteSize = 0;
};

}  // namespace

TEST(GuestMemoryTest, ReadsAndWritesAllSizesLittleEndian) {
    GuestMemory mem;
    mem.mapRam("ram", 0x1000, 0x2000, perm::RW);
    ASSERT_TRUE(mem.write<uint64_t>(0x1000, 0x0807060504030201ULL));
    uint8_t b = 0;
    uint16_t h = 0;
    uint32_t w = 0;
    uint64_t d = 0;
    ASSERT_TRUE(mem.read(0x1000, b));
    ASSERT_TRUE(mem.read(0x1000, h));
    ASSERT_TRUE(mem.read(0x1000, w));
    ASSERT_TRUE(mem.read(0x1000, d));
    EXPECT_EQ(b, 0x01);
    EXPECT_EQ(h, 0x0201);
    EXPECT_EQ(w, 0x04030201U);
    EXPECT_EQ(d, 0x0807060504030201ULL);
    EXPECT_EQ(mem.mappedRamBytes(), 0x2000U);
}

TEST(GuestMemoryTest, UnmappedAccessFaults) {
    GuestMemory mem;
    mem.mapRam("ram", 0x1000, 0x1000, perm::RW);
    uint32_t v = 0;
    EXPECT_FALSE(mem.read(0x5000, v));
    EXPECT_EQ(mem.lastFault().reason, FaultReason::Unmapped);
    EXPECT_EQ(mem.lastFault().address, 0x5000U);
    EXPECT_EQ(mem.lastFault().access, Access::Read);
    EXPECT_FALSE(mem.write<uint32_t>(0x0, 1));
    EXPECT_EQ(mem.lastFault().access, Access::Write);
    EXPECT_EQ(mem.faultCount(), 2U);
}

TEST(GuestMemoryTest, AddressesBeyond47BitsAreOutOfRange) {
    GuestMemory mem;
    uint8_t v = 0;
    EXPECT_FALSE(mem.read(0x1'0000'0000ULL, v));  // valid 64-bit address, just unmapped
    EXPECT_EQ(mem.lastFault().reason, FaultReason::Unmapped);
    EXPECT_FALSE(mem.read(GuestMemory::kAddressSpaceSize, v));
    EXPECT_EQ(mem.lastFault().reason, FaultReason::OutOfRange);
    EXPECT_FALSE(mem.read(0xFFFF'8000'0000'0000ULL, v));  // kernel half: never mapped
    EXPECT_EQ(mem.lastFault().reason, FaultReason::OutOfRange);
}

TEST(GuestMemoryTest, HighAddressesUseTheSameRules) {
    GuestMemory mem;
    const uint64_t stack = 0x7FFF'FFF0'0000ULL;  // typical top-of-user-space stack area
    mem.mapRam("pile", stack, 0x10000, perm::RW);
    mem.mapRam("code", 0x8'0000'0000ULL, 0x1000, perm::RX);
    ASSERT_TRUE(mem.write<uint64_t>(stack + 0xFFF8, 0x1122334455667788ULL));
    uint64_t v = 0;
    ASSERT_TRUE(mem.read(stack + 0xFFF8, v));
    EXPECT_EQ(v, 0x1122334455667788ULL);
    EXPECT_FALSE(mem.write<uint32_t>(0x8'0000'0000ULL, 1));
    EXPECT_EQ(mem.lastFault().reason, FaultReason::Protection);
    EXPECT_FALSE(mem.read(stack + 0x10000, v));  // just past the mapping
    EXPECT_EQ(mem.lastFault().reason, FaultReason::Unmapped);
    mem.setPermissions(stack, 0x10000, perm::Read);
    EXPECT_FALSE(mem.write<uint8_t>(stack, 1));
    EXPECT_EQ(mem.permissionsAt(0x8'0000'0000ULL), perm::RX);
    EXPECT_NE(mem.hostPointer(stack, 0x10000), nullptr);
    mem.unmapAll();
    EXPECT_FALSE(mem.isMapped(stack));
}

TEST(GuestMemoryTest, MappingAndAccessAcrossThe4GiBBoundary) {
    GuestMemory mem;
    mem.mapRam("pont", 0xFFFF'E000ULL, 0x4000, perm::RW);  // two pages below, two above 4 GiB
    ASSERT_TRUE(mem.write<uint64_t>(0xFFFF'FFFCULL, 0xA1A2A3A4B1B2B3B4ULL));  // unaligned, crosses tables
    uint64_t v = 0;
    ASSERT_TRUE(mem.read(0xFFFF'FFFCULL, v));
    EXPECT_EQ(v, 0xA1A2A3A4B1B2B3B4ULL);
    std::array<uint8_t, 8> raw{};
    ASSERT_TRUE(mem.peek(0xFFFF'FFFCULL, raw));
    EXPECT_EQ(raw[4], 0xA4);
}

TEST(GuestMemoryTest, EnforcesPermissions) {
    GuestMemory mem;
    mem.mapRam("code", 0x1000, 0x1000, perm::RX);
    mem.mapRam("data", 0x2000, 0x1000, perm::RW);
    uint32_t v = 0;
    EXPECT_TRUE(mem.read(0x1000, v, Access::Execute));
    EXPECT_FALSE(mem.write<uint32_t>(0x1000, 1));
    EXPECT_EQ(mem.lastFault().reason, FaultReason::Protection);
    EXPECT_FALSE(mem.read(0x2000, v, Access::Execute));
    EXPECT_EQ(mem.lastFault().access, Access::Execute);
    mem.setPermissions(0x2000, 0x1000, perm::None);
    EXPECT_FALSE(mem.read(0x2000, v));
    EXPECT_EQ(mem.permissionsAt(0x2000), perm::None);
    EXPECT_EQ(permToString(perm::RX), "r-x");
}

TEST(GuestMemoryTest, UnalignedAccessAcrossPages) {
    GuestMemory mem;
    mem.mapRam("ram", 0x1000, 0x2000, perm::RW);
    ASSERT_TRUE(mem.write<uint64_t>(0x1FFC, 0xAABBCCDDEEFF0011ULL));
    uint64_t v = 0;
    ASSERT_TRUE(mem.read(0x1FFC, v));
    EXPECT_EQ(v, 0xAABBCCDDEEFF0011ULL);
    uint8_t lastByteOfFirstPage = 0;
    ASSERT_TRUE(mem.read(0x1FFF, lastByteOfFirstPage));
    EXPECT_EQ(lastByteOfFirstPage, 0xEE);
}

TEST(GuestMemoryTest, FaultingCrossPageWriteLeavesMemoryUntouched) {
    GuestMemory mem;
    mem.mapRam("ram", 0x1000, 0x1000, perm::RW);
    mem.mapRam("ro", 0x2000, 0x1000, perm::Read);
    ASSERT_TRUE(mem.write<uint32_t>(0x1FFC, 0x11111111));
    EXPECT_FALSE(mem.write<uint64_t>(0x1FFC, 0x2222222222222222ULL));
    EXPECT_EQ(mem.lastFault().address, 0x2000U);
    uint32_t v = 0;
    ASSERT_TRUE(mem.read(0x1FFC, v));
    EXPECT_EQ(v, 0x11111111U);
}

TEST(GuestMemoryTest, RejectsInvalidMappings) {
    GuestMemory mem;
    mem.mapRam("ram", 0x1000, 0x2000, perm::RW);
    EXPECT_THROW(mem.mapRam("overlap", 0x2000, 0x1000, perm::RW), std::invalid_argument);
    EXPECT_THROW(mem.mapRam("unaligned", 0x5001, 0x1000, perm::RW), std::invalid_argument);
    EXPECT_THROW(mem.mapRam("empty", 0x8000, 0, perm::RW), std::invalid_argument);
    EXPECT_THROW(mem.mapRam("too big", GuestMemory::kAddressSpaceSize - 0x1000, 0x2000, perm::RW), std::invalid_argument);
    EXPECT_THROW(mem.mapMmio("null", 0x9000, 0x1000, nullptr), std::invalid_argument);
}

TEST(GuestMemoryTest, DispatchesMmioWithRelativeOffsets) {
    GuestMemory mem;
    RecordingDevice dev;
    mem.mapMmio("dev", 0xF000'0000ULL, 0x2000, &dev);
    uint32_t v = 0;
    ASSERT_TRUE(mem.read(0xF000'1010ULL, v));
    EXPECT_EQ(dev.lastReadOffset, 0x1010U);
    EXPECT_EQ(dev.lastReadSize, 4U);
    EXPECT_EQ(v, 0x55667788U);
    ASSERT_TRUE(mem.write<uint16_t>(0xF000'0008ULL, 0xBEEF));
    EXPECT_EQ(dev.lastWriteOffset, 8U);
    EXPECT_EQ(dev.lastWriteValue, 0xBEEFU);
    EXPECT_EQ(dev.lastWriteSize, 2U);
    EXPECT_FALSE(mem.read(0xF000'0000ULL, v, Access::Execute));  // MMIO is never executable
    ASSERT_EQ(mem.regions().size(), 1U);
    EXPECT_TRUE(mem.regions()[0].mmio);
}

TEST(GuestMemoryTest, PeekAndPokeIgnorePermissionsButNotMapping) {
    GuestMemory mem;
    mem.mapRam("code", 0x1000, 0x1000, perm::RX);
    const std::array<uint8_t, 3> in{1, 2, 3};
    EXPECT_TRUE(mem.poke(0x1000, in));
    std::array<uint8_t, 3> out{};
    EXPECT_TRUE(mem.peek(0x1000, out));
    EXPECT_EQ(out, in);
    EXPECT_FALSE(mem.poke(0x1FFE, in));  // crosses into unmapped memory: nothing written
    uint8_t untouched = 0xFF;
    ASSERT_TRUE(mem.read(0x1FFE, untouched));
    EXPECT_EQ(untouched, 0);
}

TEST(GuestMemoryTest, HostPointerAndClearRam) {
    GuestMemory mem;
    mem.mapRam("ram", 0x1000, 0x2000, perm::RW);
    ASSERT_TRUE(mem.write<uint32_t>(0x1800, 0xDEADBEEF));
    uint8_t* p = mem.hostPointer(0x1800, 4);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p[0], 0xEF);
    EXPECT_EQ(mem.hostPointer(0x2FFF, 2), nullptr);  // runs past the region
    mem.clearRam();
    EXPECT_EQ(p[0], 0);
    mem.unmapAll();
    EXPECT_FALSE(mem.isMapped(0x1000));
}

TEST(GuestMemoryTest, UnmappingARegionReleasesItsPages) {
    ps5v::emu::GuestMemory mem;
    mem.mapRam("a", 0x10000, 0x2000, ps5v::emu::perm::RW);
    mem.mapRam("b", 0x0000100000000000ULL, 0x3000, ps5v::emu::perm::RW);  // high (radix) part
    const uint64_t before = mem.mappedRamBytes();
    EXPECT_TRUE(mem.write<uint32_t>(0x0000100000001000ULL, 7));
    EXPECT_FALSE(mem.unmapRam(0x0000100000001000ULL));  // not the start of a region
    EXPECT_TRUE(mem.unmapRam(0x0000100000000000ULL));
    EXPECT_FALSE(mem.isMapped(0x0000100000001000ULL));
    uint32_t v = 0;
    EXPECT_FALSE(mem.read(0x0000100000001000ULL, v));
    EXPECT_EQ(mem.lastFault().reason, ps5v::emu::FaultReason::Unmapped);
    EXPECT_EQ(mem.mappedRamBytes(), before - 0x3000);
    EXPECT_TRUE(mem.isMapped(0x10000));
    // The range can be mapped again.
    mem.mapRam("b2", 0x0000100000000000ULL, 0x1000, ps5v::emu::perm::RW);
    EXPECT_TRUE(mem.read(0x0000100000000000ULL, v));
    EXPECT_EQ(v, 0U);
}
