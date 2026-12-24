#pragma once

#include <boost/signals2.hpp>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

#include "CommandTask.h"
#include "Logger.h"
#include "MetaTraderHandler.h"
#include "DroppableQueue.h"
#include "EventQueueLog.h"

// Threading model:
// - ProcessCommand, DrainEvents, DrainEventsBefore and Deinit are called on the io thread.
// - GetCommandType, GetCommandPayload and TakeCurrentTask are called directly on the terminal thread,
//   so that fetching a command never waits behind events queued on the io thread.
// - PushEvent and EventMark are called on the terminal thread.
// The command queue and the current task are shared between these threads and guarded by mutex_.
// The event queue is guarded by events_mutex_.
// Task callbacks (ProcessResponse/Cancel) must be invoked only on the io thread.
class MtExpert
{
public:
    // Max number of events waiting in the expert's queue for the io thread. When the io thread
    // handles events slower than the expert produces them, the oldest droppable events (see
    // MetaTraderHandler::IsEventDroppable) are dropped. If the queue holds only events that must
    // be kept, a new event is queued above this limit.
    static constexpr std::size_t MaxQueuedEvents = 3000;
    // Hard limit of the queue. When it is reached and nothing can be dropped, the oldest event is
    // dropped even if it must be kept, so that memory doesn't grow without bound.
    static constexpr std::size_t HardMaxQueuedEvents = 100000;

    MtExpert(int handle, std::unique_ptr<MetaTraderHandler> mt_handler);
    ~MtExpert();

    // Sends the events that are still queued, cancels pending commands and fires OnDeinit.
    void Deinit();

    // Queues an event. Returns true if the caller must schedule DrainEvents on the io thread:
    // only one drain is pending at a time, so the io queue holds at most one event handler
    // per expert, however fast events are produced.
    bool PushEvent(int event_type, std::string payload);
    // Fires OnEvent for up to max_count queued events, in order. Returns true if more events
    // remain; the caller must then schedule DrainEvents again.
    bool DrainEvents(std::size_t max_count);

    // Number of events pushed so far. Pass it to DrainEventsBefore to send the events queued up to now.
    uint64_t EventMark();
    // Fires OnEvent for the queued events pushed before the mark (see EventMark), in order, however
    // many there are. Events pushed later stay queued. Used before a command response is sent, so
    // that the events produced before the response are not sent after it.
    void DrainEventsBefore(uint64_t mark);

    void ProcessCommand(uint64_t command_id, int command_type, std::string&& payload, TaskCallback&& callback);

    struct CommandResult
    {
        int command_type;
        // Set when MetaTrader asked for a new command while the previous one was still unanswered.
        // The caller must pass it to CancelUnanswered on the io thread, so that its client gets
        // a reply instead of waiting for a timeout.
        std::unique_ptr<CommandTask> dropped_task;
    };
    CommandResult GetCommandType();
    // Replies to a task returned by GetCommandType. Must be called on the io thread.
    void CancelUnanswered(CommandTask& task);
    std::string GetCommandPayload();
    // Detaches the command that MetaTrader is responding to. The caller must invoke
    // CommandTask::ProcessResponse on the io thread.
    std::unique_ptr<CommandTask> TakeCurrentTask();

    // droppable: the event may be dropped when a send queue overflows (MetaTraderHandler::IsEventDroppable).
    boost::signals2::signal<void(int handle, int event_type, const std::string& payload, bool droppable)> OnEvent;
    boost::signals2::signal<void(int)> OnDeinit;

private:
    void CancelTasks();
    // Makes room for one event in a full queue. Called with events_mutex_ held.
    void DropOldestEvent();

    Logger log_{ "MtExpert" };
    int handle_;
    std::unique_ptr<MetaTraderHandler> mt_handler_;

    std::mutex mutex_;
    std::queue<std::unique_ptr<CommandTask>> tasks_;
    std::unique_ptr<CommandTask> current_task_;

    struct QueuedEvent
    {
        int event_type;
        std::string payload;
        bool droppable;
        uint64_t seq;    // number of the event in the order of PushEvent calls
    };

    std::mutex events_mutex_;
    DroppableQueue<QueuedEvent> events_;
    uint64_t next_event_seq_ = 0;   // guarded by events_mutex_
    bool drain_pending_ = false;    // a DrainEvents call is scheduled or running
    EventQueueLog queue_log_;        // guarded by events_mutex_
};
