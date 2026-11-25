#include <gtest/gtest.h>

#include "TestHelpers.h"
#include "emulator/memory/GuestMemory.h"
#include "emulator/system/ProgramImage.h"

using namespace ps5v;
using namespace ps5v::emu;

namespace {

ProgramImage sampleImage() {
    return test::assembleOrFail(R"(
        .title "Exemple"
        .author "Tests"
        _start: LA r1, msg
                HALT
        .data
        msg: .asciz "ok"
    )");
}

}  // namespace

TEST(ProgramImageTest, SerializeParseRoundTrip) {
    const ProgramImage img = sampleImage();
    const auto bytes = serializePvx(img);
    auto parsed = parsePvx(bytes);
    ASSERT_TRUE(parsed) << parsed.error();
    const ProgramImage& p = parsed.value();
    EXPECT_EQ(p.title, "Exemple");
    EXPECT_EQ(p.author, "Tests");
    EXPECT_EQ(p.entryPoint, img.entryPoint);
    ASSERT_EQ(p.segments.size(), img.segments.size());
    for (std::size_t i = 0; i < p.segments.size(); ++i) {
        EXPECT_EQ(p.segments[i].address, img.segments[i].address);
        EXPECT_EQ(p.segments[i].data, img.segments[i].data);
        EXPECT_EQ(p.segments[i].permissions, img.segments[i].permissions);
    }
}

TEST(ProgramImageTest, EveryTruncationIsRejectedWithoutCrashing) {
    const auto bytes = serializePvx(sampleImage());
    for (std::size_t len = 0; len < bytes.size(); ++len) {
        auto r = parsePvx(std::span<const uint8_t>(bytes.data(), len));
        EXPECT_FALSE(r) << "longueur " << len;
    }
}

TEST(ProgramImageTest, CorruptedHeadersAreRejected) {
    auto bytes = serializePvx(sampleImage());
    auto bad = bytes;
    bad[0] = 'X';
    EXPECT_NE(parsePvx(bad).error().find("PVX1"), std::string::npos);
    bad = bytes;
    bad[4] = 9;  // version
    EXPECT_NE(parsePvx(bad).error().find("version"), std::string::npos);
    bad = bytes;
    bad[6] = 0;  // zero segments
    bad[7] = 0;
    EXPECT_FALSE(parsePvx(bad));
    bad = bytes;
    bad[32 + 8] = 0xFF;  // first segment file size -> beyond the file
    bad[32 + 9] = 0xFF;
    EXPECT_FALSE(parsePvx(bad));
}

TEST(ProgramImageTest, ValidationRules) {
    ProgramImage img = sampleImage();
    EXPECT_EQ(validateProgram(img), "");

    ProgramImage noExecEntry = img;
    noExecEntry.entryPoint = img.segments[1].address;  // entry in the data segment
    EXPECT_NE(validateProgram(noExecEntry).find("point d'entree"), std::string::npos);

    ProgramImage overlap = img;
    overlap.segments[1].address = img.segments[0].address + 8;  // same 4 KiB page
    EXPECT_NE(validateProgram(overlap).find("page"), std::string::npos);

    ProgramImage nullPage = img;
    nullPage.segments[0].address = 0;
    nullPage.entryPoint = 0;
    EXPECT_NE(validateProgram(nullPage).find("page 0"), std::string::npos);

    ProgramImage huge = img;
    huge.segments[1].memorySize = kMaxSegmentSize + 1;
    EXPECT_FALSE(validateProgram(huge).empty());

    ProgramImage badPerm = img;
    badPerm.segments[1].permissions = 0x10;
    EXPECT_FALSE(validateProgram(badPerm).empty());

    ProgramImage beyond = img;
    beyond.segments[1].address = GuestMemory::kAddressSpaceSize - 0x1000;
    beyond.segments[1].memorySize = 0x2000;
    EXPECT_FALSE(validateProgram(beyond).empty());
}
