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

std::optional<StableProcessIdentity> parse_identity(std::string_view input)
{
    const auto separator = input.find(':');
    if (separator == std::string_view::npos) { return std::nullopt; }
    std::uint64_t pid = 0;
    std::uint64_t creation = 0;
    if (!parse_count(input.substr(0, separator), pid) || pid > 0xFFFFFFFFu ||
        !parse_count(input.substr(separator + 1), creation) || creation == 0) {
        return std::nullopt;
    }
    return StableProcessIdentity{static_cast<std::uint32_t>(pid), creation};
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
    std::uint64_t numeric = 0;
    std::optional<ProcessSort> sort;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument(argv[i]);
        if (argument == "--processes" && !options.processes) {
            options.processes = true;
        } else if (argument == "--analyze" && !options.analyze) {
            options.analyze = true;
        } else if (argument == "--recommend" && !options.recommend) {
            options.recommend = true;
        } else if (argument == "--enable-active-actions" && !options.active_execution_authorized) {
            options.active_execution_authorized = true;
        } else if (argument == "--action-journal" && !options.action_journal && i + 1 < argc) {
            const std::string_view path(argv[++i]);
            if (path.empty() || path.substr(0, 2) == "--") { return std::nullopt; }
            options.action_journal.emplace(path);
        } else if (argument == "--allow-process" && options.allowlist_size < options.allowlist.size() && i + 1 < argc) {
            const auto identity = parse_identity(argv[++i]);
            if (!identity) { return std::nullopt; }
            options.allowlist[options.allowlist_size++] = *identity;
        } else if (argument == "--max-actions" && options.action_limit == 0 &&
                   i + 1 < argc && parse_count(argv[++i], numeric)) {
            options.action_limit = static_cast<std::size_t>(numeric);
        } else if (argument == "--lease-seconds" && options.lease_seconds == 5 &&
                   i + 1 < argc && parse_count(argv[++i], numeric) && numeric <= 10) {
            options.lease_seconds = numeric;
        } else if (argument == "--cooldown-seconds" && options.cooldown_seconds == 30 &&
                   i + 1 < argc && parse_count(argv[++i], numeric)) {
            options.cooldown_seconds = numeric;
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
    if (((top != 0 || sort) && !options.processes) || (options.recommend && !options.analyze) ||
        (options.active_execution_authorized &&
         (!options.processes || !options.analyze || !options.recommend ||
          options.allowlist_size == 0 || options.action_limit == 0 || !options.action_journal))) {
        return std::nullopt;
    }
    return options;
}

void usage(std::ostream& out)
{
    out << "Usage: corebalancer [--samples N] [--diagnostics] [--export-diagnostics PATH]\n"
        << "                    [--analyze [--recommend]] [--processes [--top N] [--sort METRIC]]\n"
        << "                    [--enable-active-actions --allow-process PID:CREATION_100NS --action-journal PATH\n"
        << "                     --max-actions N] [--lease-seconds N] [--cooldown-seconds N]\n"
        << "Samples Windows every 2 seconds. Without a sample count, press Ctrl+C to stop.\n"
        << "--analyze reports sustained resource pressure using a bounded history.\n"
        << "--recommend adds dry-run decisions and requires --analyze. Foreground sampling requires --processes.\n"
        << "--diagnostics prints bounded timing and deadline coverage on completion or Ctrl+C.\n"
        << "--export-diagnostics PATH previews the timing summary and asks before creating a local file.\n"
        << "--enable-active-actions requires --analyze --recommend --processes, an allowlist, limits, and a journal.\n"
        << "  Active external-process mutation remains disabled in this build; this control is an authorization boundary.\n"
        << "Process table defaults to the top 10 by CPU. --top accepts 1 to " << max_top << ".\n"
        << "Sort metrics: cpu, working-set, private, read, write.\n";
}

} // namespace corebalancer
