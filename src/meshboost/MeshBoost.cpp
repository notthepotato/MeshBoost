#include "meshboost/MeshBoost.h"

#if !MESHTASTIC_EXCLUDE_MESHBOOST

#include "FSCommon.h"
#include "MeshRadio.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "PowerStatus.h"
#include "Router.h"
#include "SPILock.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "meshUtils.h"
#include "meshboost/HopPolicy.h"
#include "meshboost/MeshBoostModule.h"
#include "modules/RoutingModule.h"
#include <new>

namespace meshboost
{

MeshBoost *meshBoost = nullptr;

namespace
{
constexpr const char *SETTINGS_FILE = "/prefs/meshboost";
constexpr uint32_t SETTINGS_MAGIC = 0x5453424D; // "MBST" little-endian
constexpr uint8_t SETTINGS_VERSION = 1;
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
        switch (outbox.onAck(ackId, getFrom(p), now, &slot)) {
        case OutboxCore::AckResult::Report:
            setIntervalFromNow(0);
            break;
        case OutboxCore::AckResult::Done:
            LOG_DEBUG("MeshBoost: DM 0x%08x confirmed by 0x%08x", ackId, getFrom(p));
            freePacket(slot);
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
    concurrency::LockGuard g(spiLock);
    FSCom.mkdir("/prefs");
    if (FSCom.exists(SETTINGS_FILE))
        FSCom.remove(SETTINGS_FILE);
    auto file = FSCom.open(SETTINGS_FILE, FILE_O_WRITE);
    if (!file) {
        LOG_WARN("MeshBoost: failed to open %s for writing", SETTINGS_FILE);
        return;
    }
    SettingsFile data{SETTINGS_MAGIC, SETTINGS_VERSION, settings.saverEnabled, settings.outboxEnabled,
                      settings.hopStretchEnabled};
    file.write((uint8_t *)&data, sizeof(data));
    file.flush();
    file.close();
#endif
}

void meshBoostInit()
{
    if (meshBoost)
        return;
    meshBoost = new MeshBoost();
    meshBoost->loadSettings();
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
