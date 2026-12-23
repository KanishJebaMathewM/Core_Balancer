#include "diagnostics_export.h"

#include "../monitoring/diagnostics.h"

#include <windows.h>

#include <iostream>
#include <locale>
#include <memory>
#include <sstream>
#include <string_view>
#include <system_error>

namespace corebalancer {
namespace {

[[noreturn]] void export_error(DWORD code, const char* operation)
{
    throw std::system_error(static_cast<int>(code), std::system_category(), operation);
}

void write_report(const std::filesystem::path& destination, std::string_view report)
{
    const auto path = std::filesystem::absolute(destination).make_preferred();
    const auto drive = path.root_name().native();
    if (drive.size() != 2 || drive.back() != L':' || !path.has_filename() ||
        path.relative_path().native().find(L':') != std::wstring::npos) {
        throw std::invalid_argument("Choose a regular file path on a local drive for diagnostic export");
    }
    const auto drive_type = GetDriveTypeW(path.root_path().c_str());
    if (drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE && drive_type != DRIVE_RAMDISK) {
        throw std::invalid_argument("Choose a regular file path on a local drive for diagnostic export");
    }

    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr,
                                      CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        export_error(GetLastError(), "Could not create diagnostic export");
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> file(handle, CloseHandle);
    if (GetFileType(handle) != FILE_TYPE_DISK) {
        throw std::invalid_argument("Diagnostic export requires a regular file");
    }

    // Keep the new file marked for deletion through validation, writing, and flushing.
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition))) {
        export_error(GetLastError(), "Could not prepare diagnostic export cleanup");
    }

    // A drive-letter path can still traverse a link to a network share.
    wchar_t resolved[MAX_PATH]{};
    if (!GetFinalPathNameByHandleW(handle, resolved, MAX_PATH, VOLUME_NAME_GUID)) {
        export_error(GetLastError(), "Could not verify a local diagnostic export destination");
    }

    const auto size = static_cast<DWORD>(report.size());
    DWORD written = 0;
    if (!WriteFile(handle, report.data(), size, &written, nullptr)) {
        export_error(GetLastError(), "Could not write diagnostic export");
    }
    if (written != size) {
        throw std::ios_base::failure("Could not write the complete diagnostic export");
    }
    if (!FlushFileBuffers(handle)) {
        export_error(GetLastError(), "Could not flush diagnostic export");
    }
    disposition.DeleteFile = FALSE;
    if (!SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition))) {
        export_error(GetLastError(), "Could not retain completed diagnostic export");
    }
}

} // namespace

void preview_diagnostics_export(const std::filesystem::path& destination, const MonitoringDiagnostics& diagnostics)
{
    if (diagnostics.cycles() == 0) {
        std::cout << "Diagnostic export skipped because no monitoring cycle completed.\n";
        return;
    }

    std::ostringstream formatted;
    formatted.imbue(std::locale::classic());
    print_diagnostics(formatted, diagnostics);
    if (!formatted) { throw std::ios_base::failure("Could not format diagnostic export"); }
    const auto report = formatted.str();

    std::cout << "DIAGNOSTIC EXPORT PREVIEW\n" << report
              << "Type yes to save this summary to the path supplied with --export-diagnostics.\n" << std::flush;
    if (!std::cout) { throw std::ios_base::failure("Could not display diagnostic export preview"); }

    char answer[4]{};
    if (!std::cin.getline(answer, sizeof(answer)) || std::string_view(answer) != "yes") {
        std::cout << "Diagnostic export canceled.\n";
        return;
    }
    write_report(destination, report);
    std::cout << "Diagnostic export saved.\n";
}

} // namespace corebalancer
