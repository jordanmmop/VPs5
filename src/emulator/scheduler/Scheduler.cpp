#include "emulator/scheduler/Scheduler.h"

#include <algorithm>

namespace ps5v::emu {

Scheduler::EventId Scheduler::scheduleAt(uint64_t cycle, std::string name, Callback callback) {
    const EventId id = nextId_++;
    queue_.emplace(Key{cycle, id}, Event{std::move(name), std::move(callback)});
    dueById_.emplace(id, cycle);
    return id;
}

bool Scheduler::cancel(EventId id) {
    const auto it = dueById_.find(id);
    if (it == dueById_.end()) return false;
    queue_.erase(Key{it->second, id});
    dueById_.erase(it);
    return true;
}

void Scheduler::advanceTo(uint64_t cycle) {
    cycle = std::max(cycle, now_);
    while (!queue_.empty()) {
        auto it = queue_.begin();
        const auto [due, id] = it->first;
        if (due > cycle) break;
        Event event = std::move(it->second);
        queue_.erase(it);
        dueById_.erase(id);
        now_ = std::max(now_, due);
        ++fired_;
        // Callbacks observe the real current time (the overshoot is reported as `late`).
        if (event.callback) event.callback(cycle, cycle - due);
    }
    now_ = cycle;
}

std::optional<uint64_t> Scheduler::nextEventCycle() const {
    if (queue_.empty()) return std::nullopt;
    return queue_.begin()->first.first;
}

std::vector<Scheduler::EventInfo> Scheduler::pendingEvents() const {
    std::vector<EventInfo> out;
    out.reserve(queue_.size());
    for (const auto& [key, ev] : queue_) out.push_back({key.second, key.first, ev.name});
    return out;
}

void Scheduler::reset() {
    queue_.clear();
    dueById_.clear();
    now_ = 0;
    fired_ = 0;
}

}  // namespace ps5v::emu
