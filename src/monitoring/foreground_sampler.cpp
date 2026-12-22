#include "foreground_sampler.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <tuple>
#include <type_traits>

namespace corebalancer {
namespace {

class QueryHandle {
public:
    explicit QueryHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~QueryHandle() { if (handle_) { CloseHandle(handle_); } }
    QueryHandle(const QueryHandle&) = delete;
    QueryHandle& operator=(const QueryHandle&) = delete;
    HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_;
};

struct Owner {
    // TokenUser contains a pointer into this buffer. Each Owner stays at its original address.
    alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user_buffer{};
    DWORD session = 0;
    LUID logon{};
    PSID sid() const noexcept
    {
        TOKEN_USER user{};
        std::memcpy(&user, user_buffer.data(), sizeof(user));
        return user.User.Sid;
    }
};

bool read_owner(HANDLE process, Owner& owner) noexcept
{
    HANDLE token_value = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token_value)) { return false; }
    const QueryHandle token(token_value);
    TOKEN_STATISTICS stats{};
    DWORD bytes = 0;
    if (!GetTokenInformation(token.get(), TokenUser, owner.user_buffer.data(),
                             static_cast<DWORD>(owner.user_buffer.size()), &bytes) ||
        !GetTokenInformation(token.get(), TokenSessionId, &owner.session, sizeof(owner.session), &bytes) ||
        !GetTokenInformation(token.get(), TokenStatistics, &stats, sizeof(stats), &bytes)) { return false; }
    owner.logon = stats.AuthenticationId;
    return owner.sid() && IsValidSid(owner.sid());
}

std::optional<std::uint64_t> creation_time(HANDLE process) noexcept
{
    FILETIME created{}, exited{}, kernel{}, user{};
    DWORD exit_code = 0;
    if (!process || !GetProcessTimes(process, &created, &exited, &kernel, &user) ||
        !GetExitCodeProcess(process, &exit_code) || exit_code != STILL_ACTIVE) { return std::nullopt; }
    const auto ticks = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    return ticks != 0 ? std::optional<std::uint64_t>(ticks) : std::nullopt;
}

bool verified(const ProcessSample& row) noexcept
{
    return row.access == ProcessAccess::queried && row.pid != 0 && row.creation_100ns && *row.creation_100ns != 0;
}

struct WindowIdentity { HWND window; DWORD thread; DWORD pid; };

WindowIdentity foreground_window() noexcept
{
    WindowIdentity id{GetForegroundWindow(), 0, 0};
    if (id.window) { id.thread = GetWindowThreadProcessId(id.window, &id.pid); }
    return id;
}

ForegroundObservation foreground_identity(const ProcessSnapshot& snapshot, WindowIdentity first) noexcept
{
    if (!first.window) { return {ForegroundStatus::no_window, std::nullopt}; }
    if (first.thread == 0 || first.pid == 0) { return {ForegroundStatus::unverified, std::nullopt}; }
    const auto row = std::find_if(snapshot.rows.begin(), snapshot.rows.end(), [&](const auto& current) {
        return current.pid == first.pid;
    });
    if (row == snapshot.rows.end() || !verified(*row)) { return {ForegroundStatus::unverified, std::nullopt}; }
    const QueryHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, first.pid));
    const auto created = creation_time(process.get());
    const auto last = foreground_window();
    if (!created || created != row->creation_100ns || first.window != last.window || first.thread != last.thread ||
        first.pid != last.pid) { return {ForegroundStatus::unverified, std::nullopt}; }
    return {ForegroundStatus::verified, ProcessIdentity{first.pid, *created}};
}

SchedulingClass scheduling_class(DWORD value) noexcept
{
    switch (value) {
    case IDLE_PRIORITY_CLASS:
    case BELOW_NORMAL_PRIORITY_CLASS: return SchedulingClass::lower;
    case NORMAL_PRIORITY_CLASS: return SchedulingClass::normal;
    case ABOVE_NORMAL_PRIORITY_CLASS:
    case HIGH_PRIORITY_CLASS:
    case REALTIME_PRIORITY_CLASS: return SchedulingClass::elevated;
    default: return SchedulingClass::unknown;
    }
}

