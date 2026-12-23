#include "options.h"

#include <charconv>
#include <ostream>
#include <string_view>
#include <utility>

namespace corebalancer {
namespace {

constexpr std::uint64_t max_top = 100;

bool parse_count(std::string_view input, std::uint64_t& count)
{
    if (input.empty()) {
        return false;
    }
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, count);
    return result.ec == std::errc{} && result.ptr == end && count > 0;
}

std::optional<ProcessSort> parse_sort(std::string_view input)
{
    constexpr std::pair<std::string_view, ProcessSort> keys[] = {
        {"cpu", ProcessSort::cpu},
        {"working-set", ProcessSort::working_set},
        {"private", ProcessSort::private_commit},
        {"read", ProcessSort::read},
        {"write", ProcessSort::write}
    };
    for (const auto& entry : keys) {
        if (input == entry.first) {
            return entry.second;
        }
    }
    return std::nullopt;
}

} // namespace

std::optional<Options> parse_options(int argc, const char* const argv[])
{
    Options options;
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        options.help = true;
        return options;
    }

    std::uint64_t top = 0;
    std::optional<ProcessSort> sort;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument(argv[i]);
        if (argument == "--processes" && !options.processes) {
            options.processes = true;
        } else if (argument == "--analyze" && !options.analyze) {
            options.analyze = true;
        } else if (argument == "--recommend" && !options.recommend) {
            options.recommend = true;
        } else if (argument == "--diagnostics" && !options.diagnostics) {
            options.diagnostics = true;
        } else if (argument == "--export-diagnostics" && !options.diagnostics_export && i + 1 < argc) {
            const std::string_view path(argv[++i]);
            if (path.empty() || path.substr(0, 2) == "--") { return std::nullopt; }
            options.diagnostics_export.emplace(path);
        } else if (argument == "--samples" && options.sample_limit == 0 &&
                   i + 1 < argc && parse_count(argv[++i], options.sample_limit)) {
            continue;
        } else if (argument == "--top" && top == 0 && i + 1 < argc &&
                   parse_count(argv[++i], top) && top <= max_top) {
            options.top = static_cast<std::size_t>(top);
        } else if (argument == "--sort" && !sort && i + 1 < argc &&
                   (sort = parse_sort(argv[++i]))) {
            options.sort = *sort;
        } else {
            return std::nullopt;
        }
    }
    if (((top != 0 || sort) && !options.processes) || (options.recommend && !options.analyze)) {
        return std::nullopt;
    }
    return options;
}

void usage(std::ostream& out)
{
    out << "Usage: corebalancer [--samples N] [--diagnostics] [--export-diagnostics PATH]\n"
        << "                    [--analyze [--recommend]] [--processes [--top N] [--sort METRIC]]\n"
        << "Samples Windows every 2 seconds. Without a sample count, press Ctrl+C to stop.\n"
        << "--analyze reports sustained resource pressure using a bounded history.\n"
        << "--recommend adds dry-run decisions and requires --analyze. Foreground sampling requires --processes.\n"
        << "--diagnostics prints bounded timing and deadline coverage on completion or Ctrl+C.\n"
        << "--export-diagnostics PATH previews the timing summary and asks before creating a local file.\n"
        << "Process table defaults to the top 10 by CPU. --top accepts 1 to " << max_top << ".\n"
        << "Sort metrics: cpu, working-set, private, read, write.\n";
}

} // namespace corebalancer
