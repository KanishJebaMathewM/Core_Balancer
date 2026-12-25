#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace corebalancer {

enum class ActionJournalState {
    prepared,
    applied_verified,
    ambiguous_application,
    restore_pending,
    restored_verified,
    invalidated,
    unresolved,
    terminal_failure,
    rejected,
    cancelled
};

struct ActionJournalRecord {
    std::uint64_t sequence = 0;
    std::uint64_t action_id = 0;
    std::uint64_t controller_id = 0;
    std::uint64_t lease_id = 0;
    std::uint64_t created_unix_ms = 0;
    std::uint64_t updated_unix_ms = 0;
    std::uint64_t expires_unix_ms = 0;
    std::uint32_t pid = 0;
    std::uint64_t creation_100ns = 0;
    std::uint32_t original_priority = 0;
    std::uint32_t intended_priority = 0;
    std::uint32_t observed_priority = 0;
    ActionJournalState state = ActionJournalState::prepared;
};

struct ActionJournalRecovery {
    std::vector<ActionJournalRecord> records;
    std::uint64_t next_sequence = 1;
    std::uint64_t corrupted_tail_records = 0;
    std::array<std::uint64_t, 11> state_counts{};
    std::vector<std::uint64_t> rollback_action_ids;
    std::vector<std::uint64_t> unresolved_action_ids;
    std::vector<std::uint64_t> duplicate_action_ids;
};

class ActionJournal {
public:
    static constexpr std::size_t default_max_records = 4096;

    ActionJournal(std::filesystem::path path, std::size_t max_records = default_max_records);

    ActionJournalRecovery recover();
    ActionJournalRecovery reconcile();
    bool append(const ActionJournalRecord& record);
    bool compact();
    const std::filesystem::path& path() const noexcept;

private:
    std::filesystem::path path_;
    std::size_t max_records_;
};

} // namespace corebalancer
