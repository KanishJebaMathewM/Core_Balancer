#include "cli/decision_report.h"
#include "cli/options.h"
#include "cli/pressure_report.h"
#include "cli/process_report.h"
#include "cli/report.h"
#include "monitoring/lifecycle.h"
#include "monitoring/monitoring_session.h"

#include <iostream>
#include <system_error>

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto sample_interval = std::chrono::seconds(2);

// A console callback can run while the main thread is unregistering it.
SRWLOCK event_lock = SRWLOCK_INIT;
HANDLE stop_event = nullptr;

BOOL WINAPI on_console_interrupt(DWORD type)
{
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT) {
        return FALSE;
    }

    AcquireSRWLockShared(&event_lock);
    if (stop_event) {
        SetEvent(stop_event);
    }
    ReleaseSRWLockShared(&event_lock);
    return TRUE;
}

class ConsoleStop {
public:
    ConsoleStop()
    {
        const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event) {
            throw_windows_error(GetLastError(), "CreateEventW");
        }

        AcquireSRWLockExclusive(&event_lock);
        stop_event = event;
        ReleaseSRWLockExclusive(&event_lock);

        if (!SetConsoleCtrlHandler(on_console_interrupt, TRUE)) {
            const DWORD error = GetLastError();
            close_event();
            throw_windows_error(error, "SetConsoleCtrlHandler");
        }
    }

    ~ConsoleStop()
    {
        SetConsoleCtrlHandler(on_console_interrupt, FALSE);
        close_event();
    }

    ConsoleStop(const ConsoleStop&) = delete;
    ConsoleStop& operator=(const ConsoleStop&) = delete;

    bool wait_until(Clock::time_point deadline) const
    {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        const DWORD timeout = remaining.count() > 0 ? static_cast<DWORD>(remaining.count()) : 0;
        const DWORD result = WaitForSingleObject(stop_event, timeout);
        if (result == WAIT_FAILED) {
            throw_windows_error(GetLastError(), "WaitForSingleObject");
        }
        return result == WAIT_OBJECT_0;
    }

private:
    static void close_event()
    {
        AcquireSRWLockExclusive(&event_lock);
        CloseHandle(stop_event);
        stop_event = nullptr;
        ReleaseSRWLockExclusive(&event_lock);
    }

    [[noreturn]] static void throw_windows_error(DWORD code, const char* operation)
    {
        throw std::system_error(static_cast<int>(code), std::system_category(), operation);
    }
};

using Lifecycle = corebalancer::MonitorLifecycle<corebalancer::MonitoringSession>;

[[noreturn]] void report_monitor_failure(const Lifecycle& lifecycle)
{
    const auto primary = lifecycle.failure();
    const auto cleanup = lifecycle.cleanup_failure();
    if (primary) {
        if (cleanup) {
            try {
                std::rethrow_exception(cleanup);
            } catch (const std::exception& error) {
                std::cerr << "CoreBalancer cleanup: " << error.what() << '\n';
            }
        }
        std::rethrow_exception(primary);
    }
    if (cleanup) {
        std::rethrow_exception(cleanup);
    }
    throw std::runtime_error("Unexpected monitoring state");
}

bool display_samples(const corebalancer::Options& options, const ConsoleStop& stop,
                     corebalancer::MonitoringSession& session)
{
    auto next = Clock::now() + sample_interval;
    std::vector<const corebalancer::ProcessSample*> ranked;
    corebalancer::PressureReporter pressure_reporter;
    corebalancer::DecisionReporter decision_reporter;
    const auto limit = options.sample_limit;
    for (std::uint64_t displayed = 0; limit == 0 || displayed < limit; ++displayed) {
        if (stop.wait_until(next)) {
            return true;
        }
        const auto& system = session.collect();
        if (stop.wait_until(Clock::now())) {
            return true;
        }

        corebalancer::print_sample(std::cout, displayed + 1, system);
        if (const auto* processes = session.processes()) {
            corebalancer::rank_processes(processes->rows, options.sort, options.top, ranked);
            corebalancer::print_processes(std::cout, *processes, ranked);
        }
        const bool final_sample = limit != 0 && displayed + 1 == limit;
        if (const auto* pressure = session.pressure()) {
            pressure_reporter.write_if_due(std::cout, *pressure, final_sample);
        }
        if (const auto* decision = session.decision()) {
            decision_reporter.write_if_due(std::cout, *decision, session.decision_core_microseconds(), final_sample);
        }
        if (!std::cout) {
            throw std::ios_base::failure("Could not write sample output");
        }

        next += sample_interval;
        const auto now = Clock::now();
        if (next <= now) {
            next = now + sample_interval;
        }
    }
    return false;
}

void monitor(const corebalancer::Options& options)
{
    ConsoleStop stop;
    Lifecycle lifecycle;
    if (!lifecycle.start([&options] {
        return std::make_unique<corebalancer::MonitoringSession>(options.processes, options.analyze, options.recommend);
    })) {
        report_monitor_failure(lifecycle);
    }

    bool interrupted;
    try {
        interrupted = display_samples(options, stop, *lifecycle.observer());
    } catch (...) {
        lifecycle.fail(std::current_exception());
        report_monitor_failure(lifecycle);
    }
    if (!lifecycle.stop()) {
        report_monitor_failure(lifecycle);
    }
    if (interrupted) {
        std::cout << "Stopped by console interrupt.\n" << std::flush;
    }
}

} // namespace

int main(int argc, char* argv[])
{
    const auto options = corebalancer::parse_options(argc, argv);
    if (!options) {
        corebalancer::usage(std::cerr);
        return 2;
    }
    if (options->help) {
        corebalancer::usage(std::cout);
        return 0;
    }

    try {
        monitor(*options);
    } catch (const std::exception& error) {
        std::cerr << "CoreBalancer: " << error.what() << '\n';
        return 1;
    }
}
