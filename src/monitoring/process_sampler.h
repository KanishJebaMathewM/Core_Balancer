#pragma once

#include "process_history.h"
#include "diagnostics.h"

namespace corebalancer {

class ProcessSampler {
public:
    ProcessSampler();
    void collect(CycleTiming* timing = nullptr);
    const ProcessSnapshot& latest() const noexcept { return snapshot_; }

private:
    ProcessHistory history_;
    ProcessSnapshot snapshot_;
};

} // namespace corebalancer
