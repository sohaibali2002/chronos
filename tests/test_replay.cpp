// tests/test_replay.cpp -- scheduling, visibility, contracts and the planted lookahead.

#include "harness.hpp"

#include "chronos/adapters/synthetic_feed.hpp"
#include "chronos/core/checksum.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/replay/frontier.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/verify/contract.hpp"

using namespace chronos;

namespace {

SyntheticConfig base_config() {
    SyntheticConfig config;
    config.seed = 5;
    config.events = 400;
    config.decision_every = 20;
    return config;
}

/// Run a verifier over a trace and return the counts.
VerificationSummary verify_trace(const SyntheticTrace& trace, OrderingPolicy policy,
                                 std::vector<Violation>* out_violations = nullptr,
                                 ContractOptions options = {}) {
    Verifier verifier(options);
    ReplaySession session(trace.events, trace.clocks);
    ReplayPolicy replay;
    replay.ordering = policy;
    const ReplayReport report = session.run(verifier, replay);
    CHECK_EQ(report.outcome, Status::ok);
    if (out_violations != nullptr) *out_violations = verifier.violations();
    return verifier.summary();
}

std::uint64_t count_contract(const std::vector<Violation>& violations, ContractId contract) {
    std::uint64_t count = 0;
    for (const Violation& violation : violations) {
        if (violation.contract == contract) ++count;
    }
    return count;
}

}  // namespace

TEST(synthetic_trace_is_deterministic) {
    const auto first = generate_synthetic_trace(base_config());
    const auto second = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(first);
    REQUIRE_TRUE(second);
    REQUIRE_EQ(first.value().events.size(), second.value().events.size());
    for (std::size_t i = 0; i < first.value().events.size(); ++i) {
        CHECK_EQ(first.value().events[i].id(), second.value().events[i].id());
        CHECK_EQ(first.value().events[i].header().payload_hash,
                 second.value().events[i].header().payload_hash);
        CHECK_EQ(first.value().events[i].interval().earliest_ns,
                 second.value().events[i].interval().earliest_ns);
    }
}

TEST(captured_ordering_exposes_the_planted_lookahead) {
    SyntheticConfig config = base_config();
    config.plant_lookahead = true;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    std::vector<Violation> violations;
    const VerificationSummary summary =
        verify_trace(trace.value(), OrderingPolicy::captured, &violations);
    CHECK(count_contract(violations, ContractId::future_inputs) >= 1u);
    CHECK(summary.violations >= 1u);
}

TEST(evidence_ordering_removes_the_false_lookahead) {
    // The same trace, ordered by evidence rather than arrival, no longer shows
    // the decision using data stamped after it: the scheduler places the future
    // update after the decision where it belongs.
    SyntheticConfig config = base_config();
    config.plant_lookahead = true;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    std::vector<Violation> violations;
    const VerificationSummary summary =
        verify_trace(trace.value(), OrderingPolicy::evidence_only, &violations);
    CHECK_EQ(count_contract(violations, ContractId::future_inputs), 0u);
    CHECK_EQ(summary.violations, 0u);
}

TEST(a_capture_gap_is_reported_as_a_warning_not_a_violation) {
    SyntheticConfig config = base_config();
    config.gap_every = 17;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    std::vector<Violation> violations;
    const VerificationSummary summary =
        verify_trace(trace.value(), OrderingPolicy::evidence_only, &violations);
    CHECK(count_contract(violations, ContractId::sequence_gap) >= 1u);
    CHECK(summary.warnings >= 1u);
    CHECK_EQ(summary.violations, 0u);
}

