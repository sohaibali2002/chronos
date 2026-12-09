// causal/graph.hpp
// =================
//
// The happens-before graph.
//
// Where edges come from
// ---------------------
// CHRONOS only adds an edge A -> B when the trace *proves* A happened before B:
//
//   1. Interval evidence: A.interval.latest < B.interval.earliest, on a shared
//      reference timescale. (Weakest, and the one most systems mistake for gospel.)
//   2. Producer sequence: same stream, sequence n then n+1. A gap breaks the
//      chain; it is recorded as a hole, not silently bridged.
//   3. Explicit message causality: a fill references the order that created it;
//      an ack references the order id. These are semantic edges and are the only
//      ones that survive coarse clocks.
//
// Where edges must not come from
// ------------------------------
// Arrival order at a capture point. Two sockets read by one epoll loop produce
// an order that belongs to the reader, not to the market. This is the single
// most valuable fact CHRONOS encodes.
//
// What the graph is used for
// --------------------------
// * `relation(a, b)` answers before/after/concurrent/unknown from reachability,
//   which is exact: a path is proof, its absence is not.
// * `topological_order()` gives a replay order respecting every proven edge --
//   the only deterministic order that does not fabricate causality.
// * Cycles are a first-class error (`Status::cycle_detected`): they mean the
//   evidence is self-contradictory (bad calibration, a parser bug, or a genuine
//   multi-clock anomaly) and replay must refuse rather than pick a winner.
//
// Complexity
// ----------
// Nodes are dense indices; edges are CSR-style adjacency. `relation` is a DFS,
// O(V+E) worst case, which is fine for the per-decision queries contracts make
// and is why no transitivity closure is materialised for large traces
// (V^2 memory would be the alternative).

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/time/interval.hpp"

namespace chronos {

/// Proven relation between two events.
enum class CausalRelation : std::uint8_t {
    same,       ///< Identical node.
    before,     ///< There is a path a -> b.
    after,      ///< There is a path b -> a.
    concurrent, ///< No path either way; both writable.
    unknown,    ///< One or both nodes absent from the graph.
};

[[nodiscard]] std::string_view to_string(CausalRelation relation) noexcept;

/// Directed acyclic graph over event ids with interval annotations.
///
/// Not thread-safe; a trace is owned by one analysis thread. The writer side is
/// expected to be used single-threaded during ingest.
class CausalGraph {
public:
    CausalGraph() = default;

    /// Register a node with its interval. Re-registering an existing id updates
    /// the interval and keeps edges, which is how a reader fills a graph in
    /// arrival order and annotates it later.
    void add_node(EventId id, TimeInterval interval);

    /// Add a proven edge. An edge whose endpoints are unknown is an error,
    /// because silently dropping it would weaken a proof.
    Status add_edge(EventId parent, EventId child);

    /// Add an edge and simultaneously check for a cycle (the writer rejects the
    /// edge if it closes one). Used by ingest, which must not build a graph it
    /// cannot replay.
    Status add_edge_checked(EventId parent, EventId child);

    /// True when `id` is in the graph.
    [[nodiscard]] bool contains(EventId id) const noexcept;

    [[nodiscard]] std::size_t node_count() const noexcept { return id_to_index_.size(); }
    [[nodiscard]] std::size_t edge_count() const noexcept { return edge_count_; }

    /// Proven relation between two events (DFS reachability).
    [[nodiscard]] CausalRelation relation(EventId a, EventId b) const;

    /// Detect a cycle. Returns the participating ids in `cycle` when found.
    [[nodiscard]] Status find_cycle(std::vector<EventId>& cycle) const;

    /// Topological order, tie-broken deterministically by
    /// (interval.latest, interval.earliest, event id) so that two runs agree.
    ///
    /// Returns `Status::cycle_detected` when no such order exists.
    [[nodiscard]] Result<std::vector<EventId>> topological_order() const;

    /// Interval attached to a node, or a point at zero if absent.
    [[nodiscard]] TimeInterval interval_of(EventId id) const noexcept;

    /// Every node id, in insertion order (used by tests and reports).
    [[nodiscard]] std::vector<EventId> nodes() const;

    /// Terminal nodes (no outgoing proven edge) -- events the strategy may have
    /// been able to see at the end of the trace.
    [[nodiscard]] std::vector<EventId> sinks() const;

private:
    friend class CausalSchedule;

    struct Node {
        EventId id{0};
        TimeInterval interval{};
        std::vector<std::uint32_t> children{};
        std::vector<std::uint32_t> parents{};
    };

    [[nodiscard]] std::uint32_t index_of(EventId id) const noexcept;
    [[nodiscard]] bool reachable(std::uint32_t from, std::uint32_t to) const;

    std::vector<Node> nodes_{};
    std::unordered_map<EventId, std::uint32_t> id_to_index_{};
    std::size_t edge_count_{0};
};

}  // namespace chronos
