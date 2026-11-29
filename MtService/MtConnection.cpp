#include "pch.h"
#include "MtConnection.h"

#include <algorithm>
#include <cstdio>
#include <iostream>

namespace
{
std::string ToPointerString(const void* p)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%p", p);
    return buf;
}
}

MtConnection::MtConnection(WebsocketStream&& ws)
    : ws_(std::move(ws))
    , resolver_(ws_.get_executor())
    , queue_log_(log_, "connection " + ToPointerString(this) + ": send queue")
{
    log_.Debug("%s: connection %p created.", __FUNCTION__, this);
}

MtConnection::~MtConnection()
{
    log_.Debug("%s: connection %p destroyed.", __FUNCTION__, this);
}

void MtConnection::Accept()
{
    // Set suggested timeout settings for the websocket
    ws_.set_option(
        boost::beast::websocket::stream_base::timeout::suggested(
            boost::beast::role_type::server));

    // Set a decorator to change the Server of the handshake
    ws_.set_option(boost::beast::websocket::stream_base::decorator(
        [](boost::beast::websocket::response_type& res)
        {
        res.set(boost::beast::http::field::server,
                std::string(BOOST_BEAST_VERSION_STRING) +
                    " websocket-server-async");
    }));
    // Accept the websocket handshake
    ws_.async_accept(
        std::bind(
            &MtConnection::OnAccept,
            shared_from_this(),
            std::placeholders::_1));
}

void MtConnection::Close()
{
    log_.Debug("%s: entry.", __FUNCTION__);

    // The server removes the connection itself, so no end-of-session signal is fired.
    MarkEnded();
    ws_.async_close(boost::beast::websocket::close_code::normal,
            [](boost::beast::error_code const ec){ });
}

void MtConnection::Send(boost::beast::flat_buffer&& buffer, SendPriority priority)
{
    Send(std::make_shared<const boost::beast::flat_buffer>(std::move(buffer)), priority);
}

void MtConnection::Send(std::shared_ptr<const boost::beast::flat_buffer> buffer, SendPriority priority)
{
    // Send queues must only be touched on the io_context thread (same as DoWrite / OnWrite).
    // All callers already run there, so dispatch executes the handler inline without
    // allocating and queueing it; a call from another thread would still be posted.
    boost::asio::dispatch(ws_.get_executor(),
        [this, self = shared_from_this(), buf = std::move(buffer), priority]() mutable {
            Enqueue(std::move(buf), priority);
        });
}

void MtConnection::Enqueue(std::shared_ptr<const boost::beast::flat_buffer> buffer, SendPriority priority)
{
    if (Logger::IsEnabled(LogLevel::Trace))
        log_.Trace("%s: priority = %d, msg size = %zu, msg = %s", __FUNCTION__,
            static_cast<int>(priority),
            buffer->size(),
            ToHex(*buffer).c_str());

    // The session has ended: there is nobody to send to.
    if (closed_)
        return;

    switch (priority)
    {
    case SendPriority::Response:
        response_queue_.push(std::move(buffer));
        break;
    case SendPriority::Notification:
    case SendPriority::Event:
        QueueInOrder(std::move(buffer), false);
        break;
    case SendPriority::DroppableEvent:
        QueueInOrder(std::move(buffer), true);
        break;
    }

    if (!writing_)
        DoWrite();
}

void MtConnection::QueueInOrder(std::shared_ptr<const boost::beast::flat_buffer> buffer, bool droppable)
{
    if (notification_queue_.size() >= MaxQueuedEvents)
        DropOldestEvent();

    notification_queue_.push_back({ std::move(buffer), droppable });
    queue_log_.OnSizeChanged(notification_queue_.size());
}

void MtConnection::DropOldestEvent()
{
    if (notification_queue_.drop_oldest_droppable())
    {
        queue_log_.OnDropped(MaxQueuedEvents);
        return;
    }

    // Nothing can be dropped: the new message is queued above the limit, up to the hard limit.
    if (notification_queue_.size() < HardMaxQueuedEvents)
    {
        queue_log_.OnQueuedOverLimit(notification_queue_.size());
        return;
    }

    notification_queue_.pop_front();
    queue_log_.OnDroppedKept(HardMaxQueuedEvents);
}