TEST(replay_is_deterministic_and_policies_differ) {
    // The planted lookahead is precisely the case where arrival order and
    // evidence order disagree, so it is the right fixture for this assertion.
    SyntheticConfig config = base_config();
    config.plant_lookahead = true;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    ReplaySession first(trace.value().events, trace.value().clocks);
    ReplaySession second(trace.value().events, trace.value().clocks);

    const auto schedule_a = first.schedule(OrderingPolicy::evidence_only);
    const auto schedule_b = second.schedule(OrderingPolicy::evidence_only);
    REQUIRE_TRUE(schedule_a);
    REQUIRE_TRUE(schedule_b);
    CHECK_EQ(schedule_a.value(), schedule_b.value());

    const auto captured = first.schedule(OrderingPolicy::captured);
    REQUIRE_TRUE(captured);
    CHECK(captured.value() != schedule_a.value());

    const auto conservative = first.schedule(OrderingPolicy::conservative);
    REQUIRE_TRUE(conservative);
    CHECK_EQ(conservative.value().size(), schedule_a.value().size());
}

TEST(replay_reports_ties_broken) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);
    Verifier verifier;
    ReplaySession session(trace.value().events, trace.value().clocks);
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::evidence_only;
    const ReplayReport report = session.run(verifier, policy);
    CHECK_EQ(report.outcome, Status::ok);
    CHECK_EQ(report.events_dispatched, static_cast<std::uint64_t>(trace.value().events.size()));
    // Two clocks with different uncertainty: some adjacent pairs must overlap.
    CHECK(report.tie_break_decisions > 0u);
}

TEST(frontier_tracks_contiguity_and_visibility) {
    VisibilityFrontier frontier;
    EventHeader header;
    header.id = 10;
    header.stream = 1;
    header.source_sequence = 1;
    frontier.observe(header, TimeInterval::point(100));
    CHECK(frontier.is_visible(10));
    CHECK(!frontier.is_visible(11));
    CHECK_EQ(frontier.contiguous_sequence(1), 1u);

    header.id = 11;
    header.source_sequence = 3;  // sequence 2 is missing
    frontier.observe(header, TimeInterval::point(200));
    CHECK(frontier.has_gap(1));
    CHECK_EQ(frontier.contiguous_sequence(1), 1u);
    CHECK_EQ(frontier.gap_count(), 1u);
    CHECK_EQ(frontier.latest_observation_ns(), 200);

    header.id = 12;
    header.source_sequence = kNoSequence;
    frontier.observe(header, TimeInterval::point(50));
    CHECK(!frontier.has_gap(2));
    CHECK_EQ(frontier.observed_events(), 3u);
}

TEST(verifier_flags_an_impossible_order_transition) {
    ClockDomainRegistry clocks;
    auto domain = clocks.add("venue", 1, 0);
    ClockCalibration cal;
    cal.id = 1;
    cal.anchor_ticks = 0;
    cal.anchor_ref_ns = 0;
    clocks.find(domain.value())->add_calibration(cal);

    std::vector<EventRecord> events;
    const auto make = [&clocks, &events](std::uint64_t id, SchemaId schema,
                                         std::vector<std::byte> payload) {
        EventHeader header;
        header.id = id;
        header.stream = 1;
        header.source_sequence = id + 1;
        header.schema = schema;
        header.clock_domain = 0;
        header.raw_ticks = static_cast<Ticks>(id) * 100;
        header.payload_hash = 0;
        auto interval = clocks.find(0)->observe(header.raw_ticks);
        events.emplace_back(header, interval.value(), std::move(payload));
    };

    make(0, SchemaId::order_fill, encode(OrderFill{777, 5, 100}));
    make(1, SchemaId::order_cancel_ack, encode(OrderCancelAck{777}));

    Verifier verifier;
    ReplaySession session(std::move(events), clocks);
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::captured;
    const ReplayReport report = session.run(verifier, policy);
    CHECK_EQ(report.outcome, Status::ok);

    std::uint64_t lifecycle = 0;
    for (const Violation& violation : verifier.violations()) {
        if (violation.contract == ContractId::order_lifecycle) ++lifecycle;
    }
    CHECK_EQ(lifecycle, 2u);
    CHECK(verifier.has_at_least(Severity::violation));
}

TEST(contract_codes_round_trip) {
    for (int code = 1; code <= 9; ++code) {
        const std::string text = "CF-0" + std::to_string(code);
        ContractId id{};
        REQUIRE(parse_contract_code(text, id));
        CHECK_EQ(std::string(contract_code(id)), text);
    }
    ContractId ignored{};
    CHECK(!parse_contract_code("XX", ignored));
    CHECK(!parse_contract_code("CF-42", ignored));
}

