#include "report.h"

#include <ctime>
#include <iomanip>
#include <ostream>

namespace corebalancer {
namespace {

void metric(std::ostream& out, std::optional<double> value, const char* unit)
{
    if (value) {
        out << *value << unit;
    } else {
        out << "N/A";
    }
}

void memory(std::ostream& out, std::optional<std::uint64_t> bytes)
{
    constexpr double bytes_per_mib = 1024.0 * 1024.0;
    if (bytes) {
        metric(out, static_cast<double>(*bytes) / bytes_per_mib, " MiB");
    } else {
        out << "N/A";
    }
}

} // namespace

void print_sample(std::ostream& out, std::uint64_t number, const SystemSample& sample)
{
    const auto timestamp = std::chrono::system_clock::to_time_t(sample.timestamp);
    out << "Sample " << number << " | ";
    if (const auto* utc = std::gmtime(&timestamp)) {
        out << std::put_time(utc, "%Y-%m-%dT%H:%M:%SZ");
    } else {
        out << "N/A";
    }
    out << std::fixed << std::setprecision(3) << " | interval " << sample.interval_seconds << " s\n";

    out << std::setprecision(2) << "  CPU           total ";
    metric(out, sample.cpu_percent, "%");
    out << " | logical processors ";
    if (sample.logical_processors.empty()) {
        out << "N/A";
    } else {
        out << sample.logical_processors.size();
    }
    for (const auto& processor : sample.logical_processors) {
        out << " | " << processor.group << ':' << processor.index << ' ';
        metric(out, processor.percent, "%");
    }

    out << "\n  Physical RAM  total ";
    memory(out, sample.physical_total_bytes);
    out << " | available ";
    memory(out, sample.physical_available_bytes);
    out << " | used ";
    memory(out, sample.physical_used_bytes);
    out << " (";
    metric(out, sample.physical_used_percent, "%");
    out << ")\n  System commit ";
    memory(out, sample.committed_bytes);
    out << " / ";
    memory(out, sample.commit_limit_bytes);
    out << " (";
    metric(out, sample.commit_percent, "%");
    out << ")\n  Paging        input ";
    metric(out, sample.pages_input_per_second, " pages/s");
    out << " | output ";
    metric(out, sample.pages_output_per_second, " pages/s");
    out << " | reads ";
    metric(out, sample.page_reads_per_second, " ops/s");
    out << " | writes ";
    metric(out, sample.page_writes_per_second, " ops/s");
    out << "\n  Disk          queue ";
    metric(out, sample.disk_queue_length, " requests");
    out << " | read ";
    metric(out, sample.disk_read_bytes_per_second, " B/s");
    out << " | write ";
    metric(out, sample.disk_write_bytes_per_second, " B/s");
    out << "\n  CoreBalancer  working set ";
    memory(out, sample.self_working_set_bytes);
    out << " | private commit ";
    memory(out, sample.self_private_commit_bytes);
    out << " | CPU ";
    out << std::setprecision(3);
    metric(out, sample.self_cpu_percent, "%");
    out << "\n\n" << std::flush;
}

} // namespace corebalancer
