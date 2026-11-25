#include "emulator/system/ProgramImage.h"

#include <algorithm>
#include <cstring>
#include <format>

#include "emulator/memory/GuestMemory.h"

namespace ps5v::emu {
namespace {

constexpr uint16_t kFormatVersion = 1;
constexpr std::size_t kHeaderSize = 32;
constexpr std::size_t kSegmentEntrySize = 24;

void put16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v));
    out.push_back(static_cast<uint8_t>(v >> 8));
}
void put32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void put64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

// Bounds-checked little-endian reader for untrusted input.
class Reader {
public:
    explicit Reader(std::span<const uint8_t> bytes) : bytes_(bytes) {}
    bool read16(std::size_t at, uint16_t& v) const { return readN(at, 2, v); }
    bool read32(std::size_t at, uint32_t& v) const { return readN(at, 4, v); }
    bool read64(std::size_t at, uint64_t& v) const { return readN(at, 8, v); }
    bool slice(std::size_t at, std::size_t len, std::span<const uint8_t>& out) const {
        if (at > bytes_.size() || len > bytes_.size() - at) return false;
        out = bytes_.subspan(at, len);
        return true;
    }

private:
    template <typename T>
    bool readN(std::size_t at, std::size_t n, T& v) const {
        if (at > bytes_.size() || n > bytes_.size() - at) return false;
        uint64_t acc = 0;
        for (std::size_t i = 0; i < n; ++i) acc |= static_cast<uint64_t>(bytes_[at + i]) << (8 * i);
        v = static_cast<T>(acc);
        return true;
    }
    std::span<const uint8_t> bytes_;
};

}  // namespace

std::string validateProgram(const ProgramImage& image) {
    if (image.segments.empty()) return "le programme ne contient aucun segment";
    if (image.segments.size() > kMaxSegments) return std::format("trop de segments ({})", image.segments.size());
    if (image.title.size() > kMaxMetadataLength || image.author.size() > kMaxMetadataLength ||
        image.description.size() > kMaxMetadataLength) {
        return "metadonnees trop longues";
    }

    struct PageRange {
        uint64_t first, last;
    };
    std::vector<PageRange> ranges;
    bool entryOk = false;
    for (std::size_t i = 0; i < image.segments.size(); ++i) {
        const ProgramSegment& s = image.segments[i];
        if (s.memorySize == 0) return std::format("segment {} : taille nulle", i);
        if (s.data.size() > s.memorySize) return std::format("segment {} : donnees plus grandes que la taille memoire", i);
        if (s.memorySize > kMaxSegmentSize) return std::format("segment {} : taille {} > limite", i, s.memorySize);
        if (s.permissions > perm::RWX || s.permissions == perm::None) {
            return std::format("segment {} : permissions invalides ({})", i, s.permissions);
        }
        if (s.address >= GuestMemory::kAddressSpaceSize || s.memorySize > GuestMemory::kAddressSpaceSize - s.address) {
            return std::format("segment {} : 0x{:X}+0x{:X} hors de l'espace d'adressage", i, s.address, s.memorySize);
        }
        if (s.address < GuestMemory::kPageSize) {
            return std::format("segment {} : la page 0 est reservee (piege pointeur nul)", i);
        }
        const PageRange r{s.address / GuestMemory::kPageSize, (s.address + s.memorySize - 1) / GuestMemory::kPageSize};
        for (const PageRange& o : ranges) {
            if (r.first <= o.last && o.first <= r.last) {
                return std::format("segment {} : partage une page 4 KiB avec un autre segment", i);
            }
        }
        ranges.push_back(r);
        if ((s.permissions & perm::Execute) && image.entryPoint >= s.address &&
            image.entryPoint < s.address + s.memorySize) {
            entryOk = true;
        }
    }
    if (!entryOk) return std::format("point d'entree 0x{:X} hors de tout segment executable", image.entryPoint);
    if (image.entryPoint & 3) return std::format("point d'entree 0x{:X} non aligne sur 4 octets", image.entryPoint);
    return {};
}

