// Unit tests for meshboost::OutboxCore in src/meshboost/OutboxCore.h - the bookkeeping behind the
// MeshBoost DM outbox. When a text DM we originated runs out of retries (NextHopRouter::doRetransmissions
// hands it to MeshBoost::onReliableSendFailed), the outbox keeps it and sends it again, under a fresh
// packet id, the next time the destination is heard. The ACK for that fresh id is reported to the phone
// against the original id, so the message the user already saw fail flips to delivered.
//
// Why: a fresh id is required because relays still holding the original id in PacketHistory drop a
// repeat as a duplicate. That makes the id mapping the whole feature: lose it and late deliveries are
// never reported. The hold time and spacing keep redeliveries from adding airtime in bursts, and the
// round cap and TTL bound how long a message can sit in RAM.
//
// Regressions guarded: a redelivery that fires before the destination is heard (blind retries burn
// airtime), one that fires inside the hold window after a failure (hammering a fringe link), two that
// fire back to back (no spacing), an ACK from a relay reported to the phone as delivered (it is only
// "handed to the mesh"), a failure of a packet the outbox did not send being treated as a redelivery,
// a message retried forever, and an outbox that evicts a message whose redelivery is on the air.
#include "TestUtil.h"
#include "meshboost/OutboxCore.h"
#include <unity.h>

using meshboost::OutboxCore;

static constexpr uint32_t kDest = 0x1234abcd;
static constexpr uint32_t kOther = 0x0badf00d;
static constexpr uint32_t kOrigId = 0x1000;

static int stashOne(OutboxCore &ob, uint32_t dest, uint32_t id, uint32_t now)
{
    bool evicted = true;
    const int slot = ob.stash(dest, id, now, &evicted);
    TEST_ASSERT_FALSE(evicted);
    return slot;
}

void setUp(void) {}
void tearDown(void) {}

void test_nothing_is_due_until_the_destination_is_heard(void)
{
    OutboxCore ob;
    stashOne(ob, kDest, kOrigId, 0);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(10UL * 60UL * 1000UL));
    ob.onHeard(kOther);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(10UL * 60UL * 1000UL));
    TEST_ASSERT_TRUE(ob.onHeard(kDest));
    TEST_ASSERT_EQUAL_INT(0, ob.nextDue(10UL * 60UL * 1000UL));
}

void test_hold_window_after_failure_is_respected(void)
{
    OutboxCore ob;
    const uint32_t failedAt = 5000;
    stashOne(ob, kDest, kOrigId, failedAt);
    ob.onHeard(kDest);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(failedAt + OutboxCore::HOLD_MS - 1));
    TEST_ASSERT_EQUAL_INT(0, ob.nextDue(failedAt + OutboxCore::HOLD_MS));
}

void test_redeliveries_are_spaced(void)
{
    OutboxCore ob;
    const int a = stashOne(ob, kDest, kOrigId, 0);
    stashOne(ob, kDest, kOrigId + 1, 0);
    ob.onHeard(kDest);
    const uint32_t t = OutboxCore::HOLD_MS;
    TEST_ASSERT_EQUAL_INT(a, ob.nextDue(t));
    ob.markSent(a, 0x2000, t);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(t + OutboxCore::SPACING_MS - 1));
    TEST_ASSERT_NOT_EQUAL(-1, ob.nextDue(t + OutboxCore::SPACING_MS));
}

void test_ack_from_destination_is_reported_against_original_id(void)
{
    OutboxCore ob;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    ob.onHeard(kDest);
    ob.markSent(slot, 0x2000, OutboxCore::HOLD_MS);
    TEST_ASSERT_EQUAL_INT(-1, ob.onAck(0x9999, kDest, OutboxCore::HOLD_MS + 1));
    TEST_ASSERT_EQUAL_INT(slot, ob.onAck(0x2000, kDest, OutboxCore::HOLD_MS + 1));
    TEST_ASSERT_EQUAL_INT(slot, ob.nextPhoneAck());
    TEST_ASSERT_EQUAL_UINT32(kOrigId, ob.at(slot).origId);
    TEST_ASSERT_TRUE(ob.at(slot).phoneAck == OutboxCore::PhoneAck::Delivered);
    TEST_ASSERT_TRUE(ob.phoneAckSent(slot));
    TEST_ASSERT_TRUE(ob.at(slot).state == OutboxCore::State::Free);
    TEST_ASSERT_EQUAL_UINT8(0, ob.waiting());
}

// An implicit ACK is minted by us (from = our node), never by the destination.
void test_relay_ack_is_only_handed_off_then_upgraded_by_the_real_ack(void)
{
    OutboxCore ob;
    const uint32_t us = 0x55;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    ob.onHeard(kDest);
    ob.markSent(slot, 0x2000, OutboxCore::HOLD_MS);
    TEST_ASSERT_EQUAL_INT(slot, ob.onAck(0x2000, us, OutboxCore::HOLD_MS + 10));
    TEST_ASSERT_TRUE(ob.at(slot).phoneAck == OutboxCore::PhoneAck::Relayed);
    TEST_ASSERT_TRUE(ob.at(slot).state == OutboxCore::State::HandedOff);
    TEST_ASSERT_FALSE(ob.phoneAckSent(slot));
    TEST_ASSERT_EQUAL_UINT8(0, ob.waiting());
    TEST_ASSERT_EQUAL_INT(slot, ob.onAck(0x2000, kDest, OutboxCore::HOLD_MS + 20));
    TEST_ASSERT_TRUE(ob.at(slot).phoneAck == OutboxCore::PhoneAck::Delivered);
    TEST_ASSERT_TRUE(ob.phoneAckSent(slot));
}

