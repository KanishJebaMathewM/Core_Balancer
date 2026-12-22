#pragma once

#include "../decision/decision_types.h"
#include "../model/process_sample.h"

namespace corebalancer {

DecisionProcessFrame collect_decision_processes(const ProcessSnapshot& snapshot);

} // namespace corebalancer
