#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>

#include "emulator/memory/GuestMemory.h"

namespace ps5v::emu {

// IRQ lines of the experimental machine.
enum class Irq : uint8_t { Timer = 0, VSync = 1, Input = 2 };
inline constexpr unsigned kIrqLineCount = 16;

// 16-line interrupt controller with level semantics: a line stays pending
// until the guest acknowledges it (write 1 to ACK). Delivery to the CPU uses
// vector 16 + line, lowest line first.
//
// MMIO registers (64-bit):
//   +0x00 PENDING  (r)   pending lines
//   +0x08 MASK     (rw)  enabled lines (1 = enabled)
//   +0x10 ACK      (w)   write 1-bits to clear pending lines
//   +0x18 RAISED   (r)   total number of raise() calls (diagnostic counter)
class InterruptController final : public MmioDevice {
public:
    static constexpr uint64_t kRegPending = 0x00;
    static constexpr uint64_t kRegMask = 0x08;
    static constexpr uint64_t kRegAck = 0x10;
    static constexpr uint64_t kRegRaised = 0x18;

    void reset();
    void raise(unsigned line);
    void raise(Irq irq) { raise(static_cast<unsigned>(irq)); }
    void acknowledge(uint32_t lines) { pending_.fetch_and(~lines, std::memory_order_relaxed); }
    void setMask(uint32_t mask) { mask_.store(mask & 0xFFFF, std::memory_order_relaxed); }

    [[nodiscard]] uint32_t pending() const { return pending_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint32_t mask() const { return mask_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool hasDeliverable() const { return (pending() & mask()) != 0; }
    // Lowest pending+enabled line, or -1.
    [[nodiscard]] int nextLine() const;
    [[nodiscard]] uint64_t raisedCount(unsigned line) const { return line < kIrqLineCount ? perLine_[line] : 0; }
    [[nodiscard]] uint64_t totalRaised() const { return totalRaised_; }

    [[nodiscard]] std::string_view name() const override { return "Controleur d'interruptions"; }
    uint64_t mmioRead(uint64_t offset, unsigned size) override;
    void mmioWrite(uint64_t offset, uint64_t value, unsigned size) override;

private:
    // Atomic: with a multi-core guest, another core may write MASK/ACK while
    // core 0 polls for deliverable interrupts.
    std::atomic<uint32_t> pending_{0};
    std::atomic<uint32_t> mask_{0};
    uint64_t totalRaised_ = 0;
    std::array<uint64_t, kIrqLineCount> perLine_{};
};

}  // namespace ps5v::emu
