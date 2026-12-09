// causal/dependencies.cpp -- the two-pass dependency builder.
//
// The header explains *why* two passes are needed and what counts as proof.
// This file is the execution of that plan, in the order the passes run:
//
//   pass 1  index + collect references + report index collisions
//   pass 2  emit sequence edges, then semantic edges, then prove acyclicity
//
// Two properties are worth stating explicitly because they drive the code:
//
//   * The *first* record wins every index collision. In capture order the first
//     occurrence of an event id, a sequence number and an order submission is
//     the one the producer claims; later occurrences are the suspect ones. If
//     we let a later occurrence win, an edge could point at a different event
//     depending on how many times a message was duplicated in transit.
//
//   * Nothing here consults wall-clock time. Every emitted edge is asserted by
//     the evidence itself (a sequence number, a reference to an order id), so
//     the graph stays a lower bound on the true causal order no matter how
//     badly the clocks in the trace are calibrated.

#include "chronos/causal/dependencies.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include "chronos/event/payload.hpp"

namespace chronos {

std::string_view to_string(DependencyDefectKind kind) noexcept {
    switch (kind) {
        case DependencyDefectKind::missing_origin:
            return "missing_origin";
        case DependencyDefectKind::duplicate_submission:
            return "duplicate_submission";
        case DependencyDefectKind::duplicate_sequence:
            return "duplicate_sequence";
        case DependencyDefectKind::sequence_hole:
            return "sequence_hole";
    }
    return "unknown";
}

namespace {

/// Append a defect to the report, honouring the retention bound.
///
/// The bound exists because a damaged trace can have one defect per event, and
/// a report that grows without limit is a denial of service against the reader.
/// Counters are incremented by the caller *before* this call, so they stay
/// exact even when the list of examples is truncated.
void retain(DependencyReport& report, const DependencyDefect& defect) {
    if (report.defects.size() < DependencyReport::kMaxRetainedDefects) {
        report.defects.push_back(defect);
    } else {
        report.defects_truncated = true;
    }
}

/// A reference from one event to an order id, collected in pass 1 and resolved
/// in pass 2. Held separately from the graph so that forward references --
/// where the submission appears *later* in capture order -- resolve correctly.
struct OrderReference {
    EventId child{0};   ///< The ack/fill/cancel that refers to the order.
    OrderId order{0};   ///< The order id it names.
};

/// Everything pass 1 discovers that pass 2 needs.
///
/// Kept in one struct so the two passes share a single lifetime and the
/// function reads top to bottom as "index, then emit".
struct Index {
    /// (stream, sequence) -> event id, for the sequence edges. A nested map is
    /// used rather than a composite key because streams are few and this keeps
    /// per-stream iteration (needed for hole detection) allocation-light.
    std::unordered_map<StreamId, std::unordered_map<std::uint64_t, EventId>> sequences{};

    /// Order id -> the event that first submitted it, in capture order.
    std::unordered_map<OrderId, EventId> origins{};

