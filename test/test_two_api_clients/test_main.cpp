// Two API clients on one node: the phone app on Bluetooth and the cyberdeck on USB, through the real PhoneAPI and the
// MeshBoost fan-out (src/meshboost/ApiFanout.cpp). test_meshboost_fanout covers the queues on their own.
//
// Why: stock firmware has one queue of packets for all clients, so whichever client reads first takes a packet from
// the other. Regressions guarded: a message that only one of two connected clients gets, and a message lost for the
// phone because it was out of range while the cyberdeck kept reading.
//
// Fixture taken from test_phone_api_config_dump.
#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#include "Channels.h"
#include "CryptoEngine.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "PhoneAPI.h"
#include "Router.h"
#include "mesh-pb-constants.h"
#include <cstring>
#include <vector>

extern bool heartbeatReceived;

namespace
{
using Ids = std::vector<uint32_t>;

class ApiClient : public PhoneAPI
{
  public:
    explicit ApiClient(bool bluetooth) { api_type = bluetooth ? TYPE_BLE : TYPE_SERIAL; }

    // The config-only handshake, up to where packets flow.
    void connect()
    {
        meshtastic_ToRadio request = meshtastic_ToRadio_init_zero;
        request.which_payload_variant = meshtastic_ToRadio_want_config_id_tag;
        request.want_config_id = SPECIAL_NONCE_ONLY_CONFIG;
        uint8_t buf[meshtastic_ToRadio_size];
        const size_t len = pb_encode_to_bytes(buf, sizeof(buf), &meshtastic_ToRadio_msg, &request);
        handleToRadio(buf, len);
        for (int i = 0; i < 600 && !isSendingPackets(); i++)
            readOne(nullptr);
        TEST_ASSERT_TRUE(isSendingPackets());
    }

    // Reads until idle, returning the ids of the packets received.
    Ids readAll()
    {
        Ids ids;
        for (int i = 0; i < 200 && available(); i++)
            readOne(&ids);
        return ids;
    }

  protected:
    bool checkIsConnected() override { return true; }

  private:
    void readOne(Ids *ids)
    {
        uint8_t buf[meshtastic_FromRadio_size];
        const size_t len = getFromRadio(buf);
        if (!len || !ids)
            return;
        meshtastic_FromRadio msg = meshtastic_FromRadio_init_zero;
        TEST_ASSERT_TRUE(pb_decode_from_bytes(buf, len, &meshtastic_FromRadio_msg, &msg));
        if (msg.which_payload_variant == meshtastic_FromRadio_packet_tag)
            ids->push_back(msg.packet.id);
    }
};

class TestRouter : public Router
{
};

struct GlobalState {
    MeshService *service;
    Router *router;
    NodeDB *nodeDB;
    concurrency::Lock *cryptLock;
    meshtastic_MyNodeInfo myNodeInfo;
    Channels channels;
    meshtastic_ChannelFile channelFile;
    meshtastic_LocalConfig config;
    meshtastic_LocalModuleConfig moduleConfig;
    meshtastic_DeviceState deviceState;
};

GlobalState *savedState = nullptr;
MeshService *mockService = nullptr;
TestRouter *testRouter = nullptr;
NodeDB *testNodeDB = nullptr;
ApiClient *phone = nullptr;
ApiClient *deck = nullptr;

void configureTestChannels()
{
    channelFile = meshtastic_ChannelFile_init_default;
    channelFile.channels_count = MAX_NUM_CHANNELS;
    for (pb_size_t i = 0; i < MAX_NUM_CHANNELS; i++) {
        channelFile.channels[i].index = (int8_t)i;
        channelFile.channels[i].has_settings = true;
        channelFile.channels[i].role = i == 0 ? meshtastic_Channel_Role_PRIMARY : meshtastic_Channel_Role_SECONDARY;
    }
    channels.onConfigChanged();
}

void receive(uint32_t id, meshtastic_PortNum port = meshtastic_PortNum_TEXT_MESSAGE_APP)
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->from = 0xA01;
    p->to = NODENUM_BROADCAST;
    p->id = id;
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->decoded.portnum = port;
    service->sendToPhone(p);
}

void expectIds(const Ids &want, const Ids &got)
{
    TEST_ASSERT_EQUAL_UINT32(want.size(), got.size());
    for (size_t i = 0; i < want.size(); i++)
        TEST_ASSERT_EQUAL_UINT32(want[i], got[i]);
}
} // namespace

void setUp(void)
{
    savedState =
        new GlobalState{service, router, nodeDB, cryptLock, myNodeInfo, channels, channelFile, config, moduleConfig, devicestate};

    service = mockService = new MeshService();
    // A real boot starts with a zeroed nodeDatabase; in-process the global retains the previous
    // test's vector (the decode callback appends, it does not clear), so reset it first.
    nodeDatabase.version = 0;
    nodeDatabase.nodes.clear();
    nodeDB = testNodeDB = new NodeDB();
    configureTestChannels();
    router = testRouter = new TestRouter();
    phone = new ApiClient(true);
    deck = new ApiClient(false);
    heartbeatReceived = false;
}

void tearDown(void)
{
    delete phone; // dtor runs close(), which still needs the mock service installed
    delete deck;
    phone = deck = nullptr;
    delete testRouter;
    testRouter = nullptr;
    delete testNodeDB;
    testNodeDB = nullptr;
    delete mockService;
    mockService = nullptr;
    heartbeatReceived = false;

    service = savedState->service;
    router = savedState->router;
    nodeDB = savedState->nodeDB;
    cryptLock = savedState->cryptLock;
    myNodeInfo = savedState->myNodeInfo;
    channels = savedState->channels;
    channelFile = savedState->channelFile;
    config = savedState->config;
    moduleConfig = savedState->moduleConfig;
    devicestate = savedState->deviceState;
    delete savedState;
    savedState = nullptr;
}

void test_both_clients_get_every_packet()
{
    phone->connect();
    deck->connect();
    receive(1);
    receive(2, meshtastic_PortNum_TELEMETRY_APP);
    expectIds({1, 2}, deck->readAll());
    expectIds({1, 2}, phone->readAll());
    receive(3);
    expectIds({3}, phone->readAll());
    expectIds({3}, deck->readAll());
}

void test_phone_gets_the_messages_it_missed_while_away()
{
    phone->connect();
    deck->connect();
    phone->readAll();
    phone->close();
    receive(1);
    receive(2, meshtastic_PortNum_TELEMETRY_APP); // routine traffic isn't worth keeping
    receive(3);
    expectIds({1, 2, 3}, deck->readAll());
    phone->connect();
    receive(4);
    expectIds({4}, deck->readAll());
    expectIds({1, 3, 4}, phone->readAll());
    expectIds({}, deck->readAll()); // what the phone caught up on isn't new to the deck
}

void test_copies_unread_at_disconnect_wait_for_the_return()
{
    phone->connect();
    deck->connect();
    phone->readAll();
    receive(1);
    receive(2, meshtastic_PortNum_TELEMETRY_APP);
    expectIds({1, 2}, deck->readAll());
    phone->close();
    phone->connect();
    expectIds({1}, phone->readAll());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_both_clients_get_every_packet);
    RUN_TEST(test_phone_gets_the_messages_it_missed_while_away);
    RUN_TEST(test_copies_unread_at_disconnect_wait_for_the_return);
    exit(UNITY_END());
}

void loop() {}
