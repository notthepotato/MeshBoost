// The MeshBoost DM outbox (src/meshboost/MeshBoost.cpp) wired into the real ReliableRouter and RoutingModule, on a
// virtual clock with a captured radio. test_meshboost_outbox pins the decisions of OutboxCore on its own; this
// suite pins that the router hooks reach it with a packet that is still alive, in the right order.
//
// Why: the hooks sit between "the router stops retrying" and "the packet copy is freed", and the ACKs they react
// to are looped back through RoutingModule. A hook moved past stopRetransmission() reads a released packet or
// finds nothing, and no compile error says so.
//
// Regressions guarded: a DM that a relay repeated but the destination never confirmed is forgotten; a direct
// neighbor gets a held DM under a new id (it shows twice there if only the ACK was lost); an ACK for a new id is
// not reported against the id the phone knows; a late ACK doesn't stop the next copy; a DM the user sends again
// goes out twice; and a DM refused for a missing key is not sent again.
//
// Harness taken from test_reliable_ack_matrix.

#include "MeshTypes.h" // before TestUtil.h: provides NodeNum etc.
#include "TestUtil.h"
#include <unity.h>

#include "UptimeClock.h"
#include "airtime.h"
#include "configuration.h"
#include "gps/RTC.h"
#include "mesh/Channels.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioInterface.h"
#include "mesh/ReliableRouter.h"
#include "mesh/mesh-pb-constants.h"
#include "meshboost/MeshBoost.h"
#include "modules/RoutingModule.h"
#include <cstring>
#include <memory>
#include <vector>

static constexpr NodeNum kLocalNode = 0x11111111;
static constexpr NodeNum kRemoteNode = 0x22222222;
static constexpr uint8_t kRelayByte = 0x99;
static constexpr uint32_t kSec = 1000;
static constexpr uint32_t kMin = 60 * kSec;

class MockNodeDB : public NodeDB
{
  public:
    void clearTestNodes()
    {
        testNodes.clear();
        meshNodes = &testNodes;
        numMeshNodes = 0;
    }

    void addNode(NodeNum num, uint8_t publicKeySize = 0)
    {
        meshtastic_NodeInfoLite node = meshtastic_NodeInfoLite_init_zero;
        node.num = num;
        node.last_heard = getTime();
        node.public_key.size = publicKeySize;
        if (publicKeySize)
            memset(node.public_key.bytes, 0x5C, publicKeySize);
        nodeInfoLiteSetBit(&node, NODEINFO_BITFIELD_HAS_USER_MASK, true);
        testNodes.push_back(node);
        meshNodes = &testNodes;
        numMeshNodes = testNodes.size();
    }

    void addNodeWithKey(NodeNum num, const uint8_t *publicKey)
    {
        addNode(num, 32);
        memcpy(testNodes.back().public_key.bytes, publicKey, 32);
    }

    std::vector<meshtastic_NodeInfoLite> testNodes;
};

class RouterShim : public ReliableRouter
{
  public:
    using NextHopRouter::doRetransmissions;
    size_t pendingCount() const { return pending.size(); }
    bool filterForTest(const meshtastic_MeshPacket *p) { return ReliableRouter::shouldFilterReceived(p); }
    void sniffForTest(const meshtastic_MeshPacket *p, const meshtastic_Routing *c) { ReliableRouter::sniffReceived(p, c); }
    void clearPendingForTest()
    {
        while (!pending.empty())
            stopRetransmission(pending.begin()->first);
    }
};

class MeshBoostShim : public meshboost::MeshBoost
{
  public:
    using MeshBoost::runOnce;
};

class TimedCaptureRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        sentPackets.push_back(*p);
        packetPool.release(p);
        return ERRNO_OK;
    }

    bool cancelSending(NodeNum from, PacketId id) override
    {
        (void)from;
        (void)id;
        cancelCount++;
        return false;
    }

    bool findInTxQueue(NodeNum from, PacketId id) override
    {
        (void)from;
        (void)id;
        return false;
    }

    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return packetTimeMsec;
    }

    void reset()
    {
        sentPackets.clear();
        cancelCount = 0;
        packetTimeMsec = 0;
    }

    std::vector<meshtastic_MeshPacket> sentPackets;
    uint32_t cancelCount = 0;
    uint32_t packetTimeMsec = 0;
};

