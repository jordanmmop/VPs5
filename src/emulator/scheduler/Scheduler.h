#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps5v::emu {

// Discrete-event scheduler driven by the guest cycle counter.
//
// Devices (timer, VSync, ...) schedule callbacks at an absolute guest cycle.
// The machine runs the CPU up to the next event, then calls advanceTo(), which
// fires every due event in (time, insertion order). Events scheduled from a
// callback for a time <= the target also fire during the same advanceTo().
// While a callback runs, now() equals the event's due cycle, so scheduleIn()
// from a callback is relative to the due time: periodic events do not drift.
class Scheduler {
public:
    using EventId = uint64_t;
    // `now` is the scheduler time when the callback runs; `late` is how many
    // cycles after its due time the event fired (an instruction may overshoot).
    using Callback = std::function<void(uint64_t now, uint64_t late)>;

    struct EventInfo {
        EventId id;
        uint64_t dueCycle;
        std::string name;
    };

    EventId scheduleAt(uint64_t cycle, std::string name, Callback callback);
    EventId scheduleIn(uint64_t delta, std::string name, Callback callback) {
        return scheduleAt(now_ + delta, std::move(name), std::move(callback));
    }
    bool cancel(EventId id);

    // Fires due events and moves the clock to `cycle` (never backwards).
    void advanceTo(uint64_t cycle);

    [[nodiscard]] uint64_t now() const { return now_; }
    [[nodiscard]] std::optional<uint64_t> nextEventCycle() const;
    [[nodiscard]] std::size_t pendingCount() const { return queue_.size(); }
    [[nodiscard]] std::vector<EventInfo> pendingEvents() const;
    [[nodiscard]] uint64_t firedCount() const { return fired_; }

    void reset();  // drops all events, clock back to 0

private:
    struct Event {
        std::string name;
        Callback callback;
    };
    using Key = std::pair<uint64_t, EventId>;  // (due cycle, id) -> stable ordering

    uint64_t now_ = 0;
    EventId nextId_ = 1;
    uint64_t fired_ = 0;
    std::map<Key, Event> queue_;
    std::unordered_map<EventId, uint64_t> dueById_;
};

}  // namespace ps5v::emu
