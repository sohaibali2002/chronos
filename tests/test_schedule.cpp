// tests/test_schedule.cpp -- the incremental scheduler and the proof account.
//
// These tests pin the property the whole replay rests on: a delivery order is a
// linear extension of the proof graph, never a sort that happens to look right.
// The tie-break only ever chooses among events that are simultaneously legal,
// so changing the tie-break changes *which* legal order is produced -- it can
// never produce an illegal one.
//
// The second group of tests covers the account ReplayReport publishes: how many
// consecutive deliveries were joined by a proven edge, how many were assumed,
// and what a strict run does at the first assumed pair (it stops, indeterminate,
// before dispatching the event).

#include "harness.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "chronos/adapters/synthetic_feed.hpp"
#include "chronos/causal/dependencies.hpp"
#include "chronos/causal/schedule.hpp"
#include "chronos/event/event.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/time/clock.hpp"
#include "chronos/time/interval.hpp"

using namespace chronos;

namespace {

EventRecord record(EventId id, StreamId stream, std::uint64_t sequence, SchemaId schema,
                   std::vector<std::byte> payload, Nanoseconds at) {
    EventHeader header{};
    header.id = id;
    header.stream = stream;
    header.source_sequence = sequence;
    header.schema = schema;
    header.payload_size = static_cast<std::uint32_t>(payload.size());
    return EventRecord{header, TimeInterval::point(at), std::move(payload)};
}

EventRecord order_new(EventId id, StreamId stream, std::uint64_t sequence, OrderId order,
                      Nanoseconds at) {
    return record(id, stream, sequence, SchemaId::order_new,
                  encode(OrderNew{order, 1, Side::bid, 100, 10}), at);
}

EventRecord order_fill(EventId id, StreamId stream, std::uint64_t sequence, OrderId order,
                       Nanoseconds at) {
    return record(id, stream, sequence, SchemaId::order_fill,
                  encode(OrderFill{order, 10, 100}), at);
}

/// Minimal target: records what arrived, in order, and never fails.
struct RecordingTarget final : ReplayTarget {
    std::vector<EventId> seen;

    Status on_event(const EventView& view) override {
        seen.push_back(view.header->id);
        return Status::ok;
    }
};

}  // namespace

// A single stream with consecutive sequence numbers is the one shape where the
// evidence determines the order completely: every step has exactly one legal
// event, and every pair after the first is joined by a proven edge.
TEST(scheduler_on_a_chain_has_width_one_and_all_proofs) {
    std::vector<EventRecord> trace;
    trace.push_back(order_new(10, 1, 1, 1, 10));
    trace.push_back(order_new(11, 1, 2, 2, 20));
    trace.push_back(order_new(12, 1, 3, 3, 30));

    auto built = build_dependency_graph(trace);
    REQUIRE_TRUE(built);

    auto schedule = CausalSchedule::create(built.value().graph, CausalTieBreak::evidence);
    REQUIRE_TRUE(schedule);

    CausalSchedule& cursor = schedule.value();
    CHECK_EQ(cursor.width(), std::size_t{1});
    CHECK_EQ(cursor.take(), EventId{10});
    CHECK(!cursor.last_edge_proven());  // nothing preceded it
    CHECK_EQ(cursor.width(), std::size_t{1});
    CHECK_EQ(cursor.take(), EventId{11});
    CHECK(cursor.last_edge_proven());
    CHECK_EQ(cursor.take(), EventId{12});
    CHECK(cursor.last_edge_proven());
    CHECK(cursor.empty());
    CHECK_EQ(cursor.delivered(), std::uint64_t{3});
}

// Two streams, each numbered from 1, with no cross-stream evidence. Both first
// events are legal at the start: width 2, and either may be taken. Taking rank 1
// must give exactly the second element of ready(), which is what makes variants
// reproducible.
TEST(scheduler_exposes_the_ready_set_and_rank_order) {
    std::vector<EventRecord> trace;
    trace.push_back(order_new(10, 1, 1, 1, 10));
    trace.push_back(order_new(20, 2, 1, 2, 20));

    auto built = build_dependency_graph(trace);
    REQUIRE_TRUE(built);
    auto schedule = CausalSchedule::create(built.value().graph, CausalTieBreak::evidence);
    REQUIRE_TRUE(schedule);

    CausalSchedule& cursor = schedule.value();
    CHECK_EQ(cursor.width(), std::size_t{2});
    const std::vector<EventId> ready = cursor.ready();
    REQUIRE_EQ(ready.size(), std::size_t{2});

    // Rank 1 is the second ready event by the tie-break, whatever that is.
    CHECK_EQ(cursor.take(1), ready[1]);
    CHECK(!cursor.last_edge_proven());  // concurrent, not proven
    CHECK_EQ(cursor.width(), std::size_t{1});
    CHECK_EQ(cursor.take(), ready[0]);
}

