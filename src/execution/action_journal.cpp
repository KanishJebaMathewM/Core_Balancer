#include "action_journal.h"

#include <array>
#include <fstream>
#include <mutex>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

namespace corebalancer {
namespace {

constexpr std::uint32_t journal_magic = 0x434A4243u;
constexpr std::uint32_t journal_version = 2;
constexpr std::size_t journal_record_size = 256;

void write_u32(std::array<unsigned char, journal_record_size>& bytes, std::size_t offset, std::uint32_t value)
{
    for (std::size_t i = 0; i < 4; ++i) {
        bytes[offset + i] = static_cast<unsigned char>(value >> (i * 8));
    }
}

void write_u64(std::array<unsigned char, journal_record_size>& bytes, std::size_t offset, std::uint64_t value)
{
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[offset + i] = static_cast<unsigned char>(value >> (i * 8));
    }
}

std::uint32_t read_u32(const unsigned char* bytes, std::size_t offset)
{
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(bytes[offset + i]) << (i * 8);
    }
    return value;
}

std::uint64_t read_u64(const unsigned char* bytes, std::size_t offset)
{
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(bytes[offset + i]) << (i * 8);
    }
    return value;
}

std::uint32_t crc32(const unsigned char* data, std::size_t size) noexcept
{
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

struct RecordBytes {
    std::array<unsigned char, journal_record_size> bytes{};
};

RecordBytes encode(const ActionJournalRecord& record)
{
    RecordBytes encoded;
    write_u32(encoded.bytes, 0, journal_magic);
    write_u32(encoded.bytes, 4, journal_version);
    write_u64(encoded.bytes, 8, record.sequence);
    write_u64(encoded.bytes, 16, record.action_id);
    write_u64(encoded.bytes, 24, record.controller_id);
    write_u64(encoded.bytes, 32, record.lease_id);
    write_u64(encoded.bytes, 40, record.created_unix_ms);
    write_u64(encoded.bytes, 48, record.updated_unix_ms);
    write_u64(encoded.bytes, 56, record.expires_unix_ms);
    write_u32(encoded.bytes, 64, record.pid);
    write_u64(encoded.bytes, 68, record.creation_100ns);
    write_u32(encoded.bytes, 76, record.original_priority);
    write_u32(encoded.bytes, 80, record.intended_priority);
    write_u32(encoded.bytes, 84, record.observed_priority);
    write_u32(encoded.bytes, 88, static_cast<std::uint32_t>(record.state));
    const auto crc = crc32(encoded.bytes.data(), journal_record_size - 4);
    write_u32(encoded.bytes, journal_record_size - 4, crc);
    return encoded;
}

bool decode(const std::array<unsigned char, journal_record_size>& bytes, ActionJournalRecord& record)
{
    if (read_u32(bytes.data(), 0) != journal_magic ||
        read_u32(bytes.data(), 4) != journal_version ||
        read_u32(bytes.data(), journal_record_size - 4) !=
            crc32(bytes.data(), journal_record_size - 4)) {
        return false;
    }
    record.sequence = read_u64(bytes.data(), 8);
    record.action_id = read_u64(bytes.data(), 16);
    record.controller_id = read_u64(bytes.data(), 24);
    record.lease_id = read_u64(bytes.data(), 32);
    record.created_unix_ms = read_u64(bytes.data(), 40);
    record.updated_unix_ms = read_u64(bytes.data(), 48);
    record.expires_unix_ms = read_u64(bytes.data(), 56);
    record.pid = read_u32(bytes.data(), 64);
    record.creation_100ns = read_u64(bytes.data(), 68);
    record.original_priority = read_u32(bytes.data(), 76);
    record.intended_priority = read_u32(bytes.data(), 80);
    record.observed_priority = read_u32(bytes.data(), 84);
    const auto state = read_u32(bytes.data(), 88);
    if (state > static_cast<std::uint32_t>(ActionJournalState::cancelled)) {
        return false;
    }
    record.state = static_cast<ActionJournalState>(state);
    return true;
}

#ifdef _WIN32
std::uint64_t hash_path(const std::filesystem::path& path)
{
    std::uint64_t hash = 14695981039346656037ull;
    for (const wchar_t character : path.wstring()) {
        hash ^= static_cast<std::uint64_t>(character);
        hash *= 1099511628211ull;
    }
    return hash;
}
#endif

class JournalLock {
public:
    explicit JournalLock(const std::filesystem::path& path)
    {
#ifdef _WIN32
        const auto hash = hash_path(path);
        wchar_t name[96]{};
        swprintf(name, 96, L"Local\\CoreBalancer.ActionJournal.%016llx",
                 static_cast<unsigned long long>(hash));
        mutex_ = CreateMutexW(nullptr, FALSE, name);
        if (mutex_) {
            acquired_ = WaitForSingleObject(mutex_, INFINITE) == WAIT_OBJECT_0 ||
                        WaitForSingleObject(mutex_, 0) == WAIT_ABANDONED;
        }
#else
        fallback().lock();
        acquired_ = true;
#endif
    }

    ~JournalLock()
    {
#ifdef _WIN32
        if (acquired_) { ReleaseMutex(mutex_); }
        if (mutex_) { CloseHandle(mutex_); }
#else
        if (acquired_) { fallback().unlock(); }
#endif
    }

    bool acquired() const noexcept { return acquired_; }

private:
    static std::mutex& fallback()
    {
        static std::mutex mutex;
        return mutex;
    }
#ifdef _WIN32
    HANDLE mutex_ = nullptr;
#endif
    bool acquired_ = false;
};

bool valid_transition(ActionJournalState before, ActionJournalState after) noexcept
{
    if (before == after) { return false; }
    switch (before) {
    case ActionJournalState::prepared:
        return after == ActionJournalState::applied_verified ||
               after == ActionJournalState::ambiguous_application ||
               after == ActionJournalState::invalidated ||
               after == ActionJournalState::unresolved ||
               after == ActionJournalState::terminal_failure ||
               after == ActionJournalState::cancelled;
    case ActionJournalState::applied_verified:
        return after == ActionJournalState::restore_pending ||
               after == ActionJournalState::restored_verified ||
               after == ActionJournalState::ambiguous_application ||
               after == ActionJournalState::invalidated ||
               after == ActionJournalState::unresolved ||
               after == ActionJournalState::terminal_failure ||
               after == ActionJournalState::cancelled;
    case ActionJournalState::restore_pending:
        return after == ActionJournalState::restored_verified ||
               after == ActionJournalState::invalidated ||
               after == ActionJournalState::unresolved ||
               after == ActionJournalState::terminal_failure ||
               after == ActionJournalState::cancelled;
    case ActionJournalState::ambiguous_application:
        return after == ActionJournalState::restore_pending ||
               after == ActionJournalState::restored_verified ||
               after == ActionJournalState::invalidated ||
               after == ActionJournalState::unresolved ||
               after == ActionJournalState::terminal_failure ||
               after == ActionJournalState::cancelled;
    default:
        return false;
    }
}

} // namespace

