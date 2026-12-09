// causal/dependencies.hpp
// =======================
//
// Two-pass construction of the happens-before graph from a captured trace.
//
// The problem this module exists to solve
// ---------------------------------------
// A trace arrives in *capture* order: the order in which bytes reached the
// recorder. That is not the order in which things happened, and it is not even
// guaranteed to put causes before effects. A venue can send an execution report
// that names an order whose submission the recorder only wrote down a moment
// later (because the two arrived on different sockets and were timestamped by
// different threads), and a strategy's cancel acknowledgement can land in the
// segment before the market data that surrounded it.
//
// A single forward pass over the trace therefore cannot see every provable
// dependency: when it meets an acknowledgement for order 7 and has not yet met
// the submission of order 7, it has nothing to bind the acknowledgement to.
// The edge is simply lost, the graph becomes weaker than the evidence, and the
// scheduler is then free to place the acknowledgement *before* the order it
// acknowledges -- a replay that state machines will reject and that quietly
// breaks the promise "no event is delivered before the event that caused it".
//
// The fix is a two-pass build:
//
//   pass 1  index the trace: event id -> position, (stream, sequence) ->
//           position, order id -> first submission;
//   pass 2  emit edges from those indexes, in both directions of capture order.
//
// Pass 1 is also where contradictions are noticed, because a contradiction is
// exactly a collision in one of those indexes: two events with the same id, two
// events in one stream claiming the same sequence number, two submissions for
// the same order id. Discovering them during indexing means the report can say
// *which* index collision was found rather than "the graph looks odd".
//
// What counts as proof
// --------------------
// Only two relations are ever emitted, and both are asserted by the evidence
// itself rather than by CHRONOS:
//
//   * sequence   -- within one producer stream, sequence n provably precedes
//                   sequence n+1. A gap breaks the chain: CHRONOS does not
//                   link n to n+2, because the missing message could have
//                   carried anything, including a cause of its own;
//   * semantic   -- an ack, fill, cancel or cancel-ack refers to an order id;
//                   the first submission of that id provably precedes the
//                   reference. "First" matters: a reused order id is flagged
//                   rather than silently re-pointed at the later submission.
//
// Nothing is inferred from timestamps here. Time is a *preference* (see the
// ordering policies in replay/session.hpp), never a proof: two clocks with
// overlapping intervals cannot establish which event came first, and pretending
// otherwise is the bug this project is built to catch.
//
// Defects versus errors
// ---------------------
// A *defect* is a trace property the analyst must know about but that does not
// make the graph unsound: a reference to an order that was never captured, a
// sequence gap, a reused order id. The graph is built, the affected edges are
// simply absent, and every defect is counted and (up to a bound) described.
//
// An *error* is evidence that is self-contradictory: two events with the same
// identity, or semantic edges that close a cycle. No graph built from that can
// be trusted, so construction fails with a status the CLI turns into exit code
// 1. Weakening that failure to a warning would be the classic "we logged it and
// carried on" failure mode this project exists to avoid.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "chronos/causal/graph.hpp"
#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/event.hpp"

namespace chronos {

/// A trace property that weakens the graph without making it unsound.
enum class DependencyDefectKind : std::uint8_t {
    /// An ack/fill/cancel/cancel-ack names an order that was never submitted in
    /// this trace. Common and legitimate (the trace starts mid-session), so it
    /// is a defect rather than an error -- but it does mean the reference has
    /// no proven cause.
    missing_origin = 0,

    /// A second `order_new` for an order id that was already submitted. Either
    /// the strategy reused an id (a bug in the strategy) or the capture
    /// duplicated the message. Edges keep pointing at the *first* submission;
    /// re-pointing them at the second would reorder history.
    duplicate_submission = 1,

    /// Two events in one stream claim the same producer sequence number. The
    /// sequence index keeps the first in capture order; the sequence edge
    /// therefore follows the first, and the second is not linked at all.
    duplicate_sequence = 2,

    /// A gap in a stream's numbering. No edge is emitted across the gap: the
    /// missing messages may have carried causes, so linking n to n+2 would
    /// assert an ordering the trace does not support.
    sequence_hole = 3,
};

[[nodiscard]] std::string_view to_string(DependencyDefectKind kind) noexcept;

/// One defect, with enough context to find it in the trace.
struct DependencyDefect {
    DependencyDefectKind kind{DependencyDefectKind::missing_origin};
    EventId event{0};          ///< The event where the defect was observed.
    EventId related{0};        ///< The other event involved, or 0 when none.
    StreamId stream{0};
    OrderId order{0};
    std::uint64_t sequence{0};
};

/// Counts and examples from a dependency build.
///
/// The counters are exact for the whole trace; `defects` is bounded to keep a
/// pathological trace (one hole per event) from turning into an unbounded
/// report. When `defects_truncated` is true the counters are still complete --
/// they are incremented before the bound is applied.
struct DependencyReport {
    std::uint64_t nodes{0};
    std::uint64_t edges{0};

    /// Edges justified by producer sequence numbers, and by semantic
    /// references to an order. Both are subsets of `edges`.
    std::uint64_t sequence_edges{0};
    std::uint64_t semantic_edges{0};

    std::uint64_t missing_origins{0};
    std::uint64_t duplicate_submissions{0};
    std::uint64_t duplicate_sequences{0};
    std::uint64_t sequence_holes{0};

    /// Examples retained for the report. Ordering is by discovery (capture
    /// order for pass-1 defects, then reference order for pass-2 defects), so
    /// two runs over the same trace list the same examples.
    std::vector<DependencyDefect> defects{};
    bool defects_truncated{false};

    /// Bound on retained defects. 256 is enough to show a pattern and small
    /// enough to print after a short trace; counts remain exact beyond it.
    static constexpr std::size_t kMaxRetainedDefects = 256;
};

/// A graph and the account of how it was built.
struct DependencyGraph {
    CausalGraph graph{};
    DependencyReport report{};
};

/// Build the proven happens-before graph in two passes.
///
/// Returns `Status::duplicate` when two records share an id (the graph cannot
/// represent both, and merging them would fabricate history) and
/// `Status::cycle_detected` when semantic evidence closes a cycle.
///
/// Cost: O(V + R) expected, where R is the number of order references, plus one
/// O(V + E) cycle check. The only per-trace allocation that scales with the
/// trace is the id index, which is unavoidable for a two-pass build.
[[nodiscard]] Result<DependencyGraph> build_dependency_graph(
    std::span<const EventRecord> trace);

}  // namespace chronos
