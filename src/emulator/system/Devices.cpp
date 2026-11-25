#include "emulator/system/Devices.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "core/Logger.h"

namespace ps5v::emu {

using namespace abi;

// --- DebugConsole ----------------------------------------------------------------
void DebugConsole::reset() {
    std::lock_guard lock(mutex_);
    captured_.clear();
    pendingLine_.clear();
    written_ = 0;
}

void DebugConsole::putCharLocked(uint8_t c) {
    ++written_;
    if (captured_.size() < kMaxCapture) captured_.push_back(static_cast<char>(c));
    if (c == '\n') {
        logInfo("Guest", "{}", pendingLine_);
        pendingLine_.clear();
    } else if (c != '\r' && pendingLine_.size() < 1024) {
        pendingLine_.push_back(static_cast<char>(c));
    }
}

void DebugConsole::putChar(uint8_t c) {
    std::lock_guard lock(mutex_);
    putCharLocked(c);
}

void DebugConsole::putString(std::string_view s) {
    std::lock_guard lock(mutex_);
    for (char c : s) putCharLocked(static_cast<uint8_t>(c));
}

std::string DebugConsole::output() const {
    std::lock_guard lock(mutex_);
    return captured_;
}

uint64_t DebugConsole::bytesWritten() const {
    std::lock_guard lock(mutex_);
    return written_;
}

uint64_t DebugConsole::mmioRead(uint64_t offset, unsigned /*size*/) {
    return offset == kConsoleWritten ? bytesWritten() : 0;
}

void DebugConsole::mmioWrite(uint64_t offset, uint64_t value, unsigned /*size*/) {
    if (offset == kConsoleData) putChar(static_cast<uint8_t>(value));
}

// --- TimerDevice ------------------------------------------------------------------
void TimerDevice::reset() {
    if (event_) scheduler_.cancel(event_);
    event_ = 0;
    ctrl_ = period_ = count_ = 0;
}

void TimerDevice::reprogram() {
    if (event_) scheduler_.cancel(event_);
    event_ = 0;
    if ((ctrl_ & kTimerCtrlEnable) && period_ >= kTimerMinPeriod) {
        event_ = scheduler_.scheduleIn(period_, "Minuteur", [this](uint64_t, uint64_t) { onExpire(); });
    }
}

void TimerDevice::onExpire() {
    event_ = 0;
    ++count_;
    if (ctrl_ & kTimerCtrlIrq) irq_.raise(Irq::Timer);
    if (ctrl_ & kTimerCtrlPeriodic) {
        event_ = scheduler_.scheduleIn(period_, "Minuteur", [this](uint64_t, uint64_t) { onExpire(); });
    } else {
        ctrl_ &= ~kTimerCtrlEnable;  // one-shot
    }
}

uint64_t TimerDevice::mmioRead(uint64_t offset, unsigned /*size*/) {
    switch (offset) {
        case kTimerCtrl: return ctrl_;
        case kTimerPeriod: return period_;
        case kTimerCount: return count_;
        default: return 0;
    }
}

void TimerDevice::mmioWrite(uint64_t offset, uint64_t value, unsigned /*size*/) {
    switch (offset) {
        case kTimerCtrl:
            ctrl_ = value & (kTimerCtrlEnable | kTimerCtrlIrq | kTimerCtrlPeriodic);
            reprogram();
            break;
        case kTimerPeriod:
            period_ = value;
            if (period_ < kTimerMinPeriod && (ctrl_ & kTimerCtrlEnable)) {
                logWarning("Timer", "periode {} < {} cycles : minuteur suspendu", value, kTimerMinPeriod);
            }
            reprogram();
            break;
        default: break;
    }
}

// --- VideoDevice ------------------------------------------------------------------
void VideoDevice::reset(uint64_t cyclesPerFrame) {
    cyclesPerFrame_ = std::max<uint64_t>(1, cyclesPerFrame);
    ctrl_ = vsyncs_ = presented_ = 0;
    {
        std::lock_guard lock(frameMutex_);
        front_ = VideoFrame{};
    }
    scheduleNext();
}

void VideoDevice::scheduleNext() {
    scheduler_.scheduleIn(cyclesPerFrame_, "VSync", [this](uint64_t, uint64_t) { onVsync(); });
}

void VideoDevice::onVsync() {
    ++vsyncs_;
    if (ctrl_ & kVideoCtrlDisplay) {
        const uint8_t* src = memory_.hostPointer(kFramebufferBase, kFramebufferBytes);
        if (src) {
            std::lock_guard lock(frameMutex_);
            front_.width = kFramebufferWidth;
            front_.height = kFramebufferHeight;
            front_.pixels.assign(src, src + kFramebufferBytes);
            front_.sequence = ++presented_;
        }
    }
    if (ctrl_ & kVideoCtrlVsyncIrq) irq_.raise(Irq::VSync);
    scheduleNext();
}

bool VideoDevice::latestFrame(uint64_t lastSequence, VideoFrame& out) const {
    std::lock_guard lock(frameMutex_);
    if (front_.sequence == 0 || front_.sequence <= lastSequence) return false;
    out = front_;
    return true;
}

uint64_t VideoDevice::mmioRead(uint64_t offset, unsigned /*size*/) {
    switch (offset) {
        case kVideoCtrl: return ctrl_;
        case kVideoFrameCount: return vsyncs_;
        case kVideoWidth: return kFramebufferWidth;
        case kVideoHeight: return kFramebufferHeight;
        case kVideoFbAddr: return kFramebufferBase;
        case kVideoPresented: return presented_;
        default: return 0;
    }
}

void VideoDevice::mmioWrite(uint64_t offset, uint64_t value, unsigned /*size*/) {
    if (offset == kVideoCtrl) ctrl_ = value & (kVideoCtrlDisplay | kVideoCtrlVsyncIrq);
}

// --- InputDevice --------------------------------------------------------------------
void InputDevice::reset() {
    std::lock_guard lock(mutex_);
    buttonsChanged_ = false;
}

void InputDevice::setState(const PadRegisters& state) {
    std::lock_guard lock(mutex_);
    if (state.buttons != state_.buttons) buttonsChanged_ = true;
    state_ = state;
}

PadRegisters InputDevice::state() const {
    std::lock_guard lock(mutex_);
    return state_;
}

void InputDevice::pollHostChanges() {
    bool changed = false;
    {
        std::lock_guard lock(mutex_);
        changed = buttonsChanged_;
        buttonsChanged_ = false;
    }
    if (changed) irq_.raise(Irq::Input);
}

uint64_t InputDevice::mmioRead(uint64_t offset, unsigned /*size*/) {
    const PadRegisters s = state();
    auto sx = [](int16_t v) { return static_cast<uint64_t>(static_cast<int64_t>(v)); };
    switch (offset) {
        case kInputButtons: return s.buttons;
        case kInputLeftX: return sx(s.leftX);
        case kInputLeftY: return sx(s.leftY);
        case kInputRightX: return sx(s.rightX);
        case kInputRightY: return sx(s.rightY);
        case kInputL2: return s.l2;
        case kInputR2: return s.r2;
        case kInputConnected: return s.connected ? 1 : 0;
        default: return 0;
    }
}

void InputDevice::mmioWrite(uint64_t, uint64_t, unsigned) {}

// --- SysInfoDevice ------------------------------------------------------------------
uint64_t SysInfoDevice::mmioRead(uint64_t offset, unsigned /*size*/) {
    switch (offset) {
        case kSysRamSize: return ramSize_;
        case kSysCpuHz: return cpuHz_;
        case kSysCycles: return cycles_ ? cycles_() : 0;
        case kSysRefreshHz: return refreshHz_;
        case kSysVersion: return kMachineVersion;
        case kSysCoreCount: return cores_;
        default: return 0;
    }
}

// --- SmpDevice ------------------------------------------------------------------------
void SmpDevice::reset() {
    std::lock_guard lock(mutex_);
    stagedPc_ = stagedSp_ = 0;
    requests_.clear();
    wakeMask_ = 0;
    startedMask_ = 1;
}

std::vector<SmpDevice::StartRequest> SmpDevice::takeStartRequests() {
    std::lock_guard lock(mutex_);
    return std::exchange(requests_, {});
}

uint32_t SmpDevice::takeWakeMask() {
    std::lock_guard lock(mutex_);
    return std::exchange(wakeMask_, 0U);
}

uint64_t SmpDevice::mmioRead(uint64_t offset, unsigned /*size*/) {
    std::lock_guard lock(mutex_);
    switch (offset) {
        case kSmpCoreCount: return coreCount_;
        case kSmpStartPc: return stagedPc_;
        case kSmpStartSp: return stagedSp_;
        case kSmpStart: return startedMask_;
        default: return 0;
    }
}

void SmpDevice::mmioWrite(uint64_t offset, uint64_t value, unsigned /*size*/) {
    std::lock_guard lock(mutex_);
    switch (offset) {
        case kSmpStartPc: stagedPc_ = value; break;
        case kSmpStartSp: stagedSp_ = value; break;
        case kSmpStart:
            if (value == 0 || value >= coreCount_) {
                logWarning("SMP", "demarrage du coeur {} refuse (coeurs disponibles : 1..{})", value, coreCount_ - 1);
            } else if (startedMask_ & (1U << value)) {
                logWarning("SMP", "le coeur {} est deja demarre", value);
            } else {
                requests_.push_back({static_cast<unsigned>(value), stagedPc_, stagedSp_});
            }
            break;
        case kSmpWake: wakeMask_ |= static_cast<uint32_t>(value) & ((1U << coreCount_) - 1); break;
        default: break;
    }
}

}  // namespace ps5v::emu
