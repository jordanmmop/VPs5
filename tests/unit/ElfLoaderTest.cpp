#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "loader/ElfLoader.h"

using namespace ps5v;
using namespace ps5v::loader;
namespace fs = std::filesystem;

namespace {

std::vector<uint8_t> readBytes(const std::string& name) {
    std::ifstream f(fs::path(PS5V_X86_DIR) / "bin" / name, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

ElfImage parseOk(const std::string& name) {
    auto r = parseElf64(readBytes(name));
    EXPECT_TRUE(r) << name << " : " << r.error();
    return r ? std::move(r).value() : ElfImage{};
}

template <typename T>
void put(std::vector<uint8_t>& b, std::size_t at, T v) {
    for (std::size_t i = 0; i < sizeof(T); ++i) b[at + i] = static_cast<uint8_t>(static_cast<uint64_t>(v) >> (8 * i));
}

std::string errorOf(const std::vector<uint8_t>& bytes) {
    auto r = parseElf64(bytes);
    EXPECT_FALSE(r);
    return r ? std::string{} : r.error();
}

const char* kPrograms[] = {"hello", "fibonacci", "relocations", "simd"};

}  // namespace

TEST(ElfLoaderTest, ParsesEveryTestProgram) {
    for (const char* prog : kPrograms) {
        for (const char* kind : {"static", "pie"}) {
            const std::string name = std::string(prog) + "-" + kind + ".elf";
            const ElfImage img = parseOk(name);
            EXPECT_EQ(img.machine, elf::EM_X86_64) << name;
            EXPECT_EQ(img.type, std::string(kind) == "pie" ? elf::ET_DYN : elf::ET_EXEC) << name;
            EXPECT_FALSE(img.contentsAt(img.entry, 1).empty()) << name;
            const bool hasText = std::any_of(img.sections.begin(), img.sections.end(),
                                             [](const ElfSection& s) { return s.name == ".text"; });
            EXPECT_TRUE(hasText) << name;
        }
    }
    EXPECT_EQ(parseOk("hello-static.elf").lowestAddress, 0x200000U);  // ld.lld default image base
}

TEST(ElfLoaderTest, PositionIndependentProgramCarriesRelativeRelocations) {
    const ElfImage pie = parseOk("relocations-pie.elf");
    ASSERT_EQ(pie.relocations.size(), 6U);  // 3 function pointers + 3 string pointers
    for (const auto& r : pie.relocations) EXPECT_EQ(r.type, elf::R_X86_64_RELATIVE);
    EXPECT_TRUE(parseOk("relocations-static.elf").relocations.empty());
}

TEST(ElfLoaderTest, MapsAStaticProgramAtItsFixedAddresses) {
    const ElfImage img = parseOk("relocations-static.elf");
    emu::GuestMemory mem;
    auto loaded = mapIntoMemory(img, mem, 0);
    ASSERT_TRUE(loaded) << loaded.error();
    EXPECT_EQ(loaded.value().entry, img.entry);

    std::vector<uint8_t> code(32);
    ASSERT_TRUE(mem.peek(img.entry, code));
    const auto file = img.contentsAt(img.entry, 32);
    EXPECT_TRUE(std::equal(code.begin(), code.end(), file.begin()));
    EXPECT_EQ(mem.permissionsAt(img.entry), emu::perm::RX);

    const auto bss = std::find_if(img.sections.begin(), img.sections.end(), [](auto& s) { return s.name == ".bss"; });
    ASSERT_NE(bss, img.sections.end());
    std::vector<uint8_t> zeros(bss->size, 0xFF);
    ASSERT_TRUE(mem.peek(bss->addr, zeros));
    EXPECT_TRUE(std::all_of(zeros.begin(), zeros.end(), [](uint8_t b) { return b == 0; }));
    EXPECT_EQ(mem.permissionsAt(bss->addr), emu::perm::RW);
    uint8_t probe = 0;
    EXPECT_FALSE(mem.write<uint8_t>(img.entry, probe));  // code is not writable
}

TEST(ElfLoaderTest, MapsAPieAbove4GiBAndAppliesItsRelocations) {
    const ElfImage img = parseOk("relocations-pie.elf");
    emu::GuestMemory mem;
    auto loaded = mapIntoMemory(img, mem, kDefaultPieBase);
    ASSERT_TRUE(loaded) << loaded.error();
    EXPECT_EQ(loaded.value().entry, kDefaultPieBase + img.entry);
    EXPECT_EQ(loaded.value().relocationsApplied, 6U);
    int strings = 0;
    for (const auto& r : img.relocations) {
        uint64_t value = 0;
        ASSERT_TRUE(mem.read(kDefaultPieBase + r.offset, value));
        EXPECT_EQ(value, kDefaultPieBase + static_cast<uint64_t>(r.addend));
        char text[8] = {};
        if (mem.peek(value, std::span<uint8_t>(reinterpret_cast<uint8_t*>(text), 5)) &&
            (std::string(text, 5) == "carre" || std::string(text, 5) == "doubl" || std::string(text, 5) == "plus ")) {
            ++strings;  // relocated pointer lands on the expected string
        }
    }
    EXPECT_EQ(strings, 3);
    // The relocated pointer tables live in .data here; the RELRO range
    // (.dynamic + padding) becomes read-only once relocations are applied.
    EXPECT_EQ(loaded.value().relroPages, 1U);
    const auto relro = std::find_if(img.segments.begin(), img.segments.end(),
                                    [](const ElfSegment& s) { return s.type == elf::PT_GNU_RELRO; });
    ASSERT_NE(relro, img.segments.end());
    EXPECT_EQ(mem.permissionsAt(kDefaultPieBase + relro->vaddr), emu::perm::Read);
    uint64_t probe = 0;
    EXPECT_FALSE(mem.write(kDefaultPieBase + relro->vaddr, probe));
    for (const auto& r : img.relocations) EXPECT_EQ(mem.permissionsAt(kDefaultPieBase + r.offset), emu::perm::RW);
    // Effective layout: r-- / r-x / r-- (RELRO) / rw-
    ASSERT_EQ(loaded.value().mappings.size(), 4U);
    EXPECT_EQ(loaded.value().mappings[2].permissions, emu::perm::Read);
}

TEST(ElfLoaderTest, RefusesEncryptedOrNonElfFiles) {
    std::vector<uint8_t> junk(4096);
    for (std::size_t i = 0; i < junk.size(); ++i) junk[i] = static_cast<uint8_t>(i * 131 + 7);
    const std::string err = errorOf(junk);
    EXPECT_NE(err.find("chiffr"), std::string::npos) << err;
    EXPECT_NE(err.find("jamais"), std::string::npos) << err;
    EXPECT_FALSE(parseElf64({}));
}

TEST(ElfLoaderTest, RefusesUnsupportedVariantsWithExplicitMessages) {
    const auto good = readBytes("relocations-pie.elf");
    auto b = good;
    b[4] = 1;
    EXPECT_NE(errorOf(b).find("32 bits"), std::string::npos);
    b = good;
    b[5] = 2;
    EXPECT_NE(errorOf(b).find("big-endian"), std::string::npos);
    b = good;
    put<uint16_t>(b, 18, 183);
    EXPECT_NE(errorOf(b).find("AArch64"), std::string::npos);
    b = good;
    put<uint16_t>(b, 16, elf::ET_REL);
    EXPECT_NE(errorOf(b).find("non lie"), std::string::npos);
    b = good;
    put<uint16_t>(b, 56, 0);
    EXPECT_NE(errorOf(b).find("rien a charger"), std::string::npos);
    b = good;
    put<uint64_t>(b, 24, 0xDEAD0000);  // entry outside every segment
    EXPECT_NE(errorOf(b).find("point d'entree"), std::string::npos);

    // Program-header level corruptions.
    const ElfImage img = parseOk("relocations-pie.elf");
    uint64_t phoff = 0;
    std::memcpy(&phoff, &good[32], 8);
    for (std::size_t i = 0; i < img.segments.size(); ++i) {
        const std::size_t e = static_cast<std::size_t>(phoff) + i * 56;
        if (img.segments[i].type == elf::PT_LOAD && img.segments[i].fileSize > 0) {
            b = good;
            put<uint32_t>(b, e, elf::PT_INTERP);
            EXPECT_NE(errorOf(b).find("chargeur dynamique"), std::string::npos);
            b = good;
            put<uint64_t>(b, e + 32, img.segments[i].memSize + 1);  // filesz > memsz
            EXPECT_FALSE(parseElf64(b));
            b = good;
            put<uint64_t>(b, e + 8, good.size());  // data beyond the file
            EXPECT_NE(errorOf(b).find("hors du fichier"), std::string::npos);
            break;
        }
    }
    // Dynamic section: library dependency, unsupported relocation type.
    const auto dyn = std::find_if(img.segments.begin(), img.segments.end(), [](auto& s) { return s.type == elf::PT_DYNAMIC; });
    ASSERT_NE(dyn, img.segments.end());
    b = good;
    put<int64_t>(b, static_cast<std::size_t>(dyn->offset), elf::DT_NEEDED);
    EXPECT_NE(errorOf(b).find("DT_NEEDED"), std::string::npos);
    uint64_t relaOff = 0;
    for (uint64_t o = dyn->offset; o + 16 <= dyn->offset + dyn->fileSize; o += 16) {
        int64_t tag = 0;
        std::memcpy(&tag, &good[o], 8);
        if (tag == elf::DT_RELA) std::memcpy(&relaOff, &good[o + 8], 8);
    }
    ASSERT_NE(relaOff, 0U);
    // In this PIE the first LOAD maps file offset 0 at address 0, so the address is the offset.
    b = good;
    put<uint32_t>(b, static_cast<std::size_t>(relaOff) + 8, 6);  // R_X86_64_GLOB_DAT
    EXPECT_NE(errorOf(b).find("GLOB_DAT"), std::string::npos);
}

TEST(ElfLoaderTest, TruncatedFilesNeverCrash) {
    const auto good = readBytes("simd-pie.elf");
    for (std::size_t len = 0; len < good.size(); len += 7) {
        auto r = parseElf64(std::span<const uint8_t>(good.data(), len));
        if (r) {  // only possible when just the (informative) section table is cut
            for (const auto& s : r.value().segments) {
                if (s.type == elf::PT_LOAD) {
                    EXPECT_LE(s.offset + s.fileSize, len);
                }
            }
        }
    }
}

TEST(ElfLoaderTest, LoadingErrorsLeaveMemoryUntouched) {
    const ElfImage img = parseOk("hello-static.elf");
    emu::GuestMemory mem;
    mem.mapRam("occupe", 0x201000, 0x1000, emu::perm::RW);  // collides with the code page
    auto r = mapIntoMemory(img, mem, 0);
    ASSERT_FALSE(r);
    EXPECT_NE(r.error().find("collision"), std::string::npos);
    EXPECT_FALSE(mem.isMapped(0x200000));
    EXPECT_FALSE(mapIntoMemory(img, mem, 0x10000));  // ET_EXEC cannot be rebased
    emu::GuestMemory other;
    EXPECT_FALSE(mapIntoMemory(parseOk("hello-pie.elf"), other, 0x1234));  // unaligned base
}
