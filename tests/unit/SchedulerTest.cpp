#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "emulator/scheduler/Scheduler.h"

using ps5v::emu::Scheduler;

TEST(SchedulerTest, FiresEventsInTimeThenInsertionOrder) {
    Scheduler s;
    std::vector<std::string> order;
    s.scheduleAt(30, "c", [&](uint64_t, uint64_t) { order.push_back("c"); });
    s.scheduleAt(10, "a", [&](uint64_t, uint64_t) { order.push_back("a"); });
    s.scheduleAt(10, "b", [&](uint64_t, uint64_t) { order.push_back("b"); });
    EXPECT_EQ(s.nextEventCycle(), 10U);
    s.advanceTo(9);
    EXPECT_TRUE(order.empty());
    s.advanceTo(30);
    EXPECT_EQ(order, (std::vector<std::string>{"a", "b", "c"}));
    EXPECT_EQ(s.now(), 30U);
    EXPECT_EQ(s.firedCount(), 3U);
    EXPECT_FALSE(s.nextEventCycle().has_value());
}

TEST(SchedulerTest, ReportsLatenessAndNeverGoesBackwards) {
    Scheduler s;
    uint64_t late = 0;
    uint64_t seenNow = 0;
    s.scheduleAt(100, "e", [&](uint64_t now, uint64_t l) {
        seenNow = now;
        late = l;
    });
    s.advanceTo(103);
    EXPECT_EQ(late, 3U);
    EXPECT_EQ(seenNow, 103U);
    s.advanceTo(50);
    EXPECT_EQ(s.now(), 103U);
}

TEST(SchedulerTest, CancelRemovesPendingEvent) {
    Scheduler s;
    bool fired = false;
    const auto id = s.scheduleIn(5, "x", [&](uint64_t, uint64_t) { fired = true; });
    EXPECT_EQ(s.pendingCount(), 1U);
    EXPECT_TRUE(s.cancel(id));
    EXPECT_FALSE(s.cancel(id));
    s.advanceTo(10);
    EXPECT_FALSE(fired);
    EXPECT_EQ(s.pendingCount(), 0U);
}

TEST(SchedulerTest, PeriodicRescheduleFromCallbackDoesNotDrift) {
    Scheduler s;
    std::vector<uint64_t> due;
    std::function<void(uint64_t, uint64_t)> tick = [&](uint64_t now, uint64_t late) {
        due.push_back(now - late);
        s.scheduleIn(100, "tick", tick);
    };
    s.scheduleAt(100, "tick", tick);
    s.advanceTo(105);  // overshoot by 5 cycles
    s.advanceTo(450);  // two more periods fire inside one call
    EXPECT_EQ(due, (std::vector<uint64_t>{100, 200, 300, 400}));
    EXPECT_EQ(s.nextEventCycle(), 500U);
}

TEST(SchedulerTest, ResetDropsEverything) {
    Scheduler s;
    s.scheduleAt(10, "x", nullptr);
    s.advanceTo(5);
    s.reset();
    EXPECT_EQ(s.now(), 0U);
    EXPECT_EQ(s.pendingCount(), 0U);
    const auto list = s.pendingEvents();
    EXPECT_TRUE(list.empty());
}
