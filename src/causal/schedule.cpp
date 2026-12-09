// causal/schedule.cpp -- the incremental scheduler.
//
// The header states why this exists and what the tie-breaks mean. This file is
// the bookkeeping: initial indegrees, a sorted ready set, and the relaxation
// that admits a node the moment its last parent is delivered.
//
// The scheduler is deliberately *not* built on topological_order(). That
// function is a batch Kahn drain with the tie-break compiled in; here the
// tie-break is a parameter, the ready set is observable, and any element of it
// can be taken -- three things replay needs and a batch sort cannot offer.

#include "chronos/causal/schedule.hpp"

#include <algorithm>
#include <string_view>
#include <utility>

namespace chronos {

std::string_view to_string(CausalTieBreak tie) noexcept {
    switch (tie) {
        case CausalTieBreak::evidence:
            return "evidence";
        case CausalTieBreak::earliest:
            return "earliest";
        case CausalTieBreak::capture:
            return "capture";
    }
    return "unknown";
}

std::string_view to_string(TieBasis basis) noexcept {
    switch (basis) {
        case TieBasis::only_choice:
            return "only_choice";
        case TieBasis::proven_edge:
            return "proven_edge";
        case TieBasis::primary_stamp:
            return "primary_stamp";
        case TieBasis::secondary_stamp:
            return "secondary_stamp";
        case TieBasis::lower_id:
            return "lower_id";
    }
    return "unknown";
}

CausalSchedule::CausalSchedule(const CausalGraph& graph, CausalTieBreak tie) noexcept
    : graph_(&graph), tie_(tie) {
    // indegree_ is indexed by the graph's internal node index. Using the dense
    // index rather than the id keeps the two hot loops (relax, take) to plain
    // array access; ids are only ever produced for the caller.
    indegree_.assign(graph.nodes_.size(), 0);
    for (const CausalGraph::Node& node : graph.nodes_) {
        for (const std::uint32_t child : node.children) {
            ++indegree_[child];
        }
    }

    // Seed the ready set. Insertion into a set is O(log V) each, so this is
    // O(V log V) once; relaxing later is the same cost but only for nodes that
    // actually become ready.
    for (std::uint32_t i = 0; i < graph.nodes_.size(); ++i) {
        if (indegree_[i] == 0) ready_.insert(key_of(i));
    }
}

Result<CausalSchedule> CausalSchedule::create(const CausalGraph& graph, CausalTieBreak tie) {
    // A cyclic graph has no schedule. Detecting it here means take() never has
    // to decide what "stuck" means: the caller either has a schedulable graph
    // or an error naming the cycle.
    std::vector<EventId> cycle;
    if (graph.find_cycle(cycle) == Status::cycle_detected) {
        return Error{Status::cycle_detected, "cannot schedule a cyclic causal graph"};
    }
    return CausalSchedule(graph, tie);
}

CausalSchedule::Key CausalSchedule::key_of(std::uint32_t index) const noexcept {
    const CausalGraph::Node& node = graph_->nodes_[index];
    switch (tie_) {
        case CausalTieBreak::evidence:
            // (latest, earliest, id): the same key topological_order() uses, so
            // an "evidence" replay is byte-for-byte the order older builds
            // produced. Reproducibility of past replays matters more than
            // elegance here.
            return Key{node.interval.latest_ns, node.interval.earliest_ns, node.id, index};
        case CausalTieBreak::earliest:
            // (earliest, latest, id): prefer the event whose earliest possible
            // time is smallest. This is the conservative direction -- if the
            // clocks cannot order two events, deliver the one that might have
            // happened first, never one stamped strictly later.
            return Key{node.interval.earliest_ns, node.interval.latest_ns, node.id, index};
        case CausalTieBreak::capture:
            // Insertion order into the graph. A trace is added in capture order,
            // so this reproduces the recorder's file. `later` and `id` are then
            // unused for ordering; setting them keeps the comparison total in
            // the presence of duplicate indices (which cannot occur).
            return Key{static_cast<std::int64_t>(index), 0, node.id, index};
    }
    return Key{};
}

std::vector<EventId> CausalSchedule::ready() const {
    std::vector<EventId> ids;
    ids.reserve(ready_.size());
    // std::set iteration is in key order, which is exactly the order take(rank)
    // indexes into. Keeping the two consistent is what makes `ready()` useful
    // for reporting as well as for variants.
    for (const Key& key : ready_) ids.push_back(key.id);
    return ids;
}

EventId CausalSchedule::take(std::size_t rank) {
    if (ready_.empty()) return 0;

    auto chosen = ready_.begin();
    // Linear advance over the ready set: width is small on real traces (one
    // event per stream between sequence numbers), and a rank-addressable
    // structure would cost more memory than the walk ever saves.
    std::advance(chosen, static_cast<std::ptrdiff_t>(std::min(rank, ready_.size() - 1)));

    const Key key = *chosen;

    // Record why this was a choice before erasing the evidence for it. The
    // runner-up is the first element that is not the chosen one, i.e. the next
    // best under the same tie-break -- the event that would have been delivered
    // had policy differed by one rank.
    last_runner_up_ = 0;
    Key runner_key{};
    bool has_runner = false;
    if (ready_.size() > 1) {
        auto runner = ready_.begin();
        if (runner == chosen) ++runner;
        last_runner_up_ = runner->id;
        runner_key = *runner;
        has_runner = true;
    }

    ready_.erase(chosen);

    // Proven-edge bookkeeping. "Direct" is the honest claim: a path longer than
    // one edge can also prove order, but finding it costs a reachability query
    // per delivery, and claiming less than we proved is the safe error.
    last_edge_proven_ = false;
    if (have_last_) {
        const std::uint32_t last_index = graph_->index_of(last_);
        const std::vector<std::uint32_t>& parents = graph_->nodes_[key.index].parents;
        last_edge_proven_ =
            std::find(parents.begin(), parents.end(), last_index) != parents.end();
    }

    // Relax children. A child becomes ready exactly when its last parent is
    // delivered; every earlier relaxation left its indegree above zero, which is
    // why the order can never violate an edge.
    for (const std::uint32_t child : graph_->nodes_[key.index].children) {
        if (--indegree_[child] == 0) ready_.insert(key_of(child));
    }

    last_ = key.id;
    have_last_ = true;
    ++delivered_;

    // Classification, strongest justification first. A proven edge outranks a
    // timestamp comparison: it means the order was not a choice at all for this
    // pair, whatever the clocks said. The stamp fields are compared in key
    // order, so "primary" means whatever the instance's tie-break sorts on
    // first -- latest under `evidence`, earliest under `earliest`.
    last_basis_ = TieBasis::only_choice;
    if (has_runner) {
        if (last_edge_proven_) {
            last_basis_ = TieBasis::proven_edge;
        } else if (runner_key.earlier != key.earlier) {
            last_basis_ = TieBasis::primary_stamp;
        } else if (runner_key.later != key.later) {
            last_basis_ = TieBasis::secondary_stamp;
        } else {
            last_basis_ = TieBasis::lower_id;
        }
    }
    return key.id;
}

}  // namespace chronos
