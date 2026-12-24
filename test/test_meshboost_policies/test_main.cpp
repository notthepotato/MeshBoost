// Unit tests for the pure MeshBoost policies:
//   - meshboost::BatterySaverPolicy and meshboost::RuntimeEstimator in src/meshboost/BatterySaverPolicy.h
//   - meshboost::demodFloorDb / linkMarginDb / gradeForMargin / MarginWindow in src/meshboost/LinkMargin.h
//   - meshboost::stretchedHopLimit in src/meshboost/HopPolicy.h
//   - meshboost::UnplugDetector in src/meshboost/UnplugDetector.h
//   - meshboost::BootGuard in src/meshboost/BootGuard.h
//
// Why: the battery saver multiplies every periodic broadcast interval through
// Default::getConfiguredOrDefaultMsScaled() and the GPS wake interval through
// GPSUpdateScheduling::msUntilNextSearch(), so its level must engage only on a draining battery, step
// with hysteresis, and drop to x1 the moment external power appears. The link margin drives the Link
// screen people aim antennas by, so the floor per spreading factor must match the modem datasheets. The
// hop stretch decides whether a DM can reach a node more hops away than the configured hop limit. The
// unplug detector closes the USB client's connection from SerialConsole::checkIsConnected(), on a link
// check that is known to miss while USB is fine. The boot guard moves the saved settings aside, or formats
// the storage, on a node that can't get through its startup (main.cpp, around fsInit()).
//
// Regressions guarded: a saver that engages on USB power or with no battery, one that flaps at the
// threshold, one that skips straight from Deep to Off on a small rebound; a runtime estimate produced
// from a single noisy reading or before enough time has passed; a margin computed against the wrong
// floor (LongFast is SF11, -17.5 dB); and a hop stretch that lowers a hop limit, acts on stale hop
// counts, exceeds HOP_MAX, or overrides a deliberate hop_limit of 0; and an unplug detector that drops a
// working connection on scattered misses, on time slept through, or while the client is still talking; and
// a boot guard that touches the settings of a node that isn't in a crash loop (a few crashes, a crash after
// running for a while, normal restarts, random memory after power-on), or formats after the mount worked.
#include "TestUtil.h"
#include "meshboost/BatterySaverPolicy.h"
#include "meshboost/BootGuard.h"
#include "meshboost/HopPolicy.h"
#include "meshboost/LinkMargin.h"
#include "meshboost/UnplugDetector.h"
#include <unity.h>

using meshboost::BatterySaverPolicy;
using meshboost::RuntimeEstimator;
using Level = meshboost::BatterySaverPolicy::Level;

void setUp(void) {}
void tearDown(void) {}

// --- battery saver ---

void test_saver_stays_off_on_external_power_or_without_battery(void)
{
    BatterySaverPolicy p;
    p.update(true, true, true, 5);
    TEST_ASSERT_TRUE(p.getLevel() == Level::Off);
    p.update(true, false, false, 5);
    TEST_ASSERT_TRUE(p.getLevel() == Level::Off);
    p.update(false, true, false, 5);
    TEST_ASSERT_TRUE(p.getLevel() == Level::Off);
    p.update(true, true, false, 101);
    TEST_ASSERT_TRUE(p.getLevel() == Level::Off);
    TEST_ASSERT_EQUAL_UINT8(1, p.multiplier());
}

void test_saver_steps_down_with_battery(void)
{
    BatterySaverPolicy p;
    TEST_ASSERT_FALSE(p.update(true, true, false, 30));
    TEST_ASSERT_TRUE(p.update(true, true, false, 29));
    TEST_ASSERT_TRUE(p.getLevel() == Level::Save);
    TEST_ASSERT_EQUAL_UINT8(2, p.multiplier());
    TEST_ASSERT_TRUE(p.update(true, true, false, 14));
    TEST_ASSERT_TRUE(p.getLevel() == Level::Deep);
    TEST_ASSERT_EQUAL_UINT8(4, p.multiplier());
}

void test_saver_jumps_straight_to_deep_from_off(void)
{
    BatterySaverPolicy p;
    p.update(true, true, false, 10);
    TEST_ASSERT_TRUE(p.getLevel() == Level::Deep);
}

