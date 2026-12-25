#include "cli/decision_report.h"
#include "cli/diagnostics_export.h"
#include "cli/options.h"
#include "cli/pressure_report.h"
#include "cli/process_report.h"
#include "cli/report.h"
#include "monitoring/lifecycle.h"
#include "monitoring/monitoring_session.h"
#include "monitoring/sampling_deadline.h"

#include <filesystem>
#include <iostream>
#include <sstream>
#include <system_error>
#include <vector>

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
        do {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            const DWORD timeout = remaining.count() > 0 ? static_cast<DWORD>(remaining.count()) : 0;
            const DWORD result = WaitForSingleObject(stop_event, timeout);
            if (result == WAIT_FAILED) { throw_windows_error(GetLastError(), "WaitForSingleObject"); }
            if (result == WAIT_OBJECT_0) { return true; }
        } while (Clock::now() < deadline);
        return false;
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
using corebalancer::TimingStage;

double milliseconds(Clock::duration elapsed)
{
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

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
                     corebalancer::MonitoringSession& session, corebalancer::MonitoringDiagnostics* diagnostics)
{
    corebalancer::SamplingDeadline schedule(Clock::now(), sample_interval);
    std::vector<const corebalancer::ProcessSample*> ranked;
    corebalancer::PressureReporter pressure_reporter;
    corebalancer::DecisionReporter decision_reporter;
    std::ostringstream formatted;
    const auto limit = options.sample_limit;
    bool interrupted = false;
    for (std::uint64_t displayed = 0; limit == 0 || displayed < limit; ++displayed) {
        const auto deadline = schedule.next();
        if (stop.wait_until(deadline)) {
            interrupted = true;
            break;
        }
        const auto woke = Clock::now();
        corebalancer::CycleTiming cycle;
        auto* timing = diagnostics ? &cycle : nullptr;
        const auto& system = session.collect(timing);
        if (stop.wait_until(Clock::now())) {
            interrupted = true;
            break;
        }
        std::string output;
        {
            const corebalancer::StageTimer timer(timing, TimingStage::formatting);
            formatted.str({});
            const bool final_sample = limit != 0 && displayed + 1 == limit;
            corebalancer::print_sample(formatted, displayed + 1, system);
            if (const auto* processes = session.processes()) {
                corebalancer::rank_processes(processes->rows, options.sort, options.top, ranked);
                corebalancer::print_processes(formatted, *processes, ranked);
            }
            if (const auto* pressure = session.pressure()) {
                pressure_reporter.write_if_due(formatted, *pressure, final_sample);
            }
            if (const auto* decision = session.decision()) {
                decision_reporter.write_if_due(formatted, *decision, session.decision_core_microseconds(), final_sample);
            }
            if (!formatted) { throw std::ios_base::failure("Could not format sample output"); }
            output = formatted.str();
        }
        {
            const corebalancer::StageTimer timer(timing, TimingStage::output);
            std::cout << output << std::flush;
            if (!std::cout) { throw std::ios_base::failure("Could not write sample output"); }
        }
        const auto finished = Clock::now();
        const auto missed = schedule.complete(finished);
        if (diagnostics) {
            cycle.add(TimingStage::interval, system.interval_seconds * 1000);
            cycle.add(TimingStage::wake, milliseconds(woke > deadline ? woke - deadline : Clock::duration::zero()));
            cycle.add(TimingStage::cycle, milliseconds(finished - woke));
            diagnostics->observe(cycle, missed, woke - deadline >= sample_interval);
        }
    }
    return interrupted;
}

bool collect_samples(const corebalancer::Options& options, corebalancer::MonitoringDiagnostics* diagnostics)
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
        interrupted = display_samples(options, stop, *lifecycle.observer(), diagnostics);
    } catch (...) {
        lifecycle.fail(std::current_exception());
        report_monitor_failure(lifecycle);
    }
    if (!lifecycle.stop()) {
        report_monitor_failure(lifecycle);
    }
    return interrupted;
}

void monitor(const corebalancer::Options& options)
{
    if (options.active_execution_authorized) {
        throw std::runtime_error(
            "Phase 4B active external-process mutation is disabled in this build; "
            "owner approval is required before enabling the mutation backend");
    }
    std::optional<corebalancer::MonitoringDiagnostics> diagnostics;
    if (options.diagnostics || options.diagnostics_export) { diagnostics.emplace(); }
    const bool interrupted = collect_samples(options, diagnostics ? &*diagnostics : nullptr);

    if (options.diagnostics && (!options.diagnostics_export || diagnostics->cycles() == 0)) {
        corebalancer::print_diagnostics(std::cout, *diagnostics);
    }
    if (interrupted) {
        std::cout << "Stopped by console interrupt.\n" << std::flush;
    }
    if (options.diagnostics_export) {
        corebalancer::preview_diagnostics_export(std::filesystem::u8path(*options.diagnostics_export), *diagnostics);
    }
    if (!std::cout) { throw std::ios_base::failure("Could not write final monitor output"); }
}

std::optional<corebalancer::Options> parse_command_line(int argc, wchar_t* argv[])
{
    // The Windows wide entry point preserves paths outside the active ANSI code page.
    const auto count = static_cast<std::size_t>(argc);
    std::vector<std::string> utf8_arguments;
    std::vector<const char*> pointers;
    utf8_arguments.reserve(count);
    pointers.reserve(count);
    for (int i = 0; i < argc; ++i) {
        utf8_arguments.push_back(std::filesystem::path(argv[i]).u8string());
        pointers.push_back(utf8_arguments.back().c_str());
    }
    return corebalancer::parse_options(argc, pointers.data());
}

} // namespace

int wmain(int argc, wchar_t* argv[])
{
    try {
        const auto options = parse_command_line(argc, argv);
        if (!options) {
            corebalancer::usage(std::cerr);
            return 2;
        }
        if (options->help) {
            corebalancer::usage(std::cout);
            return 0;
        }
        monitor(*options);
    } catch (const std::exception& error) {
        std::cerr << "CoreBalancer: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
