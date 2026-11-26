#include "loader/ElfLoader.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>

namespace ps5v::loader {
namespace {

using R = Result<ElfImage>;
constexpr std::size_t kEhdrSize = 64;
constexpr std::size_t kPhdrSize = 56;
constexpr std::size_t kShdrSize = 64;
constexpr std::size_t kDynSize = 16;
constexpr std::size_t kRelaSize = 24;
constexpr uint64_t kPage = emu::GuestMemory::kPageSize;

// Bounds-checked little-endian reads; every caller checks the return value.
class Bytes {
public:
    explicit Bytes(std::span<const uint8_t> b) : b_(b) {}
    [[nodiscard]] bool fits(uint64_t at, uint64_t len) const { return at <= b_.size() && len <= b_.size() - at; }
    template <typename T>
    bool read(uint64_t at, T& out) const {
        if (!fits(at, sizeof(T))) return false;
        uint64_t v = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i) v |= uint64_t{b_[static_cast<std::size_t>(at) + i]} << (8 * i);
        out = static_cast<T>(v);
        return true;
    }
    [[nodiscard]] std::size_t size() const { return b_.size(); }

private:
    std::span<const uint8_t> b_;
};

uint64_t pageDown(uint64_t v) { return v & ~(kPage - 1); }
uint64_t pageUp(uint64_t v) { return (v + kPage - 1) & ~(kPage - 1); }

uint8_t toGuestPerms(uint32_t flags) {
    uint8_t p = emu::perm::None;
    if (flags & elf::PF_R) p |= emu::perm::Read;
    if (flags & elf::PF_W) p |= emu::perm::Write;
    if (flags & elf::PF_X) p |= emu::perm::Execute;
    return p;
}

const char* machineName(uint16_t m) {
    switch (m) {
        case 3: return "x86 32 bits";
        case 40: return "ARM 32 bits";
        case 183: return "AArch64";
        case 243: return "RISC-V";
        default: return nullptr;
    }
}

// File offset of a virtual address range fully backed by one PT_LOAD.
bool vaddrToOffset(const std::vector<ElfSegment>& segs, uint64_t vaddr, uint64_t size, uint64_t& offset) {
    for (const ElfSegment& s : segs) {
        if (s.type != elf::PT_LOAD) continue;
        if (vaddr >= s.vaddr && vaddr - s.vaddr <= s.fileSize && size <= s.fileSize - (vaddr - s.vaddr)) {
            offset = s.offset + (vaddr - s.vaddr);
            return true;
        }
    }
    return false;
}

bool insideLoad(const std::vector<ElfSegment>& segs, uint64_t vaddr, uint64_t size) {
    return std::any_of(segs.begin(), segs.end(), [&](const ElfSegment& s) {
        return s.type == elf::PT_LOAD && vaddr >= s.vaddr && vaddr - s.vaddr <= s.memSize &&
               size <= s.memSize - (vaddr - s.vaddr);
    });
}

void parseSections(const Bytes& in, uint64_t shoff, uint16_t shentsize, uint16_t shnum, uint16_t shstrndx,
                   ElfImage& img) {
    if (shoff == 0 || shnum == 0) return;
    if (shentsize != kShdrSize || !in.fits(shoff, uint64_t{shnum} * kShdrSize) || shstrndx >= shnum) {
        img.notes.emplace_back("table des sections illisible : ignoree (informative uniquement)");
        return;
    }
    uint64_t strOff = 0, strSize = 0;
    in.read(shoff + uint64_t{shstrndx} * kShdrSize + 24, strOff);
    in.read(shoff + uint64_t{shstrndx} * kShdrSize + 32, strSize);
    const bool namesOk = in.fits(strOff, strSize);
    for (uint16_t i = 0; i < shnum; ++i) {
        const uint64_t e = shoff + uint64_t{i} * kShdrSize;
        ElfSection s;
        uint32_t nameOff = 0;
        in.read(e, nameOff);
        in.read(e + 4, s.type);
        in.read(e + 8, s.flags);
        in.read(e + 16, s.addr);
        in.read(e + 24, s.offset);
        in.read(e + 32, s.size);
        if (namesOk && nameOff < strSize) {
            for (uint64_t k = strOff + nameOff; k < strOff + strSize; ++k) {
                uint8_t c = 0;
                if (!in.read(k, c) || c == 0 || s.name.size() >= 64) break;
                s.name.push_back(static_cast<char>(c));
            }
        }
        if (i > 0) img.sections.push_back(std::move(s));
    }
}

}  // namespace