class ScopedAirTimeFixture
{
  public:
    ScopedAirTimeFixture() : previous(airTime) { airTime = &instance; }
    ~ScopedAirTimeFixture() { airTime = previous; }

  private:
    AirTime instance;
    AirTime *previous;
};

static MockNodeDB *mockNodeDB = nullptr;
static RouterShim *shim = nullptr;
static TimedCaptureRadio *radio = nullptr;
static MeshBoostShim *boost = nullptr;
static std::unique_ptr<ScopedAirTimeFixture> airTimeFixture;
static PacketId nextTestPacketId = 0x7A000000;

static void configureChannels()
{
    memset(&channelFile, 0, sizeof(channelFile));
    channelFile.channels_count = 2;

    meshtastic_Channel primary = meshtastic_Channel_init_default;
    primary.index = 0;
    primary.has_settings = true;
    primary.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(primary.settings.name, "primary", sizeof(primary.settings.name) - 1);

    meshtastic_Channel secondary = meshtastic_Channel_init_default;
    secondary.index = 1;
    secondary.has_settings = true;
    secondary.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(secondary.settings.name, "second", sizeof(secondary.settings.name) - 1);
    secondary.settings.psk.size = 32;
    memset(secondary.settings.psk.bytes, 0xAB, secondary.settings.psk.size);

    channelFile.channels[0] = primary;
    channelFile.channels[1] = secondary;
    channels.onConfigChanged();
}

// ---------------------------------------------------------------------------
// The other end of the air
// ---------------------------------------------------------------------------

static PacketId sendDm(const char *text)
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->to = kRemoteNode;
    p->id = nextTestPacketId++;
    p->channel = 1;
    p->hop_limit = 3;
    p->want_ack = true;
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    p->decoded.payload.size = strlen(text);
    memcpy(p->decoded.payload.bytes, text, p->decoded.payload.size);
    const PacketId id = p->id;
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, shim->sendLocal(p, RX_SRC_USER));
    return id;
}

static meshtastic_MeshPacket fromRemote(NodeNum to, uint8_t hopsAway)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = kRemoteNode;
    p.to = to;
    p.id = nextTestPacketId++;
    p.channel = 1;
    p.hop_start = 3;
    p.hop_limit = 3 - hopsAway;
    p.relay_node = hopsAway ? kRelayByte : 0x22;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    return p;
}

// Any broadcast of the remote's, which is what tells the outbox that it is back.
static void hearRemote(uint8_t hopsAway)
{
    meshtastic_MeshPacket p = fromRemote(NODENUM_BROADCAST, hopsAway);
    p.decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
    shim->filterForTest(&p);
}

// The remote answers `id` with an ACK (NONE) or an error.
static void remoteAnswers(PacketId id, meshtastic_Routing_Error error, uint8_t hopsAway)
{
    meshtastic_MeshPacket p = fromRemote(kLocalNode, hopsAway);
    p.decoded.portnum = meshtastic_PortNum_ROUTING_APP;
    p.decoded.request_id = id;
    meshtastic_Routing r = meshtastic_Routing_init_zero;
    r.which_variant = meshtastic_Routing_error_reason_tag;
    r.error_reason = error;
    shim->filterForTest(&p);
    shim->sniffForTest(&p, &r);
}

// A relay repeats the last packet we sent, and we overhear it.
static void relayRepeatsLast()
{
    TEST_ASSERT_FALSE(radio->sentPackets.empty());
    meshtastic_MeshPacket p = radio->sentPackets.back();
    p.from = kLocalNode;
    p.hop_limit--;
    p.relay_node = kRelayByte;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    shim->filterForTest(&p);
}

static void run(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += kSec) {
        Time::advanceTestMillis(kSec);
        shim->doRetransmissions();
        boost->runOnce();
    }
}

