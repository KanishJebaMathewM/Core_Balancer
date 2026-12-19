#pragma once

#include <exception>
#include <memory>
#include <stdexcept>

namespace corebalancer {

enum class MonitorState { off, starting, observer, stopping, error };

// The owner calls this controller synchronously. A stop requested from initialize()
// takes effect once initialization returns control to start().
template <typename Session>
class MonitorLifecycle {
public:
    MonitorLifecycle() = default;
    ~MonitorLifecycle() { stop(); }
    MonitorLifecycle(const MonitorLifecycle&) = delete;
    MonitorLifecycle& operator=(const MonitorLifecycle&) = delete;

    MonitorState state() const noexcept { return state_; }
    std::exception_ptr failure() const noexcept { return failure_; }
    std::exception_ptr cleanup_failure() const noexcept { return cleanup_failure_; }
    Session* observer() noexcept { return state_ == MonitorState::observer ? session_.get() : nullptr; }

    template <typename Factory>
    bool start(Factory&& create)
    {
        if (state_ == MonitorState::observer) {
            return true;
        }
        if (state_ == MonitorState::starting || state_ == MonitorState::stopping || session_) {
            return false;
        }

        state_ = MonitorState::starting;
        failure_ = nullptr;
        cleanup_failure_ = nullptr;
        try {
            session_ = create();
            if (!session_) {
                throw std::runtime_error("Monitoring session was not created");
            }
            if (state_ == MonitorState::starting) {
                session_->initialize();
            }
            if (state_ == MonitorState::starting) {
                state_ = MonitorState::observer;
                return true;
            }
            release(MonitorState::off);
        } catch (...) {
            failure_ = std::current_exception();
            release(MonitorState::error);
        }
        return false;
    }

    bool stop() noexcept
    {
        if (state_ == MonitorState::starting) {
            state_ = MonitorState::stopping;
            return false;
        }
        if (state_ == MonitorState::stopping) {
            return false;
        }
        if (!session_) {
            state_ = MonitorState::off;
            return true;
        }
        return release(MonitorState::off);
    }

    void fail(std::exception_ptr failure) noexcept
    {
        if (state_ == MonitorState::observer) {
            failure_ = failure;
            release(MonitorState::error);
        }
    }

private:
    bool release(MonitorState final_state) noexcept
    {
        state_ = MonitorState::stopping;
        try {
            if (session_) {
                session_->close();
                session_.reset();
            }
            state_ = final_state;
            return true;
        } catch (...) {
            cleanup_failure_ = std::current_exception();
            state_ = MonitorState::error;
            return false;
        }
    }

    MonitorState state_ = MonitorState::off;
    std::unique_ptr<Session> session_;
    std::exception_ptr failure_;
    std::exception_ptr cleanup_failure_;
};

} // namespace corebalancer