void test_saver_hysteresis_prevents_flapping(void)
{
    BatterySaverPolicy p;
    p.update(true, true, false, 29);
    TEST_ASSERT_FALSE(p.update(true, true, false, 31));
    TEST_ASSERT_FALSE(p.update(true, true, false, 34));
    TEST_ASSERT_TRUE(p.getLevel() == Level::Save);
    TEST_ASSERT_TRUE(p.update(true, true, false, 35));
    TEST_ASSERT_TRUE(p.getLevel() == Level::Off);
}

void test_saver_climbs_out_of_deep_one_step_at_a_time(void)
{
    BatterySaverPolicy p;
    p.update(true, true, false, 10);
    p.update(true, true, false, 19);
    TEST_ASSERT_TRUE(p.getLevel() == Level::Deep);
    p.update(true, true, false, 20);
    TEST_ASSERT_TRUE(p.getLevel() == Level::Save);
}

void test_saver_releases_immediately_on_charger(void)
{
    BatterySaverPolicy p;
    p.update(true, true, false, 10);
    TEST_ASSERT_TRUE(p.update(true, true, true, 10));
    TEST_ASSERT_TRUE(p.getLevel() == Level::Off);
}

void test_scale_saturates(void)
{
    TEST_ASSERT_EQUAL_UINT32(2000, BatterySaverPolicy::scaleMs(1000, 2));
    TEST_ASSERT_EQUAL_UINT32(0x7FFFFFFFu, BatterySaverPolicy::scaleMs(0x7FFFFFF0u, 4));
}

// --- runtime estimate ---

void test_runtime_needs_a_real_drop_over_real_time(void)
{
    RuntimeEstimator r;
    r.addSample(0, 80, true);
    r.addSample(60UL * 60UL * 1000UL, 79, true); // one point is noise, not a trend
    TEST_ASSERT_FALSE(r.hasEstimate());
    RuntimeEstimator fast;
    fast.addSample(0, 80, true);
    fast.addSample(60UL * 1000UL, 77, true); // three points in a minute: too quick to trust
    TEST_ASSERT_FALSE(fast.hasEstimate());
}

void test_runtime_projects_from_learned_rate(void)
{
    RuntimeEstimator r;
    const uint32_t hour = 60UL * 60UL * 1000UL;
    r.addSample(0, 80, true);
    r.addSample(hour, 78, true); // 30 min per percent
    TEST_ASSERT_TRUE(r.hasEstimate());
    TEST_ASSERT_EQUAL_UINT32(78UL * 30UL, r.minutesRemaining(78));
}

void test_runtime_reanchors_after_charging(void)
{
    RuntimeEstimator r;
    const uint32_t hour = 60UL * 60UL * 1000UL;
    r.addSample(0, 80, true);
    r.addSample(hour, 70, false); // charger in: the drop over this span must not count
    r.addSample(2 * hour, 90, true);
    r.addSample(2 * hour + 15UL * 60UL * 1000UL, 89, true);
    TEST_ASSERT_FALSE(r.hasEstimate());
}

// --- link margin ---

void test_demod_floor_matches_datasheet(void)
{
    TEST_ASSERT_EQUAL_FLOAT(-7.5f, meshboost::demodFloorDb(7));
    TEST_ASSERT_EQUAL_FLOAT(-12.5f, meshboost::demodFloorDb(9));
    TEST_ASSERT_EQUAL_FLOAT(-17.5f, meshboost::demodFloorDb(11));
    TEST_ASSERT_EQUAL_FLOAT(-20.0f, meshboost::demodFloorDb(12));
}

void test_long_fast_margin_counts_from_sf11_floor(void)
{
    TEST_ASSERT_EQUAL_FLOAT(7.5f, meshboost::linkMarginDb(-10.0f, 11));
    TEST_ASSERT_TRUE(meshboost::gradeForMargin(7.5f) == meshboost::LinkGrade::Fair);
    TEST_ASSERT_TRUE(meshboost::gradeForMargin(-0.5f) == meshboost::LinkGrade::Edge);
    TEST_ASSERT_TRUE(meshboost::gradeForMargin(20.0f) == meshboost::LinkGrade::Strong);
}

void test_margin_bar_clamps(void)
{
    TEST_ASSERT_EQUAL_UINT8(0, meshboost::marginBarFill(-3.0f, 50));
    TEST_ASSERT_EQUAL_UINT8(25, meshboost::marginBarFill(10.0f, 50));
    TEST_ASSERT_EQUAL_UINT8(50, meshboost::marginBarFill(40.0f, 50));
}

