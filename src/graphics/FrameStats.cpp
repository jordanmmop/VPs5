#include "graphics/FrameStats.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

namespace ps5v::gfx {

void FrameStats::add(double milliseconds) {
    if (!std::isfinite(milliseconds) || milliseconds < 0.0) return;
    samples_.push_back(milliseconds);
    while (samples_.size() > window_) samples_.pop_front();
}

double FrameStats::average() const {
    if (samples_.empty()) return 0.0;
    return std::accumulate(samples_.begin(), samples_.end(), 0.0) / static_cast<double>(samples_.size());
}

double FrameStats::minimum() const {
    return samples_.empty() ? 0.0 : *std::min_element(samples_.begin(), samples_.end());
}

double FrameStats::maximum() const {
    return samples_.empty() ? 0.0 : *std::max_element(samples_.begin(), samples_.end());
}

double FrameStats::percentile(double fraction) const {
    if (samples_.empty()) return 0.0;
    std::vector<double> sorted(samples_.begin(), samples_.end());
    std::sort(sorted.begin(), sorted.end());
    fraction = std::clamp(fraction, 0.0, 1.0);
    const auto idx = static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(sorted.size()))) ;
    return sorted[std::min(sorted.size() - 1, idx == 0 ? 0 : idx - 1)];
}

}  // namespace ps5v::gfx
