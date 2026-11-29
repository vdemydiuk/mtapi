#pragma once

#include <cstddef>
#include <deque>
#include <utility>

// FIFO queue of items that are either droppable or must be kept (T has a bool member `droppable`).
// It finds the oldest droppable item without scanning the queue: it keeps the index of the first
// droppable item. When that item is removed, only the run of kept items up to the next droppable
// one is scanned; those items then stay in front of the first droppable index until they are
// popped, so each item is scanned at most once while it is queued.
// Not thread-safe.
template <typename T>
class DroppableQueue
{
public:
    std::size_t size() const { return items_.size(); }
    bool empty() const { return items_.empty(); }
    std::size_t droppable_count() const { return droppable_; }

    T& front() { return items_.front(); }

    void push_back(T&& item)
    {
        const bool droppable = item.droppable;
        items_.push_back(std::move(item));
        if (droppable)
            ++droppable_;
        else if (droppable_ == 0)
            ++first_droppable_;    // no droppable item: first_droppable_ == size()
    }

    void pop_front()
    {
        if (items_.front().droppable)
        {
            // first_droppable_ == 0
            items_.pop_front();
            --droppable_;
            FindFirstDroppable();
        }
        else
        {
            items_.pop_front();
            --first_droppable_;
        }
    }

    // Removes the oldest droppable item. Returns false if there is none.
    bool drop_oldest_droppable()
    {
        if (droppable_ == 0)
            return false;

        items_.erase(items_.begin() + first_droppable_);
        --droppable_;
        FindFirstDroppable();
        return true;
    }

    void clear()
    {
        items_.clear();
        droppable_ = 0;
        first_droppable_ = 0;
    }

private:
    // The item at first_droppable_ was removed: the next droppable item is at or after it.
    void FindFirstDroppable()
    {
        while (first_droppable_ < items_.size() && !items_[first_droppable_].droppable)
            ++first_droppable_;
    }

    std::deque<T> items_;
    std::size_t droppable_ = 0;         // droppable items in items_
    std::size_t first_droppable_ = 0;   // index of the oldest droppable item, size() if there is none
};
