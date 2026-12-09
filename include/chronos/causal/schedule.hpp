// causal/schedule.hpp
// ===================
//
// The scheduler: turn a proof graph into a delivery order, one choice at a time.
//
// Why not just call topological_order()
// ------------------------------------
// A batch topological sort answers "give me one order". Replay needs three more
// things that only an *incremental* scheduler can report:
//
//   * the ready set at every step -- the events that could legally be delivered
//     next. Its size is the width of the ambiguity: with one element there was
//     nothing to choose, with five the order was a decision;
//   * the rank of the element that was actually taken, so a caller can take a
//     different one deliberately. That is what makes counterfactual replays
//     (replay/lab) and the invariance report (replay/invariance) possible
//     without inventing an order: every variant is a legal linear extension;
//   * whether the chosen event was joined to the previously delivered one by a
//     proven edge, which is the difference between "the trace says this came
//     next" and "we picked this because it sorted first".
//
// Why the choice of tie-break is a parameter
// ------------------------------------------
// Edges constrain the order; they rarely determine it. When the ready set has
// more than one element, some preference decides, and the preference is a
// modelling decision the analyst should be able to state and the report should
// be able to name:
//
//   evidence   latest-known-time first -- reproduces CausalGraph::topological_order
//              exactly, so switching to this scheduler cannot silently change
//              the order older replays produced;
//   earliest   earliest-known-time first -- the "conservative" preference. A
//              message published in a 300 ns calibration window is delivered
//              before one published in a window starting later, so a strategy
//              never sees an event stamped later than one it has already seen;
//   capture    arrival order -- reproduces what the recorder actually wrote,
//              which is what an analyst wants when comparing against a log.
//
// All three are *preferences among equally legal choices*. None of them can
// violate an edge: an event is only ever ready when every parent has been
// delivered. That invariant is the whole point of the class, and it is what the
// previous `conservative` policy lacked: it sorted by timestamp alone and could
// deliver a fill before its submission, because sorting is not scheduling.
//
// Cost: O((V + E) log V) per full drain -- one set insertion per event and one
// removal per event, each O(log V). The ready set holds at most the number of
// events with no undelivered parent, which on a sequential trace is a handful.

#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <string_view>
#include <vector>

#include "chronos/causal/graph.hpp"
#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"

namespace chronos {

/// Why the scheduler chose one legal event over another.
///
/// Every delivery has a reason, and the reason is the difference between a
/// report that says "we assumed an order" and one that says "we assumed it
/// because the earliest stamp was smaller". The enum is ordered from strongest
/// to weakest justification:
///
///   only_choice    there was nothing to choose (one event was ready);
///   proven_edge    the chosen event was joined to the previous one by an edge,
///                  so the order was proved even though others were legal;
///   primary_stamp  the tie-break's first field decided (latest under
///                  `evidence`, earliest under `earliest`, capture index under
///                  `capture`);
///   secondary_stamp the second field decided (the other timestamp);
///   lower_id       the ids decided -- the weakest reason, meaningful only
///                  because it is stable.
enum class TieBasis : std::uint8_t {
    only_choice = 0,
    proven_edge = 1,
    primary_stamp = 2,
    secondary_stamp = 3,
    lower_id = 4,
};

[[nodiscard]] std::string_view to_string(TieBasis basis) noexcept;

/// How to pick among events the evidence leaves unordered.
enum class CausalTieBreak : std::uint8_t {
    /// (latest, earliest, id). Identical to CausalGraph::topological_order.
    evidence = 0,
    /// (earliest, latest, id). Earliest-known-time first.
    earliest = 1,
    /// Insertion order into the graph, which is capture order for a trace.
    capture = 2,
};

[[nodiscard]] std::string_view to_string(CausalTieBreak tie) noexcept;

/// One incremental topological scheduler over a built graph.
///
/// Copying is disabled: an instance is a cursor with an invariant (indegree
/// bookkeeping matches the events removed), and two cursors over the same data
/// are better expressed as two create() calls.
class CausalSchedule {
public:
    /// Build the initial ready set.
    ///
    /// Returns `Status::cycle_detected` only if the graph itself is cyclic
    /// (build_dependency_graph already refuses those, so a caller meeting it
    /// here has built the graph by hand).
    [[nodiscard]] static Result<CausalSchedule> create(const CausalGraph& graph,
                                                       CausalTieBreak tie);

