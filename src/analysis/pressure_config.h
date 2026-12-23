#pragma once

#include "pressure_types.h"

namespace corebalancer {

struct Thresholds {
    double elevated;
    double high;
    double elevated_exit;
    double high_exit;
    double elevated_seconds;
    double high_seconds;
};

struct MemoryThresholdBounds {
    double minimum_mib;
    double maximum_mib;
};

struct PressureConfig {
    static constexpr std::size_t max_history_capacity = 4096;
    std::size_t history_capacity = 128;
    std::array<double, index(Window::count)> window_seconds{10, 30, 60};
    double max_gap_seconds = 8;
    double minimum_valid_seconds = 8;
    double minimum_coverage = 0.8;
    double recovery_start_seconds = 4;
    double high_exit_seconds = 10;
    double recovery_seconds = 12;
    double high_confidence_seconds = 20;
    double rate_alignment_tolerance_seconds = 0.001;
    double disk_quiet_bytes_per_second = 1'048'576;
    double memory_floor_multiplier = 2;

    Thresholds cpu{75, 90, 65, 85, 20, 30};
    Thresholds memory{15, 7, 20, 10, 20, 30};
    MemoryThresholdBounds memory_elevated{256, 2048};
    MemoryThresholdBounds memory_high{128, 1024};
    MemoryThresholdBounds memory_elevated_exit{384, 2560};
    MemoryThresholdBounds memory_high_exit{192, 1536};
    Thresholds commit{80, 90, 75, 85, 20, 30};
    Thresholds paging{128, 1024, 64, 512, 15, 25};

    void validate() const;
};

} // namespace corebalancer