TEST(acknowledging_warnings_cannot_hide_violations) {
    SyntheticConfig config = base_config();
    config.plant_lookahead = true;
    config.gap_every = 11;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    Verifier verifier;
    ReplaySession session(trace.value().events, trace.value().clocks);
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::captured;
    REQUIRE(session.run(verifier, policy).outcome == Status::ok);

    const auto before = verifier.summary();
    REQUIRE(before.violations > 0u);
    REQUIRE(before.warnings > 0u);
    const std::size_t removed = verifier.acknowledge(
        {ContractId::future_inputs, ContractId::sequence_gap, ContractId::stale_inputs});
    // Every removed finding was a warning; violations are untouchable.
    CHECK(removed <= before.warnings);
    CHECK_EQ(verifier.summary().violations, before.violations);
}

TEST(gap_count_is_independent_of_ordering_policy) {
    SyntheticConfig config = base_config();
    config.gap_every = 13;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    const auto run = [&trace](OrderingPolicy policy) {
        Verifier verifier;
        ReplaySession session(trace.value().events, trace.value().clocks);
        ReplayPolicy options;
        options.ordering = policy;
        REQUIRE(session.run(verifier, options).outcome == Status::ok);
        return verifier.state().missing_messages();
    };

    const std::uint64_t captured = run(OrderingPolicy::captured);
    const std::uint64_t evidence = run(OrderingPolicy::evidence_only);
    const std::uint64_t conservative = run(OrderingPolicy::conservative);
    CHECK(captured > 0u);
    CHECK_EQ(captured, evidence);
    CHECK_EQ(captured, conservative);
}

// A book that exceeds its level capacity is the one contract the delivery-fault
// language cannot manufacture -- overflow is a property of the reconstructed
// state, not of arrival order. The fixture is built by hand for that reason.
TEST(book_overflow_is_a_violation) {
    ClockDomainRegistry clocks;
    const auto domain = clocks.add("venue-publish", 1, 0);
    REQUIRE_TRUE(domain);
    ClockCalibration calibration;
    calibration.id = 1;
    calibration.anchor_ticks = 0;
    calibration.anchor_ref_ns = 0;
    calibration.uncertainty_ns = 1;
    REQUIRE_EQ(clocks.find(domain.value())->add_calibration(calibration), Status::ok);

    std::vector<EventRecord> events;
    const std::uint32_t levels = kMaxBookLevels + 1;
    for (std::uint32_t i = 0; i < levels; ++i) {
        BookAdd add;
        add.instrument = 1;
        add.side = Side::bid;
        add.price = 1000 - static_cast<std::int64_t>(i);
        add.quantity = 10;
        std::vector<std::byte> payload = encode(add);

        const Ticks ticks = static_cast<Ticks>(i) * 1000;
        const auto interval = clocks.interval_of(ClockObservation{domain.value(), ticks, 0});
        REQUIRE_TRUE(interval);

        EventHeader header;
        header.id = static_cast<EventId>(i) + 1;
        header.stream = 1;
        header.source = 1;
        header.source_sequence = static_cast<std::uint64_t>(i) + 1;
        header.schema = SchemaId::book_add;
        header.payload_size = static_cast<std::uint32_t>(payload.size());
        header.payload_hash = fnv1a64(payload);
        header.clock_domain = domain.value();
        header.calibration_id = 1;
        header.raw_ticks = ticks;
        events.emplace_back(header, interval.value(), std::move(payload));
    }

    Verifier verifier;
    ReplaySession session(events, clocks);
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::captured;
    REQUIRE_EQ(session.run(verifier, policy).outcome, Status::ok);
    // Exactly one: the level that did not fit. The book is truncated, not corrupted.
    CHECK_EQ(count_contract(verifier.violations(), ContractId::book_overflow), 1u);
    CHECK_EQ(verifier.state().stats().book_overflows, 1u);
}
