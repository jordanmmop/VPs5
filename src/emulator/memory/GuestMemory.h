#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "host/HostMemory.h"

namespace ps5v::emu {

static_assert(std::endian::native == std::endian::little,
              "PS5 Virtual suppose un hote little-endian (x86-64 / ARM64)");

// Page permission bits.
namespace perm {
inline constexpr uint8_t None = 0;
inline constexpr uint8_t Read = 1;
inline constexpr uint8_t Write = 2;
inline constexpr uint8_t Execute = 4;
inline constexpr uint8_t RW = Read | Write;
inline constexpr uint8_t RX = Read | Execute;
inline constexpr uint8_t RWX = Read | Write | Execute;
}  // namespace perm

std::string permToString(uint8_t perms);  // "rw-", "r-x", ...

enum class Access : uint8_t { Read, Write, Execute };
enum class FaultReason : uint8_t { None, Unmapped, Protection, OutOfRange };

std::string_view toString(Access access);
std::string_view toString(FaultReason reason);

struct MemoryFault {
    uint64_t address = 0;
    Access access = Access::Read;
    FaultReason reason = FaultReason::None;
    uint8_t size = 0;
};
std::string describe(const MemoryFault& fault);

// A memory-mapped device. Offsets are relative to the start of its mapping.
class MmioDevice {
public:
    virtual ~MmioDevice() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;
    virtual uint64_t mmioRead(uint64_t offset, unsigned size) = 0;
    virtual void mmioWrite(uint64_t offset, uint64_t value, unsigned size) = 0;
};

struct MemoryRegion {
    std::string name;
    uint64_t base = 0;
    uint64_t size = 0;
    bool mmio = false;
    bool largePages = false;   // RAM only: backed by large host pages
    bool locked = false;       // RAM only: locked in host memory
    std::string hostNotes;     // RAM only: how the host memory was obtained
};

// Guest address space (experimental machine and x86-64 test programs).
//
// * 47-bit address space (the canonical lower half used by x86-64 user code),
//   4 KiB pages. Below 4 GiB a two-level table gives the fast path used by the
//   PVX-1 interpreter; above, a four-level radix tree (512 entries per level)
//   is allocated on demand.
// * Each page carries R/W/X permissions; every CPU access is checked.
// * RAM regions are backed by one contiguous host allocation each.
// * MMIO pages forward accesses to an MmioDevice.
// Accesses that fail return false and record the fault in lastFault().
//
// Threading (multi-core guests): mappings and permissions are only changed
// while no guest core runs; RAM accesses from several cores are allowed (a
// guest data race is the guest's responsibility, as on real hardware; use the
// atomic accessors for synchronisation); MMIO accesses are serialised by a
// mutex; lastFault() is per host thread.
class GuestMemory {
public:
    static constexpr unsigned kPageBits = 12;
    static constexpr uint64_t kPageSize = 1ULL << kPageBits;
    static constexpr unsigned kAddressBits = 47;
    static constexpr uint64_t kAddressSpaceSize = 1ULL << kAddressBits;
    static constexpr uint64_t kLowLimit = 1ULL << 32;  // fast two-level table below this address

    GuestMemory();
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    // Host allocation policy for RAM mapped afterwards (large pages, locking).
    void setHostAllocationOptions(const host::HostAllocationOptions& options) { hostOptions_ = options; }
    // Throw std::invalid_argument on misalignment, overflow or overlap.
    void mapRam(std::string name, uint64_t base, uint64_t size, uint8_t perms);
    void mapMmio(std::string name, uint64_t base, uint64_t size, MmioDevice* device);
    void setPermissions(uint64_t base, uint64_t size, uint8_t perms);
    // Removes the RAM region that starts at `base` (whole region only) and
    // releases its host memory. Returns false if no region starts there.
    bool unmapRam(uint64_t base);
    void unmapAll();
    // Zero-fills every RAM region (keeps mappings and permissions).
    void clearRam();