std::vector<uint8_t> serializePvx(const ProgramImage& image) {
    std::vector<uint8_t> out;
    out.insert(out.end(), std::begin(kPvxMagic), std::end(kPvxMagic));
    put16(out, kFormatVersion);
    put16(out, static_cast<uint16_t>(image.segments.size()));
    put64(out, image.entryPoint);
    put32(out, static_cast<uint32_t>(image.title.size()));
    put32(out, static_cast<uint32_t>(image.author.size()));
    put32(out, static_cast<uint32_t>(image.description.size()));
    put32(out, 0);  // reserved

    std::size_t dataOffset = kHeaderSize + image.segments.size() * kSegmentEntrySize + image.title.size() +
                             image.author.size() + image.description.size();
    for (const ProgramSegment& s : image.segments) {
        put64(out, s.address);
        put32(out, static_cast<uint32_t>(s.data.size()));
        put32(out, static_cast<uint32_t>(s.memorySize));
        out.push_back(s.permissions);
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
        put32(out, static_cast<uint32_t>(dataOffset));
        dataOffset += s.data.size();
    }
    out.insert(out.end(), image.title.begin(), image.title.end());
    out.insert(out.end(), image.author.begin(), image.author.end());
    out.insert(out.end(), image.description.begin(), image.description.end());
    for (const ProgramSegment& s : image.segments) out.insert(out.end(), s.data.begin(), s.data.end());
    return out;
}

Result<ProgramImage> parsePvx(std::span<const uint8_t> bytes) {
    using R = Result<ProgramImage>;
    const Reader in(bytes);
    if (bytes.size() < kHeaderSize) return R::fail("fichier trop court pour un en-tete PVX");
    if (std::memcmp(bytes.data(), kPvxMagic, 4) != 0) return R::fail("signature 'PVX1' absente");

    uint16_t version = 0, count = 0;
    uint32_t titleLen = 0, authorLen = 0, descLen = 0;
    ProgramImage image;
    in.read16(4, version);
    in.read16(6, count);
    in.read64(8, image.entryPoint);
    in.read32(16, titleLen);
    in.read32(20, authorLen);
    in.read32(24, descLen);
    if (version != kFormatVersion) return R::fail(std::format("version de format {} non prise en charge", version));
    if (count == 0 || count > kMaxSegments) return R::fail(std::format("nombre de segments invalide ({})", count));
    if (titleLen > kMaxMetadataLength || authorLen > kMaxMetadataLength || descLen > kMaxMetadataLength) {
        return R::fail("metadonnees trop longues");
    }

    const std::size_t tableEnd = kHeaderSize + std::size_t{count} * kSegmentEntrySize;
    std::span<const uint8_t> text;
    std::size_t at = tableEnd;
    if (!in.slice(at, titleLen, text)) return R::fail("titre tronque");
    image.title.assign(text.begin(), text.end());
    at += titleLen;
    if (!in.slice(at, authorLen, text)) return R::fail("auteur tronque");
    image.author.assign(text.begin(), text.end());
    at += authorLen;
    if (!in.slice(at, descLen, text)) return R::fail("description tronquee");
    image.description.assign(text.begin(), text.end());

    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t e = kHeaderSize + i * kSegmentEntrySize;
        ProgramSegment s;
        uint32_t fileSize = 0, memSize = 0, offset = 0;
        if (!in.read64(e, s.address) || !in.read32(e + 8, fileSize) || !in.read32(e + 12, memSize) ||
            !in.read32(e + 20, offset)) {
            return R::fail(std::format("table des segments tronquee (segment {})", i));
        }
        s.permissions = bytes[e + 16];
        s.memorySize = memSize;
        if (fileSize > memSize) return R::fail(std::format("segment {} : taille fichier > taille memoire", i));
        std::span<const uint8_t> data;
        if (!in.slice(offset, fileSize, data)) return R::fail(std::format("segment {} : donnees hors du fichier", i));
        s.data.assign(data.begin(), data.end());
        image.segments.push_back(std::move(s));
    }

    if (std::string err = validateProgram(image); !err.empty()) return R::fail(err);
    return R::ok(std::move(image));
}

}  // namespace ps5v::emu
