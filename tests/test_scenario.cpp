// tests/test_scenario.cpp -- the fault injector, and the contracts it provokes.
//
// What these tests are for
// ------------------------
// A scenario language is only useful if two things hold: the schedule is
// reproducible, and the damage actually provokes the contract it claims to
// provoke. The first is checked by running the same schedule twice and comparing
// every byte-level field; the second is checked by verifying the damaged trace
// and asserting the expected code is present.
//
// The last test writes the damaged trace to a segment and reads it back, because
// the in-memory trace and the file must agree: a fault that exists only in
// memory would be invisible to every downstream tool.

#include "harness.hpp"
#include "temp_path.hpp"

#include "chronos/adapters/synthetic_feed.hpp"
#include "chronos/ledger/segment.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/scenario/scenario.hpp"
#include "chronos/verify/contract.hpp"

using namespace chronos;

namespace {

/// A trace large enough to have a middle, small enough to stay instant.
SyntheticConfig base_config() {
    SyntheticConfig config;
    config.seed = 11;
    config.events = 600;
    config.decision_every = 40;
    return config;
}

/// Distinct contract codes a trace produces, in first-seen order.
struct Observations {
    std::vector<ContractId> codes;
    std::uint64_t warnings{0};
    std::uint64_t violations{0};
};

Observations observe(const std::vector<EventRecord>& events, const ClockDomainRegistry& clocks) {
    Observations observed;
    Verifier verifier;
    ReplaySession session(events, clocks);
    ReplayPolicy policy;
    // Capture order, deliberately. A delivery fault is a property of the order
    // the system actually saw; verifying under a policy that reconstructs the
    // true order would repair the damage before anyone looked at it.
    policy.ordering = OrderingPolicy::captured;
    const ReplayReport report = session.run(verifier, policy);
    CHECK_EQ(report.outcome, Status::ok);
    const VerificationSummary summary = verifier.summary();
    observed.warnings = summary.warnings;
    observed.violations = summary.violations;
    for (const Violation& violation : verifier.violations()) {
        if (std::find(observed.codes.begin(), observed.codes.end(), violation.contract) ==
            observed.codes.end()) {
            observed.codes.push_back(violation.contract);
        }
    }
    return observed;
}

bool produces(const std::vector<EventRecord>& events, const ClockDomainRegistry& clocks,
              ContractId contract) {
    const Observations observed = observe(events, clocks);
    return std::find(observed.codes.begin(), observed.codes.end(), contract) != observed.codes.end();
}

/// Apply a schedule written inline and verify the result.
struct Injected {
    ScenarioResult result;
    Observations observed;
};

Result<Injected> inject(const SyntheticTrace& trace, std::string_view schedule) {
    auto spec = parse_scenario(schedule);
    if (!spec.has_value()) return spec.error();
    auto applied = apply_scenario(trace.events, spec.value(), trace.clocks);
    if (!applied.has_value()) return applied.error();
    Injected injected;
    injected.observed = observe(applied.value().events, trace.clocks);
    injected.result = std::move(applied.value());
    return injected;
}

std::uint64_t count_quality(const std::vector<EventRecord>& events, Quality flag) {
    std::uint64_t count = 0;
    for (const EventRecord& event : events) {
        if (has_flag(event.header().quality, flag)) ++count;
    }
    return count;
}

bool contains_code(const std::vector<ContractId>& codes, ContractId code) {
    return std::find(codes.begin(), codes.end(), code) != codes.end();
}

}  // namespace

// ---------------------------------------------------------------------------
// The language
// ---------------------------------------------------------------------------

TEST(scenario_parser_reads_a_complete_schedule) {
    auto spec = parse_scenario(
        "# a burst on the venue stream\n"
        "name burst-delivery\n"
        "seed 4242\n"
        "fault drop stream=1 at=100 count=3\n"
        "fault duplicate stream=1 at=200\n"
        "fault delay stream=1 at=300 by=4\n"
        "fault clock_step stream=1 at=400 ns=-5000000\n"
        "fault reorder at=random count=2\n"
        "fault truncate_payload stream=1 at=500\n"
        "expect CF-01\n"
        "expect CF-02\n");
    REQUIRE_TRUE(spec);
    CHECK_EQ(spec.value().name, std::string("burst-delivery"));
    CHECK_EQ(spec.value().seed, 4242u);
    REQUIRE_EQ(spec.value().faults.size(), 6u);
    CHECK(spec.value().faults[0].kind == FaultKind::drop);
    CHECK_EQ(spec.value().faults[0].stream.value(), 1u);
    CHECK_EQ(spec.value().faults[0].at, 100u);
    CHECK_EQ(spec.value().faults[0].count, 3u);
    CHECK_EQ(spec.value().faults[1].count, 1u);  // omitted count defaults to one
    CHECK_EQ(spec.value().faults[2].by, 4u);
    CHECK_EQ(spec.value().faults[3].ns, -5'000'000);
    CHECK(spec.value().faults[4].at == kNoSequence);  // at=random
    REQUIRE_EQ(spec.value().expected.size(), 2u);
    CHECK(spec.value().expected[0] == ContractId::sequence_gap);
    CHECK(spec.value().expected[1] == ContractId::sequence_regression);
}

