// time/interval.hpp
// =================
//
// Time as an interval, not a point.
//
// The central premise of CHRONOS: a timestamp read through a real clock is an
// estimate with a bounded error. Every observation therefore maps to
// `[earliest, latest]`, and *ordering is a claim about intervals*:
//
//   * A happened strictly before B only if A.latest < B.earliest.
//   * If the intervals overlap, the evidence supports no order at all.
//   * Two observations that are within each other's uncertainty are
//     `concurrent` -- not "equal", and certainly not "A then B because it has a
//     smaller number".
//
// Everything downstream inherits this: the causal graph builds edges only from
// proven relations (doc/explanation/clocks-and-ordering.md), and the replay
// scheduler refuses to invent an order the evidence does not support.
//
// Interval arithmetic is closed under `hull` and `intersection`, and the
// relation predicates are exact for closed intervals: `</<=/>/>=` and overlap
// all use inclusive comparisons consistently.

#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

#include "chronos/core/types.hpp"

namespace chronos {

/// A closed interval `[earliest_ns, latest_ns]` on the reference timescale.
///
/// `earliest == latest` is a point estimate: evidence good enough that the
/// remaining uncertainty is below the trace's resolution. That is legal but
/// should be rare, and the ledger records which quality produced it.
struct TimeInterval {
    Nanoseconds earliest_ns{0};
    Nanoseconds latest_ns{0};

    /// A degenerate interval; used for constants and synthetic events.
    [[nodiscard]] static constexpr TimeInterval point(Nanoseconds at) noexcept {
        return TimeInterval{at, at};
    }

    /// Build from two bounds in either order.
    ///
    /// Ordering tolerance here is deliberate: a calibration can produce a
    /// negative width when its drift correction overshoots by one nanosecond,
    /// and clamping to a point keeps such a trace replayable while the audit
    /// report flags the calibration as suspect.
    [[nodiscard]] static constexpr TimeInterval from_bounds(Nanoseconds a, Nanoseconds b) noexcept {
        return (a <= b) ? TimeInterval{a, b} : TimeInterval{b, a};
    }

    [[nodiscard]] constexpr Nanoseconds width() const noexcept { return latest_ns - earliest_ns; }

    [[nodiscard]] constexpr bool is_point() const noexcept { return earliest_ns == latest_ns; }

    [[nodiscard]] constexpr bool contains(Nanoseconds at) const noexcept {
        return earliest_ns <= at && at <= latest_ns;
    }

    /// True when some instant could lie in both intervals.
    [[nodiscard]] constexpr bool overlaps(const TimeInterval& other) const noexcept {
        return earliest_ns <= other.latest_ns && other.earliest_ns <= latest_ns;
    }

    /// True when the evidence *proves* `this` finished before `other` started.
    ///
    /// Strict comparison: touching endpoints (latest == other.earliest) is not
    /// proof, because a closed interval's endpoint is itself uncertain at the
    /// resolution level. This is the only predicate allowed to create a
    /// happens-before edge from time alone.
    [[nodiscard]] constexpr bool strictly_before(const TimeInterval& other) const noexcept {
        return latest_ns < other.earliest_ns;
    }

    /// True when neither interval can be shown to precede the other.
    [[nodiscard]] constexpr bool concurrent_with(const TimeInterval& other) const noexcept {
        return !strictly_before(other) && !other.strictly_before(*this);
    }

    /// Smallest interval containing both.
    [[nodiscard]] constexpr TimeInterval hull(const TimeInterval& other) const noexcept {
        return TimeInterval{std::min(earliest_ns, other.earliest_ns),
                            std::max(latest_ns, other.latest_ns)};
    }

    /// Overlap, if any; `nullptr`-style signalling via optional-free API:
    /// returns false when the intervals are disjoint.
    [[nodiscard]] constexpr bool intersection(const TimeInterval& other, TimeInterval& out) const noexcept {
        const Nanoseconds lo = std::max(earliest_ns, other.earliest_ns);
        const Nanoseconds hi = std::min(latest_ns, other.latest_ns);
        if (lo > hi) return false;
        out = TimeInterval{lo, hi};
        return true;
    }
};

/// Total order used *only* for deterministic tie-breaking, never as evidence.
///
/// The replay scheduler needs a stable order among events that are provably
/// concurrent, so that two runs of the same binary produce the same result. Any
/// such order is arbitrary with respect to the market; the scheduler records
/// which decisions depended on one (see `ReplayReport::tie_break_sensitive`).
[[nodiscard]] constexpr bool total_order_less(const TimeInterval& a, const TimeInterval& b) noexcept {
    if (a.latest_ns != b.latest_ns) return a.latest_ns < b.latest_ns;
    return a.earliest_ns < b.earliest_ns;
}

}  // namespace chronos
