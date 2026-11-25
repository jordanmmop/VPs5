#include "host/HostMemory.h"

#include <cerrno>
#include <cstring>
#include <format>
#include <fstream>
#include <new>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace ps5v::host {
namespace {

std::size_t roundUp(std::size_t v, std::size_t a) { return a ? (v + a - 1) / a * a : v; }

#if defined(_WIN32)
// Large pages need SeLockMemoryPrivilege to be granted to the user AND enabled
// in the process token. Enabling succeeds only if an administrator granted it
// ("Lock pages in memory" in secpol.msc).
bool enableLockMemoryPrivilege() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, L"SeLockMemoryPrivilege", &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(token);
    return ok;
}
#endif

}  // namespace

LargePageSupport queryLargePageSupport() {
    LargePageSupport s;
#if defined(_WIN32)
    s.pageSize = GetLargePageMinimum();
    if (s.pageSize == 0) {
        s.reason = "non pris en charge par le processeur ou le systeme";
    } else if (!enableLockMemoryPrivilege()) {
        s.reason = "droit « Verrouiller les pages en memoire » non accorde a l'utilisateur (secpol.msc)";
    } else {
        s.available = true;
        s.reason = "disponible";
    }
#else
    s.pageSize = 2 * 1024 * 1024;
    std::ifstream in("/sys/kernel/mm/transparent_hugepage/enabled");
    std::string mode;
    std::getline(in, mode);
    if (mode.find("[never]") != std::string::npos || mode.empty()) {
        s.reason = "pages larges transparentes desactivees par le noyau";
    } else {
        s.available = true;
        s.reason = std::format("pages larges transparentes ({})", mode);
    }
#endif
    return s;
}

HostAllocation HostAllocation::allocate(std::size_t size, const HostAllocationOptions& options) {
    HostAllocation a;
    a.size_ = size;
    if (size == 0) return a;
#if defined(_WIN32)
    if (options.largePages) {
        const LargePageSupport lp = queryLargePageSupport();
        if (lp.available) {
            const std::size_t rounded = roundUp(size, lp.pageSize);
            void* p = VirtualAlloc(nullptr, rounded, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
            if (p) {
                a.data_ = static_cast<uint8_t*>(p);
                a.mappedSize_ = rounded;
                a.largePages_ = true;
                a.locked_ = true;  // large pages are never paged out on Windows
                a.notes_ = std::format("pages larges de {} Kio (non paginables)", lp.pageSize / 1024);
                return a;
            }
            a.notes_ = std::format("pages larges refusees (erreur {}, memoire physique fragmentee ?) ; ", GetLastError());
        } else {
            a.notes_ = "pages larges indisponibles : " + lp.reason + " ; ";
        }
    }
    a.mappedSize_ = roundUp(size, 4096);
    void* p = VirtualAlloc(nullptr, a.mappedSize_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) throw std::bad_alloc();
    a.data_ = static_cast<uint8_t*>(p);
    a.notes_ += "pages de 4 Kio";
    if (options.lock) {
        SIZE_T minWs = 0, maxWs = 0;
        HANDLE proc = GetCurrentProcess();
        if (GetProcessWorkingSetSize(proc, &minWs, &maxWs)) {
            SetProcessWorkingSetSize(proc, minWs + a.mappedSize_, maxWs + a.mappedSize_);
        }
        a.locked_ = VirtualLock(p, a.mappedSize_) != 0;
        a.notes_ += a.locked_ ? ", verrouillees en memoire" : std::format(", verrouillage refuse (erreur {})", GetLastError());
    }
#else
    a.mappedSize_ = roundUp(size, static_cast<std::size_t>(sysconf(_SC_PAGESIZE)));
    void* p = mmap(nullptr, a.mappedSize_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) throw std::bad_alloc();
    a.data_ = static_cast<uint8_t*>(p);
    if (options.largePages) {
        const LargePageSupport lp = queryLargePageSupport();
        a.largePages_ = lp.available && madvise(p, a.mappedSize_, MADV_HUGEPAGE) == 0;
        a.notes_ = a.largePages_ ? "pages larges transparentes demandees (le noyau decide)" : "pages de 4 Kio (" + lp.reason + ")";
    } else {
        a.notes_ = "pages de 4 Kio";
    }
    if (options.lock) {
        a.locked_ = mlock(p, a.mappedSize_) == 0;
        a.notes_ += a.locked_ ? ", verrouillees en memoire" : std::format(", verrouillage refuse ({})", std::strerror(errno));
    }
#endif
    return a;
}

void HostAllocation::zero() {
    if (!data_) return;
#if defined(_WIN32)
    // Large pages and locked pages stay resident by design: clear them in place.
    if (!largePages_ && !locked_) {
        // MEM_RESET would keep stale data; decommit + recommit guarantees zero pages.
        if (VirtualFree(data_, mappedSize_, MEM_DECOMMIT) &&
            VirtualAlloc(data_, mappedSize_, MEM_COMMIT, PAGE_READWRITE) == data_) {
            return;
        }
    }
#else
    // Transparent huge pages can be dropped too; only mlock()ed memory must be cleared in place.
    if (!locked_ && madvise(data_, mappedSize_, MADV_DONTNEED) == 0) return;  // zero-filled on next touch
#endif
    std::memset(data_, 0, size_);
}

void HostAllocation::release() {
    if (!data_) return;
#if defined(_WIN32)
    if (locked_ && !largePages_) VirtualUnlock(data_, mappedSize_);
    VirtualFree(data_, 0, MEM_RELEASE);
#else
    if (locked_) munlock(data_, mappedSize_);
    munmap(data_, mappedSize_);
#endif
    data_ = nullptr;
}

HostAllocation::~HostAllocation() { release(); }

HostAllocation::HostAllocation(HostAllocation&& o) noexcept
    : data_(std::exchange(o.data_, nullptr)),
      size_(o.size_),
      mappedSize_(o.mappedSize_),
      largePages_(o.largePages_),
      locked_(o.locked_),
      notes_(std::move(o.notes_)) {}

HostAllocation& HostAllocation::operator=(HostAllocation&& o) noexcept {
    if (this != &o) {
        release();
        data_ = std::exchange(o.data_, nullptr);
        size_ = o.size_;
        mappedSize_ = o.mappedSize_;
        largePages_ = o.largePages_;
        locked_ = o.locked_;
        notes_ = std::move(o.notes_);
    }
    return *this;
}

}  // namespace ps5v::host
