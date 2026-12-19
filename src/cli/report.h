#pragma once

#include "../model/sample.h"

#include <iosfwd>

namespace corebalancer {

void print_sample(std::ostream& out, std::uint64_t number, const SystemSample& sample);

} // namespace corebalancer
