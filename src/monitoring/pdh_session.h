#pragma once

#include <windows.h>
#include <pdh.h>

#include <optional>

namespace corebalancer {

class PdhSession {
public:
    using Counter = PDH_HCOUNTER;

    PdhSession();
    ~PdhSession();
    PdhSession(const PdhSession&) = delete;
    PdhSession& operator=(const PdhSession&) = delete;

    PDH_STATUS close() noexcept;
    Counter add(const wchar_t* english_path) const;
    void collect();
    std::optional<double> gauge(Counter counter) const;
    std::optional<double> rate(Counter counter) const;

private:
    PDH_HQUERY query_ = nullptr;
    bool current_ = false;
    bool rate_ready_ = false;
};

} // namespace corebalancer