// The property that separates a scheduler from a sort. The fill is stamped
// earlier than its submission (the clocks disagree), so an earliest-first sort
// would deliver it first. The edge forbids that, and the scheduler must refuse
// to release the fill until the submission is gone.
TEST(scheduler_never_violates_an_edge_for_the_sake_of_a_timestamp) {
    std::vector<EventRecord> trace;
    trace.push_back(order_fill(900, 2, 1, 7, 100));   // stamped first
    trace.push_back(order_new(901, 1, 1, 7, 200));    // stamped later

    auto built = build_dependency_graph(trace);
    REQUIRE_TRUE(built);
    auto schedule = CausalSchedule::create(built.value().graph, CausalTieBreak::earliest);
    REQUIRE_TRUE(schedule);

    CausalSchedule& cursor = schedule.value();
    // Only the submission is ready, despite holding the earlier timestamp.
    CHECK_EQ(cursor.width(), std::size_t{1});
    CHECK_EQ(cursor.take(), EventId{901});
    CHECK_EQ(cursor.take(), EventId{900});
    CHECK(cursor.last_edge_proven());
}

// A three-stream synthetic trace cannot be fully ordered by proof: the
// scheduler must jump between streams, and those jumps are choices. A strict
// replay therefore stops at the first of them, before dispatching it, and says
// which two events were both legal.
TEST(strict_replay_stops_at_the_first_assumed_pair) {
    SyntheticConfig config;
    config.events = 120;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    ReplaySession session(trace.value().events, trace.value().clocks);
    RecordingTarget target;
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::evidence_only;
    policy.require_proven_order = true;

    const ReplayReport report = session.run(target, policy);
    CHECK_EQ(report.outcome, Status::indeterminate);
    CHECK(report.reason.find("not proven") != std::string::npos);
    // At least the first event was delivered, and the run did not continue past
    // the ambiguity: the target saw strictly fewer events than the trace holds.
    CHECK(report.events_dispatched >= 1);
    CHECK(report.events_dispatched < trace.value().events.size());
    CHECK_EQ(target.seen.size(), static_cast<std::size_t>(report.events_dispatched));
}

// The same session, without the strict flag, completes and publishes the
// account: some pairs proven, some assumed, and at least one choice point with
// width two or more (the three streams cannot be ordered against each other).
TEST(non_strict_replay_reports_proven_and_assumed_pairs) {
    SyntheticConfig config;
    config.events = 120;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    ReplaySession session(trace.value().events, trace.value().clocks);
    RecordingTarget target;
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::evidence_only;

    const ReplayReport report = session.run(target, policy);
    CHECK_EQ(report.outcome, Status::ok);
    CHECK_EQ(report.events_dispatched, static_cast<std::uint64_t>(trace.value().events.size()));
    CHECK(report.proven_pairs > 0);
    CHECK(report.assumed_pairs > 0);
    CHECK(report.choice_points > 0);
    CHECK(report.max_choice_width >= 2);
    CHECK_EQ(report.proven_pairs + report.assumed_pairs + 1,
             report.events_dispatched);  // every pair but the first
}

// Two legal events with identical stamps: only their ids separate them, so the
// basis must say `lower_id` and the runner-up must be the event that lost.
TEST(tie_basis_names_the_field_that_decided) {
    std::vector<EventRecord> trace;
    trace.push_back(order_new(20, 2, 1, 2, 5));
    trace.push_back(order_new(10, 1, 1, 1, 5));

    auto built = build_dependency_graph(trace);
    REQUIRE_TRUE(built);
    auto schedule = CausalSchedule::create(built.value().graph, CausalTieBreak::evidence);
    REQUIRE_TRUE(schedule);

    CausalSchedule& cursor = schedule.value();
    CHECK_EQ(cursor.width(), std::size_t{2});
    CHECK_EQ(cursor.take(), EventId{10});
    CHECK(cursor.last_basis() == TieBasis::lower_id);
    CHECK_EQ(cursor.last_runner_up(), EventId{20});
}

