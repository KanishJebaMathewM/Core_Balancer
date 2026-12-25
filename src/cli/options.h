#pragma once

#include "../model/process_sample.h"
#include "../execution/process_identity.h"

#include <array>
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
    bool active_execution_authorized = false;
    std::optional<std::string> action_journal;
    std::size_t action_limit = 0;
    std::size_t allowlist_size = 0;
    std::array<StableProcessIdentity, 16> allowlist{};
    std::uint64_t lease_seconds = 5;
    std::uint64_t cooldown_seconds = 30;
};

std::optional<Options> parse_options(int argc, const char* const argv[]);
void usage(std::ostream& out);

} // namespace corebalancer
