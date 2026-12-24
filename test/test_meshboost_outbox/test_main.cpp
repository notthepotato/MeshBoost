// Unit tests for meshboost::OutboxCore in src/meshboost/OutboxCore.h - the bookkeeping behind the
// MeshBoost DM outbox. It holds text DMs we originated that the destination has not confirmed:
//   - ran out of retries (NextHopRouter::doRetransmissions -> MeshBoost::onReliableSendFailed)
//   - passed on by a relay (ReliableRouter's implicit ACK -> MeshBoost::onSendRelayed). Overhearing one
//     relay ends the router's retries, whether or not the message ever arrives.
//   - refused by the destination for a reason that can clear up (MeshBoost::onSendRefused)
// and sends each again when the destination is heard. An ACK for a redelivery's fresh id is reported to the
// phone against the original id, so the message the user already saw fail flips to delivered.
//
// Why the ids matter: relays and the destination drop an id they already have, so a redelivery normally
// needs a fresh one, and losing the mapping means late deliveries are never reported. The exception is a
// destination that hears us directly: repeating the original id makes it repeat its ACK if only the ACK was
// lost, where a fresh id would show the message twice.
//
// Regressions guarded: a redelivery before the destination is heard or long after (blind retries burn
// airtime), or inside the hold after a failure, or back to back; every round spent within minutes on a
// fringe link; messages to one node arriving out of order; a late ACK ignored, so a message that arrived
// goes out again; a relayed message forgotten without the destination's ACK, or repeated without limit;
// a relay's ACK reported to the phone as delivered; a redelivery stuck "on the air" because the router
// dropped it silently; and an outbox that evicts a message whose redelivery is on the air.
#include "TestUtil.h"
#include "meshboost/OutboxCore.h"
#include "meshboost/OutboxFile.h"
#include <cstring>
#include <unity.h>
#include <vector>

using meshboost::OutboxCore;
using meshboost::OutboxRecord;
namespace outboxfile = meshboost::outboxfile;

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

// Heard through a relay, with a packet that isn't for us: the least a sign of life can be.
static bool hear(OutboxCore &ob, uint32_t node, uint32_t now)
{
    return ob.onHeard(node, false, false, now);
}

static int ackSlot(OutboxCore &ob, uint32_t id, uint32_t from, uint32_t now)
{
    int slot = -1;
    ob.onAck(id, from, now, &slot);
    return slot;
}

static constexpr uint32_t kMin = 60UL * 1000UL;

void setUp(void) {}
void tearDown(void) {}

void test_nothing_is_due_until_the_destination_is_heard(void)
{
    OutboxCore ob;
    stashOne(ob, kDest, kOrigId, 0);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(10UL * 60UL * 1000UL));
    hear(ob, kOther, 0);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(10UL * 60UL * 1000UL));
    TEST_ASSERT_TRUE(hear(ob, kDest, 0));
    TEST_ASSERT_EQUAL_INT(0, ob.nextDue(10UL * 60UL * 1000UL));
}

void test_hold_window_after_failure_is_respected(void)
{
    OutboxCore ob;
    const uint32_t failedAt = 5000;
    stashOne(ob, kDest, kOrigId, failedAt);
    hear(ob, kDest, failedAt);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(failedAt + OutboxCore::HOLD_MS - 1));
    TEST_ASSERT_EQUAL_INT(0, ob.nextDue(failedAt + OutboxCore::HOLD_MS));
}

void test_redeliveries_are_spaced(void)
{
    OutboxCore ob;
    const int a = stashOne(ob, kDest, kOrigId, 0);
    const int b = stashOne(ob, kOther, kOrigId + 1, 0);
    hear(ob, kDest, 0);
    hear(ob, kOther, 0);
    const uint32_t t = OutboxCore::HOLD_MS;
    TEST_ASSERT_EQUAL_INT(a, ob.nextDue(t));
    ob.markSent(a, 0x2000, t);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(t + OutboxCore::SPACING_MS - 1));
    TEST_ASSERT_EQUAL_INT(b, ob.nextDue(t + OutboxCore::SPACING_MS));
}