    template <typename T>
    bool read(uint64_t address, T& out, Access access = Access::Read);
    template <typename T>
    bool write(uint64_t address, T value);

    [[nodiscard]] const MemoryFault& lastFault() const { return lastFault_; }

    // Host pointer for an aligned 64-bit atomic access to RAM with R+W rights,
    // or nullptr (fault recorded). Used by the AMO*/CAS instructions.
    uint64_t* atomicPointer64(uint64_t address);

    // Debugger/loader access: honours the mapping but ignores permissions and
    // never touches MMIO devices. Returns false if any byte is not RAM.
    bool peek(uint64_t address, std::span<uint8_t> out) const;
    bool poke(uint64_t address, std::span<const uint8_t> in);

    // Host pointer to `size` contiguous bytes of one RAM region, or nullptr.
    uint8_t* hostPointer(uint64_t address, uint64_t size);
    [[nodiscard]] uint8_t permissionsAt(uint64_t address) const;
    [[nodiscard]] bool isMapped(uint64_t address) const;

    [[nodiscard]] std::vector<MemoryRegion> regions() const;
    [[nodiscard]] uint64_t mappedRamBytes() const { return mappedRamBytes_; }
    // Incremented by every change of mappings or permissions: caches of
    // translations (interpreter TLBs) compare it instead of flushing blindly.
    [[nodiscard]] uint64_t generation() const { return generation_.load(std::memory_order_acquire); }
    [[nodiscard]] uint64_t faultCount() const { return faultCount_.load(std::memory_order_relaxed); }

private:
    struct Page {
        uint8_t* data = nullptr;       // RAM backing (null for MMIO / unmapped)
        MmioDevice* mmio = nullptr;    // device for MMIO pages
        uint64_t mmioBase = 0;         // guest address where the device mapping starts
        uint8_t perms = perm::None;
        bool mapped = false;
    };
    static constexpr unsigned kL2Bits = 10;
    static constexpr std::size_t kL2Size = 1U << kL2Bits;
    static constexpr std::size_t kL1Size = 1U << (32 - kPageBits - kL2Bits);
    using L2Table = std::array<Page, kL2Size>;
    // High addresses: page index bits split 9/9/9/9 (top level uses 8 of them).
    static constexpr unsigned kRadixBits = 9;
    static constexpr std::size_t kRadixSize = 1U << kRadixBits;
    using Leaf = std::array<Page, kRadixSize>;
    struct Level3 {
        std::array<std::unique_ptr<Leaf>, kRadixSize> next;
    };
    struct Level2 {
        std::array<std::unique_ptr<Level3>, kRadixSize> next;
    };

    struct RamBlock {
        std::string name;
        uint64_t base;
        uint64_t size;
        host::HostAllocation memory;
    };

    [[nodiscard]] const Page* lookup(uint64_t address) const {
        if (address >= kLowLimit) return lookupHigh(address);
        const uint64_t pageIndex = address >> kPageBits;
        const L2Table* l2 = l1_[pageIndex >> kL2Bits].get();
        if (!l2) return nullptr;
        const Page& p = (*l2)[pageIndex & (kL2Size - 1)];
        return p.mapped ? &p : nullptr;
    }
    [[nodiscard]] const Page* lookupHigh(uint64_t address) const;
    // Existing page entry (mapped or not), or nullptr if its table was never allocated.
    Page* findEntry(uint64_t pageIndex);
    Page& pageForMapping(uint64_t pageIndex);
    void checkRange(uint64_t base, uint64_t size) const;
    bool fault(uint64_t address, Access access, FaultReason reason, unsigned size);

    template <typename T>
    bool readSlow(uint64_t address, T& out, Access access);
    template <typename T>
    bool writeSlow(uint64_t address, T value);