ProcessDecisionObservation inspect(const ProcessSample& row, const Owner* current_owner, DWORD self) noexcept
{
    ProcessDecisionObservation observation;
    observation.identity = {row.pid, *row.creation_100ns};
    observation.self = row.pid == self;
    const QueryHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, row.pid));
    if (creation_time(process.get()) != row.creation_100ns) { return observation; }
    observation.verified = true;
    observation.cpu_percent = row.cpu_percent;
    observation.cpu_seconds = row.cpu_interval_seconds;
    observation.working_bytes = row.working_set_bytes;
    observation.private_bytes = row.private_commit_bytes;
    observation.read_bytes_per_second = row.read_bytes_per_second;
    observation.write_bytes_per_second = row.write_bytes_per_second;
    observation.io_seconds = row.io_interval_seconds;
    Owner owner;
    if (!current_owner || !read_owner(process.get(), owner)) { return observation; }
    if (owner.session == 0 || owner.session != current_owner->session || owner.logon.LowPart != current_owner->logon.LowPart ||
        owner.logon.HighPart != current_owner->logon.HighPart || !EqualSid(owner.sid(), current_owner->sid())) {
        observation.ownership = Ownership::other_user_or_session;
        return observation;
    }
    observation.ownership = Ownership::same_user_session;
    BOOL critical = FALSE;
    if (IsProcessCritical(process.get(), &critical)) { observation.critical = critical != FALSE; }
    observation.priority = scheduling_class(GetPriorityClass(process.get()));
    // Ownership and a normal priority class cannot establish safety role or app association.
    return observation;
}

constexpr std::size_t leaders_per_metric = decision_cohort_size / index(ContributorMetric::count);
using Leaders = std::array<const ProcessSample*, leaders_per_metric>;

template <typename T>
void select(Leaders& leaders, const ProcessSample& row, std::optional<T> ProcessSample::* field)
{
    const auto reading = row.*field;
    if (!reading) { return; }
    if constexpr (std::is_same_v<T, double>) {
        if (!std::isfinite(*reading) || *reading < 0) { return; }
    }
    const auto place = std::find_if(leaders.begin(), leaders.end(), [&](const auto* old) {
        if (!old || reading > old->*field) { return true; }
        return reading == old->*field && std::tie(row.pid, row.creation_100ns) < std::tie(old->pid, old->creation_100ns);
    });
    if (place == leaders.end()) { return; }
    std::move_backward(place, leaders.end() - 1, leaders.end());
    *place = &row;
}

void collect_candidate_metadata(DecisionProcessFrame& frame, const ProcessSnapshot& snapshot, CycleTiming* timing)
{
    const StageTimer timer(timing, TimingStage::decision_metadata);
    std::array<Leaders, index(ContributorMetric::count)> leaders{};
    for (const auto& row : snapshot.rows) {
        if (!verified(row)) {
            ++frame.unverified;
            continue;
        }
        select(leaders[index(ContributorMetric::cpu)], row, &ProcessSample::cpu_percent);
        select(leaders[index(ContributorMetric::working_set)], row, &ProcessSample::working_set_bytes);
        select(leaders[index(ContributorMetric::private_commit)], row, &ProcessSample::private_commit_bytes);
        select(leaders[index(ContributorMetric::read)], row, &ProcessSample::read_bytes_per_second);
        select(leaders[index(ContributorMetric::write)], row, &ProcessSample::write_bytes_per_second);
    }

    std::array<const ProcessSample*, decision_cohort_size> selected{};
    auto end = selected.begin();
    for (const auto& metric : leaders) {
        for (const auto* row : metric) {
            if (row && std::find(selected.begin(), end, row) == end) { *end++ = row; }
        }
    }
    Owner owner;
    const bool has_owner = read_owner(GetCurrentProcess(), owner) && owner.session != 0;
    const auto self = GetCurrentProcessId();
    for (auto row = selected.begin(); row != end; ++row) {
        frame.rows[frame.size++] = inspect(**row, has_owner ? &owner : nullptr, self);
    }
}

} // namespace

DecisionProcessFrame collect_decision_processes(const ProcessSnapshot& snapshot, CycleTiming* timing)
{
    DecisionProcessFrame frame;
    frame.observed = snapshot.rows.size();
    frame.denied = snapshot.denied;
    frame.complete = snapshot.enumeration_error == 0;
    if (!frame.complete) {
        frame.foreground.status = ForegroundStatus::unverified;
        return frame;
    }
    WindowIdentity focused{};
    {
        const StageTimer timer(timing, TimingStage::foreground);
        focused = foreground_window();
    }
    collect_candidate_metadata(frame, snapshot, timing);
    {
        const StageTimer timer(timing, TimingStage::foreground);
        frame.foreground = foreground_identity(snapshot, focused);
    }
    return frame;
}

} // namespace corebalancer