void test_ack_from_destination_is_reported_against_original_id(void)
{
    OutboxCore ob;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    hear(ob, kDest, 0);
    ob.markSent(slot, 0x2000, OutboxCore::HOLD_MS);
    TEST_ASSERT_EQUAL_INT(-1, ackSlot(ob, 0x9999, kDest, OutboxCore::HOLD_MS + 1));
    TEST_ASSERT_EQUAL_INT(slot, ackSlot(ob, 0x2000, kDest, OutboxCore::HOLD_MS + 1));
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
    hear(ob, kDest, 0);
    ob.markSent(slot, 0x2000, OutboxCore::HOLD_MS);
    TEST_ASSERT_EQUAL_INT(slot, ackSlot(ob, 0x2000, us, OutboxCore::HOLD_MS + 10));
    TEST_ASSERT_TRUE(ob.at(slot).phoneAck == OutboxCore::PhoneAck::Relayed);
    TEST_ASSERT_TRUE(ob.at(slot).state == OutboxCore::State::HandedOff);
    TEST_ASSERT_FALSE(ob.phoneAckSent(slot));
    TEST_ASSERT_EQUAL_UINT8(0, ob.waiting());
    TEST_ASSERT_EQUAL_INT(slot, ackSlot(ob, 0x2000, kDest, OutboxCore::HOLD_MS + 20));
    TEST_ASSERT_TRUE(ob.at(slot).phoneAck == OutboxCore::PhoneAck::Delivered);
    TEST_ASSERT_TRUE(ob.phoneAckSent(slot));
}

// Only a relay ever had it: once the wait for the destination's own ACK is over, hearing the destination
// (even during that wait) sends it again, but only MAX_HANDOFFS times in all.
void test_unconfirmed_relayed_message_goes_out_again_a_limited_number_of_times(void)
{
    OutboxCore ob;
    bool evicted = true;
    const int slot = ob.stashRelayed(kDest, kOrigId, 0, &evicted);
    TEST_ASSERT_FALSE(evicted);
    TEST_ASSERT_EQUAL_UINT8(0, ob.waiting());
    uint32_t now = 0;
    for (uint8_t handoff = 1; handoff < OutboxCore::MAX_HANDOFFS; handoff++) {
        hear(ob, kDest, now + 1);
        TEST_ASSERT_EQUAL_INT(-1, ob.expire(now + OutboxCore::CONFIRM_WAIT_MS - 1));
        TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(now + OutboxCore::CONFIRM_WAIT_MS - 1));
        now += OutboxCore::CONFIRM_WAIT_MS;
        TEST_ASSERT_EQUAL_INT(-1, ob.expire(now));
        TEST_ASSERT_EQUAL_UINT8(1, ob.waiting());
        TEST_ASSERT_EQUAL_INT(slot, ob.nextDue(now));
        ob.markSent(slot, 0x2000 + handoff, now);
        TEST_ASSERT_EQUAL_INT(slot, ackSlot(ob, 0x2000 + handoff, 0x55, now));
        ob.phoneAckSent(slot);
    }
    TEST_ASSERT_EQUAL_INT(-1, ob.expire(now + OutboxCore::CONFIRM_WAIT_MS - 1));
    TEST_ASSERT_EQUAL_INT(slot, ob.expire(now + OutboxCore::CONFIRM_WAIT_MS));
}

void test_relayed_message_is_done_when_the_destination_confirms(void)
{
    OutboxCore ob;
    bool evicted;
    ob.stashRelayed(kDest, kOrigId, 0, &evicted);
    int slot = -1;
    // Our own implicit ACK for the overheard relay follows right behind, and confirms nothing.
    TEST_ASSERT_TRUE(ob.onAck(kOrigId, 0x55, 1, &slot) == OutboxCore::AckResult::Noted);
    TEST_ASSERT_TRUE(ob.owns(kOrigId));
    // The phone gets this ACK itself: reporting it again would be a duplicate.
    TEST_ASSERT_TRUE(ob.onAck(kOrigId, kDest, 2, &slot) == OutboxCore::AckResult::Done);
    TEST_ASSERT_FALSE(ob.owns(kOrigId));
    TEST_ASSERT_EQUAL_INT(-1, ob.nextPhoneAck());
}

