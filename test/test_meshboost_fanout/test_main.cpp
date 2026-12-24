// Unit tests for meshboost::FanoutRing and meshboost::FanoutHub in src/meshboost/ApiFanout.h - the per-client
// copies PhoneAPI hands out (src/meshboost/ApiFanout.cpp) so the phone app on Bluetooth and a computer on USB
// both see every packet from the firmware's single shared to-phone queue.
//
// Why: without the hub, a packet reaches whichever client polls first, so a phone and a cyberdeck connected at
// the same time each miss part of the traffic. The hub holds owned copies, so its eviction and release paths
// must account for every item exactly once.
//
// Regressions guarded: the client that took a packet getting a second copy of it; a copy leaking when a full
// ring evicts or a client disconnects; a failed copy (pool exhausted) being queued as a null; copies for one
// client being handed to another; and a slow client's ring growing without bound.
#include "TestUtil.h"
#include "meshboost/ApiFanout.h"
#include "meshboost/ClientLine.h"
#include <unity.h>

using meshboost::ClientCounts;
using meshboost::ClientLink;
using meshboost::FanoutHub;
using meshboost::FanoutRing;
using meshboost::formatClientLine;

namespace
{
struct Item {
    int value;
};

int liveCopies = 0;
bool failCopies = false;

Item *copyItem(const Item &src)
{
    if (failCopies)
        return nullptr;
    liveCopies++;
    return new Item(src);
}

void releaseItem(Item *item)
{
    liveCopies--;
    delete item;
}

// Stand-ins for PhoneAPI connections.
int phone, deck, laptop;
const void *const allThree[] = {&phone, &deck, &laptop};
} // namespace

void setUp(void)
{
    liveCopies = 0;
    failCopies = false;
}
void tearDown(void) {}

void test_ring_evicts_oldest_when_full(void)
{
    FanoutRing<Item, 2> ring;
    Item a{1}, b{2}, c{3};
    TEST_ASSERT_NULL(ring.push(&a));
    TEST_ASSERT_NULL(ring.push(&b));
    TEST_ASSERT_EQUAL_PTR(&a, ring.push(&c));
    TEST_ASSERT_EQUAL_PTR(&b, ring.pop());
    TEST_ASSERT_EQUAL_PTR(&c, ring.pop());
    TEST_ASSERT_NULL(ring.pop());
}

void test_source_gets_no_copy_and_others_get_one_each(void)
{
    FanoutHub<Item, 4, 4> hub;
    TEST_ASSERT_EQUAL_INT(2, hub.share(&phone, Item{7}, allThree, 3, copyItem, releaseItem));
    TEST_ASSERT_EQUAL_UINT(0, hub.queued(&phone));
    TEST_ASSERT_NULL(hub.take(&phone));

    Item *forDeck = hub.take(&deck);
    Item *forLaptop = hub.take(&laptop);
    TEST_ASSERT_NOT_NULL(forDeck);
    TEST_ASSERT_NOT_NULL(forLaptop);
    TEST_ASSERT_TRUE(forDeck != forLaptop);
    TEST_ASSERT_EQUAL_INT(7, forDeck->value);
    releaseItem(forDeck);
    releaseItem(forLaptop);
    TEST_ASSERT_EQUAL_INT(0, liveCopies);
}

void test_copies_stay_in_order_per_client(void)
{
    FanoutHub<Item, 4, 4> hub;
    hub.share(&phone, Item{1}, allThree, 3, copyItem, releaseItem);
    hub.share(&laptop, Item{2}, allThree, 3, copyItem, releaseItem);
    hub.share(&phone, Item{3}, allThree, 3, copyItem, releaseItem);

    const int expected[] = {1, 2, 3};
    for (int v : expected) {
        Item *i = hub.take(&deck);
        TEST_ASSERT_NOT_NULL(i);
        TEST_ASSERT_EQUAL_INT(v, i->value);
        releaseItem(i);
    }
    TEST_ASSERT_NULL(hub.take(&deck));

    Item *i = hub.take(&phone); // the phone only gets what the laptop took
    TEST_ASSERT_NOT_NULL(i);
    TEST_ASSERT_EQUAL_INT(2, i->value);
    releaseItem(i);
    TEST_ASSERT_NULL(hub.take(&phone));

    while (Item *rest = hub.take(&laptop))
        releaseItem(rest);
    TEST_ASSERT_EQUAL_INT(0, liveCopies);
}

void test_slow_client_keeps_only_the_newest_and_nothing_leaks(void)
{
    FanoutHub<Item, 4, 3> hub;
    const void *const deckOnly[] = {&deck};
    for (int v = 1; v <= 10; v++)
        hub.share(&phone, Item{v}, deckOnly, 1, copyItem, releaseItem);
    TEST_ASSERT_EQUAL_UINT(3, hub.queued(&deck));
    TEST_ASSERT_EQUAL_INT(3, liveCopies);

    Item *first = hub.take(&deck);
    TEST_ASSERT_EQUAL_INT(8, first->value);
    releaseItem(first);

    hub.drop(&deck, releaseItem);
    TEST_ASSERT_EQUAL_UINT(0, hub.queued(&deck));
    TEST_ASSERT_EQUAL_INT(0, liveCopies);
}

