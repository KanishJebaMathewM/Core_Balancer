#pragma once

#include "../model/process_sample.h"
#include "../model/sample.h"
#include "pressure_config.h"
#include "sample_history.h"

namespace corebalancer {

class PressureAnalyzer {
public:
    explicit PressureAnalyzer(PressureConfig config = {});
    const PressureResult& observe(PressureTime time, const SystemSample& sample,
                                  const ProcessSnapshot* processes = nullptr) noexcept;
    const PressureResult& latest() const noexcept { return result_; }
    std::size_t history_size() const noexcept { return history_.size(); }

private:
    struct ResourceState {
        Severity severity = Severity::none;
        State state = State::unknown;
        Reason reason = Reason::missing;
        std::optional<PressureTime> last_valid;
    };

    void reset() noexcept;
    void calculate_metrics() noexcept;
    void assess_resources() noexcept;
    void update_diagnostics() noexcept;
    const PressureConfig config_;
    SampleHistory history_;
    PressureResult result_{};
    PressureDiagnostics diagnostics_{};
    std::array<ResourceState, index(Resource::storage)> states_{};
};

} // namespace corebalancer
