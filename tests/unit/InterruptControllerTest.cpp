#include <gtest/gtest.h>

#include "emulator/interrupts/InterruptController.h"

using namespace ps5v::emu;

TEST(InterruptControllerTest, MaskGatesDelivery) {
    InterruptController ic;
    ic.raise(Irq::VSync);
    EXPECT_EQ(ic.pending(), 0b10U);
    EXPECT_FALSE(ic.hasDeliverable());
    EXPECT_EQ(ic.nextLine(), -1);
    ic.setMask(0b10);
    EXPECT_TRUE(ic.hasDeliverable());
    EXPECT_EQ(ic.nextLine(), 1);
}

TEST(InterruptControllerTest, LowestLineHasPriorityAndAckClears) {
    InterruptController ic;
    ic.setMask(0xFFFF);
    ic.raise(5);
    ic.raise(2);
    EXPECT_EQ(ic.nextLine(), 2);
    ic.acknowledge(1U << 2);
    EXPECT_EQ(ic.nextLine(), 5);
    ic.acknowledge(1U << 5);
    EXPECT_FALSE(ic.hasDeliverable());
    EXPECT_EQ(ic.raisedCount(5), 1U);
    EXPECT_EQ(ic.totalRaised(), 2U);
    ic.raise(99);  // invalid line: ignored
    EXPECT_EQ(ic.totalRaised(), 2U);
}

TEST(InterruptControllerTest, MmioRegisters) {
    InterruptController ic;
    ic.mmioWrite(InterruptController::kRegMask, 0x3, 8);
    EXPECT_EQ(ic.mmioRead(InterruptController::kRegMask, 8), 0x3U);
    ic.raise(Irq::Timer);
    EXPECT_EQ(ic.mmioRead(InterruptController::kRegPending, 8), 0x1U);
    ic.mmioWrite(InterruptController::kRegAck, 0x1, 8);
    EXPECT_EQ(ic.mmioRead(InterruptController::kRegPending, 8), 0x0U);
    ic.mmioWrite(InterruptController::kRegPending, 0xFF, 8);  // read-only
    EXPECT_EQ(ic.pending(), 0U);
    EXPECT_EQ(ic.mmioRead(InterruptController::kRegRaised, 8), 1U);
}
