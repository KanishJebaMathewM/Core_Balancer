#pragma once

#include "../decision/decision_types.h"

#include <iosfwd>

namespace corebalancer {

void print_decisions(std::ostream& out, const DecisionResult& result);

class DecisionReporter {
public:
    void write_if_due(std::ostream& out, const DecisionResult& result, double core_microseconds, bool final_sample);

private:
    std::optional<PressureTime> last_report_;
    ForegroundObservation last_foreground_;
    bool last_settled_ = false;
    std::array<DecisionKind, index(Resource::count)> last_decisions_{};
    std::array<std::uint64_t, recommendation_capacity> last_ids_{};
    std::array<double, 128> timings_{};
    std::size_t timing_head_ = 0;
    std::size_t timing_size_ = 0;
};

} // namespace corebalancer
