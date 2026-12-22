#include "priority_lease.h"

#include <bitset>
#include <iostream>
#include <random>
#include <stdexcept>

namespace corebalancer::lease_test {
namespace {

using namespace std::chrono_literals;
constexpr Identity subject{120, 330};
constexpr LeaseClock::time_point beginning{};
std::uint64_t checks = 0;

void check(bool condition, const char* diagnostic)
{
    ++checks;
    if (!condition) { throw std::runtime_error(diagnostic); }
}

SafetyContext safe(LeaseClock::time_point time)
{
    return {true, time, ForegroundCheck::excluded};
}

class Fake final : public PriorityBackend {
public:
    Identity identity = subject;
    Priority priority = Priority::normal;
    bool alive = true;
    bool fail_apply = false;
    bool fail_restore = false;
    bool accept_apply_without_effect = false;
    bool accept_restore_without_effect = false;
    bool external_change_before_restore = false;
    std::bitset<64> failed_queries;
    std::size_t probes = 0;
    std::size_t writes = 0;
    std::size_t lowered = 0;
    std::size_t restored = 0;

    Probe inspect() noexcept override
    {
        const auto attempt = ++probes;
        if (!alive) { return {ProbeStatus::exited, {}, Priority::other, 0}; }
        if (attempt < failed_queries.size() && failed_queries[attempt]) {
            return {ProbeStatus::query_failed, {}, Priority::other, 91};
        }
        return {ProbeStatus::available, identity, priority, 0};
    }

