// experiment/compare.cpp

#include "chronos/experiment/compare.hpp"

#include <cstdio>
#include <sstream>
#include <string>

#include "chronos/core/checksum.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/state/market.hpp"

namespace chronos {

std::string_view to_string(DivergenceKind kind) noexcept {
    switch (kind) {
        case DivergenceKind::identical:
            return "identical";
        case DivergenceKind::timing_only:
            return "timing_only";
        case DivergenceKind::input_divergence:
            return "input_divergence";
        case DivergenceKind::decision_divergence:
            return "decision_divergence";
        case DivergenceKind::confounded:
            return "confounded";
        case DivergenceKind::cardinality_divergence:
            return "cardinality_divergence";
    }
    return "unknown";
}

namespace {

/// Replay target that records the decision stream and the final state digest.
class OutcomeCollector final : public ReplayTarget {
public:
    [[nodiscard]] Status on_event(const EventView& view) override {
        if (view.header == nullptr) return Status::invalid_argument;
        ++events_;
        const EventHeader& header = *view.header;

        auto payload = decode_payload(header.schema, view.payload);
        if (!payload.has_value()) return Status::ok;  // verification's job, not ours

        if (const auto* decision = std::get_if<Decision>(&payload.value())) {
            DecisionPoint point;
            point.event = header.id;
            point.strategy = decision->strategy;
            point.action = static_cast<std::uint64_t>(decision->action);
            point.order = decision->order;
            point.price = decision->price;
            point.quantity = decision->quantity;
            point.inputs_hash = decision->inputs_hash;
            point.when = view.interval;
            decisions_.push_back(point);
            state_.observe_delivery(header);
            return Status::ok;
        }

        (void)state_.apply(header, payload.value(), view.interval);
        return Status::ok;
    }

