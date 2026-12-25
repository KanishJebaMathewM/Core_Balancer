#include "../src/cli/options.h"
#include "../src/cli/process_report.h"
#include "../src/monitoring/lifecycle.h"
#include "../src/monitoring/monitoring_session.h"
#include "../src/execution/action_journal.h"

#include <windows.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <sstream>
#include <string_view>

void run_pressure_tests();
void print_pressure_example();
void run_decision_tests();
void print_decision_example();
void run_reliability_tests();
void run_phase4_tests();

namespace {

using namespace corebalancer;
using namespace std::chrono_literals;
std::uint64_t checks = 0;

void check(bool condition, const char* message)
{
    ++checks;
    if (!condition) {
        throw std::runtime_error(message);
    }
}

bool approximately(std::optional<double> actual, double expected)
{
    return actual && std::abs(*actual - expected) < 0.000001;
}

void no_rates(const ProcessSample& row)
{
    check(!row.cpu_percent && !row.read_bytes_per_second && !row.write_bytes_per_second,
          "A process without a usable baseline has a rate");
}

void process_identity()
{
    ProcessHistory history(4);
    ProcessSample row;
    ProcessReading reading{42, 100, ProcessClock::time_point{}, 1, 2,
                           ProcessIoReading{ProcessClock::time_point{}, 100, 200}};
    check(!history.observe(row, reading), "A missing baseline was counted as an invalid CPU delta");
    no_rates(row);
    history.finish_snapshot();

    reading.cpu_time += 2s;
    reading.kernel_100ns += 10'000'000;
    reading.user_100ns += 10'000'000;
    reading.io->time += 1s;
    reading.io->read_bytes += 4096;
    reading.io->write_bytes += 1024;
    check(!history.observe(row, reading), "A valid CPU rate was rejected");
    check(approximately(row.cpu_percent, 25.0), "CPU rate did not use four logical processors");
    check(approximately(row.read_bytes_per_second, 4096) && approximately(row.write_bytes_per_second, 1024),
          "Transfer rates did not use their own elapsed interval");
    history.finish_snapshot();

    reading.creation_100ns = 101;
    reading.cpu_time += 2s;
    reading.io->time += 2s;
    check(!history.observe(row, reading), "PID replacement incorrectly used the old baseline");
    no_rates(row);
    history.finish_snapshot();

    reading.cpu_time += 2s;
    reading.io->time += 2s;
    check(!history.observe(row, reading) && approximately(row.cpu_percent, 0.0),
          "Same new identity needs its own baseline");
    history.finish_snapshot();

    history.finish_snapshot(); // PID disappeared from a complete snapshot.
    reading.cpu_time += 2s;
    check(!history.observe(row, reading), "Disappeared PID left a stale baseline");
    no_rates(row);
    history.finish_snapshot();

    ProcessSnapshot denied;
    denied.rows.emplace_back().access = ProcessAccess::denied;
    denied.denied = 1;
    no_rates(denied.rows.front()); // The provider does not feed an unverified row to history.
    std::vector<const ProcessSample*> ranked;
    rank_processes(denied.rows, ProcessSort::cpu, 1, ranked);
    std::ostringstream output;
    print_processes(output, denied, ranked);
    check(output.str().find("1 access denied") != std::string::npos &&
          output.str().find("N/A") != std::string::npos, "Denied row did not show unavailable metrics");
    history.finish_snapshot();
    reading.cpu_time += 2s;
    check(!history.observe(row, reading), "Access-denied interval transferred an old baseline");
    no_rates(row);
}

void invalid_and_large_deltas()
{
    ProcessHistory history(4);
    ProcessSample row;
    const auto max = std::numeric_limits<std::uint64_t>::max();
    ProcessReading reading{12, 100, ProcessClock::time_point{}, max - 100, max - 1,
                           ProcessIoReading{ProcessClock::time_point{}, max - 100, max - 5}};
    history.observe(row, reading);
    history.finish_snapshot();
    reading.kernel_100ns += 100;
    reading.io->read_bytes += 100;
    check(history.observe(row, reading), "Zero elapsed time was accepted");
    no_rates(row);
    history.finish_snapshot();

    reading.cpu_time -= 1s;
    reading.io->time -= 1s;
    check(history.observe(row, reading), "Negative elapsed time was accepted");
    no_rates(row);
    history.finish_snapshot();

    reading.cpu_time += 1s;
    reading.io->time += 1s;
    reading.kernel_100ns = max - 200;
    reading.io->read_bytes = 1;
    check(history.observe(row, reading) && !row.cpu_percent && !row.read_bytes_per_second &&
          approximately(row.write_bytes_per_second, 0), "Counter rollbacks must invalidate only affected rates");
    history.finish_snapshot();

    reading.cpu_time += 1s;
    reading.io->time += 1s;
    reading.kernel_100ns += 200;
    reading.user_100ns += 1;
    reading.io->write_bytes = max;
    check(!history.observe(row, reading), "Near-maximum counters rejected a small valid delta");
    check(approximately(row.cpu_percent, 0.0005025) && approximately(row.write_bytes_per_second, 5.0),
          "Large accumulated counters lost precision or overflowed");
    history.finish_snapshot();

    reading.cpu_time += 1s;
    reading.io.reset();
    check(!history.observe(row, reading) && approximately(row.cpu_percent, 0) && !row.write_bytes_per_second,
          "Unavailable I/O should leave valid CPU alone");
    history.finish_snapshot();
    reading.cpu_time += 1s;
    reading.io = ProcessIoReading{reading.cpu_time, 100, 200};
    history.observe(row, reading);
    check(!row.read_bytes_per_second, "Reappearing I/O lacked a fresh baseline");

    ProcessHistory capacity(4);
    reading.kernel_100ns = 0;
    reading.user_100ns = 0;
    capacity.observe(row, reading);
    capacity.finish_snapshot();
    reading.cpu_time += 1s;
    reading.user_100ns = 40'000'000;
    check(!capacity.observe(row, reading) && approximately(row.cpu_percent, 100.0),
          "Valid full capacity was rejected");
    capacity.finish_snapshot();
    reading.cpu_time += 1s;
    reading.kernel_100ns = 40'000'001;
    check(capacity.observe(row, reading) && !row.cpu_percent, "Impossible CPU value was silently accepted");
}

void ranking()
{
    std::vector<ProcessSample> rows(4);
    rows[0].pid = 3;
    rows[1].pid = 2;
    rows[2].pid = 1;
    rows[3].pid = 4;
    rows[0].cpu_percent = 0;
    rows[1].cpu_percent = 5;
    rows[2].cpu_percent = 5;
    const auto max = std::numeric_limits<std::uint64_t>::max();
    rows[0].working_set_bytes = max;
    rows[1].working_set_bytes = max - 1;
    rows[1].private_commit_bytes = 1;
    rows[2].read_bytes_per_second = 1;
    rows[3].write_bytes_per_second = 1;

    std::vector<const ProcessSample*> ranked;
    rank_processes(rows, ProcessSort::cpu, 4, ranked);
    check(ranked.size() == 4 && ranked[0]->pid == 1 && ranked[1]->pid == 2 &&
          ranked[2]->pid == 3 && ranked[3]->pid == 4, "CPU sort order or ties incorrect");
    rank_processes(rows, ProcessSort::working_set, 1, ranked);
    check(ranked.size() == 1 && ranked[0]->pid == 3, "Byte ranking lost integer precision");
    rank_processes(rows, ProcessSort::private_commit, 1, ranked);
    check(ranked[0]->pid == 2, "Private commit was not selected");
    rank_processes(rows, ProcessSort::read, 1, ranked);
    check(ranked[0]->pid == 1, "Read rate was not selected");
    rank_processes(rows, ProcessSort::write, 1, ranked);
    check(ranked[0]->pid == 4, "Write rate was not selected");
    rank_processes(rows, ProcessSort::cpu, 0, ranked);
    check(ranked.empty(), "Zero limit should produce an empty ranking");
    rank_processes({}, ProcessSort::cpu, 10, ranked);
    check(ranked.empty(), "No rows should produce an empty ranking");
}

void command_line()
{
    const char* valid[] = {"corebalancer", "--sort", "read", "--samples", "5", "--processes", "--top", "3"};
    const auto options = parse_options(8, valid);
    check(options && options->processes && options->sort == ProcessSort::read &&
          options->top == 3 && options->sample_limit == 5, "Valid options were rejected");
    const char* help[] = {"corebalancer", "--help"};
    const auto defaults = parse_options(1, help);
    check(defaults && !defaults->processes && !defaults->analyze && !defaults->recommend && !defaults->diagnostics &&
          parse_options(2, help) && parse_options(2, help)->help,
          "Phase 1A CLI compatibility");
    const char* analysis[] = {"corebalancer", "--analyze", "--samples", "35"};
    const auto analyzed = parse_options(4, analysis);
    check(analyzed && analyzed->analyze && !analyzed->processes && analyzed->sample_limit == 35,
          "System-only analysis options were rejected");
    const char* combined[] = {"corebalancer", "--analyze", "--processes", "--top", "5", "--sort", "cpu"};
    const auto both = parse_options(7, combined);
    check(both && both->analyze && both->processes && both->top == 5 && both->sort == ProcessSort::cpu,
          "Process-plus-analysis options were rejected");
    const char* decision[] = {"corebalancer", "--recommend", "--analyze", "--samples", "35"};
    const auto system_decision = parse_options(5, decision);
    check(system_decision && system_decision->recommend && system_decision->analyze && !system_decision->processes,
          "Dry run silently enabled process monitoring or rejected the supported dependency");
    const char* process_decision[] = {"corebalancer", "--analyze", "--processes", "--recommend", "--top", "5"};
    const auto tracked = parse_options(6, process_decision);
    check(tracked && tracked->recommend && tracked->processes && tracked->top == 5,
          "Combined pressure, process, and decision options were rejected");
    const char* diagnostics[] = {"corebalancer", "--diagnostics"};
    const auto instrumented = parse_options(2, diagnostics);
    check(instrumented && instrumented->diagnostics && !instrumented->processes &&
          !instrumented->analyze && !instrumented->recommend, "Diagnostics enabled other optional collection");
    const char* export_args[] = {"corebalancer", "--export-diagnostics", "timing summary.txt", "--samples", "2"};
    const auto export_options = parse_options(5, export_args);
    check(defaults && !defaults->diagnostics_export && export_options &&
          export_options->diagnostics_export == "timing summary.txt" && export_options->sample_limit == 2 &&
          !export_options->processes && !export_options->analyze && !export_options->recommend,
          "Diagnostic export rejected a path with spaces or enabled other optional collection");
    const char* active[] = {"corebalancer", "--enable-active-actions", "--allow-process", "42:1234",
                            "--action-journal", "phase4.bin", "--max-actions", "2",
                            "--analyze", "--recommend", "--processes"};
    const auto active_options = parse_options(11, active);
    check(active_options && active_options->active_execution_authorized &&
          active_options->allowlist_size == 1 &&
          active_options->allowlist[0].pid == 42 &&
          active_options->allowlist[0].creation_100ns == 1234 &&
          active_options->action_limit == 2,
          "Verified process identity allowlist options were rejected");
    const char* pid_only[] = {"corebalancer", "--enable-active-actions", "--allow-process", "42",
                              "--action-journal", "phase4.bin", "--max-actions", "2",
                              "--analyze", "--recommend", "--processes"};
    check(!parse_options(11, pid_only),
          "PID-only process authorization was accepted");
    const char* invalid[][6] = {
        {"corebalancer", "--samples", "0"},
        {"corebalancer", "--samples", "18446744073709551616"},
        {"corebalancer", "--samples", "-5"},
        {"corebalancer", "--top", "10"},
        {"corebalancer", "--processes", "--top", "101"},
        {"corebalancer", "--processes", "--top", "10x"},
        {"corebalancer", "--processes", "--sort", "pid"},
        {"corebalancer", "--processes", "--sort"},
        {"corebalancer", "--processes", "--processes"},
        {"corebalancer", "--analyze", "--analyze"},
        {"corebalancer", "--analyze", "--top", "5"},
        {"corebalancer", "--recommend"},
        {"corebalancer", "--recommend", "--processes"},
        {"corebalancer", "--analyze", "--recommend", "--recommend"},
        {"corebalancer", "--diagnostics", "--diagnostics"},
        {"corebalancer", "--export-diagnostics"},
        {"corebalancer", "--export-diagnostics", ""},
        {"corebalancer", "--export-diagnostics", "--diagnostics"},
        {"corebalancer", "--export-diagnostics", "first.txt", "--export-diagnostics", "second.txt"},
        {"corebalancer", "--samples", "1", "--samples", "2"},
        {"corebalancer", "--help", "--processes"}
    };
    for (const auto& argv : invalid) {
        int argc = 0;
        while (argc < 6 && argv[argc]) {
            ++argc;
        }
        check(!parse_options(argc, argv), "Invalid CLI input was accepted");
    }
}

struct FakeSession {
    int& live;
    int& closed;
    std::function<void()> load;
    bool close_fails = false;

