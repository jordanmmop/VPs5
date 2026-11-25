#include "emulator/interrupts/InterruptController.h"

#include <bit>

namespace ps5v::emu {

void InterruptController::reset() {
    pending_ = 0;
    mask_ = 0;
    totalRaised_ = 0;
    perLine_.fill(0);
}

void InterruptController::raise(unsigned line) {
    if (line >= kIrqLineCount) return;
    pending_ |= 1U << line;
    ++perLine_[line];
    ++totalRaised_;
}

int InterruptController::nextLine() const {
    const uint32_t deliverable = pending_ & mask_;
    return deliverable ? std::countr_zero(deliverable) : -1;
}

uint64_t InterruptController::mmioRead(uint64_t offset, unsigned /*size*/) {
    switch (offset) {
        case kRegPending: return pending_;
        case kRegMask: return mask_;
        case kRegRaised: return totalRaised_;
        default: return 0;
    }
}

void InterruptController::mmioWrite(uint64_t offset, uint64_t value, unsigned /*size*/) {
    switch (offset) {
        case kRegMask: setMask(static_cast<uint32_t>(value)); break;
        case kRegAck: acknowledge(static_cast<uint32_t>(value)); break;
        default: break;  // read-only or unknown register: ignored
    }
}

}  // namespace ps5v::emu