    [[nodiscard]] std::uint64_t events() const noexcept { return events_; }
    [[nodiscard]] const std::vector<DecisionPoint>& decisions() const noexcept { return decisions_; }
    [[nodiscard]] std::uint64_t state_digest() const noexcept { return state_.state_digest(); }
    [[nodiscard]] std::uint64_t knowledge_hash() const noexcept { return state_.knowledge_hash(); }

private:
    MarketState state_{};
    std::vector<DecisionPoint> decisions_{};
    std::uint64_t events_{0};
};

std::uint64_t fingerprint_trace(const std::vector<EventRecord>& trace) {
    Fnv1a64 hash;
    for (const EventRecord& event : trace) {
        std::byte bytes[16];
        const std::uint64_t id = event.id();
        const std::uint64_t payload_hash = event.header().payload_hash;
        for (int i = 0; i < 8; ++i) {
            bytes[i] = static_cast<std::byte>((id >> (8 * i)) & 0xFFu);
            bytes[8 + static_cast<std::size_t>(i)] =
                static_cast<std::byte>((payload_hash >> (8 * i)) & 0xFFu);
        }
        hash.update(std::span<const std::byte>(bytes, 16));
    }
    return hash.value();
}

bool same_action(const DecisionPoint& a, const DecisionPoint& b) noexcept {
    return a.strategy == b.strategy && a.action == b.action && a.order == b.order &&
           a.price == b.price && a.quantity == b.quantity;
}

bool same_timing(const DecisionPoint& a, const DecisionPoint& b) noexcept {
    return a.when.earliest_ns == b.when.earliest_ns && a.when.latest_ns == b.when.latest_ns;
}

}  // namespace

Result<RunOutcome> replay_outcome(const std::vector<EventRecord>& trace,
                                  const ClockDomainRegistry& clocks, OrderingPolicy policy) {
    ReplaySession session(trace, clocks);
    OutcomeCollector collector;
    ReplayPolicy options;
    options.ordering = policy;

    const ReplayReport report = session.run(collector, options);
    if (report.outcome != Status::ok) {
        return Error{report.outcome, report.reason.empty() ? "replay failed" : report.reason};
    }

    RunOutcome outcome;
    outcome.ordering = policy;
    outcome.events = collector.events();
    outcome.decisions = collector.decisions();
    outcome.state_digest = collector.state_digest();
    outcome.knowledge_hash = collector.knowledge_hash();
    char buffer[17];
    std::snprintf(buffer, sizeof(buffer), "%016llx",
                  static_cast<unsigned long long>(fingerprint_trace(trace)));
    outcome.trace_fingerprint = buffer;
    return outcome;
}

CompareReport compare_runs(const RunOutcome& baseline, const RunOutcome& candidate) {
    CompareReport report;

    if (baseline.decisions.size() != candidate.decisions.size()) {
        report.verdict = DivergenceKind::cardinality_divergence;
        report.first_divergence = std::min(baseline.decisions.size(), candidate.decisions.size());
        report.differing_decisions =
            static_cast<std::uint64_t>(baseline.decisions.size() + candidate.decisions.size());
        report.summary = "the runs made a different number of decisions; compare them only after "
                         "the trace coverage and ordering policy match";
        return report;
    }

    bool action_seen = false;
    bool input_seen = false;
    bool timing_seen = false;
    std::size_t first_action = 0;
    std::size_t first_input = 0;
    std::size_t first_timing = 0;

    for (std::size_t i = 0; i < baseline.decisions.size(); ++i) {
        const DecisionPoint& a = baseline.decisions[i];
        const DecisionPoint& b = candidate.decisions[i];

        if (!same_action(a, b)) {
            if (!action_seen) {
                action_seen = true;
                first_action = i;
            }
            ++report.differing_decisions;
            continue;
        }
        if (a.inputs_hash != b.inputs_hash) {
            if (!input_seen) {
                input_seen = true;
                first_input = i;
            }
            continue;
        }
        if (!same_timing(a, b)) {
            if (!timing_seen) {
                timing_seen = true;
                first_timing = i;
            }
            ++report.timing_differences;
        }
    }

    if (action_seen) {
        // Only attribute a behavioural difference to the strategy when the
        // evidence it saw was the same. Otherwise the verdict is confounded.
        report.verdict = (baseline.knowledge_hash == candidate.knowledge_hash)
                             ? DivergenceKind::decision_divergence
                             : DivergenceKind::confounded;
        report.first_divergence = first_action;
    } else if (input_seen) {
        report.verdict = DivergenceKind::input_divergence;
        report.first_divergence = first_input;
    } else if (timing_seen) {
        report.verdict = DivergenceKind::timing_only;
        report.first_divergence = first_timing;
    } else {
        report.verdict = DivergenceKind::identical;
    }

    std::ostringstream summary;
    summary << "verdict: " << to_string(report.verdict);
    if (report.verdict != DivergenceKind::identical) {
        summary << " (first difference at decision " << report.first_divergence << ")";
    }
    summary << "; decisions=" << baseline.decisions.size()
            << " action_differences=" << report.differing_decisions
            << " timing_differences=" << report.timing_differences
            << " knowledge_hash=" << baseline.knowledge_hash << "/" << candidate.knowledge_hash;
    report.summary = summary.str();
    return report;
}

std::string render_comparison(const CompareReport& report) {
    std::ostringstream out;
    out << report.summary << "\n";
    switch (report.verdict) {
        case DivergenceKind::identical:
            out << "The two runs produced the same decisions from the same evidence.\n";
            break;
        case DivergenceKind::timing_only:
            out << "Same decisions and same inputs, different timestamps. Check the latency "
                   "model, clock calibration and capture point before treating this as a "
                   "strategy difference.\n";
            break;
        case DivergenceKind::input_divergence:
            out << "Same actions but different recorded inputs: the evidence that reached the "
                   "strategy differed. Look at trace coverage, ordering policy and sequence "
                   "gaps.\n";
            break;
        case DivergenceKind::decision_divergence:
            out << "Different actions on the same evidence: the code or its configuration "
                   "changed. This is the only verdict that implicates the strategy itself.\n";
            break;
        case DivergenceKind::confounded:
            out << "Both the evidence and the decisions differ. Nothing can be attributed from "
                   "this pair: replay both runs against the same trace, with the same ordering "
                   "policy, and compare again.\n";
            break;
        case DivergenceKind::cardinality_divergence:
            out << "Different number of decisions; the runs are not comparable yet.\n";
            break;
    }
    return out.str();
}

}  // namespace chronos