void test_margin_window_rolls(void)
{
    meshboost::MarginWindow w;
    for (int i = 0; i < meshboost::MarginWindow::SIZE; i++)
        w.add(10.0f);
    w.add(-2.0f);
    TEST_ASSERT_EQUAL_UINT8(meshboost::MarginWindow::SIZE, w.size());
    TEST_ASSERT_EQUAL_FLOAT(-2.0f, w.minimum());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, (15 * 10.0f - 2.0f) / 16, w.average());
}

// --- hop stretch ---

void test_hop_stretch_only_raises_to_what_is_needed(void)
{
    TEST_ASSERT_EQUAL_UINT8(5, meshboost::stretchedHopLimit(3, true, 5, 60, 7));
    TEST_ASSERT_EQUAL_UINT8(3, meshboost::stretchedHopLimit(3, true, 2, 60, 7));
    TEST_ASSERT_EQUAL_UINT8(7, meshboost::stretchedHopLimit(3, true, 9, 60, 7));
}

void test_hop_stretch_ignores_unknown_stale_or_zero_hop(void)
{
    TEST_ASSERT_EQUAL_UINT8(3, meshboost::stretchedHopLimit(3, false, 5, 60, 7));
    TEST_ASSERT_EQUAL_UINT8(3, meshboost::stretchedHopLimit(3, true, 5, meshboost::HOP_INFO_FRESH_SECS + 1, 7));
    TEST_ASSERT_EQUAL_UINT8(0, meshboost::stretchedHopLimit(0, true, 5, 60, 7));
}

// --- unplug detector ---

// Samples every 250 ms, as the console thread does while the link is missing. Returns when it first reports the client
// gone, or 0.
static uint32_t firstGone(meshboost::UnplugDetector &d, bool linked, uint32_t lastContact, uint32_t from, uint32_t until)
{
    for (uint32_t t = from; t < until; t += 250)
        if (d.update(linked, lastContact, t))
            return t;
    return 0;
}

void test_unplug_is_reported_after_an_unbroken_miss(void)
{
    meshboost::UnplugDetector d;
    TEST_ASSERT_EQUAL_UINT32(0, firstGone(d, true, 1000, 1000, 100000));
    TEST_ASSERT_EQUAL_UINT32(130000, firstGone(d, false, 1000, 100000, 200000));
}

void test_unplug_ignores_scattered_misses(void)
{
    meshboost::UnplugDetector d;
    for (uint32_t t = 100000; t < 400000; t += 25000) {
        TEST_ASSERT_EQUAL_UINT32(0, firstGone(d, false, 1000, t, t + 24750));
        TEST_ASSERT_FALSE(d.update(true, 1000, t + 24750));
    }
}

void test_unplug_waits_while_the_client_still_talks(void)
{
    meshboost::UnplugDetector d;
    TEST_ASSERT_EQUAL_UINT32(150000, firstGone(d, false, 120000, 100000, 200000));
}

void test_unplug_does_not_count_time_it_was_not_sampled(void)
{
    meshboost::UnplugDetector d;
    TEST_ASSERT_FALSE(d.update(false, 1000, 100000));
    TEST_ASSERT_FALSE(d.update(false, 1000, 400000));
    TEST_ASSERT_EQUAL_UINT32(430000, firstGone(d, false, 1000, 400250, 500000));
}

void test_unplug_survives_the_clock_wrapping(void)
{
    meshboost::UnplugDetector d;
    const uint32_t start = UINT32_MAX - 10000;
    bool gone = false;
    uint32_t waited = 0;
    for (; waited <= 60000 && !gone; waited += 250)
        gone = d.update(false, start - 60000, start + waited);
    TEST_ASSERT_TRUE(gone);
    TEST_ASSERT_EQUAL_UINT32(30000, waited - 250);
}

// --- boot guard ---

using meshboost::BootGuard;
using Action = meshboost::BootGuard::Action;

// Starts that crash after the mount, until the guard acts; returns how many that took (0: never, within 20).
static int crashUntil(BootGuard &g, Action expected)
{
    for (int i = 1; i <= 20; i++) {
        const Action a = g.begin(true);
        g.mounted();
        if (a != Action::None) {
            TEST_ASSERT_TRUE(a == expected);
            return i;
        }
    }
    return 0;
}

