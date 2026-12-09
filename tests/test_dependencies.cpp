// tests/test_dependencies.cpp -- two-pass dependency construction.
//
// These tests pin the properties the replay scheduler relies on:
//
//   * a reference that appears *before* its order submission in capture order
//     still gets its edge (the forward-reference case a single pass loses);
//   * a reference to an order the trace never contained is reported, not
//     silently dropped and not turned into an invented edge;
//   * sequence numbering links consecutive messages only, and a duplicate or a
//     hole weakens the chain in exactly the way the report claims;
//   * a repeated event id is refused outright, because merging two events would
//     fabricate a history that never existed.

#include "harness.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

#include "chronos/causal/dependencies.hpp"
#include "chronos/event/event.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/time/interval.hpp"

using namespace chronos;

namespace {

/// One record with a caller-chosen identity and payload.
///
/// The interval is a point: these tests are about *proof* (sequence numbers and
/// order references), and giving every event a distinct point timestamp keeps
/// any accidental reliance on time ordering visible.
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

std::size_t count_defects(const DependencyReport& report, DependencyDefectKind kind) {
    std::size_t count = 0;
    for (const DependencyDefect& defect : report.defects) {
        if (defect.kind == kind) ++count;
    }
    return count;
}

}  // namespace

// The bug a single pass cannot avoid: the fill is written down first (it came
// in on the venue socket) and the submission second (the strategy socket was
// flushed late). The edge must still exist, and it must point submission ->
// The bug a single pass cannot avoid: the fill is written down first (it came
// in on the venue socket) and the submission second (the strategy socket was
// flushed late). The edge must still exist, and it must point submission ->
// fill regardless of capture order. The two events are on different streams,
// which is exactly why nothing else orders them.
TEST(forward_reference_is_linked_by_the_second_pass) {
    std::vector<EventRecord> trace;
    trace.push_back(order_fill(900, 2, 1, 7, 100));
    trace.push_back(order_new(901, 1, 1, 7, 200));

    auto built = build_dependency_graph(trace);
    CHECK(built.has_value());

    const CausalGraph& graph = built.value().graph;
    CHECK(graph.relation(901, 900) == CausalRelation::before);
    CHECK(graph.relation(900, 901) == CausalRelation::after);
    CHECK_EQ(built.value().report.semantic_edges, std::uint64_t{1});
    CHECK_EQ(built.value().report.missing_origins, std::uint64_t{0});
}

// The same two events, but in one stream with sequence saying fill first and
// semantics saying submission first. The evidence contradicts itself, and the
// only sound answer is to refuse the trace: a graph containing both edges would
// admit no replay at all, and silently dropping one would pick a history on the
// user's behalf.
TEST(sequence_and_semantics_that_disagree_are_refused) {
    std::vector<EventRecord> trace;
    trace.push_back(order_fill(900, 1, 1, 7, 100));
    trace.push_back(order_new(901, 1, 2, 7, 200));

    auto built = build_dependency_graph(trace);
    CHECK(!built.has_value());
    CHECK(built.error().code == Status::cycle_detected);
}

// A trace that starts mid-session: the fill names an order that was submitted
// before the capture window. No edge can be proven, and the report must say so
// with the event and the order id, because that is what tells an analyst to
// widen the window rather than to doubt the replay.
TEST(missing_origin_is_reported_and_not_invented) {
    std::vector<EventRecord> trace;
    trace.push_back(order_fill(900, 1, 1, 42, 100));

    auto built = build_dependency_graph(trace);
    CHECK(built.has_value());

    const DependencyGraph& result = built.value();
    CHECK_EQ(result.report.missing_origins, std::uint64_t{1});
    CHECK_EQ(result.report.semantic_edges, std::uint64_t{0});
    CHECK_EQ(result.report.edges, std::uint64_t{0});
    CHECK_EQ(count_defects(result.report, DependencyDefectKind::missing_origin), std::size_t{1});

    const DependencyDefect& defect = result.report.defects.front();
    CHECK_EQ(defect.event, EventId{900});
    CHECK_EQ(defect.order, OrderId{42});
}

