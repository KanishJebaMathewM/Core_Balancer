#pragma once

#include "pressure_types.h"

#include <stdexcept>
#include <vector>

namespace corebalancer {

struct HistorySample {
    PressureTime time;
    double rate_seconds = 0;
    std::array<std::optional<double>, index(Metric::count)> values{};
    std::array<std::optional<ProcessIdentity>, index(ContributorMetric::count)> leaders{};
};

class SampleHistory {
public:
    explicit SampleHistory(std::size_t capacity) : samples_(capacity)
    {
        if (capacity < 2) { throw std::invalid_argument("Sample history requires two or more slots"); }
    }
    std::size_t size() const noexcept { return size_; }
    void clear() noexcept { first_ = size_ = 0; }

    const HistorySample& operator[](std::size_t offset) const noexcept
    {
        return samples_[(first_ + offset) % samples_.size()];
    }

    // The caller supplies increasing, finite times. Keep the left window anchor.
    void push(const HistorySample& sample, double horizon_seconds) noexcept
    {
        while (size_ > 1 && (sample.time - (*this)[1].time).count() >= horizon_seconds) {
            discard_oldest();
        }
        if (size_ == samples_.size()) {
            discard_oldest();
        }
        samples_[(first_ + size_) % samples_.size()] = sample;
        ++size_;
    }

private:
    void discard_oldest() noexcept
    {
        first_ = (first_ + 1) % samples_.size();
        --size_;
    }

    std::vector<HistorySample> samples_;
    std::size_t first_ = 0;
    std::size_t size_ = 0;
};

} // namespace corebalancer