// The original's ACK can arrive after its last retry was given up on, and a redelivery's after it failed.
void test_late_ack_stops_further_copies(void)
{
    OutboxCore ob;
    int slot = -1, failed = -1;
    stashOne(ob, kDest, kOrigId, 0);
    TEST_ASSERT_TRUE(ob.onAck(kOrigId, kDest, 1000, &slot) == OutboxCore::AckResult::Done);
    hear(ob, kDest, 1000);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(kMin));

    slot = stashOne(ob, kDest, kOrigId, 0);
    hear(ob, kDest, 1000);
    ob.markSent(slot, 0x2000, kMin);
    TEST_ASSERT_TRUE(ob.onLiveFailed(0x2000, 2 * kMin, &failed) == OutboxCore::FailResult::WillRetry);
    TEST_ASSERT_TRUE(ob.onAck(0x2000, kDest, 2 * kMin + 1, &slot) == OutboxCore::AckResult::Report);
    TEST_ASSERT_TRUE(ob.at(slot).phoneAck == OutboxCore::PhoneAck::Delivered);
}

void test_hold_grows_with_each_round_unless_the_destination_talks_to_us(void)
{
    for (uint8_t r = 1; r < OutboxCore::MAX_ROUNDS; r++)
        TEST_ASSERT_TRUE(OutboxCore::holdMs(r) > OutboxCore::holdMs(r - 1));
    TEST_ASSERT_EQUAL_UINT32(OutboxCore::holdMs(5), OutboxCore::holdMs(200));

    OutboxCore ob;
    int failed = -1;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    hear(ob, kDest, 0);
    ob.markSent(slot, 0x2000, kMin);
    ob.onLiveFailed(0x2000, 2 * kMin, &failed);
    hear(ob, kDest, 2 * kMin);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(2 * kMin + OutboxCore::HOLD_MS));
    ob.onHeard(kDest, false, true, 2 * kMin);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(2 * kMin + OutboxCore::HOLD_MS - 1));
    TEST_ASSERT_EQUAL_INT(slot, ob.nextDue(2 * kMin + OutboxCore::HOLD_MS));
}

void test_a_stale_sign_of_life_does_not_count(void)
{
    OutboxCore ob;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    hear(ob, kDest, 0);
    TEST_ASSERT_EQUAL_INT(slot, ob.nextDue(OutboxCore::HEARD_FRESH_MS));
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(OutboxCore::HEARD_FRESH_MS + 1));
    hear(ob, kDest, OutboxCore::HEARD_FRESH_MS + 1);
    TEST_ASSERT_EQUAL_INT(slot, ob.nextDue(OutboxCore::HEARD_FRESH_MS + 1));
}

// The destination confirmed one held message, so the link works now: the rest shouldn't wait out their holds.
void test_the_rest_follow_quickly_once_one_is_confirmed(void)
{
    OutboxCore ob;
    const int a = stashOne(ob, kDest, 0x1001, 0);
    const int b = stashOne(ob, kDest, 0x1002, 0);
    const int c = stashOne(ob, kDest, 0x1003, 0);
    const int other = stashOne(ob, kOther, 0x1004, 0);
    ob.markSent(b, 0x2000, 0); // b has a failed round behind it, so its hold is longer
    int slot;
    ob.onLiveFailed(0x2000, kMin, &slot);
    hear(ob, kDest, kMin);
    hear(ob, kOther, 10 * kMin);
    ob.markSent(a, 0x2001, kMin);
    const uint32_t t = kMin + 1000;
    TEST_ASSERT_EQUAL_INT(a, ackSlot(ob, 0x2001, kDest, t));
    ob.phoneAckSent(a);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(kMin + OutboxCore::CATCH_UP_SPACING_MS - 1));
    TEST_ASSERT_EQUAL_INT(b, ob.nextDue(kMin + OutboxCore::CATCH_UP_SPACING_MS));
    ob.markSent(b, 0x2002, kMin + OutboxCore::CATCH_UP_SPACING_MS);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(kMin + 3 * OutboxCore::CATCH_UP_SPACING_MS)); // one at a time
    ob.onLiveFailed(0x2002, 2 * kMin, &slot);                                          // gone again: back to the usual pace
    TEST_ASSERT_FALSE(ob.at(c).catchUp);
    TEST_ASSERT_FALSE(ob.at(other).catchUp);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(2 * kMin + OutboxCore::SPACING_MS));
}

void test_a_relayed_message_the_destination_skipped_is_taken_as_lost(void)
{
    OutboxCore ob;
    bool evicted;
    const int lost = ob.stashRelayed(kDest, 0x1001, 0, &evicted);
    const int recent = ob.stashRelayed(kDest, 0x1002, OutboxCore::OVERTAKEN_MS, &evicted);
    ob.stashRelayed(kDest, 0x1003, OutboxCore::OVERTAKEN_MS, &evicted);
    const uint32_t t = OutboxCore::OVERTAKEN_MS + 1000;
    ackSlot(ob, 0x1003, kDest, t);
    TEST_ASSERT_TRUE(ob.at(recent).state == OutboxCore::State::HandedOff); // its ACK may still be on the way
    TEST_ASSERT_EQUAL_INT(lost, ob.nextDue(t));
}

