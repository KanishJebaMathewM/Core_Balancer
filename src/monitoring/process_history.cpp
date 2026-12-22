#include "process_history.h"

#include <algorithm>
#include <cmath>

namespace corebalancer {
namespace {

std::optional<double> transfer_rate(std::uint64_t newer, std::uint64_t older, double elapsed)
{
    if (elapsed <= 0.0 || newer < older) {
        return std::nullopt;
    }
    return static_cast<double>(newer - older) / elapsed;
}

} // namespace

ProcessHistory::ProcessHistory(unsigned logical_processors)
    : logical_processors_(logical_processors)
{
}

bool ProcessHistory::observe(ProcessSample& row, const ProcessReading& reading)
{
    row.cpu_percent.reset();
    row.read_bytes_per_second.reset();
    row.write_bytes_per_second.reset();
    row.cpu_interval_seconds.reset();
    row.io_interval_seconds.reset();
    next_.push_back(reading);
    const auto previous = std::lower_bound(previous_.begin(), previous_.end(), reading.pid,
        [](const ProcessReading& entry, std::uint32_t pid) { return entry.pid < pid; });
    if (previous == previous_.end() || previous->pid != reading.pid ||
        previous->creation_100ns != reading.creation_100ns) {
        return false;
    }

    if (reading.io && previous->io) {
        const double elapsed = std::chrono::duration<double>(reading.io->time - previous->io->time).count();
        row.read_bytes_per_second = transfer_rate(reading.io->read_bytes, previous->io->read_bytes, elapsed);
        row.write_bytes_per_second = transfer_rate(reading.io->write_bytes, previous->io->write_bytes, elapsed);
        if (row.read_bytes_per_second || row.write_bytes_per_second) {
            row.io_interval_seconds = elapsed;
        }
    }

    if (logical_processors_ == 0) {
        return false;
    }
    const auto elapsed = std::chrono::duration<long double>(reading.cpu_time - previous->cpu_time).count();
    if (elapsed <= 0.0L || reading.kernel_100ns < previous->kernel_100ns ||
        reading.user_100ns < previous->user_100ns) {
        return true;
    }

    const auto kernel = static_cast<long double>(reading.kernel_100ns - previous->kernel_100ns);
    const auto user = static_cast<long double>(reading.user_100ns - previous->user_100ns);
    const long double capacity_100ns = elapsed * logical_processors_ * 10'000'000.0L;
    const long double percent = (kernel + user) / capacity_100ns * 100.0L;
    if (!std::isfinite(percent) || percent > 100.0L) {
        return true;
    }
    row.cpu_percent = static_cast<double>(percent);
    row.cpu_interval_seconds = static_cast<double>(elapsed);
    return false;
}

void ProcessHistory::finish_snapshot()
{
    std::sort(next_.begin(), next_.end(),
        [](const ProcessReading& left, const ProcessReading& right) { return left.pid < right.pid; });
    previous_.swap(next_);
    next_.clear();
}

} // namespace corebalancer
