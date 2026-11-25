#include "emulator/memory/GuestMemory.h"

#include <algorithm>
#include <format>
#include <stdexcept>

namespace ps5v::emu {

std::string permToString(uint8_t perms) {
    std::string s = "---";
    if (perms & perm::Read) s[0] = 'r';
    if (perms & perm::Write) s[1] = 'w';
    if (perms & perm::Execute) s[2] = 'x';
    return s;
}

std::string_view toString(Access access) {
    switch (access) {
        case Access::Read: return "lecture";
        case Access::Write: return "ecriture";
        case Access::Execute: return "execution";
    }
    return "?";
}

std::string_view toString(FaultReason reason) {
    switch (reason) {
        case FaultReason::None: return "aucune";
        case FaultReason::Unmapped: return "adresse non mappee";
        case FaultReason::Protection: return "violation de protection";
        case FaultReason::OutOfRange: return "hors de l'espace d'adressage 32 bits";
    }
    return "?";
}

std::string describe(const MemoryFault& f) {
    return std::format("faute memoire : {} de {} octet(s) a 0x{:08X} ({})", toString(f.access), f.size,
                       f.address, toString(f.reason));
}

thread_local MemoryFault GuestMemory::lastFault_;

GuestMemory::GuestMemory() = default;

uint64_t* GuestMemory::atomicPointer64(uint64_t address) {
    if (address & 7) {
        lastFault_ = MemoryFault{address, Access::Write, FaultReason::Protection, 8};
        faultCount_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const Page* p = lookup(address);
    if (!p) {
        fault(address, Access::Write, address >= kAddressSpaceSize ? FaultReason::OutOfRange : FaultReason::Unmapped, 8);
        return nullptr;
    }
    if (!p->data || (p->perms & perm::RW) != perm::RW) {
        fault(address, Access::Write, FaultReason::Protection, 8);
        return nullptr;
    }
    return reinterpret_cast<uint64_t*>(p->data + (address & (kPageSize - 1)));
}
GuestMemory::~GuestMemory() = default;

void GuestMemory::checkRange(uint64_t base, uint64_t size) const {
    if (size == 0) throw std::invalid_argument("taille de mapping nulle");
    if ((base & (kPageSize - 1)) != 0 || (size & (kPageSize - 1)) != 0) {
        throw std::invalid_argument(
            std::format("mapping 0x{:X}+0x{:X} non aligne sur 4 KiB", base, size));
    }
    if (base >= kAddressSpaceSize || size > kAddressSpaceSize - base) {
        throw std::invalid_argument(std::format("mapping 0x{:X}+0x{:X} hors de l'espace 32 bits", base, size));
    }
    for (uint64_t a = base; a < base + size; a += kPageSize) {
        if (lookup(a)) {
            throw std::invalid_argument(std::format("mapping chevauchant une region existante a 0x{:X}", a));
        }
    }
}

GuestMemory::Page& GuestMemory::pageForMapping(uint64_t pageIndex) {
    auto& l2 = l1_[pageIndex >> kL2Bits];
    if (!l2) l2 = std::make_unique<L2Table>();
    return (*l2)[pageIndex & (kL2Size - 1)];
}

void GuestMemory::mapRam(std::string name, uint64_t base, uint64_t size, uint8_t perms) {
    checkRange(base, size);
    // Zero-initialised host memory (large pages / locking per hostOptions_, with fallback).
    RamBlock block{std::move(name), base, size, host::HostAllocation::allocate(size, hostOptions_)};
    for (uint64_t off = 0; off < size; off += kPageSize) {
        Page& p = pageForMapping((base + off) >> kPageBits);
        p = Page{block.memory.data() + off, nullptr, 0, perms, true};
    }
    mappedRamBytes_ += size;
    ram_.push_back(std::move(block));
}

void GuestMemory::mapMmio(std::string name, uint64_t base, uint64_t size, MmioDevice* device) {
    if (!device) throw std::invalid_argument("peripherique MMIO nul");
    checkRange(base, size);
    for (uint64_t off = 0; off < size; off += kPageSize) {
        Page& p = pageForMapping((base + off) >> kPageBits);
        p = Page{nullptr, device, base, perm::RW, true};
    }
    mmioRegions_.push_back({std::move(name), base, size, true, false, false, {}});
}

void GuestMemory::setPermissions(uint64_t base, uint64_t size, uint8_t perms) {
    const uint64_t first = base & ~(kPageSize - 1);
    const uint64_t last = base + size;
    for (uint64_t a = first; a < last; a += kPageSize) {
        if (a >= kAddressSpaceSize) break;
        const uint64_t idx = a >> kPageBits;
        auto& l2 = l1_[idx >> kL2Bits];
        if (!l2) continue;
        Page& p = (*l2)[idx & (kL2Size - 1)];
        if (p.mapped && !p.mmio) p.perms = perms;
    }
}

void GuestMemory::unmapAll() {
    for (auto& l2 : l1_) l2.reset();
    ram_.clear();
    mmioRegions_.clear();
    mappedRamBytes_ = 0;
    lastFault_ = {};
}

void GuestMemory::clearRam() {
    for (auto& block : ram_) block.memory.zero();
}

bool GuestMemory::fault(uint64_t address, Access access, FaultReason reason, unsigned size) {
    lastFault_ = MemoryFault{address, access, reason, static_cast<uint8_t>(size)};
    faultCount_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

bool GuestMemory::peek(uint64_t address, std::span<uint8_t> out) const {
    for (std::size_t i = 0; i < out.size(); ++i) {
        const Page* p = lookup(address + i);
        if (!p || !p->data) return false;
        out[i] = p->data[(address + i) & (kPageSize - 1)];
    }
    return true;
}

bool GuestMemory::poke(uint64_t address, std::span<const uint8_t> in) {
    for (std::size_t i = 0; i < in.size(); ++i) {
        const Page* p = lookup(address + i);
        if (!p || !p->data) return false;
    }
    for (std::size_t i = 0; i < in.size(); ++i) {
        const Page* p = lookup(address + i);
        if (!p || !p->data) return false;  // unreachable: validated above
        p->data[(address + i) & (kPageSize - 1)] = in[i];
    }
    return true;
}

uint8_t* GuestMemory::hostPointer(uint64_t address, uint64_t size) {
    for (auto& block : ram_) {
        if (address >= block.base && size <= block.size && address - block.base <= block.size - size) {
            return block.memory.data() + (address - block.base);
        }
    }
    return nullptr;
}

uint8_t GuestMemory::permissionsAt(uint64_t address) const {
    const Page* p = lookup(address);
    return p ? p->perms : perm::None;
}

bool GuestMemory::isMapped(uint64_t address) const { return lookup(address) != nullptr; }

std::vector<MemoryRegion> GuestMemory::regions() const {
    std::vector<MemoryRegion> out;
    for (const auto& b : ram_) {
        out.push_back({b.name, b.base, b.size, false, b.memory.usesLargePages(), b.memory.isLocked(), b.memory.notes()});
    }
    out.insert(out.end(), mmioRegions_.begin(), mmioRegions_.end());
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.base < b.base; });
    return out;
}

}  // namespace ps5v::emu