// Slot order is not send order once slots are reused.
void test_messages_to_one_node_go_out_in_order_one_at_a_time(void)
{
    OutboxCore ob;
    const int filler = stashOne(ob, kOther, 0x1, 0);
    const int first = stashOne(ob, kDest, kOrigId, 0);
    ob.release(filler);
    const int second = stashOne(ob, kDest, kOrigId + 1, 0);
    TEST_ASSERT_TRUE(second < first);
    hear(ob, kDest, 0);
    TEST_ASSERT_EQUAL_INT(first, ob.nextDue(kMin));
    ob.markSent(first, 0x2000, kMin);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(3 * kMin));
    ackSlot(ob, 0x2000, kDest, 3 * kMin);
    ob.phoneAckSent(first);
    TEST_ASSERT_EQUAL_INT(second, ob.nextDue(3 * kMin));
}

void test_original_id_is_repeated_only_on_a_first_direct_attempt(void)
{
    OutboxCore ob;
    int failed = -1;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    hear(ob, kDest, 0);
    TEST_ASSERT_FALSE(ob.reuseOriginalId(slot));
    ob.onHeard(kDest, true, false, 0);
    TEST_ASSERT_TRUE(ob.reuseOriginalId(slot));
    ob.markSent(slot, kOrigId, kMin);
    ob.onLiveFailed(kOrigId, 2 * kMin, &failed);
    ob.onHeard(kDest, true, false, 2 * kMin);
    TEST_ASSERT_FALSE(ob.reuseOriginalId(slot));
}

// A repeated id gets the destination's earlier refusal again, so a refused message needs a fresh one.
void test_refusal_is_retried_or_dropped_by_reason(void)
{
    OutboxCore ob;
    bool evicted;
    int slot = ob.stashRefused(kDest, kOrigId, 0, &evicted);
    TEST_ASSERT_EQUAL_INT(slot, ob.nextDue(OutboxCore::HOLD_MS));
    ob.onHeard(kDest, true, true, 0);
    TEST_ASSERT_FALSE(ob.reuseOriginalId(slot));

    int got = -1;
    ob.markSent(slot, 0x2000, kMin);
    TEST_ASSERT_TRUE(ob.onRefused(0x2000, kOther, false, kMin, &got) == OutboxCore::FailResult::NotOurs);
    TEST_ASSERT_TRUE(ob.onRefused(0x2000, kDest, true, kMin, &got) == OutboxCore::FailResult::WillRetry);
    TEST_ASSERT_TRUE(ob.onRefused(0x2000, kDest, false, kMin, &got) == OutboxCore::FailResult::GaveUp);
    TEST_ASSERT_EQUAL_INT(slot, got);
    TEST_ASSERT_FALSE(ob.owns(kOrigId));
}

void test_redelivery_the_router_dropped_silently_is_retried(void)
{
    OutboxCore ob;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    hear(ob, kDest, 0);
    ob.markSent(slot, 0x2000, kMin);
    ob.expire(kMin + OutboxCore::IN_FLIGHT_MAX_MS - 1);
    TEST_ASSERT_TRUE(ob.at(slot).state == OutboxCore::State::InFlight);
    TEST_ASSERT_EQUAL_INT(-1, ob.expire(kMin + OutboxCore::IN_FLIGHT_MAX_MS));
    TEST_ASSERT_TRUE(ob.at(slot).state == OutboxCore::State::Waiting);
}

void test_find_other_skips_the_redelivery_itself(void)
{
    OutboxCore ob;
    const int a = stashOne(ob, kDest, kOrigId, 0);
    const int b = stashOne(ob, kDest, kOrigId + 1, 0);
    TEST_ASSERT_EQUAL_INT(a, ob.findOther(kDest, 0x9999, 0));
    TEST_ASSERT_EQUAL_INT(b, ob.findOther(kDest, 0x9999, a + 1));
    TEST_ASSERT_EQUAL_INT(-1, ob.findOther(kDest, 0x9999, b + 1));
    TEST_ASSERT_EQUAL_INT(-1, ob.findOther(kOther, 0x9999, 0));
    hear(ob, kDest, 0);
    ob.markSent(a, 0x2000, kMin);
    TEST_ASSERT_EQUAL_INT(b, ob.findOther(kDest, 0x2000, 0));
}

