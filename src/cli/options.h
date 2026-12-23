#pragma once

#include "../model/process_sample.h"

#include <iosfwd>
#include <optional>
#include <string>

namespace corebalancer {

struct Options {
    std::uint64_t sample_limit = 0;
    bool processes = false;
    bool analyze = false;
    bool help = false;
    std::size_t top = 10;
    ProcessSort sort = ProcessSort::cpu;
    bool recommend = false;
    bool diagnostics = false;
    std::optional<std::string> diagnostics_export;
};

std::optional<Options> parse_options(int argc, const char* const argv[]);
void usage(std::ostream& out);

} // namespace corebalancer
