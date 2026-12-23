// Unit tests for meshboost::parseApiCommand and meshboost::formatApiStatus in src/meshboost/ApiProtocol.h -
// the local status/control channel MeshBoostModule (src/meshboost/MeshBoostModule.cpp) serves on portnum
// meshboost::API_PORTNUM to the client on USB/BLE/TCP, such as the CYBERDECK MESH page.
//
// Why: the status reply has to fit in one Meshtastic Data payload (233 bytes) with every field at its
// widest, and its array layout is a protocol the cyberdeck parses by position, so the order is pinned
// here. Commands arrive as typed text, so case, trailing whitespace and line endings must not matter.
//
// Regressions guarded: a status line that grows past the payload and is silently truncated into
// invalid JSON; a reordered or dropped array element that shifts every later value on the client;
// "Saver Off\r\n" from a terminal being rejected; and an unknown word being treated as a command.
#include "TestUtil.h"
#include "meshboost/ApiProtocol.h"
#include <string.h>
#include <unity.h>

using meshboost::ApiCommand;
using meshboost::ApiStatus;

static ApiCommand parse(const char *s)
{
    return meshboost::parseApiCommand(reinterpret_cast<const uint8_t *>(s), strlen(s));
}

void setUp(void) {}
void tearDown(void) {}

void test_commands_parse_case_and_line_endings(void)
{
    TEST_ASSERT_TRUE(parse("") == ApiCommand::Status);
    TEST_ASSERT_TRUE(parse("status") == ApiCommand::Status);
    TEST_ASSERT_TRUE(parse("Saver Off\r\n") == ApiCommand::SaverOff);
    TEST_ASSERT_TRUE(parse("saver on ") == ApiCommand::SaverOn);
    TEST_ASSERT_TRUE(parse("OUTBOX CLEAR") == ApiCommand::OutboxClear);
    TEST_ASSERT_TRUE(parse("outbox off") == ApiCommand::OutboxOff);
    TEST_ASSERT_TRUE(parse("hops on") == ApiCommand::HopsOn);
    TEST_ASSERT_TRUE(parse("hops off") == ApiCommand::HopsOff);
}

void test_unknown_words_are_rejected(void)
{
    TEST_ASSERT_TRUE(parse("saver") == ApiCommand::Unknown);
    TEST_ASSERT_TRUE(parse("reboot") == ApiCommand::Unknown);
    TEST_ASSERT_TRUE(parse("saver offf") == ApiCommand::Unknown);
}

void test_status_layout_is_pinned(void)
{
    ApiStatus s;
    s.hasBattery = true;
    s.batteryPct = 87;
    s.batteryMv = 3980;
    s.minutesLeft = 580;
    s.saverLevel = 1;
    s.saverMult = 2;
    s.outboxWaiting = 1;
    s.linkAny = true;
    s.rssi = -97;
    s.snr = -3.5f;
    s.marginDb = 14.0f;
    s.avgMarginDb = 9.1f;
    s.minMarginDb = 3.0f;
    s.samples = 16;
    s.sf = 11;
    s.ageSecs = 12;
    s.lastFrom = 0x1234abcd;
    s.clients = 2;
    s.bleClients = 1;
    char buf[233];
    const size_t n = meshboost::formatApiStatus(buf, sizeof(buf), "1.0.0", s);
    TEST_ASSERT_TRUE(n > 0);
    const char *want = "{\"v\":\"1.0.0\",\"ok\":1,\"bat\":[1,87,3980,0,0,580],\"sv\":[1,1,2],\"ob\":[1,1],\"hs\":1,"
                       "\"lk\":[1,-97,-3.5,14.0,9.1,3.0,16,11,12,305441741,0],\"cl\":[2,1]}";
    TEST_ASSERT_EQUAL_INT((int)strlen(want), (int)n);
    TEST_ASSERT_TRUE(strcmp(want, buf) == 0);
}

void test_widest_status_fits_one_payload(void)
{
    ApiStatus s;
    s.hasBattery = s.externalPower = s.charging = s.linkAny = true;
    s.batteryPct = 100;
    s.batteryMv = -2147483647;
    s.minutesLeft = 4294967295u;
    s.saverLevel = 255;
    s.saverMult = 255;
    s.outboxWaiting = 255;
    s.rssi = -2147483647;
    s.snr = -99999.9f;
    s.marginDb = s.avgMarginDb = s.minMarginDb = -99999.9f;
    s.samples = s.sf = s.lastHops = 255;
    s.ageSecs = s.lastFrom = 4294967295u;
    s.clients = s.bleClients = 255;
    char buf[233];
    TEST_ASSERT_TRUE(meshboost::formatApiStatus(buf, sizeof(buf), "10.10.10", s) > 0);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_commands_parse_case_and_line_endings);
    RUN_TEST(test_unknown_words_are_rejected);
    RUN_TEST(test_status_layout_is_pinned);
    RUN_TEST(test_widest_status_fits_one_payload);
    exit(UNITY_END());
}

void loop() {}