void test_failed_copy_is_skipped(void)
{
    FanoutHub<Item, 4, 4> hub;
    failCopies = true;
    TEST_ASSERT_EQUAL_INT(0, hub.share(&phone, Item{1}, allThree, 3, copyItem, releaseItem));
    TEST_ASSERT_NULL(hub.take(&deck));
    TEST_ASSERT_EQUAL_UINT(0, hub.queued(&deck));
}

void test_clients_beyond_capacity_are_skipped_not_mixed_up(void)
{
    FanoutHub<Item, 1, 4> hub; // room for one client's copies
    TEST_ASSERT_EQUAL_INT(1, hub.share(&phone, Item{5}, allThree, 3, copyItem, releaseItem));
    TEST_ASSERT_EQUAL_UINT(1, hub.queued(&deck));
    TEST_ASSERT_EQUAL_UINT(0, hub.queued(&laptop));

    // Once the deck's copies are drained its slot frees up for the next client.
    releaseItem(hub.take(&deck));
    TEST_ASSERT_EQUAL_INT(1, hub.share(&phone, Item{6}, allThree, 3, copyItem, releaseItem));
    Item *i = hub.take(&deck);
    if (!i)
        i = hub.take(&laptop);
    TEST_ASSERT_NOT_NULL(i);
    TEST_ASSERT_EQUAL_INT(6, i->value);
    releaseItem(i);
    TEST_ASSERT_EQUAL_INT(0, liveCopies);
}

// With the cyberdeck reading, a phone that stepped away used to miss every message until it came back.
void test_backlog_keeps_only_for_a_known_kind_that_is_away(void)
{
    meshboost::AwayBacklog<int, 2, 3> b;
    int items[5];
    TEST_ASSERT_FALSE(b.wants(0, false)); // no app has ever connected this way
    b.noteReading(0);
    TEST_ASSERT_TRUE(b.wants(0, false));
    TEST_ASSERT_FALSE(b.wants(0, true));
    TEST_ASSERT_FALSE(b.wants(1, false));
    for (int i = 0; i < 3; i++)
        TEST_ASSERT_NULL(b.keep(0, &items[i]));
    TEST_ASSERT_EQUAL_PTR(&items[0], b.keep(0, &items[3])); // full: the oldest goes, back to the caller
    TEST_ASSERT_NULL(b.take(1));
    TEST_ASSERT_EQUAL_PTR(&items[1], b.take(0));
    TEST_ASSERT_EQUAL_PTR(&items[2], b.take(0));
    TEST_ASSERT_EQUAL_PTR(&items[3], b.take(0));
    TEST_ASSERT_NULL(b.take(0));
}

// The Battery screen's "Apps" line (src/meshboost/ClientLine.h). A 128 px OLED fits about 21 characters, and a
// line cut short must still be a valid string.
void test_client_line_lists_each_kind_of_connection(void)
{
    char buf[40];
    ClientCounts c;
    formatClientLine(buf, sizeof(buf), c);
    TEST_ASSERT_EQUAL_STRING("Apps: none connected", buf);
    c.add(ClientLink::Usb);
    formatClientLine(buf, sizeof(buf), c);
    TEST_ASSERT_EQUAL_STRING("Apps: USB", buf);
    c.add(ClientLink::Bluetooth);
    c.add(ClientLink::Wifi);
    c.add(ClientLink::Wifi);
    formatClientLine(buf, sizeof(buf), c);
    TEST_ASSERT_EQUAL_STRING("Apps: BT+USB+WiFi x2", buf);
    TEST_ASSERT_EQUAL_UINT8(4, c.total());
    TEST_ASSERT_EQUAL_UINT8(1, c.of(ClientLink::Bluetooth));
    char tiny[9];
    formatClientLine(tiny, sizeof(tiny), c);
    TEST_ASSERT_EQUAL_STRING("Apps: BT", tiny);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_ring_evicts_oldest_when_full);
    RUN_TEST(test_source_gets_no_copy_and_others_get_one_each);
    RUN_TEST(test_copies_stay_in_order_per_client);
    RUN_TEST(test_slow_client_keeps_only_the_newest_and_nothing_leaks);
    RUN_TEST(test_failed_copy_is_skipped);
    RUN_TEST(test_clients_beyond_capacity_are_skipped_not_mixed_up);
    RUN_TEST(test_backlog_keeps_only_for_a_known_kind_that_is_away);
    RUN_TEST(test_client_line_lists_each_kind_of_connection);
    exit(UNITY_END());
}

void loop() {}
