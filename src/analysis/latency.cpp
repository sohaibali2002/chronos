// analysis/latency.cpp

#include "chronos/analysis/latency.hpp"

#include <unordered_map>

#include "chronos/event/payload.hpp"

namespace chronos {

bool latency_is_plausible(TimeInterval from, TimeInterval to) noexcept {
    // Both endpoints must exist; a negative lower bound means B finished before
    // A started, which is a clock or ordering contradiction, not a latency.
    return to.earliest_ns >= from.latest_ns;
}

TraceLatencyReport measure_latencies(const std::vector<EventRecord>& trace) {
    TraceLatencyReport report;
    report.submit_to_ack.name = "submit_to_ack";
    report.decision_to_submit.name = "decision_to_submit";
    report.ack_to_fill.name = "ack_to_fill";

    struct OrderTimes {
        bool have_submit{false};
        bool have_ack{false};
        bool have_fill{false};
        TimeInterval submit{};
        TimeInterval ack{};
        TimeInterval decision{};
        bool have_decision{false};
    };
    std::unordered_map<OrderId, OrderTimes> orders;

    const auto record = [](LatencySeries& series, TimeInterval from, TimeInterval to) {
        if (!latency_is_plausible(from, to)) return;
        const std::uint64_t lower = static_cast<std::uint64_t>(to.earliest_ns - from.latest_ns);
        const std::uint64_t upper = static_cast<std::uint64_t>(to.latest_ns - from.earliest_ns);
        series.lower_bound_ns.record(lower);
        series.upper_bound_ns.record(upper);
    };

    for (const EventRecord& event : trace) {
        const auto payload = decode_payload(event.header().schema, event.payload());
        if (!payload.has_value()) continue;

        if (const auto* order = std::get_if<OrderNew>(&payload.value())) {
            OrderTimes& times = orders[order->order];
            times.have_submit = true;
            times.submit = event.interval();
            if (times.have_decision) {
                record(report.decision_to_submit, times.decision, event.interval());
            }
        } else if (const auto* ack = std::get_if<OrderAck>(&payload.value())) {
            OrderTimes& times = orders[ack->order];
            if (times.have_submit) {
                record(report.submit_to_ack, times.submit, event.interval());
            } else {
                ++report.unpaired_acks;
            }
            if (!times.have_ack) {
                times.have_ack = true;
                times.ack = event.interval();
            }
        } else if (const auto* fill = std::get_if<OrderFill>(&payload.value())) {
            OrderTimes& times = orders[fill->order];
            if (!times.have_fill && times.have_ack) {
                times.have_fill = true;
                record(report.ack_to_fill, times.ack, event.interval());
            } else if (!times.have_ack) {
                ++report.unpaired_fills;
            }
        } else if (const auto* decision = std::get_if<Decision>(&payload.value())) {
            if (decision->action == Action::submit) {
                OrderTimes& times = orders[decision->order];
                times.have_decision = true;
                times.decision = event.interval();
                if (times.have_submit) {
                    // Submission captured before the decision event: measure it
                    // anyway; the interval arithmetic decides plausibility.
                    record(report.decision_to_submit, times.decision, times.submit);
                }
            }
        }
    }

    return report;
}

}  // namespace chronos
