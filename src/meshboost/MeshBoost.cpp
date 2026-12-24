#include "meshboost/MeshBoost.h"
#include "meshboost/BootGuard.h"

#if !MESHTASTIC_EXCLUDE_MESHBOOST

#include "FSCommon.h"
#include "MeshRadio.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "PowerStatus.h"
#include "Router.h"
#include "SPILock.h"
#include "SafeFile.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "gps/RTC.h"
#include "main.h"
#include "meshUtils.h"
#include "meshboost/HopPolicy.h"
#include "meshboost/MeshBoostModule.h"
#include "meshboost/OutboxFile.h"
#include "modules/RoutingModule.h"
#include <algorithm>
#include <new>
#include <vector>

namespace meshboost
{

MeshBoost *meshBoost = nullptr;

namespace
{
constexpr const char *SETTINGS_FILE = "/prefs/meshboost";
constexpr uint32_t SETTINGS_MAGIC = 0x5453424D; // "MBST" little-endian
constexpr uint8_t SETTINGS_VERSION = 1;
constexpr const char *OUTBOX_FILE = "/prefs/meshboost_outbox";
constexpr uint32_t OUTBOX_SAVE_SPACING_MS = 10UL * 1000UL;
constexpr uint32_t POWER_UPDATE_MS = 30UL * 1000UL;
constexpr int32_t IDLE_INTERVAL_MS = 30 * 1000;
constexpr int32_t BUSY_INTERVAL_MS = 5 * 1000;

struct __attribute__((packed)) SettingsFile {
    uint32_t magic;
    uint8_t version;
    uint8_t saverEnabled;
    uint8_t outboxEnabled;
    uint8_t hopStretchEnabled;
};

bool isTextDm(const meshtastic_MeshPacket *p)
{
    return isFromUs(p) && !isBroadcast(p->to) && !isToUs(p) && p->want_ack &&
           p->which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
           IS_ONE_OF(p->decoded.portnum, meshtastic_PortNum_TEXT_MESSAGE_APP, meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP);
}

// Errors the destination may answer a text DM with that a later copy can get past. For an unknown key the router
// has just sent our NodeInfo, which carries it.
bool isRetryable(meshtastic_Routing_Error reason)
{
    return IS_ONE_OF(reason, meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY, meshtastic_Routing_Error_RATE_LIMIT_EXCEEDED);
}

bool isLoRa(const meshtastic_MeshPacket *p)
{
    return p->transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA ||
           p->transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA_ALT1 ||
           p->transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA_ALT2 ||
           p->transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA_ALT3;
}

#ifdef FSCom
// Replaces the file in one step, so a power cut leaves the old or the new one.
bool writePrefs(const char *path, const uint8_t *data, size_t len)
{
    {
        concurrency::LockGuard g(spiLock);
        FSCom.mkdir("/prefs");
    }
    SafeFile file(path, true); // takes spiLock itself, here and in close()
    {
        concurrency::LockGuard g(spiLock);
        file.write(data, len);
    }
    return file.close();
}
#endif
} // namespace

MeshBoost::MeshBoost() : concurrency::OSThread("MeshBoost") {}

uint8_t MeshBoost::currentSpreadFactor()
{
    if (!config.lora.use_preset)
        return clampSpreadFactor(config.lora.spread_factor);
    float bwKHz;
    uint8_t sf;
    uint8_t cr;
    modemPresetToParams(config.lora.modem_preset, false, bwKHz, sf, cr);
    return clampSpreadFactor(sf);
}

void MeshBoost::prepareOutgoing(meshtastic_MeshPacket *p)
{
    if (isTextDm(p))
        dropResent(p);
#if !USERPREFS_EVENT_MODE
    if (!settings.hopStretchEnabled || !isTextDm(p))
        return;
    const meshtastic_NodeInfoLite *n = nodeDB->getMeshNode(p->to);
    if (!n || nodeInfoLiteViaMqtt(n))
        return;
    const uint8_t limit = stretchedHopLimit(p->hop_limit, n->has_hops_away, n->hops_away, sinceLastSeen(n), HOP_MAX);
    if (limit != p->hop_limit) {
        LOG_INFO("MeshBoost: DM to 0x%08x is %u hops away, hop limit %u -> %u", p->to, n->hops_away, p->hop_limit, limit);
        p->hop_limit = limit;
    }
#endif
}

void MeshBoost::onPacketHeard(const meshtastic_MeshPacket *p)
{
    const uint32_t now = Time::getMillis();
    const bool near = isLoRa(p) && !p->via_mqtt && getHopsAway(*p) == 0;
    if (!isFromUs(p) && outbox.onHeard(getFrom(p), near, isToUs(p), now))
        LOG_INFO("MeshBoost: 0x%08x is back, queued DM redelivery", getFrom(p));
    if (!isLoRa(p) || (p->rx_snr == 0 && p->rx_rssi == 0))
        return;
    heardAny = true;
    lastSnr = p->rx_snr;
    lastRssi = p->rx_rssi;
    lastFrom = getFrom(p);
    lastRelay = p->relay_node;
    lastHops = p->hop_start >= p->hop_limit ? p->hop_start - p->hop_limit : 0;
    lastHeardMs = now;
    margins.add(linkMarginDb(p->rx_snr, currentSpreadFactor()));
}

void MeshBoost::keepPacket(int slot, const meshtastic_MeshPacket *p, bool evicted)
{
    if (evicted)
        LOG_WARN("MeshBoost: outbox full, dropped the oldest held DM");
    freePacket(slot);
    packets[slot] = new (std::nothrow) meshtastic_MeshPacket(*p);
    if (!packets[slot])
        outbox.release(slot);
}

void MeshBoost::onReliableSendFailed(const meshtastic_MeshPacket *p)
{
    if (!isTextDm(p))
        return;
    const uint32_t now = Time::getMillis();
    int slot = -1;
    switch (outbox.onLiveFailed(p->id, now, &slot)) {
    case OutboxCore::FailResult::GaveUp:
        LOG_WARN("MeshBoost: gave up on DM to 0x%08x after %u redeliveries", p->to, OutboxCore::MAX_ROUNDS);
        freePacket(slot);
        return;
    case OutboxCore::FailResult::WillRetry:
        LOG_INFO("MeshBoost: redelivery 0x%08x to 0x%08x failed, waiting to hear it again", p->id, p->to);
        return;
    case OutboxCore::FailResult::NotOurs:
        break;
    }
    if (!settings.outboxEnabled || outbox.owns(p->id))
        return;

    bool evicted = false;
    slot = outbox.stash(p->to, p->id, now, &evicted);
    keepPacket(slot, p, evicted);
    LOG_INFO("MeshBoost: holding DM 0x%08x for 0x%08x until it is heard again", p->id, p->to);
    setIntervalFromNow(BUSY_INTERVAL_MS);
}

void MeshBoost::onSendRelayed(const meshtastic_MeshPacket *p)
{
    if (!settings.outboxEnabled || !isTextDm(p) || outbox.owns(p->id))
        return;
    bool evicted = false;
    const int slot = outbox.stashRelayed(p->to, p->id, Time::getMillis(), &evicted);
    keepPacket(slot, p, evicted);
    LOG_DEBUG("MeshBoost: DM 0x%08x relayed, waiting for 0x%08x to confirm it", p->id, p->to);
}

void MeshBoost::onSendRefused(const meshtastic_MeshPacket *p, meshtastic_Routing_Error reason)
{
    if (!settings.outboxEnabled || !isTextDm(p) || !isRetryable(reason) || outbox.owns(p->id))
        return;
    bool evicted = false;
    const int slot = outbox.stashRefused(p->to, p->id, Time::getMillis(), &evicted);
    keepPacket(slot, p, evicted);
    LOG_INFO("MeshBoost: 0x%08x refused DM 0x%08x (error %d), will send it again", p->to, p->id, reason);
    setIntervalFromNow(BUSY_INTERVAL_MS);
}

void MeshBoost::onAckOrNak(const meshtastic_MeshPacket *p, PacketId ackId, PacketId nakId, meshtastic_Routing_Error reason)
{
    const uint32_t now = Time::getMillis();
    int slot = -1;
    if (ackId) {
        // Read first: Done frees the entry. Rounds tell a held message from one confirmed at the first try.
        const bool held = outbox.wasRedelivered(ackId);
        switch (outbox.onAck(ackId, getFrom(p), now, &slot)) {
        case OutboxCore::AckResult::Report:
            setIntervalFromNow(0);
            break;
        case OutboxCore::AckResult::Done:
            LOG_DEBUG("MeshBoost: DM 0x%08x confirmed by 0x%08x", ackId, getFrom(p));
            freePacket(slot);
            if (held)
                announceDelivered(getFrom(p));
            break;
        default:
            break;
        }
        return;
    }
    if (!nakId)
        return;
    const auto result = isFromUs(p) ? outbox.onLiveFailed(nakId, now, &slot)
                                    : outbox.onRefused(nakId, getFrom(p), isRetryable(reason), now, &slot);
    if (result == OutboxCore::FailResult::GaveUp)
        freePacket(slot);
}

void MeshBoost::dropResent(const meshtastic_MeshPacket *p)
{
    for (int i = -1; (i = outbox.findOther(p->to, p->id, i + 1)) >= 0;) {
        const meshtastic_MeshPacket *held = packets[i];
        if (!held || held->decoded.portnum != p->decoded.portnum || held->decoded.reply_id != p->decoded.reply_id ||
            held->decoded.emoji != p->decoded.emoji || held->decoded.payload.size != p->decoded.payload.size ||
            memcmp(held->decoded.payload.bytes, p->decoded.payload.bytes, p->decoded.payload.size) != 0)
            continue;
        LOG_INFO("MeshBoost: DM 0x%08x was sent again as 0x%08x, dropping the held copy", outbox.at(i).origId, p->id);
        if (outbox.retire(i))
            freePacket(i);
    }
}

uint8_t MeshBoost::listOutbox(ApiOutboxItem out[OutboxCore::CAPACITY]) const
{
    int order[OutboxCore::CAPACITY];
    const int n = outbox.listByAge(order);
    const uint32_t now = Time::getMillis();
    for (int i = 0; i < n; i++) {
        const OutboxCore::Entry &e = outbox.at(order[i]);
        out[i].dest = e.dest;
        out[i].ageMinutes = (now - e.storedMs) / 60000;
        out[i].rounds = e.rounds;
        out[i].state = e.state == OutboxCore::State::InFlight ? 1 : (e.state == OutboxCore::State::HandedOff ? 2 : 0);
    }
    return n;
}

// The user last saw this message fail, maybe hours ago, and may not have an app connected to tell them.
void MeshBoost::announceDelivered(uint32_t dest)
{
#if HAS_SCREEN
    if (!screen)
        return;
    const meshtastic_NodeInfoLite *n = nodeDB->getMeshNode(dest);
    char text[48];
    if (n && n->short_name[0])
        snprintf(text, sizeof(text), "Held message\ndelivered to %s", n->short_name);
    else
        snprintf(text, sizeof(text), "Held message\ndelivered to %04x", static_cast<unsigned>(dest & 0xFFFF));
    screen->showSimpleBanner(text, 3000);
#else
    (void)dest;
#endif
}

uint32_t MeshBoost::minutesRemaining() const
{
    return powerStatus ? runtime.minutesRemaining(powerStatus->getBatteryChargePercent()) : 0;
}

LinkSnapshot MeshBoost::linkSnapshot() const
{
    LinkSnapshot s;
    s.sf = currentSpreadFactor();
    s.floorDb = demodFloorDb(s.sf);
    s.any = heardAny;
    if (!heardAny)
        return s;
    s.lastSnr = lastSnr;
    s.lastRssi = lastRssi;
    s.lastMarginDb = linkMarginDb(lastSnr, s.sf);
    s.lastFrom = lastFrom;
    s.lastRelay = lastRelay;
    s.lastHops = lastHops;
    s.ageSecs = (Time::getMillis() - lastHeardMs) / 1000;
    s.avgMarginDb = margins.average();
    s.minMarginDb = margins.minimum();
    s.samples = margins.size();
    return s;
}

void MeshBoost::freePacket(int slot)
{
    if (slot < 0 || slot >= OutboxCore::CAPACITY)
        return;
    delete packets[slot];
    packets[slot] = nullptr;
}

void MeshBoost::clearOutbox()
{
    outbox.clear();
    for (int i = 0; i < OutboxCore::CAPACITY; i++)
        freePacket(i);
    saveOutbox(Time::getMillis());
    LOG_INFO("MeshBoost: outbox cleared");
}

void MeshBoost::updatePower(uint32_t now)
{
    if (!powerStatus)
        return;
    const bool hasBattery = powerStatus->getHasBattery();
    const bool external = powerStatus->getHasUSB() || powerStatus->getIsCharging();
    const uint8_t pct = powerStatus->getBatteryChargePercent();
    if (saver.update(settings.saverEnabled, hasBattery, external, pct))
        LOG_INFO("MeshBoost: battery saver now x%u (battery %u%%)", saver.multiplier(), pct);
    runtime.addSample(now, pct, hasBattery && !external);
}

void MeshBoost::sendPhoneAck(int slot)
{
    const OutboxCore::Entry &e = outbox.at(slot);
    if (routingModule && router) {
        const ChannelIndex ch = packets[slot] ? packets[slot]->channel : 0;
        meshtastic_MeshPacket *ack =
            routingModule->allocAckNak(meshtastic_Routing_Error_NONE, nodeDB->getNodeNum(), e.origId, ch, 0);
        if (ack) {
            const bool delivered = e.phoneAck == OutboxCore::PhoneAck::Delivered;
            LOG_INFO("MeshBoost: DM 0x%08x to 0x%08x %s", e.origId, e.dest, delivered ? "delivered" : "handed to the mesh");
            if (delivered) {
                // Reported against the id the phone knows, as the destination's own ACK would be. Straight to the
                // phone: this ACK was never on the air, so it must not reach MQTT uplink or routing state.
                ack->from = e.dest;
                announceDelivered(e.dest);
                if (service)
                    service->sendToPhone(ack);
                else
                    packetPool.release(ack);
            } else if (router->sendLocal(ack) == ERRNO_SHOULD_RELEASE) {
                packetPool.release(ack);
            }
        }
    }
    if (outbox.phoneAckSent(slot))
        freePacket(slot);
}

void MeshBoost::sendRedelivery(int slot, uint32_t now)
{
    if (!router || !packets[slot])
        return;
    meshtastic_MeshPacket *copy = packetPool.allocCopy(*packets[slot]);
    if (!copy)
        return;
    if (!outbox.reuseOriginalId(slot))
        copy->id = generatePacketId();
    const PacketId id = copy->id;
    copy->next_hop = NO_NEXT_HOP_PREFERENCE;
    outbox.markSent(slot, copy->id, now);
    LOG_INFO("MeshBoost: redelivering DM 0x%08x to 0x%08x as 0x%08x (round %u)", outbox.at(slot).origId, copy->to, copy->id,
             outbox.at(slot).rounds);
    const ErrorCode result = router->sendLocal(copy, RX_SRC_LOCAL);
    if (result == ERRNO_SHOULD_RELEASE)
        packetPool.release(copy);
    // Not every refusal comes with a NAK. One that did has already been counted, which makes this a no-op.
    int failed = -1;
    if (result != ERRNO_OK && outbox.onLiveFailed(id, now, &failed) == OutboxCore::FailResult::GaveUp)
        freePacket(failed);
}

int32_t MeshBoost::runOnce()
{
    const uint32_t now = Time::getMillis();
    if (!powerUpdatedOnce || now - lastPowerUpdateMs >= POWER_UPDATE_MS) {
        powerUpdatedOnce = true;
        lastPowerUpdateMs = now;
        updatePower(now);
    }

    if (!markedStable && now >= BootGuard::STABLE_AFTER_MS) {
        markedStable = true;
        bootGuardStable();
    }

    ageRestored(now);
    if (outboxSignature() != savedSignature && now - lastSaveMs >= OUTBOX_SAVE_SPACING_MS)
        saveOutbox(now);

    const int ackSlot = outbox.nextPhoneAck();
    if (ackSlot >= 0) {
        sendPhoneAck(ackSlot);
        return BUSY_INTERVAL_MS;
    }

    const int expired = outbox.expire(now);
    if (expired >= 0) {
        LOG_INFO("MeshBoost: stopped holding a DM that was never confirmed");
        freePacket(expired);
    }

    if (settings.outboxEnabled) {
        const int due = outbox.nextDue(now);
        if (due >= 0 && airTime && airTime->isTxAllowedChannelUtil(true) && airTime->isTxAllowedAirUtil())
            sendRedelivery(due, now);
    }

    return outbox.waiting() ? BUSY_INTERVAL_MS : IDLE_INTERVAL_MS;
}

void MeshBoost::setSaverEnabled(bool on)
{
    settings.saverEnabled = on;
    saveSettings();
    updatePower(Time::getMillis());
}

void MeshBoost::setOutboxEnabled(bool on)
{
    settings.outboxEnabled = on;
    saveSettings();
}

void MeshBoost::setHopStretchEnabled(bool on)
{
    settings.hopStretchEnabled = on;
    saveSettings();
}

void MeshBoost::loadSettings()
{
#ifdef FSCom
    concurrency::LockGuard g(spiLock);
    auto file = FSCom.open(SETTINGS_FILE, FILE_O_READ);
    if (!file)
        return;
    SettingsFile data{};
    const bool ok = file.read((uint8_t *)&data, sizeof(data)) == sizeof(data) && data.magic == SETTINGS_MAGIC &&
                    data.version == SETTINGS_VERSION;
    file.close();
    if (!ok) {
        LOG_WARN("MeshBoost: settings file invalid, using defaults");
        return;
    }
    settings.saverEnabled = data.saverEnabled;
    settings.outboxEnabled = data.outboxEnabled;
    settings.hopStretchEnabled = data.hopStretchEnabled;
#endif
}

void MeshBoost::saveSettings()
{
#ifdef FSCom
    const SettingsFile data{SETTINGS_MAGIC, SETTINGS_VERSION, settings.saverEnabled, settings.outboxEnabled,
                            settings.hopStretchEnabled};
    if (!writePrefs(SETTINGS_FILE, reinterpret_cast<const uint8_t *>(&data), sizeof(data)))
        LOG_WARN("MeshBoost: failed to write %s", SETTINGS_FILE);
#endif
}

// A DM a relay has only just taken on is usually confirmed within seconds: not worth a flash write.
bool MeshBoost::isWorthSaving(int slot) const
{
    const OutboxCore::Entry &e = outbox.at(slot);
    return packets[slot] && e.state != OutboxCore::State::Free && e.phoneAck != OutboxCore::PhoneAck::Delivered &&
           e.rounds < OutboxCore::MAX_ROUNDS && (e.state != OutboxCore::State::HandedOff || e.rounds > 0);
}

uint32_t MeshBoost::outboxSignature() const
{
    uint32_t sig = 0;
    for (int i = 0; i < OutboxCore::CAPACITY; i++) {
        if (!isWorthSaving(i))
            continue;
        const OutboxCore::Entry &e = outbox.at(i);
        const uint32_t parts[] = {e.origId, e.dest, e.rounds, e.handoffs, e.refused};
        sig += outboxfile::checksum(reinterpret_cast<const uint8_t *>(parts), sizeof(parts));
    }
    return sig;
}

void MeshBoost::saveOutbox(uint32_t now)
{
    lastSaveMs = now;
    savedSignature = outboxSignature(); // also after a failure: try again at the next change, not every few seconds
#if defined(FSCom) && !defined(MESHTASTIC_ENCRYPTED_STORAGE)
    int order[OutboxCore::CAPACITY];
    const int held = outbox.listByAge(order);
    std::vector<OutboxRecord> records;
    for (int i = 0; i < held; i++) {
        const int slot = order[i];
        if (!isWorthSaving(slot))
            continue;
        const OutboxCore::Entry &e = outbox.at(slot);
        const meshtastic_MeshPacket &p = *packets[slot];
        OutboxRecord r{};
        r.dest = e.dest;
        r.id = e.origId;
        r.ageSecs = (now - e.storedMs) / 1000;
        r.savedTime = getValidTime(RTCQualityFromNet);
        r.replyId = p.decoded.reply_id;
        r.emoji = p.decoded.emoji;
        r.portnum = p.decoded.portnum;
        r.channel = p.channel;
        r.hopLimit = p.hop_limit;
        r.pki = p.pki_encrypted;
        r.rounds = e.rounds;
        r.handoffs = e.handoffs;
        r.refused = e.refused;
        r.textLen = std::min<size_t>(p.decoded.payload.size, OutboxRecord::MAX_TEXT);
        memcpy(r.text, p.decoded.payload.bytes, r.textLen);
        records.push_back(r);
    }
    if (records.empty()) {
        concurrency::LockGuard g(spiLock);
        if (FSCom.exists(OUTBOX_FILE))
            FSCom.remove(OUTBOX_FILE);
        return;
    }
    std::vector<uint8_t> data(outboxfile::maxSize(records.size()));
    const size_t len = outboxfile::encode(records.data(), records.size(), data.data(), data.size());
    if (!len || !writePrefs(OUTBOX_FILE, data.data(), len))
        LOG_WARN("MeshBoost: failed to write %s", OUTBOX_FILE);
#endif
}

void MeshBoost::loadOutbox()
{
#if defined(FSCom) && !defined(MESHTASTIC_ENCRYPTED_STORAGE)
    std::vector<uint8_t> data(outboxfile::maxSize(OutboxCore::CAPACITY));
    size_t len = 0;
    {
        concurrency::LockGuard g(spiLock);
        if (!FSCom.exists(OUTBOX_FILE))
            return;
        auto file = FSCom.open(OUTBOX_FILE, FILE_O_READ);
        if (!file)
            return;
        len = file.read(data.data(), data.size());
        file.close();
    }
    std::vector<OutboxRecord> records(OutboxCore::CAPACITY);
    const int count = outboxfile::decode(data.data(), std::min(len, data.size()), records.data(), records.size());
    if (count < 0) {
        LOG_WARN("MeshBoost: held DMs in flash are damaged, ignoring them");
        return;
    }
    const uint32_t now = Time::getMillis();
    for (int i = 0; i < count; i++) {
        const OutboxRecord &r = records[i];
        const uint32_t ageMs = std::min<uint32_t>(r.ageSecs, OutboxCore::TTL_MS / 1000) * 1000;
        const int slot = outbox.restore(r.dest, r.id, r.rounds, r.handoffs, r.refused, ageMs, now);
        if (slot < 0)
            continue;
        auto *p = new (std::nothrow) meshtastic_MeshPacket(meshtastic_MeshPacket_init_zero);
        if (!p) {
            outbox.release(slot);
            continue;
        }
        p->from = nodeDB->getNodeNum();
        p->to = r.dest;
        p->id = r.id;
        p->channel = r.channel;
        p->hop_limit = r.hopLimit;
        p->want_ack = true;
        p->pki_encrypted = r.pki;
        p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        p->decoded.portnum = static_cast<meshtastic_PortNum>(r.portnum);
        p->decoded.reply_id = r.replyId;
        p->decoded.emoji = r.emoji;
        p->decoded.payload.size = r.textLen;
        memcpy(p->decoded.payload.bytes, r.text, r.textLen);
        freePacket(slot);
        packets[slot] = p;
        restoredIds[slot] = r.id;
        restoredTimes[slot] = r.savedTime;
        restoredPending |= r.savedTime != 0;
    }
    savedSignature = outboxSignature();
    LOG_INFO("MeshBoost: %u held DMs restored from flash", outbox.waiting());
#endif
}

// How long we were switched off is only known once the clock is set, by GPS, an app or the mesh.
void MeshBoost::ageRestored(uint32_t now)
{
    if (!restoredPending)
        return;
    const uint32_t time = getValidTime(RTCQualityFromNet);
    if (!time)
        return;
    restoredPending = false;
    const uint32_t upSecs = now / 1000;
    for (int i = 0; i < OutboxCore::CAPACITY; i++) {
        const uint32_t since = restoredTimes[i] + upSecs;
        if (!restoredTimes[i] || outbox.at(i).state == OutboxCore::State::Free || outbox.at(i).origId != restoredIds[i] ||
            time <= since)
            continue;
        outbox.addAge(i, std::min<uint32_t>(time - since, OutboxCore::TTL_MS / 1000) * 1000, now);
    }
}

void meshBoostInit()
{
    if (meshBoost)
        return;
    meshBoost = new MeshBoost();
    meshBoost->loadSettings();
    meshBoost->loadOutbox();
    meshBoostModule = new MeshBoostModule();
    LOG_INFO("MeshBoost %s: saver=%d outbox=%d hopstretch=%d", MESHBOOST_VERSION, meshBoost->getSettings().saverEnabled,
             meshBoost->getSettings().outboxEnabled, meshBoost->getSettings().hopStretchEnabled);
}

uint32_t scaleBroadcastMs(uint32_t ms)
{
    return meshBoost ? BatterySaverPolicy::scaleMs(ms, meshBoost->intervalMultiplier()) : ms;
}

uint32_t scaleGpsIntervalMs(uint32_t ms)
{
    constexpr uint32_t ALWAYS_ON_MS = 10UL * 1000UL;
    if (!meshBoost || ms <= ALWAYS_ON_MS)
        return ms;
    return BatterySaverPolicy::scaleMs(ms, meshBoost->intervalMultiplier());
}

} // namespace meshboost

#else

namespace meshboost
{
uint32_t scaleBroadcastMs(uint32_t ms)
{
    return ms;
}
uint32_t scaleGpsIntervalMs(uint32_t ms)
{
    return ms;
}
} // namespace meshboost

#endif
