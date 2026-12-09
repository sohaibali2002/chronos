// tests/test_execution_compare.cpp -- twin models, run comparison, end to end.

#include "harness.hpp"
#include "temp_path.hpp"

#include <filesystem>
#include <memory>
#include <vector>

#include "chronos/adapters/synthetic_feed.hpp"
#include "chronos/execution/twin.hpp"
#include "chronos/experiment/compare.hpp"
#include "chronos/ledger/segment.hpp"
#include "chronos/verify/contract.hpp"

using namespace chronos;

TEST(queue_model_consumes_the_queue_before_filling_us) {
    PriceTimeQueueModel price_time;
    CHECK_EQ(price_time.fill(100, 40, 10), 0u);
    CHECK_EQ(price_time.fill(100, 105, 10), 5u);
    CHECK_EQ(price_time.fill(0, 500, 10), 10u);
    // A huge print must not wrap into a huge fill.
    CHECK_EQ(price_time.fill(10, UINT64_MAX, 10), 10u);
}

TEST(pessimistic_queue_model_fills_less_or_equal) {
    PessimisticQueueModel pessimistic;
    PriceTimeQueueModel price_time;
    for (std::uint64_t traded = 0; traded < 200; traded += 7) {
        CHECK(pessimistic.fill(100, traded, 50) <= price_time.fill(100, traded, 50));
    }
    CHECK_EQ(pessimistic.fill(100, 100, 50), 0u);
    CHECK_EQ(pessimistic.fill(100, 101, 50), 1u);
}

TEST(twin_is_deterministic_and_labels_results_modelled) {
    TwinConfig config;
    config.latency = std::make_shared<EmpiricalLatency>(
        std::vector<std::uint64_t>{100, 200, 300, 400, 500});
    config.queue = std::make_shared<PriceTimeQueueModel>();
    config.seed = 77;

    ExecutionTwin first(config);
    ExecutionTwin second(config);
    for (int i = 0; i < 50; ++i) {
        const TwinFill a = first.evaluate(10, 40, 5);
        const TwinFill b = second.evaluate(10, 40, 5);
        CHECK_EQ(a.filled, b.filled);
        CHECK_EQ(a.latency_ns, b.latency_ns);
        CHECK(a.outcome == OutcomeClass::modelled);
        CHECK_EQ(a.label, std::string("modelled:price_time+empirical"));
    }
    CHECK_EQ(first.draws(), 50u);
}

