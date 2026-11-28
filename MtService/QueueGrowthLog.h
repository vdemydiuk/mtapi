#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <utility>

#include "Logger.h"

// Logs when an event queue grows, before it is full and starts dropping events: while it fills,
// the client already receives events late.
// - A warning when the queue reaches HighWaterMark, with the number of queued events.
// - When the queue goes back under LowWaterMark, a line with the peak size it reached.
// The queue size goes up and down constantly in backtests without tick locking. To avoid
// flooding the log, a new warning needs the queue to have gone under LowWaterMark first, and
// warnings are logged at most once per MinWarningInterval(); the growths in between are counted
// and reported with the next warning.
// Not thread-safe: the owner calls it under the lock that guards its queue.
class QueueGrowthLog
{
public:
    static constexpr std::size_t HighWaterMark = 1000;
    static constexpr std::size_t LowWaterMark = 100;
    static std::chrono::seconds MinWarningInterval() { return std::chrono::seconds(10); }

    // queue_name is used in log lines, e.g. "expert 5: event queue".
    QueueGrowthLog(Logger& log, std::string queue_name)
        : log_(log)
        , queue_name_(std::move(queue_name))
    {
    }

    // Call after the queue size changed.
    void Update(std::size_t size)
    {
        if (!high_)
        {
            if (size < HighWaterMark)
                return;

            high_ = true;
            peak_ = size;

            const auto now = std::chrono::steady_clock::now();
            logged_ = last_warning_ == std::chrono::steady_clock::time_point{} || now - last_warning_ >= MinWarningInterval();
            if (!logged_)
            {
                ++suppressed_;
                return;
            }

            last_warning_ = now;
            if (suppressed_ > 0)
                log_.Warning("%s: %zu events are queued, events are produced faster than they are sent "
                    "(the queue also grew past %zu events %zu more times since the last warning, peak %zu).",
                    queue_name_.c_str(), size, HighWaterMark, suppressed_, suppressed_peak_);
            else
                log_.Warning("%s: %zu events are queued, events are produced faster than they are sent.",
                    queue_name_.c_str(), size);
            suppressed_ = 0;
            suppressed_peak_ = 0;
            return;
        }

        if (size > peak_)
            peak_ = size;

        if (size >= LowWaterMark)
            return;

        high_ = false;
        if (logged_)
            log_.Info("%s: back to %zu queued events, peak was %zu.", queue_name_.c_str(), size, peak_);
        else if (peak_ > suppressed_peak_)
            suppressed_peak_ = peak_;
    }

private:
    Logger& log_;
    std::string queue_name_;

    bool high_ = false;            // the queue reached HighWaterMark and has not gone under LowWaterMark since
    bool logged_ = false;          // the warning of the current growth was logged
    std::size_t peak_ = 0;         // peak size of the current growth
    std::size_t suppressed_ = 0;   // growths not logged since the last warning
    std::size_t suppressed_peak_ = 0;
    std::chrono::steady_clock::time_point last_warning_{};
};