ActionJournal::ActionJournal(std::filesystem::path path, std::size_t max_records)
    : path_(std::move(path)), max_records_(max_records)
{}

ActionJournalRecovery ActionJournal::recover()
{
    JournalLock lock(path_);
    ActionJournalRecovery recovery;
    if (!lock.acquired()) { return recovery; }
    std::ifstream file(path_, std::ios::binary);
    if (!file) { return recovery; }
    std::array<unsigned char, journal_record_size> bytes{};
    while (file.read(reinterpret_cast<char*>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()))) {
        ActionJournalRecord record;
        if (!decode(bytes, record)) {
            ++recovery.corrupted_tail_records;
            break;
        }
        recovery.records.push_back(record);
        if (record.sequence >= recovery.next_sequence) {
            recovery.next_sequence = record.sequence + 1;
        }
    }
    if (file.gcount() != 0) {
        ++recovery.corrupted_tail_records;
    }
    return recovery;
}

ActionJournalRecovery ActionJournal::reconcile()
{
    auto recovery = recover();
    std::array<std::uint64_t, 11> counts{};
    std::vector<std::uint64_t> rollback;
    std::vector<std::uint64_t> unresolved;
    std::array<std::uint64_t, 4096> last_action_ids{};
    std::size_t last_action_count = 0;
    for (const auto& record : recovery.records) {
        const auto state = static_cast<std::size_t>(record.state);
        if (state < counts.size()) { ++counts[state]; }
        bool seen = false;
        for (std::size_t i = 0; i < last_action_count; ++i) {
            if (last_action_ids[i] == record.action_id) { seen = true; break; }
        }
        if (!seen && last_action_count < last_action_ids.size()) {
            last_action_ids[last_action_count++] = record.action_id;
        }
    }
    recovery.state_counts = counts;
    for (std::size_t i = 0; i < last_action_count; ++i) {
        const auto action_id = last_action_ids[i];
        ActionJournalState final_state = ActionJournalState::prepared;
        bool found = false;
        for (const auto& record : recovery.records) {
            if (record.action_id == action_id) {
                final_state = record.state;
                found = true;
            }
        }
        if (!found) { continue; }
        if (final_state == ActionJournalState::applied_verified ||
            final_state == ActionJournalState::ambiguous_application ||
            final_state == ActionJournalState::restore_pending) {
            rollback.push_back(action_id);
        }
        if (final_state == ActionJournalState::unresolved) {
            unresolved.push_back(action_id);
        }
    }
    recovery.rollback_action_ids = std::move(rollback);
    recovery.unresolved_action_ids = std::move(unresolved);
    return recovery;
}