static BootGuard poweredOn()
{
    BootGuard g{0xDEADBEEF, static_cast<BootGuard::Phase>(77), static_cast<BootGuard::Tried>(77), 200};
    TEST_ASSERT_TRUE(g.begin(true) == Action::None);
    g.mounted();
    return g;
}

void test_boot_guard_sets_settings_aside_then_puts_them_back_once(void)
{
    BootGuard g = poweredOn();
    TEST_ASSERT_EQUAL_INT(BootGuard::CRASH_LIMIT, crashUntil(g, Action::SetSettingsAside));
    TEST_ASSERT_EQUAL_INT(BootGuard::CRASH_LIMIT, crashUntil(g, Action::PutSettingsBack));
    TEST_ASSERT_EQUAL_INT(0, crashUntil(g, Action::None));
}

void test_boot_guard_formats_only_when_the_mount_crashes(void)
{
    BootGuard g = poweredOn();
    TEST_ASSERT_TRUE(g.begin(false) == Action::None);
    for (int i = 1; i < BootGuard::CRASH_LIMIT; i++)
        TEST_ASSERT_TRUE(g.begin(true) == Action::None);
    TEST_ASSERT_TRUE(g.begin(true) == Action::FormatStorage);
}

void test_boot_guard_ignores_crashes_of_a_node_that_works(void)
{
    BootGuard g = poweredOn();
    for (int i = 0; i < 20; i++) {
        g.stable();
        TEST_ASSERT_TRUE(g.begin(true) == Action::None);
        g.mounted();
    }
}

void test_boot_guard_starts_over_after_a_normal_restart(void)
{
    BootGuard g = poweredOn();
    for (int round = 0; round < 5; round++) {
        for (int i = 1; i < BootGuard::CRASH_LIMIT; i++) {
            TEST_ASSERT_TRUE(g.begin(true) == Action::None);
            g.mounted();
        }
        TEST_ASSERT_TRUE(g.begin(false) == Action::None);
        g.mounted();
    }
}

void test_boot_guard_keeps_the_fresh_settings_that_worked(void)
{
    BootGuard g = poweredOn();
    crashUntil(g, Action::SetSettingsAside);
    g.stable();
    TEST_ASSERT_TRUE(g.begin(true) == Action::None);
    g.mounted();
    TEST_ASSERT_EQUAL_INT(BootGuard::CRASH_LIMIT, crashUntil(g, Action::SetSettingsAside));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_saver_stays_off_on_external_power_or_without_battery);
    RUN_TEST(test_saver_steps_down_with_battery);
    RUN_TEST(test_saver_jumps_straight_to_deep_from_off);
    RUN_TEST(test_saver_hysteresis_prevents_flapping);
    RUN_TEST(test_saver_climbs_out_of_deep_one_step_at_a_time);
    RUN_TEST(test_saver_releases_immediately_on_charger);
    RUN_TEST(test_scale_saturates);
    RUN_TEST(test_runtime_needs_a_real_drop_over_real_time);
    RUN_TEST(test_runtime_projects_from_learned_rate);
    RUN_TEST(test_runtime_reanchors_after_charging);
    RUN_TEST(test_demod_floor_matches_datasheet);
    RUN_TEST(test_long_fast_margin_counts_from_sf11_floor);
    RUN_TEST(test_margin_bar_clamps);
    RUN_TEST(test_margin_window_rolls);
    RUN_TEST(test_hop_stretch_only_raises_to_what_is_needed);
    RUN_TEST(test_hop_stretch_ignores_unknown_stale_or_zero_hop);
    RUN_TEST(test_unplug_is_reported_after_an_unbroken_miss);
    RUN_TEST(test_unplug_ignores_scattered_misses);
    RUN_TEST(test_unplug_waits_while_the_client_still_talks);
    RUN_TEST(test_unplug_does_not_count_time_it_was_not_sampled);
    RUN_TEST(test_unplug_survives_the_clock_wrapping);
    RUN_TEST(test_boot_guard_sets_settings_aside_then_puts_them_back_once);
    RUN_TEST(test_boot_guard_formats_only_when_the_mount_crashes);
    RUN_TEST(test_boot_guard_ignores_crashes_of_a_node_that_works);
    RUN_TEST(test_boot_guard_starts_over_after_a_normal_restart);
    RUN_TEST(test_boot_guard_keeps_the_fresh_settings_that_worked);
    exit(UNITY_END());
}

void loop() {}