TEST(scenario_parser_rejects_malformed_schedules) {
    const auto rejects = [](std::string_view text) {
        const auto spec = parse_scenario(text);
        return !spec.has_value() && spec.error().code == Status::invalid_argument;
    };

    CHECK(rejects(""));                                          // no faults
    CHECK(rejects("fault drop stream=1\n"));                     // no at=
    CHECK(rejects("fault drop stream=1 at=1 bogus=2\n"));        // unknown key
    CHECK(rejects("fault vanish stream=1 at=1\n"));              // unknown kind
    CHECK(rejects("fault delay stream=1 at=1\n"));               // delay without by=
    CHECK(rejects("fault promote stream=1 at=1\n"));             // promote without by=
    CHECK(rejects("fault delay stream=1 at=1 by=0\n"));          // zero displacement
    CHECK(rejects("fault clock_step stream=1 at=1\n"));          // step without ns=
    CHECK(rejects("fault clock_step stream=1 at=1 ns=0\n"));     // zero step
    CHECK(rejects("fault drop stream=1 at=1 ns=5\n"));           // ns on a drop
    CHECK(rejects("fault drop stream=1 at=1 by=2\n"));           // by on a drop
    CHECK(rejects("fault drop stream=1 at=-2\n"));               // negative position
    CHECK(rejects("fault drop stream=1 at=1 count=0\n"));        // empty selection
    CHECK(rejects("expect CF-99\nfault drop at=1\n"));           // unknown code
    CHECK(rejects("directive nonsense\n"));                      // unknown directive
    CHECK(rejects("fault drop at=1 extra\n"));                   // bare token
}

TEST(scenario_parser_reports_the_offending_line) {
    const auto spec = parse_scenario("seed 1\nfault drop at=1\nnonsense here\n");
    REQUIRE(!spec.has_value());
    CHECK(spec.error().detail.find("line 3") != std::string::npos);
}

TEST(scenario_parser_enforces_the_fault_limit) {
    std::string text;
    for (std::uint64_t i = 0; i < kMaxScenarioFaults + 1; ++i) {
        text += "fault drop at=1\n";
    }
    const auto spec = parse_scenario(text);
    CHECK(!spec.has_value());
    CHECK(spec.error().detail.find("64 faults") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Every fault provokes the contract it claims to
// ---------------------------------------------------------------------------

TEST(scenario_drop_opens_a_sequence_gap) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);
    // The baseline trace has no gaps: gap_every is zero.
    CHECK(!produces(trace.value().events, trace.value().clocks, ContractId::sequence_gap));

    const auto injected = inject(trace.value(),
                                 "name lost-messages\n"
                                 "fault drop stream=1 at=100 count=3\n"
                                 "expect CF-01\n");
    REQUIRE_TRUE(injected);
    CHECK_EQ(injected.value().result.events.size(), trace.value().events.size() - 3);
    CHECK(contains_code(injected.value().observed.codes, ContractId::sequence_gap));
    CHECK_EQ(injected.value().result.evidence.size(), 1u);
    CHECK_EQ(injected.value().result.evidence[0].affected, 3u);
    CHECK_EQ(injected.value().result.evidence[0].events.size(), 3u);
}

TEST(scenario_duplicate_is_flagged_and_regresses_the_sequence) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);

    const auto injected = inject(trace.value(),
                                 "fault duplicate stream=1 at=120\n"
                                 "expect CF-02\n");
    REQUIRE_TRUE(injected);
    CHECK_EQ(injected.value().result.events.size(), trace.value().events.size() + 1);
    CHECK_EQ(count_quality(injected.value().result.events, Quality::duplicated), 1u);
    CHECK(contains_code(injected.value().observed.codes, ContractId::sequence_regression));
}

TEST(scenario_reorder_opens_a_transient_gap) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);

    // Swapping neighbours means the higher number arrives first. The reducer
    // records that as a gap and credits the arrival as a recovery -- it is a
    // loss that was repaired, not a duplicate, so the code is CF-01.
    const auto injected = inject(trace.value(), "fault reorder stream=1 at=140\n");
    REQUIRE_TRUE(injected);
    CHECK_EQ(count_quality(injected.value().result.events, Quality::reordered), 2u);
    CHECK(contains_code(injected.value().observed.codes, ContractId::sequence_gap));
}