    WriteResult write_if(Priority expected, Priority replacement) noexcept override
    {
        ++writes;
        const bool apply = replacement == Priority::below_normal;
        if (!apply && external_change_before_restore) { priority = Priority::other; }
        if (!alive || !(identity == subject) || priority != expected || (apply ? fail_apply : fail_restore)) {
            return {false, 92};
        }
        if (apply ? accept_apply_without_effect : accept_restore_without_effect) { return {true, 0}; }
        priority = replacement;
        if (apply) { ++lowered; } else { ++restored; }
        return {true, 0};
    }
};

void expiry_and_idempotency()
{
    Fake fake;
    PriorityLease lease(fake, subject);
    check(lease.start(beginning, 5s, safe(beginning)) && lease.result().original == Priority::normal &&
          lease.result().applied == Priority::below_normal, "Expected normal-to-below-normal application was not verified");
    check(!lease.start(beginning, 5s, safe(beginning)) && fake.writes == 1, "Duplicate start wrote priority again");
    for (int i = 1; i <= 10; ++i) {
        const auto now = beginning + i * 500ms;
        lease.tick(now, safe(now));
        check(fake.writes == (i == 10 ? 2u : 1u), "Lease wrote early or missed expiry");
    }
    check(lease.result().state == LeaseState::restored && lease.result().stop == StopCause::expired &&
          lease.result().restored == Priority::normal && fake.priority == Priority::normal,
          "Expiry failed to verify conditional restoration");
    lease.cancel(StopCause::cancelled);
    lease.tick(beginning + 20s, safe(beginning + 20s));
    check(fake.writes == 2, "Repeated cleanup rewrote a restored worker");

    Fake raii;
    try {
        PriorityLease guarded(raii, subject);
        check(guarded.start(beginning, 5s, safe(beginning)), "RAII fixture never became active");
        throw std::runtime_error("injected controller exception");
    } catch (const std::runtime_error&) {
        check(raii.priority == Priority::normal && raii.writes == 2 && raii.restored == 1,
              "Controller exception escaped restoration or repeated a write");
    }
    Fake cancel;
    PriorityLease cancelled(cancel, subject);
    cancelled.start(beginning, 5s, safe(beginning));
    cancelled.cancel(StopCause::cancelled);
    cancelled.cancel(StopCause::controller_shutdown);
    check(cancelled.result().stop == StopCause::cancelled && cancel.restored == 1, "Cancellation was not idempotent");
}

void disqualifying_conditions()
{
    for (const auto stop : {StopCause::observation_gap, StopCause::monitoring_off, StopCause::stale_foreground,
                            StopCause::foreground_changed}) {
        Fake fake;
        PriorityLease lease(fake, subject);
        check(lease.start(beginning, 5s, safe(beginning)), "Safety fixture did not start");
        const auto now = beginning + (stop == StopCause::observation_gap ? 1500ms : 100ms);
        auto context = safe(now);
        if (stop == StopCause::monitoring_off) { context.monitoring = false; }
        if (stop == StopCause::stale_foreground) { context.measured_at.reset(); }
        if (stop == StopCause::foreground_changed) { context.foreground = ForegroundCheck::protected_process; }
        lease.tick(now, context);
        check(lease.result().state == LeaseState::restored && lease.result().stop == stop && fake.restored == 1,
              "A safety loss did not stop and restore the live lease");
    }

    Fake fake;
    PriorityLease stale(fake, subject);
    check(!stale.start(beginning, 5s, {true, beginning - 500ms, ForegroundCheck::excluded}) && fake.writes == 0,
          "Stale foreground allowed application");
    PriorityLease off(fake, subject);
    check(!off.start(beginning, 5s, {false, beginning, ForegroundCheck::excluded}) && fake.writes == 0,
          "OFF allowed a new lease");
    PriorityLease long_lease(fake, subject);
    check(!long_lease.start(beginning, 11s, safe(beginning)) && fake.writes == 0, "Unbounded lease accepted");
    PriorityLease overflow(fake, subject);
    check(!overflow.start(LeaseClock::time_point::max(), 1s, safe(LeaseClock::time_point::max())) && fake.writes == 0,
          "Clock overflow allowed a lease");
    fake.priority = Priority::other;
    PriorityLease unexpected(fake, subject);
    check(!unexpected.start(beginning, 5s, safe(beginning)) && unexpected.result().failure == Failure::unexpected_original &&
          fake.writes == 0, "An unexpected original priority was overridden");
    fake.priority = Priority::normal;
    fake.identity.creation += 1;
    PriorityLease replacement(fake, subject);
    check(!replacement.start(beginning, 5s, safe(beginning)) && replacement.result().failure == Failure::identity &&
          fake.writes == 0, "A replacement process accepted an old PID lease");
}

void failure_paths()
{
    for (int fault = 0; fault < 11; ++fault) {
        Fake fake;
        if (fault == 0) { fake.failed_queries.set(1); }
        if (fault == 1) { fake.fail_apply = true; }
        if (fault == 2) { fake.failed_queries.set(2); }
        if (fault == 3) { fake.accept_apply_without_effect = true; }
        if (fault == 4) { fake.fail_restore = true; }
        if (fault == 5) { fake.failed_queries.set(4); }
        if (fault == 6) { fake.accept_restore_without_effect = true; }
        if (fault == 7) { fake.external_change_before_restore = true; }
        PriorityLease lease(fake, subject);
        const auto started = lease.start(beginning, 5s, safe(beginning));
        if (fault == 8) { fake.alive = false; }
        if (fault == 9) { fake.identity.creation += 1; }
        if (fault == 10) { fake.priority = Priority::other; }
        lease.cancel(StopCause::monitoring_off);
        const auto& result = lease.result();
        check(started == (fault >= 4) && result.state != LeaseState::active, "Failure injection leaked an active state");
        check((result.restored == Priority::normal) == (fault == 2), "Failed or unowned restoration was marked verified");
        check(fake.restored == (fault == 2 || fault == 5 ? 1u : 0u), "Wrong identity or external priority was restored");
        if (fault == 2) {
            check(!result.applied && result.failure == Failure::apply_verification && result.stop == StopCause::unverified_application,
                  "Rollback after partial application was misreported as an active verified lease");
        }
        if (fault == 5 || fault == 6) {
            check(result.failure == Failure::restore_verification, "Write acceptance substituted for a restoration readback");
        }
        if (fault == 7 || fault == 10) { check(fake.priority == Priority::other, "An external priority change was overwritten"); }
        const auto before = fake.writes;
        lease.cancel(StopCause::controller_shutdown);
        check(fake.writes == before, "Terminal failure retried a mutating step");
    }

    Fake lost_query;
    PriorityLease lease(lost_query, subject);
    lease.start(beginning, 5s, safe(beginning));
    lost_query.failed_queries.set(3);
    lost_query.failed_queries.set(4);
    lease.tick(beginning + 100ms, safe(beginning + 100ms));
    check(lease.result().state == LeaseState::failed && lease.result().failure == Failure::query &&
          !lease.result().restored && lost_query.writes == 1, "Repeated query failure triggered a blind rollback");
}

void randomized_transitions()
{
    std::mt19937 rng(0x4A0'2501u);
    for (int i = 0; i < 100'000; ++i) {
        const auto path = rng() % 10;
        Fake fake;
        PriorityLease lease(fake, subject);
        auto context = safe(beginning);
        if (path == 0) { context.foreground = ForegroundCheck::unknown; }
        if (path == 1) { fake.identity.creation += 1; }
        if (path == 2) { fake.fail_apply = true; }
        const bool started = lease.start(beginning, 5s, context);
        check(started == (path >= 3), "Independent preflight model rejected start result");
        const auto now = beginning + 100ms;
        if (path == 3) { fake.priority = Priority::other; }
        if (path == 4) { fake.alive = false; }
        if (path == 5) { fake.identity.creation += 1; }
        if (path == 6) { fake.fail_restore = true; }
        if (path == 7) { lease.tick(now, {false, now, ForegroundCheck::excluded}); }
        if (path == 8) { lease.tick(now, {true, now, ForegroundCheck::protected_process}); }
        if (path == 9) { lease.tick(beginning + 1300ms, safe(beginning + 1300ms)); }
        lease.cancel(StopCause::controller_shutdown);
        check(fake.lowered == (path >= 3 ? 1u : 0u) && fake.restored == (path >= 7 ? 1u : 0u) &&
              fake.writes <= 2 && (path != 3 || fake.priority == Priority::other),
              "Independent write model rejected a priority transition");
        check((lease.result().restored == Priority::normal) == (path >= 7) && lease.result().state != LeaseState::active,
              "Unverified or stale data authorized a rollback claim");
    }
}

} // namespace

void run_synthetic_lease_tests()
{
    expiry_and_idempotency();
    disqualifying_conditions();
    failure_paths();
    randomized_transitions();
    std::cout << checks << " synthetic lease assertions passed across 4 suites, including 100000 fixed-seed lease scenarios\n"
              << std::flush;
}

} // namespace corebalancer::lease_test
