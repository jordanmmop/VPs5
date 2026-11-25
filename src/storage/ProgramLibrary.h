#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "compatibility/FileProbe.h"
#include "core/Result.h"
#include "emulator/system/ProgramImage.h"

namespace ps5v::storage {

inline constexpr uint64_t kMaxProgramFileSize = 64ULL * 1024 * 1024;

struct LibraryEntry {
    std::filesystem::path path;
    std::string fileName;
    compat::FileKind kind = compat::FileKind::Unknown;
    std::string title;        // from program metadata, or the file name
    std::string author;
    std::string description;
    bool loadable = false;    // assembles/parses successfully for the experimental machine
    std::string status;       // human-readable status or error
    uint64_t sizeBytes = 0;
};

// Reads a program for the experimental machine: assembles .pvxasm sources,
// parses .pvx binaries. Any other format is refused with the probe summary.
Result<emu::ProgramImage> loadProgramFile(const std::filesystem::path& path);

// Lists the files of `directory` (non-recursive) that look like programs or
// executables, sorted by title. Unknown formats are skipped.
std::vector<LibraryEntry> scanProgramDirectory(const std::filesystem::path& directory, std::string* error = nullptr);

}  // namespace ps5v::storage