// The commit-3 property at session level: under `conservative`, an event with a
// later stamp but a proven cause is delivered first. The fill is stamped 100 ns
// before its submission; a timestamp sort would invert them, a scheduler cannot.
TEST(conservative_cannot_deliver_a_fill_before_its_submission) {
    std::vector<EventRecord> trace;
    trace.push_back(order_fill(900, 2, 1, 7, 100));
    trace.push_back(order_new(901, 1, 1, 7, 200));
    ClockDomainRegistry clocks;

    ReplaySession session(trace, clocks);
    RecordingTarget target;
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::conservative;

    const ReplayReport report = session.run(target, policy);
    CHECK_EQ(report.outcome, Status::ok);

    REQUIRE_EQ(target.seen.size(), std::size_t{2});
    CHECK_EQ(target.seen[0], EventId{901});
    CHECK_EQ(target.seen[1], EventId{900});
    CHECK_EQ(report.assumed_pairs, std::uint64_t{0});
    CHECK_EQ(report.proven_pairs, std::uint64_t{1});
    // The fill was never legal until the submission was gone, so there was no
    // choice to resolve: both steps had exactly one ready event.
    CHECK_EQ(report.ties.only_choice, std::uint64_t{2});
    CHECK_EQ(report.ties.proven_edge, std::uint64_t{0});
}

// Determinism is not an accident of a stable sort: the scheduler's choices are
// fully determined by (graph, tie-break), so two independent cursors over the
// same graph must produce the same order and the same basis for every step.
TEST(conservative_is_deterministic_across_two_sessions) {
    SyntheticConfig config;
    config.events = 150;
    const auto trace = generate_synthetic_trace(config);
    REQUIRE_TRUE(trace);

    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::conservative;

    ReplaySession first(trace.value().events, trace.value().clocks);
    RecordingTarget first_target;
    const ReplayReport first_report = first.run(first_target, policy);

    ReplaySession second(trace.value().events, trace.value().clocks);
    RecordingTarget second_target;
    const ReplayReport second_report = second.run(second_target, policy);

    CHECK_EQ(first_report.outcome, second_report.outcome);
    CHECK_EQ(first_target.seen.size(), second_target.seen.size());
    CHECK(std::equal(first_target.seen.begin(), first_target.seen.end(),
                     second_target.seen.begin()));
    CHECK_EQ(first_report.ties.proven_edge, second_report.ties.proven_edge);
    CHECK_EQ(first_report.ties.lower_id, second_report.ties.lower_id);
    // Every delivery is counted under exactly one basis.
    const TieAccount& ties = first_report.ties;
    CHECK_EQ(ties.only_choice + ties.proven_edge + ties.primary_stamp + ties.secondary_stamp +
                 ties.lower_id,
             first_report.events_dispatched);
}

// A hand-built chain is fully proven, so the strict replay accepts it end to
// end. This is the positive case for require_proven_order: the flag refuses
// ambiguity, it does not refuse replay.
TEST(strict_replay_accepts_a_fully_proven_chain) {
    std::vector<EventRecord> trace;
    trace.push_back(order_new(10, 1, 1, 1, 10));
    trace.push_back(order_new(11, 1, 2, 2, 20));
    trace.push_back(order_new(12, 1, 3, 3, 30));
    ClockDomainRegistry clocks;

    ReplaySession session(trace, clocks);
    RecordingTarget target;
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::evidence_only;
    policy.require_proven_order = true;

    const ReplayReport report = session.run(target, policy);
    CHECK_EQ(report.outcome, Status::ok);
    CHECK_EQ(report.assumed_pairs, std::uint64_t{0});
    CHECK_EQ(report.proven_pairs, std::uint64_t{2});
    CHECK_EQ(report.choice_points, std::uint64_t{0});
    REQUIRE_EQ(target.seen.size(), std::size_t{3});
    CHECK_EQ(target.seen[0], EventId{10});
    CHECK_EQ(target.seen[1], EventId{11});
    CHECK_EQ(target.seen[2], EventId{12});
}
