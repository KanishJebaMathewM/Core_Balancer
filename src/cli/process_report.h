#pragma once

#include "../model/process_sample.h"

#include <iosfwd>

namespace corebalancer {

void rank_processes(const std::vector<ProcessSample>& rows, ProcessSort sort, std::size_t limit,
                    std::vector<const ProcessSample*>& ranked);
void print_processes(std::ostream& out, const ProcessSnapshot& snapshot,
                     const std::vector<const ProcessSample*>& ranked);

} // namespace corebalancer
