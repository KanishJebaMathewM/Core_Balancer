#pragma once

#include "../decision/decision_types.h"
#include "../model/process_sample.h"
#include "diagnostics.h"

namespace corebalancer {

DecisionProcessFrame collect_decision_processes(const ProcessSnapshot& snapshot, CycleTiming* timing = nullptr);

} // namespace corebalancer