    /// References to resolve once every origin is known.
    std::vector<OrderReference> references{};
};

}  // namespace

Result<DependencyGraph> build_dependency_graph(std::span<const EventRecord> trace) {
    DependencyGraph built;
    CausalGraph& graph = built.graph;
    DependencyReport& report = built.report;

    report.nodes = trace.size();

    // ------------------------------------------------------------------
    // Pass 1: index and collect.
    //
    // The loop does three jobs at once because they all visit the same event
    // exactly once: register the node, place it in the sequence index, and --
    // only for schemas that can name an order -- decode the payload and place
    // it in the order index. Decoding is the expensive part (it is the only
    // step that touches the payload bytes), so it is skipped for the market
    // data that dominates a real trace.
    // ------------------------------------------------------------------
    Index index;
    index.references.reserve(trace.size() / 8 + 1);

    for (const EventRecord& record : trace) {
        const EventHeader& header = record.header();

        // Node registration. A repeated id is self-contradictory evidence: the
        // graph keys nodes by id, so accepting the second would silently merge
        // two distinct events into one and let one inherit the other's edges.
        if (graph.contains(header.id)) {
            return Error{Status::duplicate, "trace contains duplicate event id " +
                                                 std::to_string(header.id)};
        }
        graph.add_node(header.id, record.interval());

        // Producer sequence index. The key is per stream: two venues (or a feed
        // and an order gateway) both numbering from 1 must not collide.
        if (header.source_sequence != kNoSequence) {
            auto& stream = index.sequences[header.stream];
            const auto [slot, inserted] = stream.emplace(header.source_sequence, header.id);
            if (!inserted && slot->second != header.id) {
                // Same sequence number, different event: a duplicate delivery
                // or an adapter bug. The first carrier stays authoritative; the
                // duplicate is reported and deliberately not linked, because
                // linking it would assert an order between two events that both
                // claim the same position in the stream.
                ++report.duplicate_sequences;
                retain(report, DependencyDefect{DependencyDefectKind::duplicate_sequence,
                                                header.id, slot->second, header.stream, 0,
                                                header.source_sequence});
            }
        }

        // Order index. Only five schemas can name an order; anything else is
        // skipped before the decoder runs.
        const bool may_reference_order =
            header.schema == SchemaId::order_new || header.schema == SchemaId::order_ack ||
            header.schema == SchemaId::order_fill || header.schema == SchemaId::order_cancel ||
            header.schema == SchemaId::order_cancel_ack;
        if (!may_reference_order) continue;

        const auto payload = decode_payload(header.schema, record.payload());
        // A payload that does not decode is the verifier's finding to report,
        // not a construction error: CHRONOS can still prove sequence order for
        // this event, it just cannot prove anything semantic about it.
        if (!payload.has_value()) continue;

        if (const auto* order = std::get_if<OrderNew>(&payload.value())) {
            const auto [slot, inserted] = index.origins.emplace(order->order, header.id);
            if (!inserted) {
                ++report.duplicate_submissions;
                retain(report, DependencyDefect{DependencyDefectKind::duplicate_submission,
                                                header.id, slot->second, header.stream,
                                                order->order, 0});
            }
            continue;  // a submission has no parent of its own
        }

        // Every remaining order schema names exactly one order id. The order of
        // these checks mirrors declaration order in payload.hpp and costs one
        // type test each on a variant that holds at most eleven alternatives.
        OrderId referenced = 0;
        bool names_order = false;
        if (const auto* ack = std::get_if<OrderAck>(&payload.value())) {
            referenced = ack->order;
            names_order = true;
        } else if (const auto* fill = std::get_if<OrderFill>(&payload.value())) {
            referenced = fill->order;
            names_order = true;
        } else if (const auto* cancel = std::get_if<OrderCancel>(&payload.value())) {
            referenced = cancel->order;
            names_order = true;
        } else if (const auto* cancel_ack = std::get_if<OrderCancelAck>(&payload.value())) {
            referenced = cancel_ack->order;
            names_order = true;
        }

        if (names_order) {
            index.references.push_back(OrderReference{header.id, referenced});
        }
    }

    // ------------------------------------------------------------------
    // Pass 2a: sequence edges.
    //
    // For each stream the carriers are sorted by sequence number and adjacent
    // pairs are linked *only* when they are consecutive. Sorting is what makes
    // this independent of capture order: a message that arrived late still
    // occupies its own sequence position, so the chain stays correct.
    // ------------------------------------------------------------------
    for (auto& [stream_id, carriers] : index.sequences) {
        std::vector<std::pair<std::uint64_t, EventId>> ordered(carriers.begin(), carriers.end());
        std::sort(ordered.begin(), ordered.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });

        for (std::size_t i = 1; i < ordered.size(); ++i) {
            const std::uint64_t previous = ordered[i - 1].first;
            const std::uint64_t current = ordered[i].first;
            if (current == previous + 1) {
                // n -> n+1 is proven by the producer's own numbering. Each
                // edge is known to point "forward" in sequence space, so no
                // cycle check is needed here (one check after the build is
                // both cheaper and equivalent to checking each edge).
                const Status added = graph.add_edge(ordered[i - 1].second, ordered[i].second);
                if (added != Status::ok) {
                    return Error{added, "sequence edge rejected"};
                }
                ++report.sequence_edges;
                continue;
            }

            // A gap. The thread is deliberately *broken* here: the events that
            // would have occupied the missing sequence numbers could have
            // caused anything, so linking across the hole would assert an
            // order nothing in the trace supports. The count of holes is one
            // per gap between observed carriers, which is what an analyst
            // reads as "how many lost stretches does this capture have".
            ++report.sequence_holes;
            retain(report, DependencyDefect{DependencyDefectKind::sequence_hole,
                                            ordered[i].second, ordered[i - 1].second, stream_id,
                                            0, current});
        }
    }

    // ------------------------------------------------------------------
    // Pass 2b: semantic edges.
    //
    // Resolved after every submission has been indexed, which is the entire
    // point of the two-pass design: a fill that precedes its submission in
    // capture order still gets its edge, because the origin is looked up in a
    // complete index rather than in "what I have seen so far".
    // ------------------------------------------------------------------
    for (const OrderReference& reference : index.references) {
        const auto origin = index.origins.find(reference.order);

        if (origin == index.origins.end()) {
            // The trace begins mid-session, or the submission was lost. Either
            // way the reference has no proven cause, so no edge is emitted --
            // and the defect says which order and which event, so an analyst
            // can widen the capture window instead of guessing.
            ++report.missing_origins;
            retain(report, DependencyDefect{DependencyDefectKind::missing_origin,
                                            reference.child, 0, 0, reference.order, 0});
            continue;
        }

        // A reference *to itself* can only be a malformed payload (an ack for
        // the order it is currently creating); add_edge_checked reports it as
        // the cycle it is, which is the honest classification.
        const Status added = graph.add_edge_checked(origin->second, reference.child);
        if (added == Status::cycle_detected) {
            return Error{added, "semantic evidence contradicts itself (order reference closes a "
                                 "cycle)"};
        }
        if (added != Status::ok) return Error{added, "semantic edge rejected"};
        ++report.semantic_edges;
    }

    // One pass over the finished graph. Sequence edges are acyclic by
    // construction (each points from a lower sequence number to a higher one),
    // so any cycle here can only come from semantic evidence that contradicts
    // itself -- for example an ack for order 7 recorded before order 7 was
    // submitted *and* an edge in the other direction from elsewhere.
    std::vector<EventId> cycle;
    if (graph.find_cycle(cycle) == Status::cycle_detected) {
        return Error{Status::cycle_detected, "causal evidence contains a cycle of length " +
                                                 std::to_string(cycle.size())};
    }

    report.edges = graph.edge_count();
    return built;
}

}  // namespace chronos