// Lets a DM run out of retries. Returns with nothing pending.
static void runUntilGivenUp()
{
    for (int i = 0; i < 600 && shim->pendingCount(); i++)
        run(kSec);
    TEST_ASSERT_EQUAL_UINT32(0, shim->pendingCount());
}

// Empties the phone queue, counting delivery ACKs from the remote for `id`.
static int phoneDeliveries(PacketId id)
{
    int n = 0;
    while (meshtastic_MeshPacket *q = service->getForPhone()) {
        if (q->decoded.portnum == meshtastic_PortNum_ROUTING_APP && q->decoded.request_id == id && q->from == kRemoteNode)
            n++;
        service->releaseToPool(q);
    }
    return n;
}

void setUp(void)
{
    Time::setTestMillis(10 * kMin);
    myNodeInfo.my_node_num = kLocalNode;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    config.lora.override_duty_cycle = true;
    config.lora.hop_limit = 3;
    config.security.private_key.size = 0;
    owner.is_licensed = false;
    owner.public_key.size = 0; // else the PKI_UNKNOWN_PUBKEY handler uses nodeInfoModule, null here
    mockNodeDB->clearTestNodes();
    mockNodeDB->addNode(kLocalNode);
    mockNodeDB->addNode(kRemoteNode);
    shim->clearPendingForTest();
    radio->reset();
    phoneDeliveries(0);
    configureChannels();
    boost = new MeshBoostShim();
    meshboost::meshBoost = boost;
}

void tearDown(void)
{
    meshboost::meshBoost = nullptr;
    boost->clearOutbox();
    delete boost;
    boost = nullptr;
}

void test_relayed_but_unconfirmed_dm_goes_out_again_and_is_reported_delivered(void)
{
    const PacketId id = sendDm("hello");
    TEST_ASSERT_EQUAL_UINT32(1, radio->sentPackets.size());
    relayRepeatsLast();
    TEST_ASSERT_EQUAL_UINT32(0, shim->pendingCount()); // the router is done with it
    run(5 * kMin);
    TEST_ASSERT_EQUAL_UINT32(1, radio->sentPackets.size());

    hearRemote(2);
    run(2 * kSec); // less than the router's own first retry, which repeats the redelivery
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    const PacketId again = radio->sentPackets.back().id;
    TEST_ASSERT_NOT_EQUAL(id, again); // relays would drop the old id

    TEST_ASSERT_EQUAL_INT(0, phoneDeliveries(id));
    remoteAnswers(again, meshtastic_Routing_Error_NONE, 2);
    run(10 * kSec);
    TEST_ASSERT_EQUAL_INT(1, phoneDeliveries(id));
    hearRemote(2);
    run(20 * kMin);
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
}

void test_confirmed_dm_is_not_sent_again(void)
{
    const PacketId id = sendDm("hello");
    relayRepeatsLast();
    remoteAnswers(id, meshtastic_Routing_Error_NONE, 2);
    hearRemote(0);
    run(20 * kMin);
    hearRemote(0);
    run(kMin);
    TEST_ASSERT_EQUAL_UINT32(1, radio->sentPackets.size());
}

void test_dm_to_a_returning_direct_neighbor_repeats_its_id(void)
{
    const PacketId id = sendDm("hello");
    runUntilGivenUp();
    const size_t tries = radio->sentPackets.size();
    TEST_ASSERT_EQUAL_UINT8(1, boost->outboxWaiting());
    hearRemote(0);
    run(2 * kMin);
    TEST_ASSERT_TRUE(radio->sentPackets.size() > tries);
    TEST_ASSERT_EQUAL_HEX32(id, radio->sentPackets[tries].id);
    remoteAnswers(id, meshtastic_Routing_Error_NONE, 0);
    TEST_ASSERT_EQUAL_UINT32(0, shim->pendingCount());
    TEST_ASSERT_EQUAL_UINT8(0, boost->outboxWaiting());
}

