#pragma once

#include <cstddef>
#include <deque>

namespace ps5v::gfx {

// Rolling statistics over the last N measured frame durations (milliseconds).
// Only fed with real measurements (CPU timers / GPU timestamp queries).
class FrameStats {
public:
    explicit FrameStats(std::size_t window = 120) : window_(window ? window : 1) {}

    void add(double milliseconds);
    void clear() { samples_.clear(); }

    [[nodiscard]] std::size_t count() const { return samples_.size(); }
    [[nodiscard]] double last() const { return samples_.empty() ? 0.0 : samples_.back(); }
    [[nodiscard]] double average() const;
    [[nodiscard]] double minimum() const;
    [[nodiscard]] double maximum() const;
    // Value below which `fraction` of the samples fall (e.g. 0.99).
    [[nodiscard]] double percentile(double fraction) const;

private:
    std::size_t window_;
    std::deque<double> samples_;
};

}  // namespace ps5v::gfx
