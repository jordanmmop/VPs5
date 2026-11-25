#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "core/Result.h"

namespace ps5v::emu {

// A loadable program for the experimental machine (produced by the PVX-1
// assembler or read from a .pvx file).
struct ProgramSegment {
    uint64_t address = 0;
    std::vector<uint8_t> data;  // initialised bytes
    uint64_t memorySize = 0;    // >= data.size(); the rest is zero-filled
    uint8_t permissions = 0;    // perm::Read | Write | Execute
};

struct ProgramImage {
    std::string title;
    std::string author;
    std::string description;
    uint64_t entryPoint = 0;
    std::vector<ProgramSegment> segments;
};

// Limits enforced when reading untrusted .pvx files.
inline constexpr std::size_t kMaxSegments = 64;
inline constexpr uint64_t kMaxSegmentSize = 256ULL * 1024 * 1024;
inline constexpr std::size_t kMaxMetadataLength = 4096;

// Structural checks shared by the assembler output and the file loader:
// segment bounds, page-level overlap, permissions, entry point in an
// executable segment. Returns an empty string when valid.
std::string validateProgram(const ProgramImage& image);

// .pvx binary format v1 (little-endian), see docs/pvx1-isa.md.
std::vector<uint8_t> serializePvx(const ProgramImage& image);
Result<ProgramImage> parsePvx(std::span<const uint8_t> bytes);

inline constexpr char kPvxMagic[4] = {'P', 'V', 'X', '1'};

}  // namespace ps5v::emu
