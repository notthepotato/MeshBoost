#include "meshboost/ApiFanoutGlue.h"

#if !MESHTASTIC_EXCLUDE_MESHBOOST

#include "MeshService.h"
#include "MeshTypes.h"
#include "NodeDB.h"
#include "PhoneAPI.h"
#include "concurrency/LockGuard.h"
#include "meshboost/ApiFanout.h"
#include "meshboost/ApiProtocol.h"

namespace meshboost
{

namespace
{
constexpr uint8_t MAX_CLIENTS = 8;
constexpr uint8_t DEPTH = 8; // copies held per client before the oldest is dropped

// Created on first use: some PhoneAPIs (the web server's) are globals, constructed before this file's statics.
concurrency::Lock *fanoutLock()
{
    static concurrency::Lock lock;
    return &lock;
}

PhoneAPI *clients[MAX_CLIENTS] = {};
bool usesMeshBoost[MAX_CLIENTS] = {}; // has sent on the MeshBoost status channel (the cyberdeck does, the phone app doesn't)
FanoutHub<meshtastic_MeshPacket, MAX_CLIENTS, DEPTH> packetHub;
AwayBacklog<meshtastic_MeshPacket, 2, 10> backlog; // Bluetooth, everything else
FanoutHub<meshtastic_QueueStatus, MAX_CLIENTS, DEPTH> statusHub;

bool isMeshBoostReply(const meshtastic_MeshPacket &p)
{
    return p.which_payload_variant == meshtastic_MeshPacket_decoded_tag && p.decoded.portnum == API_PORTNUM;
}

// What a user would miss: messages, and what became of the ones they sent.
bool isWorthKeeping(const meshtastic_MeshPacket &p)
{
    if (p.which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return false;
    return IS_ONE_OF(p.decoded.portnum, meshtastic_PortNum_TEXT_MESSAGE_APP, meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP,
                     meshtastic_PortNum_ALERT_APP, meshtastic_PortNum_WAYPOINT_APP, meshtastic_PortNum_DETECTION_SENSOR_APP) ||
           (p.decoded.portnum == meshtastic_PortNum_ROUTING_APP && p.decoded.request_id != 0);
}

uint8_t kindOf(const PhoneAPI *client)
{
    return client->meshBoostLink() == ClientLink::Bluetooth ? 0 : 1;
}

int indexOf(const PhoneAPI *client)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i] == client)
            return i;
    return -1;
}

// Clients other than `source` that are past their config download (and, for MeshBoost status replies, use that
// channel). Caller holds fanoutLock().
size_t receivingClients(const PhoneAPI *source, bool meshBoostOnly, const void *out[MAX_CLIENTS])
{
    size_t n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        PhoneAPI *c = clients[i];
        if (c && c != source && c->isSendingPackets() && (!meshBoostOnly || usesMeshBoost[i]))
            out[n++] = c;
    }
    return n;
}

meshtastic_MeshPacket *copyPacket(const meshtastic_MeshPacket &p)
{
    return packetPool.allocCopy(p, 0); // never wait: a missing copy is better than a stalled main loop
}

void releasePacket(meshtastic_MeshPacket *p)
{
    packetPool.release(p);
}

meshtastic_QueueStatus *copyStatus(const meshtastic_QueueStatus &s)
{
    return queueStatusPool.allocCopy(s, 0);
}

void releaseStatus(meshtastic_QueueStatus *s)
{
    queueStatusPool.release(s);
}

// `source` took `p` from the shared queue: keep a copy for apps that connect another way and are away right now.
// Caller holds fanoutLock().
void keepForAway(const PhoneAPI *source, const meshtastic_MeshPacket &p)
{
    if (!isWorthKeeping(p))
        return;
    const uint8_t kind = 1 - kindOf(source);
    bool reading = false;
    for (PhoneAPI *c : clients)
        reading |= c && kindOf(c) == kind && c->isSendingPackets();
    if (!backlog.wants(kind, reading))
        return;
    if (meshtastic_MeshPacket *copy = copyPacket(p))
        if (meshtastic_MeshPacket *evicted = backlog.keep(kind, copy))
            releasePacket(evicted);
}

// Tell each target its copy is waiting (a Bluetooth phone only reads when notified). Called without the lock held.
void wake(const void *const *targets, size_t n)
{
    for (size_t i = 0; i < n; i++)
        static_cast<PhoneAPI *>(const_cast<void *>(targets[i]))->meshBoostWake();
}
} // namespace

void fanoutRegister(PhoneAPI *client)
{
    concurrency::LockGuard g(fanoutLock());
    for (PhoneAPI *c : clients)
        if (c == client)
            return;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i]) {
            clients[i] = client;
            usesMeshBoost[i] = false;
            return;
        }
    }
}

