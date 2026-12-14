#pragma once
#include <stdint.h>

namespace meshboost
{

// Only trust a recorded hop count this recent when stretching a DM's hop limit.
static constexpr uint32_t HOP_INFO_FRESH_SECS = 3UL * 60UL * 60UL;

// A DM sent with fewer hops than the destination is known to be away cannot arrive. Mirror what
// RoutingModule::getHopLimitForResponse() already does for replies: give it exactly the hops it needs.
inline uint8_t stretchedHopLimit(uint8_t requested, bool hopsKnown, uint8_t hopsAway, uint32_t secsSinceHeard, uint8_t hopMax)
{
    if (requested == 0 || !hopsKnown || secsSinceHeard > HOP_INFO_FRESH_SECS)
        return requested;
    if (hopsAway <= requested)
        return requested;
    return hopsAway > hopMax ? hopMax : hopsAway;
}

} // namespace meshboost