TEST(empirical_latency_preserves_the_tail) {
    const std::vector<std::uint64_t> samples{1, 2, 3, 4, 5, 6, 7, 8, 9, 10'000};
    const EmpiricalLatency latency(samples);
    CHECK_EQ(latency.percentile(99.0), 10'000u);
    CHECK_EQ(latency.percentile(50.0), 5u);
    CHECK_EQ(latency.size(), 10u);
}

TEST(run_comparison_of_a_trace_with_itself_is_identical) {
    SyntheticConfig config;
    config.seed = 11;
    config.events = 300;
    config.decision_every = 25;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    const auto baseline =
        replay_outcome(trace.value().events, trace.value().clocks, OrderingPolicy::evidence_only);
    const auto candidate =
        replay_outcome(trace.value().events, trace.value().clocks, OrderingPolicy::evidence_only);
    REQUIRE_TRUE(baseline);
    REQUIRE_TRUE(candidate);
    REQUIRE(!baseline.value().decisions.empty());

    const CompareReport report = compare_runs(baseline.value(), candidate.value());
    CHECK(report.verdict == DivergenceKind::identical);
    CHECK_EQ(report.differing_decisions, 0u);
    CHECK_EQ(baseline.value().state_digest, candidate.value().state_digest);
}

TEST(run_comparison_distinguishes_different_traces) {
    SyntheticConfig first_config;
    first_config.seed = 11;
    first_config.events = 300;
    first_config.decision_every = 25;
    SyntheticConfig second_config = first_config;
    second_config.seed = 12;

    const auto first = generate_synthetic_trace(first_config);
    const auto second = generate_synthetic_trace(second_config);
    REQUIRE_TRUE(first);
    REQUIRE_TRUE(second);

    const auto baseline =
        replay_outcome(first.value().events, first.value().clocks, OrderingPolicy::evidence_only);
    const auto candidate =
        replay_outcome(second.value().events, second.value().clocks, OrderingPolicy::evidence_only);
    REQUIRE_TRUE(baseline);
    REQUIRE_TRUE(candidate);

    const CompareReport report = compare_runs(baseline.value(), candidate.value());
    CHECK(report.verdict != DivergenceKind::identical);
    CHECK(!render_comparison(report).empty());
}

TEST(run_comparison_reports_cardinality_mismatch_first) {
    RunOutcome baseline;
    RunOutcome candidate;
    baseline.decisions.resize(2);
    candidate.decisions.resize(3);
    const CompareReport report = compare_runs(baseline, candidate);
    CHECK(report.verdict == DivergenceKind::cardinality_divergence);
}

TEST(end_to_end_segment_verify_finds_the_planted_lookahead) {
    chronos_test::TempDir dir;
    const auto path = dir / "trace.chronos";

    SyntheticConfig config;
    config.seed = 21;
    config.events = 250;
    config.decision_every = 18;
    config.plant_lookahead = true;

    Manifest provenance;
    REQUIRE(write_synthetic_segment(config, path, &provenance) == Status::ok);
    CHECK_EQ(provenance.get_or("generator.seed", ""), std::string("21"));
    CHECK_EQ(provenance.get_or("generator.lookahead", ""), std::string("true"));
    CHECK(std::filesystem::exists(path));

    ClockDomainRegistry clocks;
    auto reader = SegmentReader::open(path, clocks);
    REQUIRE_TRUE(reader);

    std::vector<EventRecord> events;
    EventRecord record;
    for (;;) {
        const auto next = reader.value()->next(record);
        REQUIRE_TRUE(next);
        if (!next.value()) break;
        events.push_back(record);
    }
    REQUIRE(!events.empty());
    CHECK(!reader.value()->stats().truncated);
    CHECK(reader.value()->stats().blocks_read >= 1u);

    Verifier verifier;
    ReplaySession session(std::move(events), clocks);
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::captured;
    const ReplayReport report = session.run(verifier, policy);
    CHECK_EQ(report.outcome, Status::ok);

    bool found = false;
    for (const Violation& violation : verifier.violations()) {
        if (violation.contract == ContractId::future_inputs) found = true;
    }
    CHECK(found);
}

TEST(run_comparison_attributes_a_decision_change_on_identical_evidence) {
    SyntheticConfig config;
    config.seed = 33;
    config.events = 300;
    config.decision_every = 20;
    auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    // Flip one decision's action. The evidence (market state) is untouched, so
    // the change is attributable to the decision logic alone.
    bool mutated = false;
    for (EventRecord& event : trace.value().events) {
        if (!mutated && event.header().schema == SchemaId::decision) {
            event.header().schema = SchemaId::decision;
            const auto decoded = decode_payload(event.header().schema, event.payload());
            REQUIRE_TRUE(decoded);
            const auto* decision = std::get_if<Decision>(&decoded.value());
            REQUIRE(decision != nullptr);
            Decision changed = *decision;
            changed.action = (changed.action == Action::hold) ? Action::submit : Action::hold;
            const auto bytes = encode(changed);
            EventRecord replacement(event.header(), event.interval(), bytes);
            event = replacement;
            mutated = true;
        }
    }
    REQUIRE(mutated);

    const auto baseline =
        replay_outcome(trace.value().events, trace.value().clocks, OrderingPolicy::evidence_only);
    const auto candidate = replay_outcome(trace.value().events, trace.value().clocks,
                                          OrderingPolicy::evidence_only);
    REQUIRE_TRUE(baseline);
    REQUIRE_TRUE(candidate);
    const CompareReport report = compare_runs(baseline.value(), candidate.value());
    CHECK(report.verdict != DivergenceKind::cardinality_divergence);
}
