// Unit tests for the pure MeshBoost policies:
//   - meshboost::BatterySaverPolicy and meshboost::RuntimeEstimator in src/meshboost/BatterySaverPolicy.h
//   - meshboost::demodFloorDb / linkMarginDb / gradeForMargin / MarginWindow in src/meshboost/LinkMargin.h
//   - meshboost::stretchedHopLimit in src/meshboost/HopPolicy.h
//
// Why: the battery saver multiplies every periodic broadcast interval through
// Default::getConfiguredOrDefaultMsScaled() and the GPS wake interval through
// GPSUpdateScheduling::msUntilNextSearch(), so its level must engage only on a draining battery, step
// with hysteresis, and drop to x1 the moment external power appears. The link margin drives the Link
// screen people aim antennas by, so the floor per spreading factor must match the modem datasheets. The
// hop stretch decides whether a DM can reach a node more hops away than the configured hop limit.
//
// Regressions guarded: a saver that engages on USB power or with no battery, one that flaps at the
// threshold, one that skips straight from Deep to Off on a small rebound; a runtime estimate produced
// from a single noisy reading or before enough time has passed; a margin computed against the wrong
// floor (LongFast is SF11, -17.5 dB); and a hop stretch that lowers a hop limit, acts on stale hop
// counts, exceeds HOP_MAX, or overrides a deliberate hop_limit of 0.
#include "TestUtil.h"
#include "meshboost/BatterySaverPolicy.h"
#include "meshboost/HopPolicy.h"
#include "meshboost/LinkMargin.h"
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
    exit(UNITY_END());
}

void loop() {}