// Freeing an attempt that is under way would make its failure look like a new message to hold.
void test_retired_message_finishes_its_attempt_and_goes_no_further(void)
{
    OutboxCore ob;
    int got = -1;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    TEST_ASSERT_TRUE(ob.retire(slot));
    TEST_ASSERT_FALSE(ob.owns(kOrigId));

    stashOne(ob, kDest, kOrigId, 0);
    hear(ob, kDest, 0);
    ob.markSent(slot, 0x2000, kMin);
    TEST_ASSERT_FALSE(ob.retire(slot));
    TEST_ASSERT_TRUE(ob.onLiveFailed(0x2000, kMin, &got) == OutboxCore::FailResult::GaveUp);

    bool evicted;
    ob.stashRelayed(kDest, kOrigId, 0, &evicted);
    TEST_ASSERT_FALSE(ob.retire(slot));
    TEST_ASSERT_EQUAL_INT(slot, ob.expire(OutboxCore::CONFIRM_WAIT_MS));
}

// Time held before the restart, and time switched off, both count toward the 24 hours.
void test_restored_message_keeps_its_rounds_order_and_age(void)
{
    OutboxCore ob;
    const uint32_t now = 5000;
    TEST_ASSERT_EQUAL_INT(-1, ob.restore(kDest, 1, 0, 0, false, OutboxCore::TTL_MS, now));
    TEST_ASSERT_EQUAL_INT(-1, ob.restore(kDest, 1, OutboxCore::MAX_ROUNDS, 0, false, 0, now));
    const int first = ob.restore(kDest, kOrigId, 1, 0, true, 60 * kMin, now);
    const int second = ob.restore(kDest, kOrigId + 1, 0, 0, false, kMin, now);
    hear(ob, kDest, now);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(now + OutboxCore::HOLD_MS));
    TEST_ASSERT_EQUAL_INT(first, ob.nextDue(now + OutboxCore::holdMs(1)));
    TEST_ASSERT_FALSE(ob.reuseOriginalId(first));
    int order[OutboxCore::CAPACITY];
    TEST_ASSERT_EQUAL_INT(2, ob.listByAge(order));
    TEST_ASSERT_EQUAL_INT(first, order[0]);
    TEST_ASSERT_EQUAL_INT(second, order[1]);

    TEST_ASSERT_EQUAL_INT(-1, ob.expire(now + OutboxCore::TTL_MS - 60 * kMin - 1));
    ob.addAge(second, OutboxCore::TTL_MS - 2 * kMin, now);
    TEST_ASSERT_EQUAL_INT(-1, ob.expire(now + kMin - 1));
    TEST_ASSERT_EQUAL_INT(second, ob.expire(now + kMin));
    ob.addAge(first, UINT32_MAX, now);
    TEST_ASSERT_EQUAL_INT(first, ob.expire(now));
}

void test_outbox_file_round_trips_and_rejects_damage(void)
{
    OutboxRecord in[2] = {};
    in[0].dest = kDest;
    in[0].id = kOrigId;
    in[0].portnum = 1;
    in[0].textLen = 5;
    memcpy(in[0].text, "hello", 5);
    in[1].dest = kOther;
    in[1].rounds = 3;
    in[1].textLen = OutboxRecord::MAX_TEXT;
    memset(in[1].text, 0xA5, sizeof(in[1].text));

    std::vector<uint8_t> file(outboxfile::maxSize(2));
    const size_t len = outboxfile::encode(in, 2, file.data(), file.size());
    TEST_ASSERT_TRUE(len > 0 && len < file.size());
    TEST_ASSERT_EQUAL_UINT32(0, outboxfile::encode(in, 2, file.data(), len - 1));
    file.resize(len); // so that ASan sees any read past the end

    OutboxRecord out[2];
    TEST_ASSERT_EQUAL_INT(2, outboxfile::decode(file.data(), len, out, 2));
    TEST_ASSERT_EQUAL_INT(0, memcmp(in, out, sizeof(in)));
    TEST_ASSERT_EQUAL_INT(-1, outboxfile::decode(file.data(), len, out, 1));
    for (size_t cut = 0; cut < len; cut++) {
        const std::vector<uint8_t> part(file.begin(), file.begin() + cut);
        TEST_ASSERT_EQUAL_INT(-1, outboxfile::decode(part.data(), cut, out, 2));
    }
    for (size_t i = 0; i < len; i++) {
        file[i] ^= 0x10;
        TEST_ASSERT_EQUAL_INT(-1, outboxfile::decode(file.data(), len, out, 2));
        file[i] ^= 0x10;
    }
    TEST_ASSERT_EQUAL_INT(2, outboxfile::decode(file.data(), len, out, 2));
}

