#pragma once
#include "meshboost/ClientLine.h"
#include "meshboost/MeshBoost.h"

#if !MESHTASTIC_EXCLUDE_MESHBOOST

#include "mesh-pb-constants.h"

class PhoneAPI;

// Gives every connected API client (the phone app on Bluetooth, a computer on USB, TCP clients) its own copy of
// each packet and queue status from the shared to-phone queues. State lives here, keyed by PhoneAPI*, rather than
// in PhoneAPI itself, whose layout must not grow (see the access-control notes in PhoneAPI.h).
namespace meshboost
{
void fanoutRegister(PhoneAPI *client);
void fanoutUnregister(PhoneAPI *client);
// The connection closed: messages still queued for it are kept for its return, the rest is released.
void fanoutDrop(PhoneAPI *client);

// `source` took this from the shared queue; copy it to the other clients that are receiving packets.
void fanoutSharePacket(PhoneAPI *source, const meshtastic_MeshPacket &p);
void fanoutShareStatus(PhoneAPI *source, const meshtastic_QueueStatus &s);

// A packet `client` sent to the radio. Clients that use the MeshBoost status channel get its replies; others
// (the phone app) never see them.
void fanoutNoteSent(PhoneAPI *client, const meshtastic_MeshPacket &p);
// A text message `client` is sending. The firmware never echoes what a client sends back to any client, so the
// cyberdeck would miss everything typed on the phone; clients that use the MeshBoost channel get a copy.
void fanoutShareSentText(PhoneAPI *client, const meshtastic_MeshPacket &p);

// Whether `client` should leave app-only messages (the MQTT proxy, notifications) to another one: they go to a single
// client, and the cyberdeck can neither reach the MQTT server for us nor show them.
bool fanoutLeavesToApp(PhoneAPI *client);

// Whether `client` should be handed `p` at all.
bool fanoutWants(PhoneAPI *client, const meshtastic_MeshPacket &p);

// Deliver a MeshBoost status reply only to the clients that use that channel, waking just them. Takes ownership
// of `p` and returns true; returns false (keeping ownership) when no such client is known, so the caller can fall
// back to MeshService::sendToPhone().
bool fanoutDeliverMeshBoostReply(meshtastic_MeshPacket *p);

// API clients receiving packets right now.
ClientCounts fanoutCountClients();

// The next copy another client shared with `client`, or nullptr. Release it to packetPool / queueStatusPool.
meshtastic_MeshPacket *fanoutTakePacket(PhoneAPI *client);
meshtastic_QueueStatus *fanoutTakeStatus(PhoneAPI *client);
} // namespace meshboost

#endif