std::string_view segmentTypeName(uint32_t t) {
    switch (t) {
        case elf::PT_NULL: return "NULL";
        case elf::PT_LOAD: return "LOAD";
        case elf::PT_DYNAMIC: return "DYNAMIC";
        case elf::PT_INTERP: return "INTERP";
        case elf::PT_NOTE: return "NOTE";
        case elf::PT_PHDR: return "PHDR";
        case elf::PT_TLS: return "TLS";
        case elf::PT_GNU_EH_FRAME: return "GNU_EH_FRAME";
        case elf::PT_GNU_STACK: return "GNU_STACK";
        case elf::PT_GNU_RELRO: return "GNU_RELRO";
        default: return "?";
    }
}

std::string_view elfTypeName(uint16_t t) {
    switch (t) {
        case elf::ET_REL: return "objet relogeable (non lie)";
        case elf::ET_EXEC: return "executable (adresses fixes)";
        case elf::ET_DYN: return "executable position-independante / objet partage";
        case elf::ET_CORE: return "core dump";
        default: return "type inconnu";
    }
}

std::string relocationTypeName(uint32_t t) {
    switch (t) {
        case 0: return "R_X86_64_NONE";
        case 1: return "R_X86_64_64";
        case 2: return "R_X86_64_PC32";
        case 5: return "R_X86_64_COPY";
        case 6: return "R_X86_64_GLOB_DAT";
        case 7: return "R_X86_64_JUMP_SLOT";
        case 8: return "R_X86_64_RELATIVE";
        case 16: return "R_X86_64_DTPMOD64";
        case 17: return "R_X86_64_DTPOFF64";
        case 18: return "R_X86_64_TPOFF64";
        case 37: return "R_X86_64_IRELATIVE";
        default: return std::format("relocation de type {}", t);
    }
}

std::string segmentFlagsToString(uint32_t f) {
    std::string s = "---";
    if (f & elf::PF_R) s[0] = 'r';
    if (f & elf::PF_W) s[1] = 'w';
    if (f & elf::PF_X) s[2] = 'x';
    return s;
}

std::span<const uint8_t> ElfImage::contentsAt(uint64_t vaddr, uint64_t size) const {
    uint64_t offset = 0;
    if (!vaddrToOffset(segments, vaddr, size, offset) || offset > bytes.size() || size > bytes.size() - offset) {
        return {};
    }
    return std::span<const uint8_t>(bytes).subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
}