// A message a relay already has is the least loss.
void test_full_outbox_evicts_a_relayed_message_first(void)
{
    OutboxCore ob;
    bool evicted;
    for (uint8_t i = 0; i < OutboxCore::CAPACITY - 1; i++)
        stashOne(ob, kDest + i, kOrigId + i, 0);
    const int relayed = ob.stashRelayed(kOther, 0x3000, 0, &evicted);
    TEST_ASSERT_EQUAL_INT(relayed, ob.stash(kOther, 0x3001, 0, &evicted));
    TEST_ASSERT_TRUE(evicted);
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
    hear(ob, kDest, 0);
    ob.markSent(slot, 0x2000, OutboxCore::HOLD_MS);
    int got = -1;
    const uint32_t failedAt = 10UL * 60UL * 1000UL;
    TEST_ASSERT_TRUE(ob.onLiveFailed(0x2000, failedAt, &got) == OutboxCore::FailResult::WillRetry);
    TEST_ASSERT_EQUAL_INT(slot, got);
    TEST_ASSERT_EQUAL_INT(-1, ob.nextDue(failedAt + OutboxCore::holdMs(1)));
    hear(ob, kDest, failedAt);
    TEST_ASSERT_EQUAL_INT(slot, ob.nextDue(failedAt + OutboxCore::holdMs(1)));
}

void test_message_is_dropped_after_max_rounds(void)
{
    OutboxCore ob;
    const int slot = stashOne(ob, kDest, kOrigId, 0);
    uint32_t now = 0;
    for (uint8_t round = 1; round <= OutboxCore::MAX_ROUNDS; round++) {
        now += OutboxCore::holdMs(round - 1) + OutboxCore::SPACING_MS;
        hear(ob, kDest, now);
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
    hear(ob, kDest, 1000 + OutboxCore::CAPACITY);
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
    hear(ob, kDest, failedAt);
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
    RUN_TEST(test_unconfirmed_relayed_message_goes_out_again_a_limited_number_of_times);
    RUN_TEST(test_relayed_message_is_done_when_the_destination_confirms);
    RUN_TEST(test_late_ack_stops_further_copies);
    RUN_TEST(test_hold_grows_with_each_round_unless_the_destination_talks_to_us);
    RUN_TEST(test_a_stale_sign_of_life_does_not_count);
    RUN_TEST(test_the_rest_follow_quickly_once_one_is_confirmed);
    RUN_TEST(test_a_relayed_message_the_destination_skipped_is_taken_as_lost);
    RUN_TEST(test_messages_to_one_node_go_out_in_order_one_at_a_time);
    RUN_TEST(test_original_id_is_repeated_only_on_a_first_direct_attempt);
    RUN_TEST(test_refusal_is_retried_or_dropped_by_reason);
    RUN_TEST(test_redelivery_the_router_dropped_silently_is_retried);
    RUN_TEST(test_find_other_skips_the_redelivery_itself);
    RUN_TEST(test_retired_message_finishes_its_attempt_and_goes_no_further);
    RUN_TEST(test_restored_message_keeps_its_rounds_order_and_age);
    RUN_TEST(test_outbox_file_round_trips_and_rejects_damage);
    RUN_TEST(test_full_outbox_evicts_a_relayed_message_first);
    RUN_TEST(test_failure_of_an_unknown_packet_is_not_ours);
    RUN_TEST(test_failed_redelivery_waits_for_the_next_hearing);
    RUN_TEST(test_message_is_dropped_after_max_rounds);
    RUN_TEST(test_waiting_message_expires_after_ttl);
    RUN_TEST(test_full_outbox_evicts_oldest_not_in_flight);
    RUN_TEST(test_timing_survives_millis_wrap);
    exit(UNITY_END());
}

void loop() {}
