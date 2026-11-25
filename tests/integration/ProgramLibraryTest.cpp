#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "storage/ProgramLibrary.h"

using namespace ps5v;
namespace fs = std::filesystem;

TEST(ProgramLibraryTest, ScansTheHomebrewDirectory) {
    std::string error;
    const auto entries = storage::scanProgramDirectory(PS5V_HOMEBREW_DIR, &error);
    EXPECT_TRUE(error.empty()) << error;
    ASSERT_GE(entries.size(), 5U);
    for (const auto& e : entries) {
        EXPECT_TRUE(e.loadable) << e.fileName << " : " << e.status;
        EXPECT_FALSE(e.title.empty());
        EXPECT_EQ(e.kind, compat::FileKind::PvxAssembly);
    }
}

TEST(ProgramLibraryTest, ReportsBrokenAndForeignFiles) {
    const fs::path dir = fs::temp_directory_path() / "ps5v_library_test";
    fs::remove_all(dir);
    fs::create_directories(dir);
    std::ofstream(dir / "casse.pvxasm") << "_start:\n  INCONNU r1\n";
    std::ofstream(dir / "notes.txt") << "pas un programme";
    {
        std::ofstream elf(dir / "programme.elf", std::ios::binary);
        const unsigned char header[20] = {0x7F, 'E', 'L', 'F', 2, 1, 1, 9, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0x3E, 0};
        elf.write(reinterpret_cast<const char*>(header), sizeof(header));
    }
    const auto entries = storage::scanProgramDirectory(dir);
    ASSERT_EQ(entries.size(), 2U);  // notes.txt is skipped
    for (const auto& e : entries) {
        EXPECT_FALSE(e.loadable);
        if (e.fileName == "casse.pvxasm") {
            EXPECT_NE(e.status.find("casse.pvxasm:2:"), std::string::npos) << e.status;
        }
        if (e.fileName == "programme.elf") {
            EXPECT_NE(e.status.find("non executable"), std::string::npos);
        }
    }
    auto elf = storage::loadProgramFile(dir / "programme.elf");
    EXPECT_FALSE(elf);
    EXPECT_FALSE(storage::loadProgramFile(dir / "absent.pvx"));
    fs::remove_all(dir);

    std::string error;
    EXPECT_TRUE(storage::scanProgramDirectory(dir, &error).empty());
    EXPECT_FALSE(error.empty());
}
