#include <gtest/gtest.h>

#include <filesystem>

#include <array>
#include <vector>

#include "compatibility/FeatureRegistry.h"
#include "compatibility/FileProbe.h"

using namespace ps5v::compat;

TEST(FileProbeTest, RecognisesPvxBinaryAndSource) {
    const std::array<uint8_t, 8> pvx{'P', 'V', 'X', '1', 1, 0, 1, 0};
    EXPECT_EQ(probeBytes(pvx, "prog.bin").kind, FileKind::PvxProgram);
    EXPECT_TRUE(probeBytes(pvx, "prog.bin").runnable);
    EXPECT_EQ(probeBytes({}, "demo.PVXASM").kind, FileKind::PvxAssembly);
}

TEST(FileProbeTest, IdentifiesElfButNeverMarksItRunnable) {
    std::vector<uint8_t> elf(64, 0);
    elf[0] = 0x7F;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[4] = 2;   // ELF64
    elf[5] = 1;   // little-endian
    elf[7] = 9;   // FreeBSD ABI
    elf[16] = 2;  // ET_EXEC
    elf[18] = 0x3E;  // x86-64
    const ProbeResult r = probeBytes(elf, "programme.elf");
    EXPECT_EQ(r.kind, FileKind::Elf);
    EXPECT_FALSE(r.runnable);
    EXPECT_NE(r.summary.find("x86-64"), std::string::npos);
    EXPECT_NE(r.details.find("FreeBSD"), std::string::npos);
    EXPECT_NE(r.details.find("ne peut pas"), std::string::npos);
}

TEST(FileProbeTest, ElfFilesAreValidatedByTheLoaderButStayNotRunnable) {
    const auto ok = probeFile(std::filesystem::path(PS5V_X86_DIR) / "bin" / "relocations-pie.elf");
    EXPECT_EQ(ok.kind, FileKind::Elf);
    EXPECT_FALSE(ok.runnable);
    EXPECT_NE(ok.summary.find("analysable"), std::string::npos) << ok.summary;
    EXPECT_NE(ok.details.find("accepté"), std::string::npos) << ok.details;
    EXPECT_NE(ok.details.find("RELATIVE : 6"), std::string::npos) << ok.details;
}

TEST(FileProbeTest, UnknownDataIsRejected) {
    const std::array<uint8_t, 4> junk{1, 2, 3, 4};
    const ProbeResult r = probeBytes(junk, "jeu.bin");
    EXPECT_EQ(r.kind, FileKind::Unknown);
    EXPECT_FALSE(r.runnable);
    EXPECT_EQ(probeFile("/fichier/inexistant").kind, FileKind::Unknown);
}

// Guard against over-claiming: nothing about real PS5 emulation may be
// reported as implemented until it is actually implemented and tested.
TEST(FeatureRegistryTest, NoPs5FeatureIsClaimedAsWorking) {
    bool sawPs5Area = false;
    for (const Feature& f : features()) {
        if (f.area == "PS5") {
            sawPs5Area = true;
            EXPECT_EQ(f.status, FeatureStatus::Absent) << f.name;
        }
        EXPECT_FALSE(f.name.empty());
        EXPECT_FALSE(f.description.empty());
    }
    EXPECT_TRUE(sawPs5Area);
}

TEST(FeatureRegistryTest, LegalLimitsAreListedAsOutOfScope) {
    int outOfScope = 0;
    for (const Feature& f : features()) {
        if (f.status == FeatureStatus::OutOfScope) ++outOfScope;
    }
    EXPECT_GE(outOfScope, 2);
}
