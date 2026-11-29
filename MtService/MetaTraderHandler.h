#pragma once

class MetaTraderHandler
{
public:
    virtual ~MetaTraderHandler() = default;
    virtual void SendTickToMetaTrader() = 0;
    // Returns true if an event of this type may be dropped when an event queue overflows:
    // a later event of the same type replaces it (ticks, book events). Events that nothing
    // sends again (bars, chart events, trade transactions) must return false.
    // Called on the terminal thread.
    virtual bool IsEventDroppable(int event_type) const = 0;
};