void test_late_ack_stops_the_held_copy(void)
{
    const PacketId id = sendDm("hello");
    runUntilGivenUp();
    const size_t tries = radio->sentPackets.size();
    remoteAnswers(id, meshtastic_Routing_Error_NONE, 2);
    hearRemote(2);
    run(10 * kMin);
    TEST_ASSERT_EQUAL_UINT32(tries, radio->sentPackets.size());
}

void test_dm_sent_again_by_hand_replaces_the_held_one(void)
{
    sendDm("hello");
    runUntilGivenUp();
    sendDm("something else");
    runUntilGivenUp();
    TEST_ASSERT_EQUAL_UINT8(2, boost->outboxWaiting());
    const PacketId again = sendDm("hello");
    TEST_ASSERT_EQUAL_UINT8(1, boost->outboxWaiting());
    remoteAnswers(again, meshtastic_Routing_Error_NONE, 0);
    TEST_ASSERT_EQUAL_UINT8(1, boost->outboxWaiting());
}

void test_dm_refused_for_a_missing_key_goes_out_again_under_a_new_id(void)
{
    const PacketId id = sendDm("hello");
    remoteAnswers(id, meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY, 0);
    TEST_ASSERT_EQUAL_UINT32(0, shim->pendingCount());
    TEST_ASSERT_EQUAL_UINT32(1, radio->sentPackets.size());
    hearRemote(0);
    run(kMin + 10 * kSec);
    TEST_ASSERT_TRUE(radio->sentPackets.size() > 1);
    TEST_ASSERT_NOT_EQUAL(id, radio->sentPackets[1].id);
}

void test_held_dm_survives_a_restart(void)
{
    const PacketId id = sendDm("hello");
    runUntilGivenUp();
    run(30 * kSec);

    MeshBoostShim *restarted = new MeshBoostShim();
    restarted->loadOutbox();
    TEST_ASSERT_EQUAL_UINT8(1, restarted->outboxWaiting());
    MeshBoostShim *old = boost;
    meshboost::meshBoost = boost = restarted;
    radio->reset();
    hearRemote(0);
    run(2 * kMin);
    TEST_ASSERT_FALSE(radio->sentPackets.empty());
    TEST_ASSERT_EQUAL_HEX32(id, radio->sentPackets[0].id);
    remoteAnswers(id, meshtastic_Routing_Error_NONE, 0);
    run(30 * kSec);

    MeshBoostShim empty;
    empty.loadOutbox();
    TEST_ASSERT_EQUAL_UINT8(0, empty.outboxWaiting());
    old->clearOutbox();
    delete old;
}

void test_dm_refused_for_good_is_not_held(void)
{
    const PacketId id = sendDm("hello");
    remoteAnswers(id, meshtastic_Routing_Error_NO_CHANNEL, 0);
    hearRemote(0);
    run(5 * kMin);
    TEST_ASSERT_EQUAL_UINT32(1, radio->sentPackets.size());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();

    airTimeFixture = std::make_unique<ScopedAirTimeFixture>();
    mockNodeDB = new MockNodeDB();
    nodeDB = mockNodeDB;
    shim = new RouterShim();
    auto capture = std::make_unique<TimedCaptureRadio>();
    radio = capture.get();
    shim->addInterface(std::move(capture));
    routingModule = new RoutingModule();
    router = shim;
    service = new MeshService();

    RUN_TEST(test_relayed_but_unconfirmed_dm_goes_out_again_and_is_reported_delivered);
    RUN_TEST(test_confirmed_dm_is_not_sent_again);
    RUN_TEST(test_dm_to_a_returning_direct_neighbor_repeats_its_id);
    RUN_TEST(test_late_ack_stops_the_held_copy);
    RUN_TEST(test_dm_sent_again_by_hand_replaces_the_held_one);
    RUN_TEST(test_dm_refused_for_a_missing_key_goes_out_again_under_a_new_id);
    RUN_TEST(test_held_dm_survives_a_restart);
    RUN_TEST(test_dm_refused_for_good_is_not_held);

    int result = UNITY_END();
    airTimeFixture.reset();
    exit(result);
}

void loop() {}
