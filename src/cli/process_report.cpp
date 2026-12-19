#include "process_report.h"

#include <windows.h>

#include <algorithm>
#include <iomanip>
#include <ostream>

namespace corebalancer {
namespace {

template <typename T>
int descending(std::optional<T> left, std::optional<T> right)
{
    if (left == right) {
        return 0;
    }
    return left > right ? -1 : 1;
}

int metric_order(const ProcessSample& left, const ProcessSample& right, ProcessSort sort)
{
    switch (sort) {
    case ProcessSort::cpu: return descending(left.cpu_percent, right.cpu_percent);
    case ProcessSort::working_set: return descending(left.working_set_bytes, right.working_set_bytes);
    case ProcessSort::private_commit: return descending(left.private_commit_bytes, right.private_commit_bytes);
    case ProcessSort::read: return descending(left.read_bytes_per_second, right.read_bytes_per_second);
    case ProcessSort::write: return descending(left.write_bytes_per_second, right.write_bytes_per_second);
    }
    return 0;
}

template <typename T>
void field(std::ostream& out, int width, std::optional<T> value)
{
    out << ' ' << std::setw(width);
    if (value) {
        out << *value;
    } else {
        out << "N/A";
    }
}

std::optional<double> mib(std::optional<std::uint64_t> bytes)
{
    if (bytes) {
        return static_cast<double>(*bytes) / 1'048'576.0;
    }
    return std::nullopt;
}

const char* access_label(ProcessAccess access)
{
    switch (access) {
    case ProcessAccess::queried: return "queried";
    case ProcessAccess::denied: return "denied";
    case ProcessAccess::unavailable: return "unavailable";
    case ProcessAccess::unverified: return "unverified";
    }
    return "unavailable";
}

} // namespace

void rank_processes(const std::vector<ProcessSample>& rows, ProcessSort sort, std::size_t limit,
                    std::vector<const ProcessSample*>& ranked)
{
    ranked.clear();
    const auto count = std::min(limit, rows.size());
    if (count == 0) {
        return;
    }
    ranked.reserve(rows.size());
    for (const auto& row : rows) {
        ranked.push_back(&row);
    }

    const auto middle = ranked.begin() + static_cast<std::ptrdiff_t>(count);
    std::partial_sort(ranked.begin(), middle, ranked.end(), [sort](const auto* left, const auto* right) {
        const int order = metric_order(*left, *right, sort);
        if (order != 0) {
            return order < 0;
        }
        if (left->pid != right->pid) {
            return left->pid < right->pid;
        }
        return left->creation_100ns < right->creation_100ns;
    });
    ranked.resize(count);
}

void print_processes(std::ostream& out, const ProcessSnapshot& snapshot,
                     const std::vector<const ProcessSample*>& ranked)
{
    out << "  Processes     " << snapshot.rows.size() << " observed | " << ranked.size()
        << " shown | " << snapshot.denied << " access denied | "
        << snapshot.rejected_cpu_deltas << " rejected CPU deltas";
    if (snapshot.enumeration_error != 0) {
        out << " | snapshot incomplete (Windows error " << snapshot.enumeration_error << ')';
    }
    out << '\n';

    if (!ranked.empty()) {
        out << "     PID  Executable                  CPU%    WS MiB  Priv MiB       Read B/s"
               "      Write B/s Threads Handles  Access\n";
    }
    for (const auto* row : ranked) {
        using Basename = decltype(row->basename);
        char name[3 * std::tuple_size<Basename>::value + 1]{};
        const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, row->basename.data(),
                                               -1, name, sizeof(name), nullptr, nullptr);
        out << std::right << std::setw(8) << row->pid << "  " << std::left << std::setw(24)
            << (length > 1 ? name : "N/A") << std::right << std::fixed << std::setprecision(3);
        field(out, 9, row->cpu_percent);
        out << std::setprecision(2);
        field(out, 9, mib(row->working_set_bytes));
        field(out, 9, mib(row->private_commit_bytes));
        field(out, 14, row->read_bytes_per_second);
        field(out, 14, row->write_bytes_per_second);
        out << ' ' << std::setw(7) << row->threads;
        field(out, 7, row->handles);
        out << "  " << access_label(row->access) << '\n';
    }
    out << '\n' << std::flush;
}

} // namespace corebalancer