    FakeSession(int& live_count, int& close_count) : live(live_count), closed(close_count) { ++live; }
    ~FakeSession() { --live; }
    void initialize() { if (load) { load(); } }
    void close()
    {
        if (close_fails) {
            close_fails = false;
            throw std::runtime_error("simulated close failure");
        }
        ++closed;
    }
};

void simulated_lifecycle()
{
    int live = 0;
    int closed = 0;
    const auto factory = [&] { return std::make_unique<FakeSession>(live, closed); };
    MonitorLifecycle<FakeSession> lifecycle;
    check(lifecycle.stop() && lifecycle.stop() && live == 0, "Repeated stop while OFF");
    for (int i = 0; i < 1000; ++i) {
        check(lifecycle.start(factory) && lifecycle.start(factory) && live == 1 &&
              lifecycle.state() == MonitorState::observer, "Repeated start duplicated resources");
        check(lifecycle.stop() && lifecycle.stop() && live == 0 && !lifecycle.observer(),
              "Repeated stop retained resources");
    }
    check(closed == 1000, "Simulated cycles must each release exactly once");

    const bool cancelled = lifecycle.start([&] {
        auto session = factory();
        session->load = [&] {
            check(lifecycle.state() == MonitorState::starting && !lifecycle.observer(), "STARTING visible as active");
            check(!lifecycle.start(factory) && live == 1, "Reentrant start duplicated resources");
            check(!lifecycle.stop() && !lifecycle.stop() && lifecycle.state() == MonitorState::stopping &&
                  live == 1, "Stop during initialization destroyed resources prematurely");
        };
        return session;
    });
    check(!cancelled && lifecycle.state() == MonitorState::off && live == 0 && !lifecycle.failure(),
          "Cancelled initialization did not clean up");

    check(!lifecycle.start([&] {
        auto session = factory();
        session->load = [] { throw std::runtime_error("simulated partial initialization failure"); };
        return session;
    }) && lifecycle.state() == MonitorState::error && live == 0 && lifecycle.failure(),
          "Partial initialization lost diagnostics or leaked resources");
    check(lifecycle.start(factory) && !lifecycle.failure(), "Initialization failure did not permit retry");

    lifecycle.observer()->close_fails = true;
    check(!lifecycle.stop() && lifecycle.state() == MonitorState::error && live == 1 &&
          lifecycle.cleanup_failure() && !lifecycle.start(factory),
          "Cleanup failure falsely reported success or permitted duplicate startup");
    check(lifecycle.stop() && live == 0 && lifecycle.state() == MonitorState::off,
          "Controlled cleanup retry failed");

    check(lifecycle.start(factory), "Could not restart after successful cleanup retry");
    lifecycle.fail(std::make_exception_ptr(std::runtime_error("simulated sampling failure")));
    check(lifecycle.state() == MonitorState::error && lifecycle.failure() && live == 0,
          "Exception during observation did not produce ERROR and clean up");

    try {
        MonitorLifecycle<FakeSession> unwind;
        check(unwind.start(factory), "Could not start scope-unwind test");
        throw "simulated owner failure";
    } catch (const char*) {
        check(live == 0, "Scope unwinding left a live session");
    }
}

void windows_lifecycle()
{
    MonitorLifecycle<MonitoringSession> lifecycle;
    const auto factory = [] { return std::make_unique<MonitoringSession>(true, true); };
    std::size_t denied = 0;
    const HANDLE self = GetCurrentProcess();
    for (int cycle = 1; cycle <= 3; ++cycle) {
        check(lifecycle.start(factory) && lifecycle.start(factory), "Real monitoring did not start");
        const auto* snapshot = lifecycle.observer()->processes();
        check(snapshot && snapshot->enumeration_error == 0 && !snapshot->rows.empty(),
              "Real process enumeration failed during startup");
        denied += snapshot->denied;
        for (const auto& row : snapshot->rows) {
            no_rates(row);
            if (row.access != ProcessAccess::queried) {
                check(!row.creation_100ns && !row.working_set_bytes && !row.private_commit_bytes &&
                      !row.handles, "An unverified row received fabricated metrics");
            }
        }
        const auto* started = lifecycle.observer()->pressure();
        check(started && !started->time && !started->processes &&
              started->resources[index(Resource::cpu)].state == State::unknown,
              "STARTING analyzed the priming sample or restart reused pressure history");
        lifecycle.observer()->collect();
        const auto* observing = lifecycle.observer()->pressure();
        const auto state = observing->resources[index(Resource::cpu)].state;
        check(observing->time && observing->processes && (state == State::unknown || state == State::warming_up),
              "First real observation reused old analysis evidence");
        check(lifecycle.stop() && lifecycle.stop() && lifecycle.state() == MonitorState::off &&
              !lifecycle.observer(), "Real monitoring did not return to OFF");
        DWORD handles = 0;
        check(GetProcessHandleCount(self, &handles) != FALSE, "Could not inspect own handle count");
        std::cout << "  Windows cycle " << cycle << " returned to OFF with " << handles << " handles\n"
                  << std::flush;
    }
    std::cout << "  Access-denied rows across the three real startup snapshots: " << denied << '\n';
}

void windows_decision_lifecycle()
{
    MonitorLifecycle<MonitoringSession> lifecycle;
    for (const bool processes : {false, true, true}) {
        const auto factory = [=] { return std::make_unique<MonitoringSession>(processes, true, true); };
        check(lifecycle.start(factory) && lifecycle.start(factory) && lifecycle.observer(), "Dry-run lifecycle did not start");
        const auto* started = lifecycle.observer()->decision();
        check(started && !started->time && started->recommendation_count == 0 && started->assessed == 0,
              "Live restart reused decision or foreground state");
        lifecycle.observer()->collect();
        const auto* active = lifecycle.observer()->decision();
        check(active && active->time && active->processes_enabled == processes && active->recommendation_count == 0,
              "Live first decision skipped warm-up or process consent");
        check(processes || active->foreground.status == ForegroundStatus::disabled,
              "System-only dry run sampled foreground process information");
        check(lifecycle.stop() && lifecycle.stop() && !lifecycle.observer() && lifecycle.state() == MonitorState::off,
              "Dry-run lifecycle did not cleanly return to OFF");
    }
    bool rejected = false;
    try { MonitoringSession invalid(false, false, true); } catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "Session API allowed decision evaluation without pressure analysis");
}

