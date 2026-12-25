#include "process_identity.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <utility>

namespace corebalancer {

#ifdef _WIN32

StableProcessHandle::StableProcessHandle(void* handle, std::uint32_t pid) noexcept
    : handle_(handle), pid_(pid)
{}

StableProcessHandle::~StableProcessHandle()
{
    if (handle_) { CloseHandle(static_cast<HANDLE>(handle_)); }
}

StableProcessHandle::StableProcessHandle(StableProcessHandle&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)), pid_(std::exchange(other.pid_, 0))
{}

StableProcessHandle& StableProcessHandle::operator=(StableProcessHandle&& other) noexcept
{
    if (this != &other) {
        if (handle_) { CloseHandle(static_cast<HANDLE>(handle_)); }
        handle_ = std::exchange(other.handle_, nullptr);
        pid_ = std::exchange(other.pid_, 0);
    }
    return *this;
}

StableProcessHandle StableProcessHandle::open(std::uint32_t pid) noexcept
{
    if (pid == 0) { return {}; }
    const HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!handle) { return {}; }
    return StableProcessHandle(handle, pid);
}

bool StableProcessHandle::valid() const noexcept
{
    return handle_ != nullptr;
}

std::uint32_t StableProcessHandle::pid() const noexcept
{
    return pid_;
}

ProcessIdentityProbe StableProcessHandle::inspect() noexcept
{
    ProcessIdentityProbe result;
    if (!handle_) { return result; }
    DWORD exit = STILL_ACTIVE;
    if (!GetExitCodeProcess(static_cast<HANDLE>(handle_), &exit)) {
        result.status = ProcessIdentityStatus::denied;
        result.windows_error = GetLastError();
        return result;
    }

    if (exit != STILL_ACTIVE) {
        result.status = ProcessIdentityStatus::exited;
        return result;
    }
    FILETIME created{}, exit_time{}, kernel{}, user{};
    if (!GetProcessTimes(static_cast<HANDLE>(handle_), &created, &exit_time, &kernel, &user)) {
        result.status = ProcessIdentityStatus::denied;
        result.windows_error = GetLastError();
        return result;
    }
    result.status = ProcessIdentityStatus::available;
    result.identity.pid = pid_;
    result.identity.creation_100ns = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) |
                                     created.dwLowDateTime;
    return result;
}

ProcessIdentityProbe StableProcessHandle::inspect_expected(std::uint64_t creation_100ns) noexcept
{
    auto result = inspect();
    if (result.status == ProcessIdentityStatus::available &&
        result.identity.creation_100ns != creation_100ns) {
        result.status = ProcessIdentityStatus::identity_mismatch;
    }
    return result;
}

#else

StableProcessHandle::~StableProcessHandle() = default;
StableProcessHandle::StableProcessHandle(StableProcessHandle&&) noexcept = default;
StableProcessHandle& StableProcessHandle::operator=(StableProcessHandle&&) noexcept = default;
StableProcessHandle StableProcessHandle::open(std::uint32_t) noexcept { return {}; }
bool StableProcessHandle::valid() const noexcept { return false; }
std::uint32_t StableProcessHandle::pid() const noexcept { return 0; }
ProcessIdentityProbe StableProcessHandle::inspect() noexcept { return {}; }
ProcessIdentityProbe StableProcessHandle::inspect_expected(std::uint64_t) noexcept { return {}; }

#endif

} // namespace corebalancer
