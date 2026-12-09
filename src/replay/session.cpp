// replay/session.cpp -- graph construction, scheduling, dispatch.

#include "chronos/replay/session.hpp"

#include <algorithm>
#include <unordered_map>

#include "chronos/event/payload.hpp"

namespace chronos {

std::string_view to_string(OrderingPolicy policy) noexcept {
    switch (policy) {
        case OrderingPolicy::captured:
            return "captured";
        case OrderingPolicy::evidence_only:
            return "evidence_only";
        case OrderingPolicy::conservative:
            return "conservative";
    }
    return "unknown";
}

bool parse_ordering_policy(std::string_view name, OrderingPolicy& out) noexcept {
    if (name == "captured" || name == "arrival") {
        out = OrderingPolicy::captured;
        return true;
    }
    if (name == "evidence_only" || name == "evidence") {
        out = OrderingPolicy::evidence_only;
        return true;
    }
    if (name == "conservative" || name == "earliest") {
        out = OrderingPolicy::conservative;
        return true;
    }
    return false;
}

Result<CausalGraph> build_trace_graph(const std::vector<EventRecord>& trace) {
    CausalGraph graph;
    for (const EventRecord& record : trace) {
        graph.add_node(record.id(), record.interval());
    }

    // Per-stream sequence index: id of the event that carried sequence n.
    std::unordered_map<StreamId, std::unordered_map<std::uint64_t, EventId>> sequences;
    // Order id -> the event that first referenced it (a submission).
    std::unordered_map<OrderId, EventId> order_origin;

    for (const EventRecord& record : trace) {
        const EventHeader& header = record.header();

        // 1. Producer-sequence edges: n -> n+1 within a stream is proof.
        if (header.source_sequence != kNoSequence) {
            auto& stream = sequences[header.stream];
            const auto previous = stream.find(header.source_sequence - 1);
            if (previous != stream.end()) {
                // Sequence edges can only ever point forward in arrival order, so
                // they cannot close a cycle. Checking each one with a DFS would
                // make construction O(V*E) -- 250 ms for a 100k-event trace.
                // One cycle check over the finished graph is both cheaper and
                // equivalent.
                const Status added = graph.add_edge(previous->second, header.id);
                if (added != Status::ok) return Error{added, "sequence edge rejected"};
            }
            stream[header.source_sequence] = header.id;
        }

        // 2. Semantic edges: an ack/fill/cancel refers to the order that
        //    created it. Decode failures are not fatal here -- the verifier
        //    reports them -- but they do mean no edge is inferred.
        // Only schemas that reference an order can contribute a semantic edge;
        // skipping the decoder for everything else is a large win on traces
        // dominated by market data.
        const bool may_reference_order =
            header.schema == SchemaId::order_new || header.schema == SchemaId::order_ack ||
            header.schema == SchemaId::order_fill || header.schema == SchemaId::order_cancel ||
            header.schema == SchemaId::order_cancel_ack;
        if (!may_reference_order) continue;

        const auto payload = decode_payload(header.schema, record.payload());
        if (!payload.has_value()) continue;

        if (const auto* order = std::get_if<OrderNew>(&payload.value())) {
            order_origin[order->order] = header.id;
            continue;
        }

        OrderId referenced = 0;
        bool has_reference = false;
        if (const auto* ack = std::get_if<OrderAck>(&payload.value())) {
            referenced = ack->order;
            has_reference = true;
        } else if (const auto* fill = std::get_if<OrderFill>(&payload.value())) {
            referenced = fill->order;
            has_reference = true;
        } else if (const auto* cancel = std::get_if<OrderCancel>(&payload.value())) {
            referenced = cancel->order;
            has_reference = true;
        } else if (const auto* cancel_ack = std::get_if<OrderCancelAck>(&payload.value())) {
            referenced = cancel_ack->order;
            has_reference = true;
        }

        if (has_reference) {
            const auto origin = order_origin.find(referenced);
            if (origin != order_origin.end()) {
                // Semantic edges can point backwards in capture order (an ack
                // may arrive after later market data), so these *are* checked.
                const Status added = graph.add_edge_checked(origin->second, header.id);
                if (added == Status::cycle_detected) {
                    return Error{added, "semantic evidence contradicts itself"};
                }
            }
        }
    }

    // One pass over the finished graph. Sequence edges are acyclic by
    // construction, so a cycle here can only come from semantic evidence.
    std::vector<EventId> cycle;
    if (graph.find_cycle(cycle) == Status::cycle_detected) {
        return Error{Status::cycle_detected, "causal evidence contains a cycle"};
    }
    return graph;
}

ReplaySession::ReplaySession(std::vector<EventRecord> trace, ClockDomainRegistry clocks)
    : trace_(std::move(trace)), clocks_(std::move(clocks)) {}

void ReplaySession::build_graph() const {
    if (graph_.has_value() || graph_status_ != Status::ok) return;
    auto built = build_trace_graph(trace_);
    if (!built.has_value()) {
        graph_status_ = built.error().code;
        return;
    }
    graph_ = std::move(built).value();
}

const CausalGraph& ReplaySession::graph() const {
    build_graph();
    if (!graph_.has_value()) {
        static const CausalGraph kEmpty;
        return kEmpty;
    }
    return *graph_;
}

Result<std::vector<std::size_t>> ReplaySession::schedule(OrderingPolicy policy) const {
    std::vector<std::size_t> order;
    order.reserve(trace_.size());

    switch (policy) {
        case OrderingPolicy::captured: {
            for (std::size_t i = 0; i < trace_.size(); ++i) order.push_back(i);
            return order;
        }
        case OrderingPolicy::conservative: {
            // Earliest-first: the strictest total order the trace can justify.
            for (std::size_t i = 0; i < trace_.size(); ++i) order.push_back(i);
            std::stable_sort(order.begin(), order.end(), [this](std::size_t a, std::size_t b) {
                const TimeInterval& ta = trace_[a].interval();
                const TimeInterval& tb = trace_[b].interval();
                if (ta.earliest_ns != tb.earliest_ns) return ta.earliest_ns < tb.earliest_ns;
                if (ta.latest_ns != tb.latest_ns) return ta.latest_ns < tb.latest_ns;
                return trace_[a].id() < trace_[b].id();
            });
            return order;
        }
        case OrderingPolicy::evidence_only: {
            build_graph();
            if (!graph_.has_value()) {
                return Error{graph_status_, "cannot schedule: causal graph failed to build"};
            }
            auto topo = graph_->topological_order();
            if (!topo.has_value()) return Error(topo.error());

            std::unordered_map<EventId, std::size_t> position;
            position.reserve(trace_.size());
            for (std::size_t i = 0; i < trace_.size(); ++i) {
                position.emplace(trace_[i].id(), i);
            }
            for (const EventId id : topo.value()) {
                const auto found = position.find(id);
                if (found != position.end()) order.push_back(found->second);
            }
            // Events absent from the graph (should not happen; defensive) are
            // appended in capture order rather than dropped silently.
            if (order.size() != trace_.size()) {
                std::vector<bool> present(trace_.size(), false);
                for (const std::size_t index : order) present[index] = true;
                for (std::size_t i = 0; i < trace_.size(); ++i) {
                    if (!present[i]) order.push_back(i);
                }
            }
            return order;
        }
    }
    return Error{Status::invalid_argument, "unknown ordering policy"};
}

ReplayReport ReplaySession::run(ReplayTarget& target, const ReplayPolicy& policy) const {
    ReplayReport report;

    auto order = schedule(policy.ordering);
    if (!order.has_value()) {
        report.outcome = order.error().code;
        report.reason = order.error().detail;
        return report;
    }

    const std::vector<std::size_t>& indices = order.value();
    const TimeInterval* previous = nullptr;

    for (const std::size_t index : indices) {
        if (policy.max_events != 0 && report.events_dispatched >= policy.max_events) break;

        const EventRecord& record = trace_[index];
        const EventView view = record.view();

        // Count the places where ordering was a choice rather than a proof.
        if (previous != nullptr && previous->concurrent_with(record.interval())) {
            ++report.tie_break_decisions;
        }
        previous = &record.interval();

        Status status = Status::ok;
        if (record.header().schema == SchemaId::timer) {
            const auto payload = decode_payload(record.header().schema, record.payload());
            if (payload.has_value()) {
                const auto* timer = std::get_if<TimerPayload>(&payload.value());
                if (timer != nullptr) {
                    status = target.on_timer(timer->timer_id);
                    ++report.timers_dispatched;
                }
            }
            if (status != Status::ok) {
                // fall through to count the error
            }
        } else {
            status = target.on_event(view);
        }

        ++report.events_dispatched;
        if (status != Status::ok) {
            ++report.target_errors;
            report.outcome = status;
            if (policy.stop_on_target_error) break;
        }
    }

    return report;
}

}  // namespace chronos
