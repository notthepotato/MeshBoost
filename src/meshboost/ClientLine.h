#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

namespace meshboost
{

enum class ClientLink : uint8_t { Bluetooth, Usb, Wifi, Ethernet, Count };

// API clients receiving packets right now, by how they are connected.
struct ClientCounts {
    uint8_t by[static_cast<size_t>(ClientLink::Count)] = {};

    void add(ClientLink link) { by[static_cast<size_t>(link)]++; }
    uint8_t of(ClientLink link) const { return by[static_cast<size_t>(link)]; }
    uint8_t total() const
    {
        uint8_t n = 0;
        for (uint8_t c : by)
            n += c;
        return n;
    }
};

// One screen line, e.g. "Apps: BT+USB" or "Apps: USB+WiFi x2".
inline void formatClientLine(char *out, size_t cap, const ClientCounts &counts)
{
    static const char *const NAMES[] = {"BT", "USB", "WiFi", "Eth"};
    if (!counts.total()) {
        snprintf(out, cap, "Apps: none connected");
        return;
    }
    size_t len = snprintf(out, cap, "Apps: ");
    const char *sep = "";
    for (size_t i = 0; i < static_cast<size_t>(ClientLink::Count) && len < cap; i++) {
        if (!counts.by[i])
            continue;
        len += snprintf(out + len, cap - len, "%s%s", sep, NAMES[i]);
        if (counts.by[i] > 1 && len < cap)
            len += snprintf(out + len, cap - len, " x%u", counts.by[i]);
        sep = "+";
    }
}

} // namespace meshboost
