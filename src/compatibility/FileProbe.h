#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

namespace ps5v::compat {

enum class FileKind : uint8_t {
    PvxProgram,   // .pvx binary for the experimental machine
    PvxAssembly,  // .pvxasm source for the experimental machine
    Elf,          // ELF object (identified, NOT executable by PS5 Virtual)
    Unknown,
};

struct ProbeResult {
    FileKind kind = FileKind::Unknown;
    bool runnable = false;  // can the experimental machine load it?
    std::string summary;    // one line for the UI
    std::string details;    // multi-line technical description
};

// Identifies a file from its first bytes (and extension for text sources).
// Never executes or decrypts anything.
ProbeResult probeBytes(std::span<const uint8_t> head, const std::filesystem::path& name);
ProbeResult probeFile(const std::filesystem::path& path);

}  // namespace ps5v::compat
