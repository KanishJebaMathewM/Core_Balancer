#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace corebalancer {

struct ResponsivenessProbeSummary {
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double maximum_ms = 0.0;
    double deadline_miss_rate = 0.0;
    std::uint64_t samples = 0;
};

class ResponsivenessProbe {
public:
    ResponsivenessProbe(std::size_t capacity, double deadline_ms) noexcept;

    void record(double latency_ms) noexcept;
    ResponsivenessProbeSummary summary() const;
    void clear() noexcept;

private:
    std::size_t capacity_;
    double deadline_ms_;
    std::size_t next_ = 0;
    std::uint64_t measured_ = 0;
    std::uint64_t deadline_misses_ = 0;
    std::vector<double> samples_;
};

} // namespace corebalancer
