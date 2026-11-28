//MT5Handler.h

#pragma once

#include <Windows.h>
#include <MetaTraderHandler.h>

class MT5Handler: public MetaTraderHandler
{
public:
    MT5Handler(int handle)
        : handle_(handle)
    {
        msg_id_ = WM_TIMER;
    }

    ~MT5Handler() override = default;

private:
    void SendTickToMetaTrader() override
    {
        PostMessage((HWND)handle_, msg_id_, 0, 0);
    }

    // Event types of MtApi5.mq5 (MtApi5/MtProtocol/Mt5EventTypes.cs).
    enum EventType
    {
        OnTradeTransaction = 1,
        OnBookEvent = 2,
        OnTick = 3,
        OnLastTimeBar = 4,
        OnLockTicks = 5
    };

    bool IsEventDroppable(int event_type) const override
    {
        return event_type == OnTick || event_type == OnBookEvent;
    }

    int handle_;
    unsigned int msg_id_;
};