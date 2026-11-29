#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <utility>

#include "Logger.h"

// Logs the state of a bounded event queue without flooding the log. In backtests without tick
// locking the queue fills, overflows and drains every few seconds, and drops tens of thousands
// of events per second.
//
// Growth (before the queue is full, while the client already receives events late):
// - A warning when the queue reaches HighWaterMark, with the number of queued events.
// - When the queue goes back under LowWaterMark, a line with the peak size it reached.
// A new warning needs the queue to have gone under LowWaterMark first, and is logged at most
// once per ReportInterval(); the growths in between are counted and reported with the next one.
//
// Overflow:
// - A warning when an overflow starts dropping events (an overflow ends when the queue goes under
//   LowWaterMark), at most once per ReportInterval(); then at most one line per ReportInterval()
//   with the number of events dropped since the previous line. A count not reported yet is logged as soon as ReportInterval() has
//   passed and the queue size changes, or when the queue is destroyed.
// - A warning, at most once per ReportInterval(), when nothing can be dropped and events are
//   queued above the limit.
// - An error, reported the same way as dropped droppable events, when the queue reaches its hard
//   limit and events that must be kept are dropped.
//
// Not thread-safe: the owner calls it under the lock that guards its queue. The Logger must
// outlive this object.
class EventQueueLog
{
public:
    static constexpr std::size_t HighWaterMark = 1000;
    static constexpr std::size_t LowWaterMark = 100;
    static std::chrono::seconds ReportInterval() { return std::chrono::seconds(10); }

    // queue_name is used in log lines, e.g. "expert 5: event queue".
    EventQueueLog(Logger& log, std::string queue_name)
        : log_(log)
        , queue_name_(std::move(queue_name))
    {
    }

    ~EventQueueLog()
    {
        ReportDropped();
    }

    EventQueueLog(const EventQueueLog&) = delete;
    EventQueueLog& operator=(const EventQueueLog&) = delete;

    // Call after the queue size changed.
    void OnSizeChanged(std::size_t size)
    {
        if ((dropped_ > 0 || dropped_kept_ > 0) && Elapsed(last_drop_report_))
            ReportDropped();

        if (size < LowWaterMark)
            overflowing_ = false;

        if (!high_)
        {
            if (size >= HighWaterMark)
                OnHighWaterMark(size);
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

    // Call when the queue is full and its oldest droppable event was dropped.
    void OnDropped(std::size_t max_size)
    {
        const bool starts_overflow = !overflowing_;
        overflowing_ = true;
        ++dropped_;

        // The start of an overflow has its own rate limit, so that a count reported just before
        // (when the queue size changed) doesn't hide it.
        if (!starts_overflow || !Elapsed(last_overflow_report_))
        {
            if (Elapsed(last_drop_report_))
                ReportDropped();
            return;
        }

        // Drops of an earlier overflow that were not reported yet are included in this warning.
        const std::size_t earlier = dropped_ - 1;
        if (earlier > 0)
            log_.Warning("%s: more than %zu events are queued, events are produced faster than they are sent. "
                "Dropping the oldest droppable events (ticks, book events). "
                "%zu more were dropped in earlier overflows since the last report.",
                queue_name_.c_str(), max_size, earlier);
        else
            log_.Warning("%s: more than %zu events are queued, events are produced faster than they are sent. "
                "Dropping the oldest droppable events (ticks, book events).", queue_name_.c_str(), max_size);
        dropped_ = 0;
        last_drop_report_ = last_overflow_report_ = std::chrono::steady_clock::now();
        if (dropped_kept_ > 0)
            ReportDropped();
    }

    // Call when the queue reached its hard limit, holds no droppable event and its oldest event,
    // which must be kept, was dropped.
    void OnDroppedKept(std::size_t hard_max_size)
    {
        ++dropped_kept_;
        if (dropped_kept_ == 1 && Elapsed(last_drop_report_))
        {
            log_.Error("%s: %zu events are queued and none of them can be dropped, the client does not read them. "
                "Dropping the oldest events, including events that must be kept (bars, chart events, trade transactions).",
                queue_name_.c_str(), hard_max_size);
            dropped_kept_ = 0;
            last_drop_report_ = std::chrono::steady_clock::now();
            if (dropped_ > 0)
                ReportDropped();
        }
        else if (Elapsed(last_drop_report_))
            ReportDropped();
    }

    // Call when the queue is full, nothing can be dropped and the new event is queued above the limit.
    void OnQueuedOverLimit(std::size_t size)
    {
        if (!Elapsed(last_over_limit_report_))
            return;

        last_over_limit_report_ = std::chrono::steady_clock::now();
        log_.Warning("%s: the queue is full of events that must be kept (%zu events queued), "
            "new events are queued above the limit.", queue_name_.c_str(), size);
    }

private:
    void OnHighWaterMark(std::size_t size)
    {
        high_ = true;
        peak_ = size;

        logged_ = Elapsed(last_growth_report_);
        if (!logged_)
        {
            ++suppressed_;
            return;
        }

        last_growth_report_ = std::chrono::steady_clock::now();
        if (suppressed_ > 0)
            log_.Warning("%s: %zu events are queued, events are produced faster than they are sent "
                "(the queue also grew past %zu events %zu more %s since the last warning, peak %zu).",
                queue_name_.c_str(), size, HighWaterMark, suppressed_, suppressed_ == 1 ? "time" : "times",
                suppressed_peak_);
        else
            log_.Warning("%s: %zu events are queued, events are produced faster than they are sent.",
                queue_name_.c_str(), size);
        suppressed_ = 0;
        suppressed_peak_ = 0;
    }

    // Logs the counts not reported yet, whatever time has passed since the last report.
    void ReportDropped()
    {
        if (dropped_ == 0 && dropped_kept_ == 0)
            return;

        if (dropped_ > 0)
            log_.Warning("%s: %zu droppable events (ticks, book events) dropped since the last report.",
                queue_name_.c_str(), dropped_);
        if (dropped_kept_ > 0)
            log_.Error("%s: %zu events that must be kept (bars, chart events, trade transactions) "
                "dropped since the last report, the client does not read them.",
                queue_name_.c_str(), dropped_kept_);
        dropped_ = 0;
        dropped_kept_ = 0;
        last_drop_report_ = std::chrono::steady_clock::now();
    }

    // True if ReportInterval() has passed since time (or time was never set).
    static bool Elapsed(std::chrono::steady_clock::time_point time)
    {
        return time == std::chrono::steady_clock::time_point{}
            || std::chrono::steady_clock::now() - time >= ReportInterval();
    }

    Logger& log_;
    std::string queue_name_;

    // Growth
    bool high_ = false;            // the queue reached HighWaterMark and has not gone under LowWaterMark since
    bool logged_ = false;          // the warning of the current growth was logged
    std::size_t peak_ = 0;         // peak size of the current growth
    std::size_t suppressed_ = 0;   // growths not logged since the last warning
    std::size_t suppressed_peak_ = 0;
    std::chrono::steady_clock::time_point last_growth_report_{};

    // Overflow
    bool overflowing_ = false;         // events were dropped and the queue has not gone under LowWaterMark since
    std::size_t dropped_ = 0;          // droppable events dropped and not reported yet
    std::size_t dropped_kept_ = 0;     // events that must be kept dropped (hard limit) and not reported yet
    std::chrono::steady_clock::time_point last_drop_report_{};
    std::chrono::steady_clock::time_point last_overflow_report_{};   // last "Dropping the oldest..." warning
    std::chrono::steady_clock::time_point last_over_limit_report_{};
};