void MtConnection::OnAccept(boost::beast::error_code ec)
{
    log_.Trace("%s: entry.", __FUNCTION__);

    if (ec)
    {
        log_.Error("%s: %s", __FUNCTION__, ec.what().c_str());
        if (MarkEnded())
            OnConnectionFailed(ec.message());
        return;
    }

    DoRead();
    OnConnected();
}

void MtConnection::DoRead()
{
    log_.Trace("%s: enter.", __FUNCTION__);

    // Read a message into our buffer
    ws_.async_read(
        read_buffer_,
        std::bind(
            &MtConnection::OnRead,
            shared_from_this(),
            std::placeholders::_1,
            std::placeholders::_2));
}

void MtConnection::OnRead(
    boost::beast::error_code ec,
    std::size_t bytes_transferred)
{
    boost::ignore_unused(bytes_transferred);

    // This indicates that the session was closed
    if (ec == boost::beast::websocket::error::closed)
    {
        log_.Info("%s: session was closed.", __FUNCTION__);
        if (MarkEnded())
            OnDisconnected();
        return;
    }

    if (ec == boost::asio::error::operation_aborted)
    {
        log_.Info("%s: session was aborted.", __FUNCTION__);
        if (MarkEnded())
            OnDisconnected();
        return;
    }

    if (ec == boost::asio::error::eof)
    {
        log_.Info("%s: %s. Remote peer gracefully closes the connection.", __FUNCTION__, ec.message().c_str());
        if (MarkEnded())
            OnDisconnected();
        return;
    }

    if (ec)
    {
        log_.Error("%s: %s", __FUNCTION__, ec.message().c_str());
        if (MarkEnded())
            OnConnectionFailed(ec.message());
    }
    else
    {
        OnMessageReceived(read_buffer_);

        // Clear the buffer
        read_buffer_.consume(read_buffer_.size());

        boost::asio::dispatch(ws_.get_executor(),
                              std::bind(
                                  &MtConnection::DoRead,
                                  shared_from_this()));
    }
}

void MtConnection::DoWrite()
{
    // Responses go first: they must not wait behind queued events.
    if (!response_queue_.empty())
    {
        writing_ = std::move(response_queue_.front());
        response_queue_.pop();
    }
    else if (!notification_queue_.empty())
    {
        writing_ = std::move(notification_queue_.front().buffer);
        notification_queue_.pop_front();
        queue_log_.OnSizeChanged(notification_queue_.size());
    }
    else
    {
        writing_.reset();
        return;
    }

    log_.Trace("%s: msg size = %zu", __FUNCTION__, writing_->size());

    ws_.binary(true);
    // writing_ keeps the data alive until OnWrite is called.
    ws_.async_write(
        writing_->data(),
        std::bind(
            &MtConnection::OnWrite,
            shared_from_this(),
            std::placeholders::_1,
            std::placeholders::_2));
}

void MtConnection::OnWrite(
    boost::beast::error_code ec,
    std::size_t bytes_transferred)
{
    boost::ignore_unused(bytes_transferred);

    if (ec)
    {
        // Keep writing_ set so that no new write is started on the failed stream.

        // The session is ending (e.g. the client closed it while this write was pending, so the
        // write completes with operation_aborted): the expected end of the write. The pending read
        // reports the end of the session (OnRead), whether it completes before or after this write.
        if (closed_
            || ec == boost::asio::error::operation_aborted
            || ec == boost::beast::websocket::error::closed)
        {
            log_.Debug("%s: write ended because the session was closed: %s", __FUNCTION__, ec.message().c_str());
            StopSending();
            return;
        }

        if (MarkEnded())
        {
            log_.Error("%s, %s", __FUNCTION__, ec.what().c_str());
            OnConnectionFailed(ec.message());
        }
        return;
    }

    DoWrite();
}

void MtConnection::StopSending()
{
    closed_ = true;
    response_queue_ = {};
    if (!notification_queue_.empty())
    {
        notification_queue_.clear();
        queue_log_.OnSizeChanged(0);
    }
}

bool MtConnection::MarkEnded()
{
    StopSending();

    if (ended_)
        return false;

    ended_ = true;
    return true;
}
