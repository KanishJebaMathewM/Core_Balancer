#pragma once

#include "../analysis/pressure_types.h"

#include <iosfwd>
#include <utility>

namespace corebalancer {

const char* pressure_state_label(State state, Severity pending = Severity::none) noexcept;

void print_pressure(std::ostream& out, const PressureResult& result);

class PressureReporter {
public:
    void write_if_due(std::ostream& out, const PressureResult& result, bool final_sample);

private:
    std::optional<PressureTime> last_report_;
    std::array<std::pair<State, Severity>, index(Resource::count)> reported_states_{};
    MonitoringHealth reported_health_ = MonitoringHealth::recovering;
};

} // namespace corebalancer
