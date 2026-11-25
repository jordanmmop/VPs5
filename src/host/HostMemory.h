#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ps5v::host {

struct HostAllocationOptions {
    bool largePages = false;  // 2 Mio pages: fewer TLB misses on large guest memories
    bool lock = false;        // keep the memory resident (no paging to disk)
};

struct LargePageSupport {
    bool available = false;
    std::size_t pageSize = 0;
    std::string reason;
};

// Windows: large pages require the "Lock pages in memory" right (SeLockMemoryPrivilege).
// Linux: transparent huge pages (madvise) when enabled by the kernel.
LargePageSupport queryLargePageSupport();

// Zero-initialised, page-aligned host memory for guest RAM. Never throws on
// option failures: it falls back to normal pages / unlocked memory and says so
// in notes(). Throws std::bad_alloc if no memory at all can be obtained.
class HostAllocation {
public:
    HostAllocation() = default;
    static HostAllocation allocate(std::size_t size, const HostAllocationOptions& options);
    ~HostAllocation();
    HostAllocation(HostAllocation&& other) noexcept;
    HostAllocation& operator=(HostAllocation&& other) noexcept;
    HostAllocation(const HostAllocation&) = delete;
    HostAllocation& operator=(const HostAllocation&) = delete;

    [[nodiscard]] uint8_t* data() const { return data_; }
    [[nodiscard]] std::size_t size() const { return size_; }
    [[nodiscard]] bool usesLargePages() const { return largePages_; }
    [[nodiscard]] bool isLocked() const { return locked_; }
    [[nodiscard]] const std::string& notes() const { return notes_; }
    // Zero-fills the whole allocation. Normal pages are returned to the OS and
    // come back zeroed on first touch, so an unused guest RAM costs no physical
    // memory; large / locked pages are cleared in place.
    void zero();

private:
    void release();
    uint8_t* data_ = nullptr;
    std::size_t size_ = 0;        // requested size
    std::size_t mappedSize_ = 0;  // rounded size actually mapped
    bool largePages_ = false;
    bool locked_ = false;
    std::string notes_;
};

}  // namespace ps5v::host
