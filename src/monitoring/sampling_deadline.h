#pragma once

#include <chrono>
#include <cstdint>
#include <stdexcept>

namespace corebalancer {

class SamplingDeadline {
public:
    using Clock = std::chrono::steady_clock;

    SamplingDeadline(Clock::time_point start, Clock::duration period) : next_(start), period_(period)
    {
        if (period_ <= Clock::duration::zero()) {
            throw std::invalid_argument("Sampling period must be positive");
        }
        next_ += period_;
    }

    Clock::time_point next() const noexcept { return next_; }

    // Retain the original cadence and skip only slots already in the past.
    std::uint64_t complete(Clock::time_point finished) noexcept
    {
        next_ += period_;
        if (finished <= next_) { return 0; }
        const auto elapsed = finished - next_;
        auto skipped = elapsed / period_;
        if (elapsed % period_ != Clock::duration::zero()) { ++skipped; }
        next_ += period_ * skipped;
        return static_cast<std::uint64_t>(skipped);
    }

private:
    Clock::time_point next_;
    Clock::duration period_;
};

} // namespace corebalancer
