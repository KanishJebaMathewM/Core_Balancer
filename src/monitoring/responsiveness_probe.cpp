#include "responsiveness_probe.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace corebalancer {

ResponsivenessProbe::ResponsivenessProbe(std::size_t capacity, double deadline_ms) noexcept
    : capacity_(capacity), deadline_ms_(deadline_ms)
{
    if (capacity_ == 0) { capacity_ = 1; }
    samples_.assign(capacity_, 0.0);
}

void ResponsivenessProbe::record(double latency_ms) noexcept
{
    if (!std::isfinite(latency_ms) || latency_ms < 0.0) { return; }
    samples_[next_] = latency_ms;
    next_ = (next_ + 1) % capacity_;
    ++measured_;
    if (deadline_ms_ > 0.0 && latency_ms > deadline_ms_) { ++deadline_misses_; }
}

ResponsivenessProbeSummary ResponsivenessProbe::summary() const
{
    ResponsivenessProbeSummary result;
    if (measured_ == 0) { return result; }

    const std::size_t count = static_cast<std::size_t>(
        std::min<std::uint64_t>(measured_, static_cast<std::uint64_t>(capacity_)));
    std::vector<double> ordered(samples_.begin(), std::next(samples_.begin(),
                                                           static_cast<std::ptrdiff_t>(count)));
    std::sort(ordered.begin(), ordered.end());

    const auto percentile = [&](double fraction) {
        const std::size_t index =
            std::min(count - 1,
                     static_cast<std::size_t>(fraction * static_cast<double>(count)));
        return ordered[index];
    };
    result.p50_ms = percentile(0.50);
    result.p95_ms = percentile(0.95);
    result.p99_ms = percentile(0.99);
    result.maximum_ms = ordered.back();
    result.samples = measured_;
    result.deadline_miss_rate = static_cast<double>(deadline_misses_) /
                                static_cast<double>(measured_);
    return result;
}

void ResponsivenessProbe::clear() noexcept
{
    next_ = 0;
    measured_ = 0;
    deadline_misses_ = 0;
    std::fill(samples_.begin(), samples_.end(), 0.0);
}

} // namespace corebalancer
