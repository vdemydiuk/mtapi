#pragma once

#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/signals2.hpp>
#include <memory>
#include <string>
#include <queue>

#include "Logger.h"
#include "DroppableQueue.h"
#include "EventQueueLog.h"

typedef boost::beast::websocket::stream<boost::asio::ip::tcp::socket> WebsocketStream;

static std::string ToHex(const boost::beast::flat_buffer& buffer, size_t maxBytes = 256)
{
    static const char* digits = "0123456789ABCDEF";

    const auto data = buffer.data();
    const auto* p = static_cast<const unsigned char*>(data.data());
    const size_t size = data.size();
    const size_t n = std::min(size, maxBytes);

    std::string out;
    out.reserve(n * 3 + 16);

    for (size_t i = 0; i < n; ++i)
    {
        out.push_back(digits[p[i] >> 4]);
        out.push_back(digits[p[i] & 0x0F]);
        if (i + 1 < n)
            out.push_back(' ');
    }

    if (size > n)
        out += " ...(" + std::to_string(size - n) + " more bytes)";

    return out;
}

// How a queued outgoing message is treated when the client reads slower than messages are produced.
enum class SendPriority
{
    // Reply to a client request (MtResponse, MtExpertList). Sent before any queued notification
    // and never dropped.
    Response,
    // Notification that the client relies on to keep its state (MtExpertAdded, MtExpertRemoved).
    // Kept in order with events. Dropped only when HardMaxQueuedEvents is reached.
    Notification,
    // MtEvent that nothing sends again (bars, chart events, trade transactions). Kept in order
    // with notifications. Dropped only when HardMaxQueuedEvents is reached (the client stopped reading).
    Event,
    // MtEvent that a later event replaces (ticks, book events). Kept in order with notifications.
    // The oldest ones are dropped when MaxQueuedEvents messages are waiting to be sent.
    DroppableEvent
};

class MtConnection : public std::enable_shared_from_this<MtConnection>
{
public:
    // Max number of events and notifications waiting in the send queue of one connection.
    // When it is reached, the oldest DroppableEvent is dropped. If there is none, the new message
    // is queued above this limit.
    static constexpr std::size_t MaxQueuedEvents = 3000;
    // Hard limit of the send queue (a client that stopped reading). When it is reached and nothing
    // can be dropped, the oldest message is dropped even if it must be kept, so that memory doesn't
    // grow without bound.
    static constexpr std::size_t HardMaxQueuedEvents = 100000;

    MtConnection(WebsocketStream&& ws);
    ~MtConnection();

    void Accept();
    void Close();
    void Send(boost::beast::flat_buffer&& buffer, SendPriority priority);
    // Queue an already-encoded message that may be shared with other connections (broadcast).
    void Send(std::shared_ptr<const boost::beast::flat_buffer> buffer, SendPriority priority);

    boost::signals2::signal<void()> OnConnected;
    boost::signals2::signal<void(const std::string&)> OnConnectionFailed;
    boost::signals2::signal<void()> OnDisconnected;
    boost::signals2::signal<void(const boost::beast::flat_buffer& buffer)> OnMessageReceived;

private:
    void OnAccept(boost::beast::error_code ec);
    void DoRead();
    void OnRead(
        boost::beast::error_code ec,
        std::size_t bytes_transferred);
    void Enqueue(std::shared_ptr<const boost::beast::flat_buffer> buffer, SendPriority priority);
    void DropOldestEvent();
    void QueueInOrder(std::shared_ptr<const boost::beast::flat_buffer> buffer, bool droppable);
    void DoWrite();
    void OnWrite(
        boost::beast::error_code ec,
        std::size_t bytes_transferred);
    // Stops sending on the connection: clears the send queues and ignores new messages.
    void StopSending();
    // Stops sending and marks the end of the session as reported. Returns false if it was already
    // reported, so that OnDisconnected / OnConnectionFailed fire at most once per connection.
    bool MarkEnded();

    Logger log_{ "MtConnection" };
    WebsocketStream ws_;
    boost::asio::ip::tcp::resolver resolver_; 
    std::string host_;
    boost::beast::flat_buffer read_buffer_;

    struct QueuedMessage
    {
        std::shared_ptr<const boost::beast::flat_buffer> buffer;
        bool droppable;
    };

    // Send queues are only touched on the io_context thread.
    std::queue<std::shared_ptr<const boost::beast::flat_buffer>> response_queue_;
    DroppableQueue<QueuedMessage> notification_queue_;   // events and notifications, in order
    EventQueueLog queue_log_;                        // logs size, drops and overflow of notification_queue_
    // Message being written now; it must stay alive until OnWrite is called.
    std::shared_ptr<const boost::beast::flat_buffer> writing_;
    // Set once the session is ending (closed by either side, or failed): nothing new is sent, and
    // errors of the write still pending on the stream are expected.
    bool closed_ = false;
    // Set once the end of the session was reported (OnDisconnected / OnConnectionFailed) or the
    // server closed the connection itself.
    bool ended_ = false;
};