Result<ElfImage> parseElf64(std::span<const uint8_t> bytes) {
    if (bytes.size() > kMaxElfFileSize) return R::fail(std::format("fichier trop gros (> {} Mio)", kMaxElfFileSize >> 20));
    if (bytes.size() < 4 || !(bytes[0] == 0x7F && bytes[1] == 'E' && bytes[2] == 'L' && bytes[3] == 'F')) {
        return R::fail(
            "refuse : ce n'est pas un ELF en clair (signature 7F 'ELF' absente). PS5 Virtual ne charge que des "
            "executables ELF64 x86-64 non chiffres ; les executables signes ou chiffres (conteneurs de type SELF, "
            "fichiers proteges) ne sont pas pris en charge et ne seront jamais dechiffres.");
    }
    if (bytes.size() < kEhdrSize) return R::fail("fichier trop court pour un en-tete ELF64");
    const Bytes in(bytes);
    if (bytes[4] != 2) return R::fail("refuse : ELF 32 bits (ELF64 attendu)");
    if (bytes[5] != 1) return R::fail("refuse : ELF big-endian (little-endian attendu)");
    if (bytes[6] != 1) return R::fail(std::format("refuse : version d'en-tete ELF {} inconnue", bytes[6]));

    ElfImage img;
    img.osAbi = bytes[7];
    uint32_t version = 0, flags = 0;
    uint64_t phoff = 0, shoff = 0;
    uint16_t ehsize = 0, phentsize = 0, phnum = 0, shentsize = 0, shnum = 0, shstrndx = 0;
    in.read(16, img.type);
    in.read(18, img.machine);
    in.read(20, version);
    in.read(24, img.entry);
    in.read(32, phoff);
    in.read(40, shoff);
    in.read(48, flags);
    in.read(52, ehsize);
    in.read(54, phentsize);
    in.read(56, phnum);
    in.read(58, shentsize);
    in.read(60, shnum);
    in.read(62, shstrndx);

    if (img.machine != elf::EM_X86_64) {
        const char* name = machineName(img.machine);
        return R::fail(name ? std::format("refuse : architecture {} (x86-64 attendue)", name)
                            : std::format("refuse : architecture 0x{:X} (x86-64 attendue)", img.machine));
    }
    if (img.type == elf::ET_REL) return R::fail("refuse : fichier objet non lie (ET_REL) : un executable est attendu");
    if (img.type != elf::ET_EXEC && img.type != elf::ET_DYN) {
        return R::fail(std::format("refuse : type ELF {} ({})", img.type, elfTypeName(img.type)));
    }
    if (version != 1) return R::fail(std::format("refuse : version ELF {} inconnue", version));
    if (ehsize != kEhdrSize) return R::fail(std::format("en-tete ELF de taille {} invalide", ehsize));
    if (phnum == 0) return R::fail("aucun en-tete de programme : rien a charger");
    if (phnum == 0xFFFF || phnum > kMaxProgramHeaders) return R::fail(std::format("trop d'en-tetes de programme ({})", phnum));
    if (phentsize != kPhdrSize) return R::fail(std::format("taille d'en-tete de programme {} invalide", phentsize));
    if (!in.fits(phoff, uint64_t{phnum} * kPhdrSize)) return R::fail("table des en-tetes de programme hors du fichier");

    const ElfSegment* dynamic = nullptr;
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint64_t e = phoff + uint64_t{i} * kPhdrSize;
        ElfSegment s;
        in.read(e, s.type);
        in.read(e + 4, s.flags);
        in.read(e + 8, s.offset);
        in.read(e + 16, s.vaddr);
        in.read(e + 32, s.fileSize);
        in.read(e + 40, s.memSize);
        in.read(e + 48, s.align);
        img.segments.push_back(s);
    }

    bool anyLoad = false;
    img.lowestAddress = ~uint64_t{0};
    for (std::size_t i = 0; i < img.segments.size(); ++i) {
        const ElfSegment& s = img.segments[i];
        switch (s.type) {
            case elf::PT_LOAD: {
                if (s.memSize == 0) {
                    img.notes.push_back(std::format("segment LOAD {} vide : ignore", i));
                    continue;
                }
                if (s.fileSize > s.memSize) return R::fail(std::format("segment {} : taille fichier > taille memoire", i));
                if (!in.fits(s.offset, s.fileSize)) return R::fail(std::format("segment {} : donnees hors du fichier", i));
                if (s.memSize > kMaxSegmentMemory) return R::fail(std::format("segment {} : {} octets (limite 1 Gio)", i, s.memSize));
                if (s.vaddr >= emu::GuestMemory::kAddressSpaceSize ||
                    s.memSize > emu::GuestMemory::kAddressSpaceSize - s.vaddr) {
                    return R::fail(std::format("segment {} : adresse 0x{:X} hors de l'espace utilisateur 47 bits", i, s.vaddr));
                }
                if (s.flags & ~uint32_t{7}) img.notes.push_back(std::format("segment {} : drapeaux inconnus 0x{:X} ignores", i, s.flags));
                anyLoad = true;
                img.lowestAddress = std::min(img.lowestAddress, s.vaddr);
                img.highestAddress = std::max(img.highestAddress, s.vaddr + s.memSize);
                break;
            }
            case elf::PT_INTERP:
                return R::fail("refuse : le programme demande un chargeur dynamique (PT_INTERP) ; seuls les "
                               "executables autonomes sont pris en charge");
            case elf::PT_DYNAMIC:
                if (!in.fits(s.offset, s.fileSize)) return R::fail("segment DYNAMIC hors du fichier");
                dynamic = &img.segments[i];
                break;
            case elf::PT_TLS:
                img.notes.emplace_back("stockage local aux threads (PT_TLS) : mis en place pour chaque thread par la couche systeme x86-64");
                break;
            case elf::PT_NULL:
            case elf::PT_NOTE:
            case elf::PT_PHDR:
            case elf::PT_GNU_EH_FRAME:
            case elf::PT_GNU_STACK:
            case elf::PT_GNU_RELRO: break;
            default:
                img.notes.push_back(std::format("segment {} de type 0x{:X} (specifique a un systeme) : ignore", i, s.type));
                break;
        }
    }
    if (!anyLoad) return R::fail("aucun segment LOAD : rien a charger");
    if (img.highestAddress - img.lowestAddress > kMaxImageSpan) return R::fail("image trop etendue (> 4 Gio)");

    // PT_LOAD segments must not overlap (byte ranges).
    std::vector<const ElfSegment*> loads;
    for (const auto& s : img.segments) {
        if (s.type == elf::PT_LOAD && s.memSize) loads.push_back(&s);
    }
    std::sort(loads.begin(), loads.end(), [](auto* a, auto* b) { return a->vaddr < b->vaddr; });
    for (std::size_t i = 1; i < loads.size(); ++i) {
        if (loads[i]->vaddr < loads[i - 1]->vaddr + loads[i - 1]->memSize) {
            return R::fail(std::format("segments LOAD qui se chevauchent a 0x{:X}", loads[i]->vaddr));
        }
    }
    const bool entryOk = std::any_of(loads.begin(), loads.end(), [&](auto* s) {
        return (s->flags & elf::PF_X) && img.entry >= s->vaddr && img.entry < s->vaddr + s->memSize;
    });
    if (!entryOk) return R::fail(std::format("point d'entree 0x{:X} hors de tout segment executable", img.entry));

    // Dynamic section: only self-relocation (DT_RELA with RELATIVE entries) is supported.
    if (dynamic) {
        uint64_t rela = 0, relaSize = 0, relaEnt = kRelaSize, pltRelSize = 0;
        bool haveRela = false;
        for (uint64_t off = 0; off + kDynSize <= dynamic->fileSize; off += kDynSize) {
            int64_t tag = 0;
            uint64_t val = 0;
            in.read(dynamic->offset + off, tag);
            in.read(dynamic->offset + off + 8, val);
            if (tag == elf::DT_NULL) break;
            switch (tag) {
                case elf::DT_NEEDED:
                    return R::fail("refuse : le programme depend de bibliotheques dynamiques (DT_NEEDED) ; seuls les "
                                   "executables autonomes sont pris en charge");
                case elf::DT_RELA: rela = val; haveRela = true; break;
                case elf::DT_RELASZ: relaSize = val; break;
                case elf::DT_RELAENT: relaEnt = val; break;
                case elf::DT_PLTRELSZ: pltRelSize = val; break;
                case elf::DT_REL: return R::fail("refuse : relocations au format REL (RELA attendu sur x86-64)");
                case elf::DT_RELR: return R::fail("refuse : relocations compactes RELR non prises en charge");
                default: break;
            }
        }
        if (pltRelSize > 0) return R::fail("refuse : relocations PLT (liaison dynamique) non prises en charge");
        if (haveRela && relaSize > 0) {
            if (relaEnt != kRelaSize) return R::fail(std::format("taille d'entree de relocation {} invalide", relaEnt));
            if (relaSize % kRelaSize != 0 || relaSize / kRelaSize > kMaxRelocations) {
                return R::fail("table de relocations de taille invalide");
            }
            uint64_t tableOffset = 0;
            if (!vaddrToOffset(img.segments, rela, relaSize, tableOffset) || !in.fits(tableOffset, relaSize)) {
                return R::fail("table de relocations hors des segments du fichier");
            }
            for (uint64_t off = 0; off < relaSize; off += kRelaSize) {
                ElfRelocation r;
                uint64_t info = 0;
                in.read(tableOffset + off, r.offset);
                in.read(tableOffset + off + 8, info);
                in.read(tableOffset + off + 16, r.addend);
                r.type = static_cast<uint32_t>(info & 0xFFFFFFFFU);
                r.symbol = static_cast<uint32_t>(info >> 32);
                if (r.type == elf::R_X86_64_NONE) continue;
                if (r.type != elf::R_X86_64_RELATIVE) {
                    return R::fail(std::format("refuse : {} non prise en charge (seule R_X86_64_RELATIVE l'est)",
                                               relocationTypeName(r.type)));
                }
                if (!insideLoad(img.segments, r.offset, 8)) {
                    return R::fail(std::format("relocation a 0x{:X} hors des segments charges", r.offset));
                }
                img.relocations.push_back(r);
            }
        }
    }

    parseSections(in, shoff, shentsize, shnum, shstrndx, img);
    img.bytes.assign(bytes.begin(), bytes.end());
    return R::ok(std::move(img));
}