TEST(scenario_delay_moves_the_event_and_exposes_a_gap) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);

    const auto injected = inject(trace.value(),
                                 "fault delay stream=1 at=160 by=2\n"
                                 "expect CF-01\n");
    REQUIRE_TRUE(injected);
    CHECK_EQ(injected.value().result.events.size(), trace.value().events.size());
    CHECK_EQ(count_quality(injected.value().result.events, Quality::reordered), 1u);
    CHECK(contains_code(injected.value().observed.codes, ContractId::sequence_gap));

    // Nothing was invented or lost: the multiset of identities is unchanged.
    std::vector<EventId> before;
    std::vector<EventId> after;
    for (const EventRecord& event : trace.value().events) before.push_back(event.id());
    for (const EventRecord& event : injected.value().result.events) after.push_back(event.id());
    std::sort(before.begin(), before.end());
    std::sort(after.begin(), after.end());
    CHECK(before == after);
}

TEST(scenario_clock_step_is_a_clock_regression) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);
    CHECK(!produces(trace.value().events, trace.value().clocks, ContractId::clock_regression));

    const auto injected = inject(trace.value(),
                                 "fault clock_step stream=1 at=180 ns=-5000000\n"
                                 "expect CF-08\n");
    REQUIRE_TRUE(injected);
    CHECK_EQ(injected.value().result.evidence[0].applied_ns, -5'000'000);
    CHECK(contains_code(injected.value().observed.codes, ContractId::clock_regression));
}

TEST(scenario_truncated_payload_is_undecodable) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);
    CHECK(!produces(trace.value().events, trace.value().clocks, ContractId::undecodable_payload));

    const auto injected = inject(trace.value(),
                                 "fault truncate_payload stream=1 at=200\n"
                                 "expect CF-09\n");
    REQUIRE_TRUE(injected);
    CHECK_EQ(count_quality(injected.value().result.events, Quality::truncated), 1u);
    CHECK(contains_code(injected.value().observed.codes, ContractId::undecodable_payload));
    CHECK(injected.value().observed.violations >= 1u);
}

// ---------------------------------------------------------------------------
// Reproducibility
// ---------------------------------------------------------------------------

TEST(scenario_random_choice_is_seeded_and_reproducible) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);

    const char* schedule =
        "seed 7\n"
        "fault drop at=random count=5\n";
    const auto first = inject(trace.value(), schedule);
    const auto second = inject(trace.value(), schedule);
    REQUIRE_TRUE(first);
    REQUIRE_TRUE(second);

    REQUIRE_EQ(first.value().result.evidence[0].events.size(),
               second.value().result.evidence[0].events.size());
    for (std::size_t i = 0; i < first.value().result.evidence[0].events.size(); ++i) {
        CHECK_EQ(first.value().result.evidence[0].events[i].position,
                 second.value().result.evidence[0].events[i].position);
    }
    REQUIRE_EQ(first.value().result.events.size(), second.value().result.events.size());
    for (std::size_t i = 0; i < first.value().result.events.size(); ++i) {
        CHECK_EQ(first.value().result.events[i].id(), second.value().result.events[i].id());
    }

    // A different seed must choose differently, or the seed is decoration.
    const auto other = inject(trace.value(),
                              "seed 8\n"
                              "fault drop at=random count=5\n");
    REQUIRE_TRUE(other);
    bool differs = false;
    for (std::size_t i = 0; i < first.value().result.evidence[0].events.size(); ++i) {
        if (first.value().result.evidence[0].events[i].position !=
            other.value().result.evidence[0].events[i].position) {
            differs = true;
        }
    }
    CHECK(differs);
}

TEST(scenario_faults_apply_in_file_order) {
    // The drop shifts the positions the duplicate sees; the evidence records the
    // post-drop positions, which is what the reference promises.
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);

    const auto injected = inject(trace.value(),
                                 "fault drop stream=1 at=100 count=2\n"
                                 "fault duplicate stream=1 at=100\n");
    REQUIRE_TRUE(injected);
    const FaultEvidence& drop = injected.value().result.evidence[0];
    const FaultEvidence& duplicate = injected.value().result.evidence[1];
    CHECK_EQ(drop.affected, 2u);
    CHECK_EQ(duplicate.affected, 1u);
    // The two removed records free their slots, so the event that followed them
    // now sits at the first dropped position, and its duplicate lands right
    // behind it. The recorded positions therefore differ by one -- evidence of
    // the schedule applying as a sequence, not against the original numbering.
    CHECK_EQ(duplicate.events[0].position, drop.events[0].position + 1);
    CHECK_EQ(injected.value().result.events.size(), trace.value().events.size() - 1);
}

