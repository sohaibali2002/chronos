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
    // The construction itself lives in causal/dependencies.cpp, which documents
    // and implements the two-pass build. This function is the graph-only view
    // kept for callers that do not need the defect report (the CLI's `inspect`
    // and the acceptance gate); ReplaySession calls the full builder so it can
    // expose the report alongside the graph.
    auto built = build_dependency_graph(trace);
    if (!built.has_value()) return built.error();
    return std::move(built).value().graph;
}

ReplaySession::ReplaySession(std::vector<EventRecord> trace, ClockDomainRegistry clocks)
    : trace_(std::move(trace)), clocks_(std::move(clocks)) {}

void ReplaySession::build_graph() const {
    if (graph_.has_value() || graph_status_ != Status::ok) return;
    // The full builder is used here (rather than the graph-only wrapper) so the
    // defect report stays attached to the session: `inspect` prints it, and the
    // gate's provenance criteria can require that probes had no missing origins.
    auto built = build_dependency_graph(trace_);
    if (!built.has_value()) {
        graph_status_ = built.error().code;
        return;
    }
    dependency_report_ = built.value().report;
    graph_ = std::move(built).value().graph;
}

const DependencyReport& ReplaySession::dependency_report() const {
    // Building on demand keeps the "graph is built on first access" contract
    // for this accessor too; after a failed build the report is the empty one,
    // which is correct -- nothing was built, so nothing was proven.
    build_graph();
    return dependency_report_;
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
