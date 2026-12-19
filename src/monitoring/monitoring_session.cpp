#include "monitoring_session.h"

#include <stdexcept>
#include <string>

namespace corebalancer {

MonitoringSession::MonitoringSession(bool include_processes)
{
    if (include_processes) {
        processes_.emplace();
    }
}

void MonitoringSession::initialize()
{
    const auto& sample = collect();
    if (!sample.physical_total_bytes && !sample.committed_bytes &&
        !sample.self_working_set_bytes && !sample.disk_queue_length) {
        throw std::runtime_error("Windows returned no usable system metrics at initialization");
    }
}

void MonitoringSession::close()
{
    processes_.reset();
    const auto status = system_.close();
    if (status != ERROR_SUCCESS) {
        throw std::runtime_error("PdhCloseQuery failed with status " +
                                 std::to_string(static_cast<std::uint32_t>(status)));
    }
}

const SystemSample& MonitoringSession::collect()
{
    const auto& sample = system_.collect();
    if (processes_) {
        processes_->collect();
    }
    return sample;
}

const ProcessSnapshot* MonitoringSession::processes() const noexcept
{
    return processes_ ? &processes_->latest() : nullptr;
}

} // namespace corebalancer
