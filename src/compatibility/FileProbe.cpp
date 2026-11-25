#include "compatibility/FileProbe.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <fstream>
#include <vector>

#include "loader/ElfLoader.h"

namespace ps5v::compat {
namespace {

uint16_t le16(std::span<const uint8_t> b, std::size_t at) {
    return static_cast<uint16_t>(b[at] | (b[at + 1] << 8));
}

std::string elfMachineName(uint16_t m) {
    switch (m) {
        case 0x03: return "x86 (32 bits)";
        case 0x3E: return "x86-64";
        case 0x28: return "ARM (32 bits)";
        case 0xB7: return "AArch64";
        case 0xF3: return "RISC-V";
        default: return std::format("machine 0x{:X}", m);
    }
}

std::string elfOsAbiName(uint8_t abi) {
    switch (abi) {
        case 0: return "System V";
        case 3: return "Linux";
        case 9: return "FreeBSD";
        default: return std::format("ABI {}", abi);
    }
}

std::string elfTypeName(uint16_t t) {
    switch (t) {
        case 1: return "objet relogeable";
        case 2: return "executable";
        case 3: return "objet partagé / PIE";
        case 4: return "core dump";
        default: return std::format("type 0x{:X}", t);
    }
}

}  // namespace

ProbeResult probeBytes(std::span<const uint8_t> head, const std::filesystem::path& name) {
    ProbeResult r;
    std::string ext = name.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (head.size() >= 4 && std::memcmp(head.data(), "PVX1", 4) == 0) {
        r.kind = FileKind::PvxProgram;
        r.runnable = true;
        r.summary = "Programme PVX-1 (machine expérimentale)";
        r.details = "Binaire au format .pvx v1 pour le processeur pédagogique PVX-1.";
        return r;
    }
    if (ext == ".pvxasm") {
        r.kind = FileKind::PvxAssembly;
        r.runnable = true;
        r.summary = "Source assembleur PVX-1 (machine expérimentale)";
        r.details = "Source texte assemblé au chargement par l'assembleur intégré.";
        return r;
    }
    if (head.size() >= 20 && head[0] == 0x7F && head[1] == 'E' && head[2] == 'L' && head[3] == 'F') {
        r.kind = FileKind::Elf;
        r.runnable = false;
        const bool is64 = head[4] == 2;
        const bool little = head[5] == 1;
        const uint16_t type = little ? le16(head, 16) : 0;
        const uint16_t machine = little ? le16(head, 18) : 0;
        r.summary = std::format("ELF {} {} ({}) - non exécutable par PS5 Virtual", is64 ? "64 bits" : "32 bits",
                                little ? elfMachineName(machine) : "big-endian", little ? elfTypeName(type) : "?");
        r.details = std::format(
            "Classe : {}\nOrdre des octets : {}\nABI : {}\nType : {}\nMachine : {}\n\n"
            "PS5 Virtual sait analyser ce format mais ne peut pas l'exécuter : le chargeur ELF64 et le "
            "désassembleur x86-64 servent à l'analyse ; aucun processeur x86-64 ni aucun noyau invité n'est "
            "encore émulé (voir docs/roadmap.md).",
            is64 ? "ELF64" : "ELF32", little ? "little-endian" : "big-endian", elfOsAbiName(head[7]),
            little ? elfTypeName(type) : "?", little ? elfMachineName(machine) : "?");
        return r;
    }
    r.kind = FileKind::Unknown;
    r.runnable = false;
    r.summary = "Format inconnu ou non pris en charge";
    r.details =
        "Ce fichier n'est ni un programme PVX-1 ni un format reconnu. PS5 Virtual n'exécute aucun logiciel PS5 "
        "et ne déchiffre aucun fichier.";
    return r;
}

ProbeResult probeFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        ProbeResult r;
        r.summary = "Fichier illisible";
        r.details = std::format("Impossible d'ouvrir '{}'.", path.string());
        return r;
    }
    std::vector<uint8_t> head(64);
    in.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<std::size_t>(in.gcount()));
    ProbeResult r = probeBytes(head, path);
    if (r.kind != FileKind::Elf) return r;

    // Full validation by the ELF64 loader (parsing only: nothing is mapped or run).
    auto image = loader::readElfFile(path);
    if (!image) {
        r.details += std::format("\n\nChargeur ELF64 : refusé - {}", image.error());
        return r;
    }
    const loader::ElfImage& img = image.value();
    std::size_t loads = 0;
    for (const auto& seg : img.segments) loads += seg.type == loader::elf::PT_LOAD ? 1 : 0;
    r.summary = std::format("ELF64 x86-64 ({}) - analysable, non exécutable par PS5 Virtual",
                            img.positionIndependent() ? "position indépendante" : "adresses fixes");
    r.details += std::format(
        "\n\nChargeur ELF64 : accepté (analyse uniquement)\n  Point d'entrée : 0x{:x}\n  Segments PT_LOAD : {}\n"
        "  Relocations R_X86_64_RELATIVE : {}\n  Commandes : « ps5v-cli elf » et « ps5v-cli x86dis ».",
        img.entry, loads, img.relocations.size());
    return r;
}

}  // namespace ps5v::compat
