#pragma once

// ELF64 loader for x86-64 programs.
//
// Scope (v0.3): plain, unencrypted ELF64 little-endian x86-64 executables
// (ET_EXEC) and position-independent executables (ET_DYN) that need no dynamic
// linker: PT_LOAD segments, BSS, permissions and R_X86_64_RELATIVE relocations.
// Everything else is refused with an explicit message. In particular, signed
// or encrypted executables (such as console "SELF" containers) are NOT ELF
// files and are refused: PS5 Virtual never decrypts anything.
// Loading maps the program into guest memory; executing x86-64 code is not
// implemented yet (see docs/roadmap.md).

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/Result.h"
#include "emulator/memory/GuestMemory.h"

namespace ps5v::loader {

// ELF constants used by the loader (from the System V ABI / x86-64 psABI).
namespace elf {
inline constexpr uint16_t ET_REL = 1, ET_EXEC = 2, ET_DYN = 3, ET_CORE = 4;
inline constexpr uint16_t EM_X86_64 = 62;
inline constexpr uint32_t PT_NULL = 0, PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PT_NOTE = 4, PT_PHDR = 6,
                          PT_TLS = 7, PT_GNU_EH_FRAME = 0x6474E550, PT_GNU_STACK = 0x6474E551,
                          PT_GNU_RELRO = 0x6474E552;
inline constexpr uint32_t PF_X = 1, PF_W = 2, PF_R = 4;
inline constexpr int64_t DT_NULL = 0, DT_NEEDED = 1, DT_PLTRELSZ = 2, DT_RELA = 7, DT_RELASZ = 8, DT_RELAENT = 9,
                         DT_REL = 17, DT_JMPREL = 23, DT_RELR = 36;
inline constexpr uint32_t R_X86_64_NONE = 0, R_X86_64_RELATIVE = 8;
}  // namespace elf

// Upper bounds enforced on untrusted files.
inline constexpr std::size_t kMaxElfFileSize = 256ULL * 1024 * 1024;
inline constexpr std::size_t kMaxProgramHeaders = 256;
inline constexpr uint64_t kMaxSegmentMemory = 1ULL << 30;  // 1 GiB per segment
inline constexpr uint64_t kMaxImageSpan = 4ULL << 30;      // 4 GiB between lowest and highest address
inline constexpr std::size_t kMaxRelocations = 1'000'000;

struct ElfSegment {
    uint32_t type = 0;
    uint32_t flags = 0;
    uint64_t offset = 0;
    uint64_t vaddr = 0;
    uint64_t fileSize = 0;
    uint64_t memSize = 0;
    uint64_t align = 0;
};

struct ElfRelocation {
    uint64_t offset = 0;  // virtual address to patch (before adding the load base)
    uint32_t type = 0;
    uint32_t symbol = 0;
    int64_t addend = 0;
};

struct ElfSection {
    std::string name;
    uint32_t type = 0;
    uint64_t flags = 0;
    uint64_t addr = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct ElfImage {
    uint16_t type = 0;  // ET_EXEC or ET_DYN
    uint8_t osAbi = 0;
    uint16_t machine = 0;
    uint64_t entry = 0;
    std::vector<ElfSegment> segments;        // every program header
    std::vector<ElfRelocation> relocations;  // from DT_RELA
    std::vector<ElfSection> sections;        // informative (may be empty)
    std::vector<std::string> notes;          // ignored headers, remarks
    uint64_t lowestAddress = 0;              // span of the PT_LOAD segments
    uint64_t highestAddress = 0;
    std::vector<uint8_t> bytes;              // the file (segment contents are read from it)

    [[nodiscard]] bool positionIndependent() const { return type == elf::ET_DYN; }
    // Bytes of the file backing [vaddr, vaddr + size) inside one PT_LOAD
    // (empty if not entirely file-backed).
    [[nodiscard]] std::span<const uint8_t> contentsAt(uint64_t vaddr, uint64_t size) const;
};

std::string_view segmentTypeName(uint32_t type);
std::string_view elfTypeName(uint16_t type);
std::string relocationTypeName(uint32_t type);
std::string segmentFlagsToString(uint32_t flags);  // "r-x"

// Parses and validates. Never reads outside `bytes`.
Result<ElfImage> parseElf64(std::span<const uint8_t> bytes);
Result<ElfImage> readElfFile(const std::filesystem::path& path);

struct MappedSegment {
    uint64_t address = 0;  // page-aligned guest address
    uint64_t size = 0;     // page-aligned size
    uint8_t permissions = 0;
};

struct LoadedProgram {
    uint64_t base = 0;   // load bias (0 for ET_EXEC)
    uint64_t entry = 0;  // absolute entry point
    std::vector<MappedSegment> mappings;  // effective page rights, merged
    std::size_t relocationsApplied = 0;
    std::size_t relroPages = 0;  // pages made read-only after relocation (PT_GNU_RELRO)
};

// Default load base for position-independent programs: above 4 GiB, which
// exercises the 64-bit part of the guest address space.
inline constexpr uint64_t kDefaultPieBase = 0x0000'0008'0000'0000ULL;

// Maps the PT_LOAD segments into `memory` (zero-filled BSS, page permissions
// from the segment flags), applies the relocations, then makes the
// PT_GNU_RELRO range read-only. `base` must be 0 for
// ET_EXEC and page-aligned for ET_DYN. Fails without throwing on collisions
// with existing mappings.
Result<LoadedProgram> mapIntoMemory(const ElfImage& image, emu::GuestMemory& memory, uint64_t base);

}  // namespace ps5v::loader
