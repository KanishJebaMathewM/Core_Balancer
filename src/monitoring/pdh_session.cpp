#include "pdh_session.h"

#include <pdhmsg.h>

#include <cmath>

namespace corebalancer {

PdhSession::PdhSession()
{
    PDH_HQUERY query = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS) {
        query_ = query;
    }
}

PdhSession::~PdhSession()
{
    close();
}

PDH_STATUS PdhSession::close() noexcept
{
    if (!query_) {
        return ERROR_SUCCESS;
    }
    const PDH_STATUS status = PdhCloseQuery(query_);
    if (status == ERROR_SUCCESS) {
        query_ = nullptr;
        current_ = false;
        rate_ready_ = false;
    }
    return status;
}

PdhSession::Counter PdhSession::add(const wchar_t* english_path) const
{
    Counter counter = nullptr;
    if (query_ && PdhAddEnglishCounterW(query_, english_path, 0, &counter) == ERROR_SUCCESS) {
        return counter;
    }
    return nullptr;
}

void PdhSession::collect()
{
    const bool previous = current_;
    current_ = query_ && PdhCollectQueryData(query_) == ERROR_SUCCESS;
    rate_ready_ = previous && current_;
}

std::optional<double> PdhSession::gauge(Counter counter) const
{
    PDH_FMT_COUNTERVALUE value{};
    if (!current_ || !counter ||
        PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100,
                                   nullptr, &value) != ERROR_SUCCESS) {
        return std::nullopt;
    }

    if ((value.CStatus != PDH_CSTATUS_VALID_DATA && value.CStatus != PDH_CSTATUS_NEW_DATA) ||
        !std::isfinite(value.doubleValue) || value.doubleValue < 0.0) {
        return std::nullopt;
    }
    return value.doubleValue;
}

std::optional<double> PdhSession::rate(Counter counter) const
{
    return rate_ready_ ? gauge(counter) : std::nullopt;
}

} // namespace corebalancer