void fanoutUnregister(PhoneAPI *client)
{
    concurrency::LockGuard g(fanoutLock());
    packetHub.drop(client, releasePacket);
    statusHub.drop(client, releaseStatus);
    const int i = indexOf(client);
    if (i >= 0) {
        clients[i] = nullptr;
        usesMeshBoost[i] = false;
    }
}

void fanoutDrop(PhoneAPI *client)
{
    concurrency::LockGuard g(fanoutLock());
    // Messages it was sent but had not read yet wait for its return.
    const uint8_t kind = kindOf(client);
    packetHub.drop(client, [kind](meshtastic_MeshPacket *p) {
        meshtastic_MeshPacket *unwanted = isWorthKeeping(*p) ? backlog.keep(kind, p) : p;
        if (unwanted)
            releasePacket(unwanted);
    });
    statusHub.drop(client, releaseStatus);
    const int i = indexOf(client);
    if (i >= 0)
        usesMeshBoost[i] = false; // a new connection on this transport may be a different program
}

void fanoutNoteSent(PhoneAPI *client, const meshtastic_MeshPacket &p)
{
    if (!isMeshBoostReply(p))
        return;
    concurrency::LockGuard g(fanoutLock());
    const int i = indexOf(client);
    if (i >= 0)
        usesMeshBoost[i] = true;
}

void fanoutShareSentText(PhoneAPI *client, const meshtastic_MeshPacket &p)
{
    if (p.which_payload_variant != meshtastic_MeshPacket_decoded_tag ||
        p.decoded.portnum != meshtastic_PortNum_TEXT_MESSAGE_APP || !nodeDB)
        return;
    meshtastic_MeshPacket copy = p;
    copy.from = nodeDB->getNodeNum(); // clients send with from = 0
    const void *targets[MAX_CLIENTS];
    size_t n;
    {
        concurrency::LockGuard g(fanoutLock());
        n = receivingClients(client, true, targets);
        if (!n || !packetHub.share(client, copy, targets, n, copyPacket, releasePacket))
            return;
    }
    wake(targets, n);
}

bool fanoutWants(PhoneAPI *client, const meshtastic_MeshPacket &p)
{
    if (!isMeshBoostReply(p))
        return true;
    concurrency::LockGuard g(fanoutLock());
    const int i = indexOf(client);
    return i < 0 || usesMeshBoost[i]; // unregistered (registry full): old behavior, take everything
}

bool fanoutLeavesToApp(PhoneAPI *client)
{
    concurrency::LockGuard g(fanoutLock());
    const int self = indexOf(client);
    if (self < 0 || !usesMeshBoost[self])
        return false;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i] && !usesMeshBoost[i] && clients[i]->isSendingPackets())
            return true;
    return false;
}

void fanoutSharePacket(PhoneAPI *source, const meshtastic_MeshPacket &p)
{
    const void *targets[MAX_CLIENTS];
    size_t n;
    {
        concurrency::LockGuard g(fanoutLock());
        keepForAway(source, p);
        n = receivingClients(source, isMeshBoostReply(p), targets);
        if (!n || !packetHub.share(source, p, targets, n, copyPacket, releasePacket))
            return;
    }
    wake(targets, n);
}

void fanoutShareStatus(PhoneAPI *source, const meshtastic_QueueStatus &s)
{
    const void *targets[MAX_CLIENTS];
    size_t n;
    {
        concurrency::LockGuard g(fanoutLock());
        n = receivingClients(source, false, targets);
        if (!n || !statusHub.share(source, s, targets, n, copyStatus, releaseStatus))
            return;
    }
    wake(targets, n);
}

bool fanoutDeliverMeshBoostReply(meshtastic_MeshPacket *p)
{
    const void *targets[MAX_CLIENTS];
    size_t n;
    {
        concurrency::LockGuard g(fanoutLock());
        n = receivingClients(nullptr, true, targets);
        if (!n)
            return false;
        packetHub.share(nullptr, *p, targets, n, copyPacket, releasePacket);
    }
    packetPool.release(p);
    wake(targets, n);
    return true;
}

ClientCounts fanoutCountClients()
{
    concurrency::LockGuard g(fanoutLock());
    ClientCounts counts;
    for (PhoneAPI *c : clients)
        if (c && c->isSendingPackets())
            counts.add(c->meshBoostLink());
    return counts;
}

meshtastic_MeshPacket *fanoutTakePacket(PhoneAPI *client)
{
    concurrency::LockGuard g(fanoutLock());
    const uint8_t kind = kindOf(client);
    backlog.noteReading(kind);
    if (meshtastic_MeshPacket *kept = backlog.take(kind))
        return kept;
    return packetHub.take(client);
}

meshtastic_QueueStatus *fanoutTakeStatus(PhoneAPI *client)
{
    concurrency::LockGuard g(fanoutLock());
    return statusHub.take(client);
}

} // namespace meshboost

#endif