// Two events claim sequence 1 in the same stream. The first in capture order is
// the producer's numbering; the second is reported and not linked at all. The
// edge from sequence 1 to sequence 2 therefore leaves from the first carrier.
TEST(duplicate_sequence_keeps_the_first_carrier) {
    std::vector<EventRecord> trace;
    trace.push_back(order_new(10, 5, 1, 1, 10));
    trace.push_back(order_new(11, 5, 1, 2, 11));
    trace.push_back(order_new(12, 5, 2, 3, 12));

    auto built = build_dependency_graph(trace);
    CHECK(built.has_value());

    const CausalGraph& graph = built.value().graph;
    CHECK(graph.relation(10, 12) == CausalRelation::before);
    // The duplicate must not also be linked to 12: it has no proven position.
    CHECK(graph.relation(11, 12) == CausalRelation::concurrent);
    CHECK_EQ(built.value().report.duplicate_sequences, std::uint64_t{1});
    CHECK_EQ(built.value().report.sequence_edges, std::uint64_t{1});
    CHECK_EQ(count_defects(built.value().report, DependencyDefectKind::duplicate_sequence),
             std::size_t{1});
}

// A gap in the numbering. Sequence 1 -> 2 is proven; nothing may be claimed
// across the missing 3, because the lost message could have caused sequence 4.
// This is the difference between "we lost data" and "we know the order anyway",
// and the builder must never convert the first into the second.
TEST(sequence_hole_breaks_the_chain) {
    std::vector<EventRecord> trace;
    trace.push_back(order_new(10, 5, 1, 1, 10));
    trace.push_back(order_new(11, 5, 2, 2, 11));
    trace.push_back(order_new(12, 5, 4, 3, 12));

    auto built = build_dependency_graph(trace);
    CHECK(built.has_value());

    const CausalGraph& graph = built.value().graph;
    CHECK(graph.relation(10, 11) == CausalRelation::before);
    CHECK(graph.relation(11, 12) == CausalRelation::concurrent);
    CHECK(graph.relation(10, 12) == CausalRelation::concurrent);
    CHECK_EQ(built.value().report.sequence_holes, std::uint64_t{1});
    CHECK_EQ(built.value().report.sequence_edges, std::uint64_t{1});
}

// An order id submitted twice -- a strategy bug or a duplicated message. All
// references bind to the *first* submission, so history is not rewritten by the
// arrival of a second one; the collision is reported.
//
// The stream numbering is switched off here (kNoSequence) so that the only
// edges in play are the semantic ones this test is about; otherwise the
// consecutive sequence numbers would order the three events by themselves and
// hide which relation the assertion is checking.
TEST(duplicate_submission_keeps_the_first_origin) {
    std::vector<EventRecord> trace;
    trace.push_back(order_new(10, 5, kNoSequence, 7, 10));
    trace.push_back(order_new(11, 5, kNoSequence, 7, 11));
    trace.push_back(order_fill(12, 5, kNoSequence, 7, 12));

    auto built = build_dependency_graph(trace);
    CHECK(built.has_value());

    const CausalGraph& graph = built.value().graph;
    CHECK(graph.relation(10, 12) == CausalRelation::before);
    CHECK(graph.relation(11, 12) == CausalRelation::concurrent);
    CHECK_EQ(built.value().report.duplicate_submissions, std::uint64_t{1});
    CHECK_EQ(built.value().report.semantic_edges, std::uint64_t{1});
}

// Two records with one id. The graph keys nodes by id, so accepting both would
// merge two events into one and let it inherit the other's edges. That is a
// hard error, not a defect: no sound graph exists for this trace.
TEST(duplicate_event_id_is_an_error) {
    std::vector<EventRecord> trace;
    trace.push_back(order_new(10, 5, 1, 1, 10));
    trace.push_back(order_new(10, 5, 2, 2, 11));

    auto built = build_dependency_graph(trace);
    CHECK(!built.has_value());
    CHECK(built.error().code == Status::duplicate);
}

// The retained defect list is bounded so that a badly damaged trace cannot
// produce an unbounded report, while the counters stay exact. 400 dangling
// references must yield 400 counted and 256 retained.
TEST(defect_report_is_bounded_but_counters_exact) {
    std::vector<EventRecord> trace;
    for (std::uint64_t i = 0; i < 400; ++i) {
        trace.push_back(order_fill(1000 + i, 1, i + 1, 9000 + i, static_cast<Nanoseconds>(i)));
    }

    auto built = build_dependency_graph(trace);
    CHECK(built.has_value());

    const DependencyReport& report = built.value().report;
    CHECK_EQ(report.missing_origins, std::uint64_t{400});
    CHECK_EQ(report.defects.size(), DependencyReport::kMaxRetainedDefects);
    CHECK(report.defects_truncated);
}
