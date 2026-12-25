#pragma once

#include <filesystem>

namespace corebalancer {

class MonitoringDiagnostics;

void preview_diagnostics_export(const std::filesystem::path& destination, const MonitoringDiagnostics& diagnostics);

} // namespace corebalancer