TEST(scenario_position_past_the_end_touches_nothing) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);

    const auto injected = inject(trace.value(), "fault drop stream=1 at=1000000 count=4\n");
    REQUIRE_TRUE(injected);
    CHECK_EQ(injected.value().result.evidence[0].affected, 0u);
    CHECK_EQ(injected.value().result.events.size(), trace.value().events.size());
}

TEST(scenario_promote_puts_a_decision_before_its_inputs) {
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);

    // The first strategy decision sits behind the market data that preceded it.
    // Moving it to the front of the capture is the logging-clock failure that
    // produces a decision with no book state at all.
    std::size_t stream_index = 0;
    bool found = false;
    for (const EventRecord& event : trace.value().events) {
        if (event.stream() != 1) {
            if (event.header().schema == SchemaId::decision) {
                found = true;
                break;
            }
            ++stream_index;
        }
    }
    REQUIRE(found);

    const std::string schedule =
        "fault promote stream=2 at=" + std::to_string(stream_index) + " by=1000000\n";
    const auto injected = inject(trace.value(), schedule);
    REQUIRE_TRUE(injected);
    CHECK(injected.value().result.evidence[0].affected == 1u);
    CHECK(contains_code(injected.value().observed.codes, ContractId::decision_without_inputs));
}

// ---------------------------------------------------------------------------
// Expectations
// ---------------------------------------------------------------------------

TEST(scenario_expectations_name_what_was_missing_and_what_was_extra) {
    const std::vector<ContractId> expected{ContractId::sequence_gap,
                                           ContractId::clock_regression};
    const std::vector<ContractId> observed{ContractId::sequence_gap,
                                           ContractId::sequence_regression};
    std::vector<ContractId> missing;
    std::vector<ContractId> extra;
    const bool met = expectations_met(observed, expected, &missing, &extra);
    CHECK(!met);
    REQUIRE_EQ(missing.size(), 1u);
    CHECK(missing[0] == ContractId::clock_regression);
    REQUIRE_EQ(extra.size(), 1u);
    CHECK(extra[0] == ContractId::sequence_regression);

    std::vector<ContractId> none;
    CHECK(expectations_met(observed, observed, &none, &none));
    CHECK_EQ(none.size(), 0u);
}

// ---------------------------------------------------------------------------
// The damaged trace survives the ledger
// ---------------------------------------------------------------------------

TEST(scenario_damage_is_written_and_read_back_unchanged) {
    chronos_test::TempDir temp;
    const auto trace = generate_synthetic_trace(base_config());
    REQUIRE_TRUE(trace);

    const auto spec = parse_scenario(
        "name roundtrip\n"
        "fault drop stream=1 at=100 count=2\n"
        "fault duplicate stream=1 at=200\n"
        "fault truncate_payload stream=1 at=300\n");
    REQUIRE_TRUE(spec);
    const auto applied =
        apply_scenario(trace.value().events, spec.value(), trace.value().clocks);
    REQUIRE_TRUE(applied);

    const std::filesystem::path path = temp / "damaged.chronos";
    SegmentOptions options;
    options.label = "scenario:roundtrip";
    auto writer = SegmentWriter::create(path, trace.value().clocks, options);
    REQUIRE_TRUE(writer);
    for (const EventRecord& event : applied.value().events) {
        const auto appended = writer.value()->append(event.header(), event.payload());
        REQUIRE_TRUE(appended);
    }
    REQUIRE_EQ(writer.value()->finalize(), Status::ok);

    ClockDomainRegistry clocks;
    auto reader = SegmentReader::open(path, clocks);
    REQUIRE_TRUE(reader);
    std::vector<EventRecord> read_back;
    for (;;) {
        EventRecord record;
        const auto next = reader.value()->next(record);
        REQUIRE_TRUE(next);
        if (!next.value()) break;
        read_back.push_back(std::move(record));
    }
    REQUIRE_EQ(read_back.size(), applied.value().events.size());
    CHECK_EQ(count_quality(read_back, Quality::duplicated), 1u);
    CHECK_EQ(count_quality(read_back, Quality::truncated), 1u);
    CHECK_EQ(reader.value()->stats().events_read, applied.value().events.size());

    // And the damage still provokes the contracts after a round trip through
    // the file: the property is in the evidence, not in the process' memory.
    const Observations observed = observe(read_back, clocks);
    CHECK(contains_code(observed.codes, ContractId::sequence_gap));
    CHECK(contains_code(observed.codes, ContractId::sequence_regression));
    CHECK(contains_code(observed.codes, ContractId::undecodable_payload));
}