void run(const char* name, void (*test)())
{
    test();
    std::cout << "PASS " << name << '\n' << std::flush;
}

} // namespace

int main(int argc, char* argv[])
{
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--internal-crash-stage") {
            const int stage = std::atoi(argv[2]);
            ActionJournal journal(std::filesystem::u8path(argv[3]));
            ActionJournalRecord record;
            record.action_id = 7000 + static_cast<std::uint64_t>(stage);
            record.controller_id = 8000;
            record.lease_id = 9000;
            record.pid = 42;
            record.creation_100ns = 1234;
            record.original_priority = 32;
            record.intended_priority = 16384;
            if (stage >= 1) {
                record.sequence = 1;
                record.state = ActionJournalState::prepared;
                journal.append(record);
            }
            if (stage == 2 || stage == 3 || stage >= 4) {
                record.sequence = 2;
                record.state = stage == 2
                    ? ActionJournalState::ambiguous_application
                    : stage == 3
                    ? ActionJournalState::applied_verified
                    : ActionJournalState::applied_verified;
                journal.append(record);
            }
            if (stage >= 5) {
                record.sequence = 3;
                record.state = ActionJournalState::restore_pending;
                journal.append(record);
            }
            if (stage >= 6) {
                record.sequence = 4;
                record.state = ActionJournalState::restored_verified;
                journal.append(record);
            }
            if (stage == 7) {
                std::ofstream interrupted(std::filesystem::u8path(argv[3]),
                                          std::ios::binary | std::ios::app);
                const char partial[] = "interrupted";
                interrupted.write(partial, sizeof(partial) - 1);
                interrupted.close();
            }
            ExitProcess(static_cast<UINT>(100 + stage));
        }
        if (argc == 2 && std::string_view(argv[1]) == "--windows-integration") {
            run("real lifecycle and inaccessible processes", windows_lifecycle);
            std::cout << checks << " Windows integration assertions passed\n" << std::flush;
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--pressure-example") {
            print_pressure_example();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--decision-windows-integration") {
            run("real decision lifecycle and system-only process consent", windows_decision_lifecycle);
            std::cout << checks << " Windows decision lifecycle assertions passed\n" << std::flush;
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--decision-example") {
            print_decision_example();
            return 0;
        }
        if (argc != 1) {
            return 2;
        }
        run("PID identity, disappearance, access denial and missing baselines", process_identity);
        run("CPU/I/O normalization, invalid intervals and large counters", invalid_and_large_deltas);
        run("ranking ties, unavailable values and empty inputs", ranking);
        run("CLI options", command_line);
        run("simulated lifecycle and cleanup", simulated_lifecycle);
        std::cout << checks << " regression assertions passed across 5 suites\n";
        run_pressure_tests();
        run_decision_tests();
        run_reliability_tests();
        run_phase4_tests();
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
