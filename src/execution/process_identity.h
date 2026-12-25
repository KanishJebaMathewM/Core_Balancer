#pragma once

#include <cstdint>
#include <optional>

namespace corebalancer {

enum class ProcessIdentityStatus { available, exited, denied, identity_mismatch };

struct StableProcessIdentity {
    std::uint32_t pid = 0;
    std::uint64_t creation_100ns = 0;
};

struct ProcessIdentityProbe {
    ProcessIdentityStatus status = ProcessIdentityStatus::denied;
    StableProcessIdentity identity{};
    std::uint32_t windows_error = 0;
};

class StableProcessHandle {
public:
    StableProcessHandle() noexcept = default;
    ~StableProcessHandle();
    StableProcessHandle(const StableProcessHandle&) = delete;
    StableProcessHandle& operator=(const StableProcessHandle&) = delete;
    StableProcessHandle(StableProcessHandle&& other) noexcept;
    StableProcessHandle& operator=(StableProcessHandle&& other) noexcept;

    static StableProcessHandle open(std::uint32_t pid) noexcept;
    bool valid() const noexcept;
    ProcessIdentityProbe inspect() noexcept;
    std::uint32_t pid() const noexcept;
    ProcessIdentityProbe inspect_expected(std::uint64_t creation_100ns) noexcept;

private:
    StableProcessHandle(void* handle, std::uint32_t pid) noexcept;
    void* handle_ = nullptr;
    std::uint32_t pid_ = 0;
};

class ProcessIdentityVerifier {
public:
    virtual ~ProcessIdentityVerifier() = default;
    virtual ProcessIdentityProbe inspect(std::uint32_t pid) noexcept = 0;
};

} // namespace corebalancer
