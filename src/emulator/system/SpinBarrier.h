#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

namespace ps5v::emu {

// Barrier for the multi-core quanta: arriving threads first spin (with the CPU
// "pause" hint) for a short time, then block (std::atomic::wait -> futex /
// WaitOnAddress). Quanta last tens of microseconds, so a kernel round trip per
// synchronisation (std::barrier) would cost more than the guest work itself.
class SpinBarrier {
public:
    explicit SpinBarrier(unsigned participants, std::chrono::microseconds spin = std::chrono::microseconds(50))
        : participants_(participants), spin_(spin) {}

    void arriveAndWait() {
        const uint32_t generation = generation_.load(std::memory_order_acquire);
        if (count_.fetch_add(1, std::memory_order_acq_rel) + 1 == participants_) {
            count_.store(0, std::memory_order_relaxed);  // before releasing: nobody can re-arrive earlier
            generation_.fetch_add(1, std::memory_order_release);
            generation_.notify_all();
            return;
        }
        const auto deadline = std::chrono::steady_clock::now() + spin_;
        for (unsigned i = 0;; ++i) {
            if (generation_.load(std::memory_order_acquire) != generation) return;
            cpuRelax();
            if ((i & 63) == 63 && std::chrono::steady_clock::now() >= deadline) break;
        }
        while (generation_.load(std::memory_order_acquire) == generation) {
            generation_.wait(generation, std::memory_order_acquire);
        }
    }

private:
    static void cpuRelax() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
        _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        asm volatile("yield");
#endif
    }

    const uint32_t participants_;
    const std::chrono::microseconds spin_;
    std::atomic<uint32_t> count_{0};
    std::atomic<uint32_t> generation_{0};
};

}  // namespace ps5v::emu
