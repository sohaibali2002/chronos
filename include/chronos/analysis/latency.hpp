// analysis/latency.hpp
// =====================
//
// Latency measurements taken *from the trace*, with their uncertainty intact.
//
// Why this is analysis and not profiling
// --------------------------------------
// These numbers answer "how long did our order take from decision to ack?" for
// a specific day, from evidence. They are not the framework's own overhead
// (that is benchmarks/, measured separately). Keeping the two apart matters:
// conflating "our capture adds 40 ns" with "the venue answered in 220 us" is how
// performance claims get inflated.
//
// The measurement rule
// --------------------
// Latency between A and B is reported as an interval:
//
//     lower = B.earliest - A.latest      (best case: B really did happen later)
//     upper = B.latest   - A.earliest    (worst case, given both clocks)
//
// Reporting the lower bound alone is the industry's usual overclaim; reporting
// the interval is the only defensible version. The histogram records the lower
// bound (the standard, comparable number) and the report carries the median
// upper bound next to it.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/event/event.hpp"
#include "chronos/profiling/histogram.hpp"
#include "chronos/time/interval.hpp"

namespace chronos {

/// One measured latency series.
struct LatencySeries {
    std::string name;
    Histogram lower_bound_ns{7};
    Histogram upper_bound_ns{7};

    [[nodiscard]] std::uint64_t samples() const noexcept { return lower_bound_ns.count(); }
};

/// Latency relationships CHRONOS can measure from a trace as-is.
struct TraceLatencyReport {
    LatencySeries submit_to_ack;      ///< OrderNew -> OrderAck, by order id.
    LatencySeries decision_to_submit; ///< Decision(submit) -> OrderNew, by order id.
    LatencySeries ack_to_fill;        ///< OrderAck -> first OrderFill, by order id.
    std::uint64_t unpaired_acks{0};   ///< Acks with no captured submission.
    std::uint64_t unpaired_fills{0};
};

/// Walk a trace once and populate the report. Pure: no state outside the result.
[[nodiscard]] TraceLatencyReport measure_latencies(const std::vector<EventRecord>& trace);

/// True when a measurement is defensible: both endpoints came from calibrated
/// clocks and the lower bound is non-negative. Negative values mean the ordering
/// evidence contradicts the latency claim, and the sample is not recorded.
[[nodiscard]] bool latency_is_plausible(TimeInterval from, TimeInterval to) noexcept;

}  // namespace chronos
