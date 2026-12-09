// replay/session.cpp -- graph construction, scheduling, dispatch.

#include "chronos/replay/session.hpp"

#include <algorithm>
#include <string>
#include <unordered_map>

#include "chronos/causal/schedule.hpp"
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

    // Index from event id to trace position. The scheduler works in ids; the
    // dispatcher needs records, and this is the one map between them.
    std::unordered_map<EventId, std::size_t> position;
    position.reserve(trace_.size());
    for (std::size_t i = 0; i < trace_.size(); ++i) position.emplace(trace_[i].id(), i);

    const TimeInterval* previous = nullptr;

    // Dispatch one record. Extracted so the two driver loops below (plain order
    // for `captured`, scheduler-driven for proof orderings) cannot drift apart
    // in what they do with timers, target errors or the event cap.
    auto dispatch = [&](std::size_t index) {
        const EventRecord& record = trace_[index];
        const EventView view = record.view();

        // Interval overlap is the *clock* ambiguity: two events whose
        // calibration windows overlap cannot be ordered by time. It is counted
        // separately from the proof-based account because the two answer
        // different questions ("were the clocks precise enough?" versus "did
        // the trace prove this order?").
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
            // Timer failures fall through to the common error accounting below.
        } else {
            status = target.on_event(view);
        }

        ++report.events_dispatched;
        if (status != Status::ok) {
            ++report.target_errors;
            report.outcome = status;
        }
        return status;
    };

    if (policy.ordering == OrderingPolicy::captured) {
        // No ordering claim, so no proof accounting: the file's own order is
        // the object under test, not a construction of ours.
        for (const std::size_t index : order.value()) {
            if (policy.max_events != 0 && report.events_dispatched >= policy.max_events) break;
            if (dispatch(index) != Status::ok && policy.stop_on_target_error) break;
        }
        return report;
    }

    // Proof-based ordering: drive the incremental scheduler so that the width of
    // each ready set, and whether the taken event was joined to the previous one
    // by an edge, are recorded as they happen rather than inferred afterwards.
    const CausalTieBreak tie = policy.ordering == OrderingPolicy::conservative
                                   ? CausalTieBreak::earliest
                                   : CausalTieBreak::evidence;
    auto schedule_cursor = CausalSchedule::create(graph(), tie);
    if (!schedule_cursor.has_value()) {
        report.outcome = schedule_cursor.error().code;
        report.reason = schedule_cursor.error().detail;
        return report;
    }

    CausalSchedule& cursor = schedule_cursor.value();
    while (!cursor.empty()) {
        if (policy.max_events != 0 && report.events_dispatched >= policy.max_events) break;

        const std::size_t width = cursor.width();
        if (width > 1) {
            ++report.choice_points;
            if (width > report.max_choice_width) {
                report.max_choice_width = width;
            }
        }

        const EventId previous_id = cursor.last();
        const EventId next = cursor.take();
        const bool proven = cursor.last_edge_proven();

        // Record why the step resolved as it did. Width 1 means there was no
        // decision to explain; every wider step is counted under exactly one
        // basis, so the five counters always sum to the number of deliveries.
        const TieBasis basis = cursor.last_basis();
        TieAccount& ties = report.ties;
        switch (basis) {
            case TieBasis::only_choice:
                ++ties.only_choice;
                break;
            case TieBasis::proven_edge:
                ++ties.proven_edge;
                break;
            case TieBasis::primary_stamp:
                ++ties.primary_stamp;
                break;
            case TieBasis::secondary_stamp:
                ++ties.secondary_stamp;
                break;
            case TieBasis::lower_id:
                ++ties.lower_id;
                break;
        }
        if (basis != TieBasis::only_choice) {
            if (ties.examples.size() < TieAccount::kMaxExamples) {
                ties.examples.push_back(TieRecord{next, cursor.last_runner_up(), basis});
            } else {
                ties.truncated = true;
            }
        }
        if (cursor.delivered() > 1) {
            if (proven) {
                ++report.proven_pairs;
            } else {
                ++report.assumed_pairs;
            }
        }

        // Strict mode: stop *before* the assumed delivery, so everything in the
        // report's state is downstream of proven order only. Dispatching first
        // and complaining afterwards would leave exactly the contamination the
        // caller asked to exclude.
        if (policy.require_proven_order && cursor.delivered() > 1 && !proven) {
            report.outcome = Status::indeterminate;
            report.reason = "ordering between event " + std::to_string(previous_id) +
                            " and event " + std::to_string(next) +
                            " is not proven; both were ready at the same step";
            return report;
        }

        const auto found = position.find(next);
        if (found == position.end()) {
            // The graph and the trace disagree about what exists. That is an
            // internal inconsistency, not a data property: say so rather than
            // silently skipping the event.
            report.outcome = Status::internal;
            report.reason = "scheduler produced an event absent from the trace";
            return report;
        }

        if (dispatch(found->second) != Status::ok && policy.stop_on_target_error) break;
    }

    // A scheduler that cannot drain a non-empty graph is looking at a cycle.
    // build_dependency_graph refuses those, so reaching here means the graph was
    // built by hand; the outcome must still be honest rather than a silent
    // truncation of the replay.
    if (cursor.stuck() && report.outcome == Status::ok) {
        report.outcome = Status::cycle_detected;
        report.reason = "causal graph cannot be drained";
    }

    return report;
}

}  // namespace chronos
