#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace meshboost
{

// Private-range portnum the MeshBoost status/control channel uses. Only packets from the locally connected
// client (USB serial, BLE or TCP API) are answered; nothing on this port is ever sent over the air.
static constexpr uint16_t API_PORTNUM = 300;

enum class ApiCommand : uint8_t {
    Status,
    SaverOn,
    SaverOff,
    OutboxOn,
    OutboxOff,
    OutboxClear,
    OutboxList,
    HopsOn,
    HopsOff,
    Unknown,
};

// Commands are short ASCII words, e.g. "saver off". An empty payload means "status".
inline ApiCommand parseApiCommand(const uint8_t *payload, size_t len)
{
    char buf[32];
    size_t n = 0;
    for (size_t i = 0; i < len && n < sizeof(buf) - 1; i++) {
        char c = static_cast<char>(payload[i]);
        if (c == '\r' || c == '\n' || c == '\0')
            break;
        buf[n++] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    while (n && buf[n - 1] == ' ')
        n--;
    buf[n] = '\0';
    struct Entry {
        const char *word;
        ApiCommand cmd;
    };
    static const Entry table[] = {
        {"", ApiCommand::Status},
        {"status", ApiCommand::Status},
        {"saver on", ApiCommand::SaverOn},
        {"saver off", ApiCommand::SaverOff},
        {"outbox on", ApiCommand::OutboxOn},
        {"outbox off", ApiCommand::OutboxOff},
        {"outbox clear", ApiCommand::OutboxClear},
        {"outbox list", ApiCommand::OutboxList},
        {"hops on", ApiCommand::HopsOn},
        {"hops off", ApiCommand::HopsOff},
    };
    for (const auto &e : table)
        if (strcmp(buf, e.word) == 0)
            return e.cmd;
    return ApiCommand::Unknown;
}

struct ApiStatus {
    bool ok = true;
    // battery: present, percent, millivolts, external power, charging, minutes left (0 = unknown)
    bool hasBattery = false;
    uint8_t batteryPct = 0;
    int batteryMv = 0;
    bool externalPower = false;
    bool charging = false;
    uint32_t minutesLeft = 0;
    // saver: enabled, level (0 off, 1 save, 2 deep), interval multiplier
    bool saverOn = true;
    uint8_t saverLevel = 0;
    uint8_t saverMult = 1;
    // outbox: enabled, messages waiting
    bool outboxOn = true;
    uint8_t outboxWaiting = 0;
    bool hopsOn = true;
    // link: heard anything, last RSSI, SNR, margin, average and minimum margin, samples, SF, age, last sender, hops
    bool linkAny = false;
    int32_t rssi = 0;
    float snr = 0;
    float marginDb = 0;
    float avgMarginDb = 0;
    float minMarginDb = 0;
    uint8_t samples = 0;
    uint8_t sf = 0;
    uint32_t ageSecs = 0;
    uint32_t lastFrom = 0;
    uint8_t lastHops = 0;
    // API clients receiving packets right now (USB, Bluetooth, TCP), and how many of them are on Bluetooth
    uint8_t clients = 0;
    uint8_t bleClients = 0;
};

// Compact JSON (arrays keep it inside one 233-byte Meshtastic payload). Field order is part of the protocol:
//   "bat": [has, pct, mv, ext, chg, minLeft]   "sv": [on, level, mult]   "ob": [on, waiting]   "hs": on
//   "lk":  [any, rssi, snr, margin, avg, min, samples, sf, ageSecs, lastFrom, lastHops]   "cl": [clients, bluetooth]
// Returns the length written, or 0 if it did not fit.
inline size_t formatApiStatus(char *out, size_t cap, const char *version, const ApiStatus &s)
{
    const int n = snprintf(out, cap,
                           "{\"v\":\"%s\",\"ok\":%d,\"bat\":[%d,%u,%d,%d,%d,%lu],\"sv\":[%d,%u,%u],\"ob\":[%d,%u],\"hs\":%d,"
                           "\"lk\":[%d,%ld,%.1f,%.1f,%.1f,%.1f,%u,%u,%lu,%lu,%u],\"cl\":[%u,%u]}",
                           version, s.ok ? 1 : 0, s.hasBattery ? 1 : 0, s.batteryPct, s.batteryMv, s.externalPower ? 1 : 0,
                           s.charging ? 1 : 0, (unsigned long)s.minutesLeft, s.saverOn ? 1 : 0, s.saverLevel, s.saverMult,
                           s.outboxOn ? 1 : 0, s.outboxWaiting, s.hopsOn ? 1 : 0, s.linkAny ? 1 : 0, (long)s.rssi, (double)s.snr,
                           (double)s.marginDb, (double)s.avgMarginDb, (double)s.minMarginDb, s.samples, s.sf,
                           (unsigned long)s.ageSecs, (unsigned long)s.lastFrom, s.lastHops, s.clients, s.bleClients);
    return (n > 0 && static_cast<size_t>(n) < cap) ? static_cast<size_t>(n) : 0;
}

// One held DM. State: 0 waiting for the destination, 1 on the air, 2 relayed and waiting for confirmation.
struct ApiOutboxItem {
    uint32_t dest = 0;
    uint16_t ageMinutes = 0;
    uint8_t rounds = 0;
    uint8_t state = 0;
};

// Reply to "outbox list", oldest message first: "obl": [[dest, ageMinutes, rounds, state], ...]
// Returns the length written, or 0 if it did not fit.
inline size_t formatApiOutbox(char *out, size_t cap, const char *version, const ApiOutboxItem *items, uint8_t count)
{
    int n = snprintf(out, cap, "{\"v\":\"%s\",\"ok\":1,\"obl\":[", version);
    size_t len = n > 0 ? n : cap;
    for (uint8_t i = 0; i < count && len < cap; i++) {
        n = snprintf(out + len, cap - len, "%s[%lu,%u,%u,%u]", i ? "," : "", (unsigned long)items[i].dest, items[i].ageMinutes,
                     items[i].rounds, items[i].state);
        len += n > 0 ? n : cap;
    }
    if (len < cap) {
        n = snprintf(out + len, cap - len, "]}");
        len += n > 0 ? n : cap;
    }
    return len < cap ? len : 0;
}

} // namespace meshboost
