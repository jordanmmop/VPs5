#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "emulator/interrupts/InterruptController.h"
#include "emulator/memory/GuestMemory.h"
#include "emulator/scheduler/Scheduler.h"
#include "emulator/system/Abi.h"

namespace ps5v::emu {

// Debug console: bytes written by the guest (MMIO or PUTCHAR/PUTS syscalls).
// Complete lines are forwarded to the logger under the "Guest" category.
class DebugConsole final : public MmioDevice {
public:
    static constexpr std::size_t kMaxCapture = 1 << 20;  // keep at most 1 MiB of output

    void reset();
    void putChar(uint8_t c);
    void putString(std::string_view s);
    [[nodiscard]] std::string output() const;
    [[nodiscard]] uint64_t bytesWritten() const;

    [[nodiscard]] std::string_view name() const override { return "Console de debogage"; }
    uint64_t mmioRead(uint64_t offset, unsigned size) override;
    void mmioWrite(uint64_t offset, uint64_t value, unsigned size) override;

private:
    void putCharLocked(uint8_t c);
    mutable std::mutex mutex_;  // output() is read from the UI thread
    std::string captured_;
    std::string pendingLine_;
    uint64_t written_ = 0;
};

// Programmable timer driven by the scheduler; raises IRQ_TIMER on expiry.
class TimerDevice final : public MmioDevice {
public:
    TimerDevice(Scheduler& scheduler, InterruptController& irq) : scheduler_(scheduler), irq_(irq) {}
    void reset();

    [[nodiscard]] uint64_t control() const { return ctrl_; }
    [[nodiscard]] uint64_t period() const { return period_; }
    [[nodiscard]] uint64_t expirations() const { return count_; }

    [[nodiscard]] std::string_view name() const override { return "Minuteur"; }
    uint64_t mmioRead(uint64_t offset, unsigned size) override;
    void mmioWrite(uint64_t offset, uint64_t value, unsigned size) override;

private:
    void reprogram();
    void onExpire();
    Scheduler& scheduler_;
    InterruptController& irq_;
    uint64_t ctrl_ = 0;
    uint64_t period_ = 0;
    uint64_t count_ = 0;
    Scheduler::EventId event_ = 0;
};

// A frame copied out of guest memory at VSync, ready for the host renderer.
struct VideoFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels;  // BGRA8 rows (0xAARRGGBB words), width*4 bytes per row
    uint64_t sequence = 0;        // increases with every presented frame
};

// Display controller: generates VSync at the configured rate, copies the
// guest framebuffer to a front buffer when display is enabled, and can raise
// IRQ_VSYNC.
class VideoDevice final : public MmioDevice {
public:
    VideoDevice(Scheduler& scheduler, InterruptController& irq, GuestMemory& memory)
        : scheduler_(scheduler), irq_(irq), memory_(memory) {}
    // Starts the VSync event stream. cyclesPerFrame must be > 0.
    void reset(uint64_t cyclesPerFrame);

    // Copies the latest presented frame if newer than `lastSequence`. Thread-safe.
    bool latestFrame(uint64_t lastSequence, VideoFrame& out) const;
    [[nodiscard]] uint64_t vsyncCount() const { return vsyncs_; }
    [[nodiscard]] uint64_t presentedCount() const { return presented_; }
    [[nodiscard]] uint64_t control() const { return ctrl_; }

    [[nodiscard]] std::string_view name() const override { return "Controleur video"; }
    uint64_t mmioRead(uint64_t offset, unsigned size) override;
    void mmioWrite(uint64_t offset, uint64_t value, unsigned size) override;

private:
    void scheduleNext();
    void onVsync();
    Scheduler& scheduler_;
    InterruptController& irq_;
    GuestMemory& memory_;
    uint64_t cyclesPerFrame_ = 1;
    uint64_t ctrl_ = 0;
    uint64_t vsyncs_ = 0;
    uint64_t presented_ = 0;
    mutable std::mutex frameMutex_;
    VideoFrame front_;
};

// Gamepad registers as seen by the guest (layout: Abi.h).
struct PadRegisters {
    uint32_t buttons = 0;  // bit n = abi::ButtonBit n
    int16_t leftX = 0, leftY = 0, rightX = 0, rightY = 0;
    uint16_t l2 = 0, r2 = 0;  // 0..32767
    bool connected = false;
};

class InputDevice final : public MmioDevice {
public:
    explicit InputDevice(InterruptController& irq) : irq_(irq) {}
    void reset();
    // Called from the host (UI) thread; only records the new state.
    void setState(const PadRegisters& state);
    [[nodiscard]] PadRegisters state() const;
    // Called on the emulation thread: raises IRQ_INPUT if buttons changed
    // since the last poll (the interrupt controller is not thread-safe).
    void pollHostChanges();

    [[nodiscard]] std::string_view name() const override { return "Manette"; }
    uint64_t mmioRead(uint64_t offset, unsigned size) override;
    void mmioWrite(uint64_t offset, uint64_t value, unsigned size) override;

private:
    InterruptController& irq_;
    mutable std::mutex mutex_;
    PadRegisters state_;
    bool buttonsChanged_ = false;
};

class SysInfoDevice final : public MmioDevice {
public:
    using CycleSource = std::function<uint64_t()>;
    SysInfoDevice(uint64_t ramSize, uint64_t cpuHz, uint32_t refreshHz, unsigned cores, CycleSource cycles)
        : ramSize_(ramSize), cpuHz_(cpuHz), refreshHz_(refreshHz), cores_(cores), cycles_(std::move(cycles)) {}

    [[nodiscard]] std::string_view name() const override { return "Informations systeme"; }
    uint64_t mmioRead(uint64_t offset, unsigned size) override;
    void mmioWrite(uint64_t, uint64_t, unsigned) override {}

private:
    uint64_t ramSize_;
    uint64_t cpuHz_;
    uint32_t refreshHz_;
    unsigned cores_;
    CycleSource cycles_;
};

// SMP controller: lets core 0 start secondary cores and wake them from WFI.
// Requests are queued and applied by the machine between quanta, when no core runs.
class SmpDevice final : public MmioDevice {
public:
    struct StartRequest {
        unsigned core;
        uint64_t pc;
        uint64_t sp;
    };
    explicit SmpDevice(unsigned coreCount) : coreCount_(coreCount) {}
    void reset();
    std::vector<StartRequest> takeStartRequests();
    uint32_t takeWakeMask();
    void markStarted(unsigned core) {
        std::lock_guard lock(mutex_);
        startedMask_ |= 1U << core;
    }
    [[nodiscard]] uint32_t startedMask() const {
        std::lock_guard lock(mutex_);
        return startedMask_;
    }

    [[nodiscard]] std::string_view name() const override { return "Controleur SMP"; }
    uint64_t mmioRead(uint64_t offset, unsigned size) override;
    void mmioWrite(uint64_t offset, uint64_t value, unsigned size) override;

private:
    mutable std::mutex mutex_;
    unsigned coreCount_;
    uint64_t stagedPc_ = 0;
    uint64_t stagedSp_ = 0;
    std::vector<StartRequest> requests_;
    uint32_t wakeMask_ = 0;
    uint32_t startedMask_ = 1;  // core 0 always runs
};

}  // namespace ps5v::emu