void test_handed_off_entry_expires_after_the_wait(void)
{
    OutboxCore ob;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    ob.onHeard(kDest);
    ob.markSent(slot, 0x2000, OutboxCore::HOLD_MS);
    ob.onAck(0x2000, 0x55, OutboxCore::HOLD_MS);
    ob.phoneAckSent(slot);
    TEST_ASSERT_EQUAL_INT(-1, ob.expire(OutboxCore::HOLD_MS + OutboxCore::HANDOFF_WAIT_MS - 1));
    TEST_ASSERT_EQUAL_INT(slot, ob.expire(OutboxCore::HOLD_MS + OutboxCore::HANDOFF_WAIT_MS));
}

void test_failure_of_an_unknown_packet_is_not_ours(void)
{
    OutboxCore ob;
    int slot = 7;
    TEST_ASSERT_TRUE(ob.onLiveFailed(0x4242, 0, &slot) == OutboxCore::FailResult::NotOurs);
    TEST_ASSERT_EQUAL_INT(-1, slot);
    // The original id is not "live" until it has been redelivered by the outbox.
    stashOne(ob, kDest, kOrigId, 0);
    TEST_ASSERT_TRUE(ob.onLiveFailed(kOrigId, 0, &slot) == OutboxCore::FailResult::NotOurs);
}

void test_failed_redelivery_waits_for_the_next_hearing(void)
{
    OutboxCore ob;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    ob.onHeard(kDest);
    ob.markSent(slot, 0x2000, OutboxCore::HOLD_MS);
    int got = -1;
    const uint32_t failedAt = 10UL * 60UL * 1000UL;
    TEST_ASSERT_TRUE(ob.onLiveFailed(0x2000, failedAt, &got) == OutboxCore::FailResult::WillRetry);
    TEST_ASSERT_EQUAL_INT(slot, got);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(failedAt + OutboxCore::HOLD_MS));
    ob.onHeard(kDest);
    TEST_ASSERT_EQUAL_INT(slot, ob.nextDue(failedAt + OutboxCore::HOLD_MS));
}

void test_message_is_dropped_after_max_rounds(void)
{
    OutboxCore ob;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    uint32_t now = 0;
    for (uint8_t round = 1; round <= OutboxCore::MAX_ROUNDS; round++) {
        now += OutboxCore::HOLD_MS + OutboxCore::SPACING_MS;
        ob.onHeard(kDest);
        TEST_ASSERT_EQUAL_INT(slot, ob.nextDue(now));
        ob.markSent(slot, 0x2000 + round, now);
        int got = -1;
        const auto r = ob.onLiveFailed(0x2000 + round, now, &got);
        if (round < OutboxCore::MAX_ROUNDS)
            TEST_ASSERT_TRUE(r == OutboxCore::FailResult::WillRetry);
        else
            TEST_ASSERT_TRUE(r == OutboxCore::FailResult::GaveUp);
    }
    TEST_ASSERT_TRUE(ob.at(slot).state == OutboxCore::State::Free);
}

void test_waiting_message_expires_after_ttl(void)
{
    OutboxCore ob;
    const int slot = stashOne(ob, kDest, kOrigId, 1000);
    TEST_ASSERT_EQUAL_INT(-1, ob.expire(1000 + OutboxCore::TTL_MS - 1));
    TEST_ASSERT_EQUAL_INT(slot, ob.expire(1000 + OutboxCore::TTL_MS));
}

void test_full_outbox_evicts_oldest_not_in_flight(void)
{
    OutboxCore ob;
    for (uint8_t i = 0; i < OutboxCore::CAPACITY; i++)
        stashOne(ob, kDest + i, kOrigId + i, 1000 + i);
    // Slot 0 is the oldest but has a redelivery on the air.
    ob.onHeard(kDest);
    ob.markSent(0, 0x2000, OutboxCore::HOLD_MS + 1000);
    bool evicted = false;
    const int slot = ob.stash(kOther, 0x3000, OutboxCore::HOLD_MS + 2000, &evicted);
    TEST_ASSERT_TRUE(evicted);
    TEST_ASSERT_EQUAL_INT(1, slot);
    TEST_ASSERT_EQUAL_UINT32(kOther, ob.at(slot).dest);
    TEST_ASSERT_TRUE(ob.at(0).state == OutboxCore::State::InFlight);
}

void test_timing_survives_millis_wrap(void)
{
    OutboxCore ob;
    const uint32_t failedAt = 0xFFFFF000u;
    stashOne(ob, kDest, kOrigId, failedAt);
    ob.onHeard(kDest);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(failedAt + 1000));
    TEST_ASSERT_EQUAL_INT(0, ob.nextDue(failedAt + OutboxCore::HOLD_MS));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_nothing_is_due_until_the_destination_is_heard);
    RUN_TEST(test_hold_window_after_failure_is_respected);
    RUN_TEST(test_redeliveries_are_spaced);
    RUN_TEST(test_ack_from_destination_is_reported_against_original_id);
    RUN_TEST(test_relay_ack_is_only_handed_off_then_upgraded_by_the_real_ack);
    RUN_TEST(test_handed_off_entry_expires_after_the_wait);
    RUN_TEST(test_failure_of_an_unknown_packet_is_not_ours);
    RUN_TEST(test_failed_redelivery_waits_for_the_next_hearing);
    RUN_TEST(test_message_is_dropped_after_max_rounds);
    RUN_TEST(test_waiting_message_expires_after_ttl);
    RUN_TEST(test_full_outbox_evicts_oldest_not_in_flight);
    RUN_TEST(test_timing_survives_millis_wrap);
    exit(UNITY_END());
}

void loop() {}