Result<ElfImage> readElfFile(const std::filesystem::path& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return R::fail(std::format("impossible de lire '{}' : {}", path.string(), ec.message()));
    if (size > kMaxElfFileSize) return R::fail("fichier trop gros");
    std::ifstream f(path, std::ios::binary);
    if (!f) return R::fail(std::format("impossible d'ouvrir '{}'", path.string()));
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return parseElf64(bytes);
}

Result<LoadedProgram> mapIntoMemory(const ElfImage& image, emu::GuestMemory& memory, uint64_t base) {
    using LR = Result<LoadedProgram>;
    if (image.type == elf::ET_EXEC && base != 0) return LR::fail("un executable ET_EXEC se charge a ses adresses fixes (base 0)");
    if (base & (kPage - 1)) return LR::fail("base de chargement non alignee sur 4 Kio");

    struct Range {
        uint64_t start, end;
    };
    std::vector<Range> ranges;
    for (const ElfSegment& s : image.segments) {
        if (s.type != elf::PT_LOAD || s.memSize == 0) continue;
        const uint64_t lo = base + s.vaddr;
        if (lo < base || s.memSize > emu::GuestMemory::kAddressSpaceSize || lo > emu::GuestMemory::kAddressSpaceSize - s.memSize) {
            return LR::fail(std::format("segment a 0x{:X} hors de l'espace d'adressage avec la base 0x{:X}", s.vaddr, base));
        }
        ranges.push_back({pageDown(lo), pageUp(lo + s.memSize)});
    }
    std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) { return a.start < b.start; });
    std::vector<Range> regions;
    for (const Range& r : ranges) {
        if (!regions.empty() && r.start < regions.back().end) {
            regions.back().end = std::max(regions.back().end, r.end);  // segments sharing a page
        } else {
            regions.push_back(r);
        }
    }
    // Check every page first so that a collision leaves memory untouched.
    for (const Range& r : regions) {
        if (r.start < kPage) return LR::fail("le programme utiliserait la page 0 (reservee)");
        for (uint64_t a = r.start; a < r.end; a += kPage) {
            if (memory.isMapped(a)) return LR::fail(std::format("collision avec une zone deja mappee a 0x{:X}", a));
        }
    }
    LoadedProgram out;
    out.base = base;
    out.entry = base + image.entry;
    try {
        for (std::size_t i = 0; i < regions.size(); ++i) {
            memory.mapRam(std::format("ELF {}", i), regions[i].start, regions[i].end - regions[i].start, emu::perm::RW);
        }
    } catch (const std::exception& e) {
        return LR::fail(std::format("mapping impossible : {}", e.what()));
    }

    // Contents (BSS stays zero: fresh guest RAM is zero-filled).
    for (const ElfSegment& s : image.segments) {
        if (s.type != elf::PT_LOAD || s.memSize == 0) continue;
        const auto data = std::span<const uint8_t>(image.bytes).subspan(static_cast<std::size_t>(s.offset),
                                                                         static_cast<std::size_t>(s.fileSize));
        if (!memory.poke(base + s.vaddr, data)) return LR::fail("copie d'un segment impossible");
    }
    // Relocations: *(base + offset) = base + addend.
    for (const ElfRelocation& r : image.relocations) {
        const uint64_t value = base + static_cast<uint64_t>(r.addend);
        uint8_t le[8];
        for (int k = 0; k < 8; ++k) le[k] = static_cast<uint8_t>(value >> (8 * k));
        if (!memory.poke(base + r.offset, le)) return LR::fail(std::format("relocation a 0x{:X} impossible", r.offset));
        ++out.relocationsApplied;
    }
    // Page permissions = union of the flags of the segments touching each page.
    std::map<uint64_t, uint8_t> pagePerms;
    for (const Range& r : regions) {
        for (uint64_t a = r.start; a < r.end; a += kPage) pagePerms[a] = emu::perm::None;
    }
    for (const ElfSegment& s : image.segments) {
        if (s.type != elf::PT_LOAD || s.memSize == 0) continue;
        const uint64_t lo = pageDown(base + s.vaddr);
        const uint64_t hi = pageUp(base + s.vaddr + s.memSize);
        for (uint64_t a = lo; a < hi; a += kPage) pagePerms[a] |= toGuestPerms(s.flags);
    }
    // PT_GNU_RELRO: read-only once relocated, as a dynamic loader does with
    // mprotect (start and end rounded down to a page, like glibc).
    for (const ElfSegment& s : image.segments) {
        if (s.type != elf::PT_GNU_RELRO || s.memSize == 0) continue;
        const uint64_t lo = pageDown(base + s.vaddr);
        const uint64_t hi = pageDown(base + s.vaddr + s.memSize);
        for (uint64_t a = lo; a < hi; a += kPage) {
            if (auto it = pagePerms.find(a); it != pagePerms.end()) {
                it->second = static_cast<uint8_t>(it->second & ~emu::perm::Write);
                ++out.relroPages;
            }
        }
    }
    for (const auto& [page, p] : pagePerms) {
        memory.setPermissions(page, kPage, p);
        // Effective layout: consecutive pages with the same rights are merged.
        if (!out.mappings.empty() && out.mappings.back().address + out.mappings.back().size == page &&
            out.mappings.back().permissions == p) {
            out.mappings.back().size += kPage;
        } else {
            out.mappings.push_back({page, kPage, p});
        }
    }
    return LR::ok(std::move(out));
}

}  // namespace ps5v::loader