    /// Default-constructible so that `Result<CausalSchedule>` can hold its
    /// value inline. A default instance is an empty schedule: it holds no graph
    /// and delivers nothing. Never use one as a scheduler; create() is the only
    /// way to get a usable cursor.
    CausalSchedule() = default;

    CausalSchedule(const CausalSchedule&) = delete;
    CausalSchedule& operator=(const CausalSchedule&) = delete;
    CausalSchedule(CausalSchedule&&) = default;
    CausalSchedule& operator=(CausalSchedule&&) = default;

    /// True when every node has been delivered.
    [[nodiscard]] bool empty() const noexcept {
        return graph_ == nullptr || delivered_ == graph_->node_count();
    }

    /// True when the cursor cannot advance although nodes remain: only possible
    /// on a cyclic graph, which create() already refuses. Callers that build a
    /// graph by hand should check this rather than loop forever.
    [[nodiscard]] bool stuck() const noexcept {
        return ready_.empty() && delivered_ != graph_->node_count();
    }

    /// Number of events that could legally be delivered next. 0 at the start of
    /// a cyclic graph; 1 when the evidence determines exactly one successor.
    [[nodiscard]] std::size_t width() const noexcept { return ready_.size(); }

    /// The ready set, in tie-break order (the order take(rank) indexes into).
    [[nodiscard]] std::vector<EventId> ready() const;

    /// Remove and return the `rank`-th ready event (0 = the tie-break's first
    /// choice). The default rank is what an honest replay takes; a non-zero
    /// rank is how a counterfactual takes a different legal choice.
    ///
    /// Precondition: `rank < width()`. The caller is expected to check; taking
    /// from an empty set returns 0, which no real event can have, rather than
    /// throwing -- this library does not use exceptions.
    EventId take(std::size_t rank = 0);

    /// True when the event returned by the last take() had a *direct* proven
    /// edge from the event returned by the take before it.
    ///
    /// Directness is deliberate: a longer path can also prove order, but
    /// checking for one costs a reachability query per step, and a false
    /// "assumed" is the safe direction -- it makes the replay claim less, never
    /// more. Reports using this flag say "proven edge", not "proven order".
    [[nodiscard]] bool last_edge_proven() const noexcept { return last_edge_proven_; }

    /// Why the last take() picked what it did. See TieBasis.
    [[nodiscard]] TieBasis last_basis() const noexcept { return last_basis_; }

    /// The event that lost the last choice, or 0 when there was nothing to
    /// choose. Recorded so a report can name the alternative rather than
    /// claiming "some other event" -- an analyst needs the id.
    [[nodiscard]] EventId last_runner_up() const noexcept { return last_runner_up_; }

    /// True once take() has returned at least one event. Needed because event
    /// id 0 is a legal id (synthetic traces are zero-based), so zero cannot be
    /// used as the "nothing delivered yet" sentinel.
    [[nodiscard]] bool has_last() const noexcept { return have_last_; }

    /// The last event delivered, or 0 before the first take().
    [[nodiscard]] EventId last() const noexcept { return last_; }

    /// How many events have been delivered so far (equals the position of the
    /// cursor in the produced order).
    [[nodiscard]] std::uint64_t delivered() const noexcept { return delivered_; }

private:
    CausalSchedule(const CausalGraph& graph, CausalTieBreak tie) noexcept;

    struct Key {
        std::int64_t earlier{0};   ///< first sort field (see key_of)
        std::int64_t later{0};     ///< second sort field
        std::uint64_t id{0};
        std::uint32_t index{0};

        /// Ordering is (earlier, later, id). Chosen so that a set's begin() is
        /// the tie-break's first choice for every policy: the policy decides
        /// which timestamp goes into `earlier`.
        [[nodiscard]] bool operator<(const Key& other) const noexcept {
            if (earlier != other.earlier) return earlier < other.earlier;
            if (later != other.later) return later < other.later;
            return id < other.id;
        }
    };

    /// Key for a node under the instance's tie-break. Declared here so the
    /// mapping from "policy" to "sort fields" is visible in one place.
    [[nodiscard]] Key key_of(std::uint32_t index) const noexcept;

    const CausalGraph* graph_{nullptr};
    CausalTieBreak tie_{CausalTieBreak::evidence};
    std::vector<std::uint32_t> indegree_{};
    std::set<Key> ready_{};
    std::uint64_t delivered_{0};
    EventId last_{0};
    bool have_last_{false};
    bool last_edge_proven_{false};
    TieBasis last_basis_{TieBasis::only_choice};
    EventId last_runner_up_{0};
};

}  // namespace chronos