    std::array<std::unique_ptr<L2Table>, kL1Size> l1_;
    std::array<std::unique_ptr<Level2>, kRadixSize> high_;
    std::vector<RamBlock> ram_;
    std::vector<MemoryRegion> mmioRegions_;
    uint64_t mappedRamBytes_ = 0;
    std::atomic<uint64_t> faultCount_{0};
    std::atomic<uint64_t> generation_{0};
    static thread_local MemoryFault lastFault_;
    std::mutex mmioMutex_;
    host::HostAllocationOptions hostOptions_;
};

// ---------------------------------------------------------------------------
// Inline fast paths (hot: called for every instruction fetch / load / store)
// ---------------------------------------------------------------------------
template <typename T>
bool GuestMemory::read(uint64_t address, T& out, Access access) {
    static_assert(std::is_unsigned_v<T> && sizeof(T) <= 8);
    const uint64_t offset = address & (kPageSize - 1);
    if (offset + sizeof(T) > kPageSize) return readSlow(address, out, access);
    const Page* p = lookup(address);
    if (!p) return fault(address, access, address >= kAddressSpaceSize ? FaultReason::OutOfRange
                                                                       : FaultReason::Unmapped,
                         sizeof(T));
    const uint8_t needed = access == Access::Execute ? perm::Execute : perm::Read;
    if ((p->perms & needed) == 0) return fault(address, access, FaultReason::Protection, sizeof(T));
    if (p->mmio) {
        std::lock_guard lock(mmioMutex_);
        out = static_cast<T>(p->mmio->mmioRead(address - p->mmioBase, sizeof(T)));
        return true;
    }
    std::memcpy(&out, p->data + offset, sizeof(T));
    return true;
}

template <typename T>
bool GuestMemory::write(uint64_t address, T value) {
    static_assert(std::is_unsigned_v<T> && sizeof(T) <= 8);
    const uint64_t offset = address & (kPageSize - 1);
    if (offset + sizeof(T) > kPageSize) return writeSlow(address, value);
    const Page* p = lookup(address);
    if (!p) return fault(address, Access::Write, address >= kAddressSpaceSize ? FaultReason::OutOfRange
                                                                              : FaultReason::Unmapped,
                         sizeof(T));
    if ((p->perms & perm::Write) == 0) return fault(address, Access::Write, FaultReason::Protection, sizeof(T));
    if (p->mmio) {
        std::lock_guard lock(mmioMutex_);
        p->mmio->mmioWrite(address - p->mmioBase, value, sizeof(T));
        return true;
    }
    std::memcpy(p->data + offset, &value, sizeof(T));
    return true;
}

// Unaligned access spanning two pages: validate every byte first so a fault
// never leaves a partially written value behind.
template <typename T>
bool GuestMemory::readSlow(uint64_t address, T& out, Access access) {
    uint64_t value = 0;
    for (unsigned i = 0; i < sizeof(T); ++i) {
        uint8_t byte = 0;
        if (!read<uint8_t>(address + i, byte, access)) {
            lastFault_.size = sizeof(T);
            return false;
        }
        value |= static_cast<uint64_t>(byte) << (8 * i);
    }
    out = static_cast<T>(value);
    return true;
}

template <typename T>
bool GuestMemory::writeSlow(uint64_t address, T value) {
    for (unsigned i = 0; i < sizeof(T); ++i) {
        const uint64_t a = address + i;
        const Page* p = lookup(a);
        if (!p) return fault(a, Access::Write, a >= kAddressSpaceSize ? FaultReason::OutOfRange
                                                                      : FaultReason::Unmapped,
                             sizeof(T));
        if ((p->perms & perm::Write) == 0) return fault(a, Access::Write, FaultReason::Protection, sizeof(T));
    }
    for (unsigned i = 0; i < sizeof(T); ++i) {
        write<uint8_t>(address + i, static_cast<uint8_t>(static_cast<uint64_t>(value) >> (8 * i)));
    }
    return true;
}

}  // namespace ps5v::emu
