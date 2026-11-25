#include "storage/ProgramLibrary.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <iterator>

#include "emulator/cpu/Assembler.h"

namespace ps5v::storage {
namespace {

Result<std::vector<uint8_t>> readFile(const std::filesystem::path& path) {
    using R = Result<std::vector<uint8_t>>;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return R::fail(std::format("impossible de lire '{}' : {}", path.string(), ec.message()));
    if (size > kMaxProgramFileSize) {
        return R::fail(std::format("'{}' depasse la taille maximale ({} octets)", path.string(), kMaxProgramFileSize));
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) return R::fail(std::format("impossible d'ouvrir '{}'", path.string()));
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return R::ok(std::move(bytes));
}

}  // namespace

Result<emu::ProgramImage> loadProgramFile(const std::filesystem::path& path) {
    using R = Result<emu::ProgramImage>;
    auto bytes = readFile(path);
    if (!bytes) return R::fail(bytes.error());
    const compat::ProbeResult probe = compat::probeBytes(bytes.value(), path);
    switch (probe.kind) {
        case compat::FileKind::PvxProgram: {
            auto image = emu::parsePvx(bytes.value());
            if (!image) return R::fail(std::format("{} : {}", path.filename().string(), image.error()));
            return image;
        }
        case compat::FileKind::PvxAssembly: {
            const std::string source(bytes.value().begin(), bytes.value().end());
            emu::pvx::AssemblyResult result = emu::pvx::assemble(source);
            if (!result.ok()) return R::fail(result.errorReport(path.filename().string()));
            if (result.image.title.empty()) result.image.title = path.stem().string();
            return R::ok(std::move(result.image));
        }
        default: return R::fail(std::format("{} : {}", path.filename().string(), probe.summary));
    }
}

std::vector<LibraryEntry> scanProgramDirectory(const std::filesystem::path& directory, std::string* error) {
    std::vector<LibraryEntry> entries;
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) {
        if (error) *error = std::format("dossier introuvable : {}", directory.string());
        return entries;
    }
    for (const auto& item : std::filesystem::directory_iterator(directory, ec)) {
        if (!item.is_regular_file(ec)) continue;
        LibraryEntry e;
        e.path = item.path();
        e.fileName = item.path().filename().string();
        e.sizeBytes = item.file_size(ec);
        const compat::ProbeResult probe = compat::probeFile(e.path);
        e.kind = probe.kind;
        if (probe.kind == compat::FileKind::Unknown) continue;
        e.title = e.path.stem().string();
        if (probe.runnable) {
            auto image = loadProgramFile(e.path);
            if (image) {
                e.loadable = true;
                if (!image.value().title.empty()) e.title = image.value().title;
                e.author = image.value().author;
                e.description = image.value().description;
                e.status = "Pret (machine experimentale)";
            } else {
                e.status = image.error();
            }
        } else {
            e.status = probe.summary;
            e.description = probe.details;
        }
        entries.push_back(std::move(e));
    }
    std::sort(entries.begin(), entries.end(), [](const LibraryEntry& a, const LibraryEntry& b) {
        if (a.loadable != b.loadable) return a.loadable;
        return a.title < b.title;
    });
    return entries;
}

}  // namespace ps5v::storage
