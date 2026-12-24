#include "meshboost/MeshBoostModule.h"

#if !MESHTASTIC_EXCLUDE_MESHBOOST

#include "MeshService.h"
#include "NodeDB.h"
#include "PowerStatus.h"
#include "meshboost/ApiFanoutGlue.h"
#include "meshboost/ApiProtocol.h"

namespace meshboost
{

MeshBoostModule *meshBoostModule = nullptr;

MeshBoostModule::MeshBoostModule() : SinglePortModule("MeshBoost", static_cast<meshtastic_PortNum>(API_PORTNUM)) {}

static ApiStatus collectStatus()
{
    ApiStatus s;
    const ClientCounts clients = fanoutCountClients();
    s.clients = clients.total();
    s.bleClients = clients.of(ClientLink::Bluetooth);
    if (powerStatus) {
        s.hasBattery = powerStatus->getHasBattery();
        s.batteryPct = s.hasBattery ? powerStatus->getBatteryChargePercent() : 0;
        s.batteryMv = powerStatus->getBatteryVoltageMv();
        s.externalPower = powerStatus->getHasUSB() || powerStatus->getIsCharging();
        s.charging = powerStatus->getIsCharging();
    }
    if (!meshBoost)
        return s;
    const Settings &st = meshBoost->getSettings();
    s.minutesLeft = s.externalPower ? 0 : meshBoost->minutesRemaining();
    s.saverOn = st.saverEnabled;
    s.saverLevel = static_cast<uint8_t>(meshBoost->saverLevel());
    s.saverMult = meshBoost->intervalMultiplier();
    s.outboxOn = st.outboxEnabled;
    s.outboxWaiting = meshBoost->outboxWaiting();
    s.hopsOn = st.hopStretchEnabled;
    const LinkSnapshot l = meshBoost->linkSnapshot();
    s.linkAny = l.any;
    s.rssi = l.lastRssi;
    s.snr = l.lastSnr;
    s.marginDb = l.lastMarginDb;
    s.avgMarginDb = l.avgMarginDb;
    s.minMarginDb = l.minMarginDb;
    s.samples = l.samples;
    s.sf = l.sf;
    s.ageSecs = l.ageSecs;
    s.lastFrom = l.lastFrom;
    s.lastHops = l.lastHops;
    return s;
}

static bool applyCommand(ApiCommand cmd)
{
    if (!meshBoost)
        return cmd == ApiCommand::Status;
    switch (cmd) {
    case ApiCommand::Status:
        return true;
    case ApiCommand::SaverOn:
    case ApiCommand::SaverOff:
        meshBoost->setSaverEnabled(cmd == ApiCommand::SaverOn);
        return true;
    case ApiCommand::OutboxOn:
    case ApiCommand::OutboxOff:
        meshBoost->setOutboxEnabled(cmd == ApiCommand::OutboxOn);
        return true;
    case ApiCommand::OutboxClear:
        meshBoost->clearOutbox();
        return true;
    case ApiCommand::HopsOn:
    case ApiCommand::HopsOff:
        meshBoost->setHopStretchEnabled(cmd == ApiCommand::HopsOn);
        return true;
    case ApiCommand::OutboxList: // answered in handleReceived()
    case ApiCommand::Unknown:
        break;
    }
    return false;
}

ProcessMessage MeshBoostModule::handleReceived(const meshtastic_MeshPacket &mp)
{
    // Local client only: handleToRadio() zeroes `from` on everything an API client sends, and radio
    // traffic on this port (which no MeshBoost node ever transmits) is never acted on.
    if (mp.from != 0 || !isToUs(&mp) || currentRequestSource != RX_SRC_USER ||
        mp.which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return ProcessMessage::CONTINUE;

    const ApiCommand cmd = parseApiCommand(mp.decoded.payload.bytes, mp.decoded.payload.size);
    bool ok = true;
    if (cmd != ApiCommand::Status && cmd != ApiCommand::OutboxList) {
        ok = applyCommand(cmd);
        LOG_INFO("MeshBoost: API command %u -> %s", static_cast<unsigned>(cmd), ok ? "ok" : "unknown");
    }
    ApiStatus status = collectStatus();
    status.ok = ok;

    meshtastic_MeshPacket *reply = allocDataPacket();
    if (!reply || !service)
        return ProcessMessage::STOP;
    reply->to = nodeDB->getNodeNum();
    reply->decoded.request_id = mp.id;
    char *out = reinterpret_cast<char *>(reply->decoded.payload.bytes);
    constexpr size_t cap = sizeof(reply->decoded.payload.bytes);
    if (cmd == ApiCommand::OutboxList) {
        ApiOutboxItem items[OutboxCore::CAPACITY];
        const uint8_t count = meshBoost ? meshBoost->listOutbox(items) : 0;
        reply->decoded.payload.size = formatApiOutbox(out, cap, MESHBOOST_VERSION, items, count);
    } else {
        reply->decoded.payload.size = formatApiStatus(out, cap, MESHBOOST_VERSION, status);
    }
    // Only to the clients that asked on this channel (the cyberdeck), so a phone app connected at the same
    // time isn't woken every couple of seconds for a packet it would ignore.
    if (!fanoutDeliverMeshBoostReply(reply))
        service->sendToPhone(reply);
    return ProcessMessage::STOP;
}

} // namespace meshboost

#endif