bool ActionJournal::append(const ActionJournalRecord& record)
{
    if (record.sequence == 0 || record.action_id == 0 ||
        record.controller_id == 0 || record.lease_id == 0) {
        return false;
    }
    JournalLock lock(path_);
    if (!lock.acquired()) { return false; }

    ActionJournalRecovery recovery;
    std::ifstream existing(path_, std::ios::binary);
    if (existing) {
        std::array<unsigned char, journal_record_size> bytes{};
        while (existing.read(reinterpret_cast<char*>(bytes.data()),
                             static_cast<std::streamsize>(bytes.size()))) {
            ActionJournalRecord previous;
            if (!decode(bytes, previous)) { return false; }
            recovery.records.push_back(previous);
            if (previous.sequence >= recovery.next_sequence) {
                recovery.next_sequence = previous.sequence + 1;
            }
        }
        if (existing.gcount() != 0) { return false; }
    }
    if (record.sequence != recovery.next_sequence) { return false; }
    for (const auto& previous : recovery.records) {
        if (previous.action_id == record.action_id &&
            previous.sequence == record.sequence &&
            previous.state == record.state) {
            return false;
        }
    }
    bool found_action = false;
    ActionJournalState previous_state = ActionJournalState::prepared;
    for (const auto& previous : recovery.records) {
        if (previous.action_id == record.action_id) {
            previous_state = previous.state;
            found_action = true;
        }
    }
    if (found_action) {
        if (!valid_transition(previous_state, record.state)) { return false; }
    } else if (record.state != ActionJournalState::prepared &&
               record.state != ActionJournalState::rejected) {
        return false;
    }

    std::error_code ignored;
    if (path_.has_parent_path()) {
        std::filesystem::create_directories(path_.parent_path(), ignored);
        if (ignored) { return false; }
    }
#ifdef _WIN32
    const HANDLE file = CreateFileW(path_.c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                                    FILE_SHARE_READ | FILE_SHARE_DELETE,
                                    nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { return false; }
    const auto encoded = encode(record);
    DWORD written = 0;
    const BOOL write_ok = WriteFile(file, encoded.bytes.data(),
                                    static_cast<DWORD>(encoded.bytes.size()), &written, nullptr);
    const BOOL flush_ok = write_ok && written == encoded.bytes.size()
        ? FlushFileBuffers(file) : FALSE;
    CloseHandle(file);
    return write_ok && written == encoded.bytes.size() && flush_ok;
#else
    std::ofstream file(path_, std::ios::binary | std::ios::app);
    if (!file) { return false; }
    const auto encoded = encode(record);
    file.write(reinterpret_cast<const char*>(encoded.bytes.data()),
               static_cast<std::streamsize>(encoded.bytes.size()));
    file.flush();
    return static_cast<bool>(file);
#endif
}

bool ActionJournal::compact()
{
    JournalLock lock(path_);
    if (!lock.acquired()) { return false; }

    const auto recovery = [&]() {
        ActionJournalRecovery result;
        std::ifstream file(path_, std::ios::binary);
        if (!file) { return result; }
        std::array<unsigned char, journal_record_size> bytes{};
        while (file.read(reinterpret_cast<char*>(bytes.data()),
                         static_cast<std::streamsize>(bytes.size()))) {
            ActionJournalRecord record;
            if (!decode(bytes, record)) {
                ++result.corrupted_tail_records;
                break;
            }
            result.records.push_back(record);
        }
        if (file.gcount() != 0) { ++result.corrupted_tail_records; }
        return result;
    }();
    if (recovery.corrupted_tail_records != 0) { return false; }
    if (recovery.records.empty()) { return true; }

    std::vector<ActionJournalRecord> retained = recovery.records;
    if (retained.size() > max_records_) {
        retained.erase(retained.begin(),
                       retained.end() - static_cast<std::ptrdiff_t>(max_records_));
    }
#ifdef _WIN32
    const auto temp = std::filesystem::path(path_.wstring() + L".compact.tmp");
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_DELETE,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { return false; }
    bool complete = true;
    for (const auto& record : retained) {
        const auto encoded = encode(record);
        DWORD written = 0;
        if (!WriteFile(file, encoded.bytes.data(),
                       static_cast<DWORD>(encoded.bytes.size()), &written, nullptr) ||
            written != encoded.bytes.size()) {
            complete = false;
            break;
        }
    }
    if (complete) { complete = FlushFileBuffers(file) == TRUE; }
    CloseHandle(file);
    if (!complete) { return false; }
    if (!ReplaceFileW(path_.c_str(), temp.c_str(), nullptr,
                      REPLACEFILE_WRITE_THROUGH | REPLACEFILE_IGNORE_MERGE_ERRORS,
                      nullptr, nullptr)) {
        return false;
    }
    return true;
#else
    const auto temp = std::filesystem::path(path_.string() + ".compact.tmp");
    std::ofstream file(temp, std::ios::binary | std::ios::trunc);
    if (!file) { return false; }
    for (const auto& record : retained) {
        const auto encoded = encode(record);
        file.write(reinterpret_cast<const char*>(encoded.bytes.data()),
                   static_cast<std::streamsize>(encoded.bytes.size()));
    }
    file.flush();
    if (!file) { return false; }
    std::error_code ignored;
    std::filesystem::rename(temp, path_, ignored);
    return !ignored;
#endif
}

const std::filesystem::path& ActionJournal::path() const noexcept
{
    return path_;
}

} // namespace corebalancer
