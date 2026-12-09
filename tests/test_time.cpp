// tests/test_time.cpp -- interval algebra and clock calibration.

#include "harness.hpp"

#include <vector>

#include "chronos/time/clock.hpp"
#include "chronos/time/interval.hpp"

using namespace chronos;

TEST(interval_predicates_are_closed_and_strict_where_it_matters) {
    const TimeInterval a = TimeInterval::from_bounds(10, 20);
    const TimeInterval b = TimeInterval::from_bounds(30, 40);
    const TimeInterval touching = TimeInterval::from_bounds(20, 25);

    CHECK(a.strictly_before(b));
    CHECK(!b.strictly_before(a));
    // Touching endpoints are not proof: the endpoint is itself uncertain.
    CHECK(!a.strictly_before(touching));
    CHECK(a.concurrent_with(touching));
    CHECK(a.overlaps(touching));
    CHECK(!a.overlaps(b));
    CHECK(a.contains(20));
    CHECK(!a.contains(21));
    CHECK_EQ(a.width(), 10);
}

TEST(interval_hull_and_intersection) {
    const TimeInterval a = TimeInterval::from_bounds(10, 20);
    const TimeInterval b = TimeInterval::from_bounds(15, 30);
    CHECK_EQ(a.hull(b).earliest_ns, 10);
    CHECK_EQ(a.hull(b).latest_ns, 30);

    TimeInterval out{};
    CHECK(a.intersection(b, out));
    CHECK_EQ(out.earliest_ns, 15);
    CHECK_EQ(out.latest_ns, 20);

    const TimeInterval c = TimeInterval::from_bounds(21, 22);
    CHECK(!a.intersection(c, out));
}

TEST(from_bounds_normalises_reversed_input) {
    const TimeInterval interval = TimeInterval::from_bounds(20, 10);
    CHECK_EQ(interval.earliest_ns, 10);
    CHECK_EQ(interval.latest_ns, 20);
}

TEST(clock_observation_maps_to_bounded_interval) {
    ClockDomain domain(0, "venue", /*resolution*/ 10, /*base uncertainty*/ 50);
    ClockCalibration cal;
    cal.id = 1;
    cal.anchor_ticks = 0;
    cal.anchor_ref_ns = 1'000'000;
    cal.drift_ppb = 0;
    cal.uncertainty_ns = 100;
    cal.valid_for_ns = 0;
    REQUIRE(domain.add_calibration(cal) == Status::ok);

    const auto interval = domain.observe(/*ticks*/ 1000);
    REQUIRE_TRUE(interval);
    // centre = 1'000'000 + 1000 * 10 = 1'010'000
    CHECK_EQ(interval.value().earliest_ns, 1'010'000 - (50 + 100 + 10));
    CHECK_EQ(interval.value().latest_ns, 1'010'000 + (50 + 100 + 10));
}

TEST(clock_drift_is_applied_in_128_bit_arithmetic) {
    ClockDomain domain(0, "tsc", 1, 0);
    ClockCalibration cal;
    cal.id = 1;
    cal.anchor_ticks = 0;
    cal.anchor_ref_ns = 0;
    cal.drift_ppb = 1'000'000;  // 0.1 %
    cal.uncertainty_ns = 0;
    cal.valid_for_ns = 0;
    REQUIRE(domain.add_calibration(cal) == Status::ok);

    const auto interval = domain.observe(1'000'000'000);
    REQUIRE_TRUE(interval);
    // 1e9 ticks at 1 ns + 0.1 % drift = 1'001'000'000 ns, +/- one tick of resolution.
    CHECK_EQ(interval.value().earliest_ns, 1'001'000'000 - 1);
    CHECK_EQ(interval.value().latest_ns, 1'001'000'000 + 1);
}

TEST(clock_without_calibration_refuses_to_guess) {
    ClockDomain domain(3, "uncalibrated", 1, 0);
    const auto result = domain.observe(5);
    CHECK_EQ(result.status(), Status::not_found);
}

TEST(clock_uses_latest_calibration_at_or_before_the_observation) {
    ClockDomain domain(0, "venue", 1, 0);
    ClockCalibration early;
    early.id = 1;
    early.anchor_ticks = 0;
    early.anchor_ref_ns = 0;
    early.uncertainty_ns = 10;
    ClockCalibration late;
    late.id = 2;
    late.anchor_ticks = 1000;
    late.anchor_ref_ns = 0;  // clock was stepped: offset changes at the anchor
    late.uncertainty_ns = 10;
    REQUIRE(domain.add_calibration(late) == Status::ok);
    REQUIRE(domain.add_calibration(early) == Status::ok);

    CHECK_EQ(domain.calibrations().front().id, 1u);
    const auto before = domain.observe(500);
    REQUIRE_TRUE(before);
    CHECK_EQ(before.value().earliest_ns, 500 - 10 - 1);

    const auto after = domain.observe(1500);
    REQUIRE_TRUE(after);
    // Uses calibration 2: anchor 1000 -> ref 0, so tick 1500 resolves to 500.
    CHECK_EQ(after.value().latest_ns, 500 + 10 + 1);
}

TEST(clock_extrapolation_adds_uncertainty_past_validity) {
    ClockDomain domain(0, "slow", 1, 0);
    ClockCalibration cal;
    cal.id = 1;
    cal.anchor_ticks = 0;
    cal.anchor_ref_ns = 0;
    cal.uncertainty_ns = 0;
    cal.valid_for_ns = 1000;
    cal.extrapolation_ppb = 1000;  // 1 ppm of elapsed time
    REQUIRE(domain.add_calibration(cal) == Status::ok);

    const auto interval = domain.observe(1'000'000'000);
    REQUIRE_TRUE(interval);
    // extra = (1e9 - 1000) * 1000 / 1e9 = 999 ns (integer division)
    CHECK_EQ(interval.value().latest_ns, 1'000'000'000 + 999 + 1);
}

TEST(registry_assigns_ids_and_resolves) {
    ClockDomainRegistry registry;
    auto first = registry.add("a", 1, 0);
    auto second = registry.add("b", 2, 0);
    REQUIRE_TRUE(first);
    REQUIRE_TRUE(second);
    CHECK_EQ(first.value(), 0);
    CHECK_EQ(second.value(), 1);
    CHECK(registry.find(1) != nullptr);
    CHECK(registry.find(2) == nullptr);

    const auto missing = registry.interval_of(ClockObservation{1, 0, 0});
    CHECK_EQ(missing.status(), Status::not_found);
}
