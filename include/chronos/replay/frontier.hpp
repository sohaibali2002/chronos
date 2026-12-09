// replay/frontier.hpp
// ====================
//
// What the strategy could actually have seen, at each instant.
//
// This is the object that makes "no future information" checkable. A message
// being present in the capture does not mean it was visible: it may have arrived
// after the decision, or behind a gap that hid everything after it. The frontier
// tracks, per stream, the highest sequence number with an unbroken chain from
// the start of the capture -- the classic contiguous-delivery guarantee -- and
// answers whether a given event was delivered.
//
// Why the *contiguous* sequence and not the highest seen: once a message is
// missing, every later state update built on top of it is unverified. Treating
// the later ones as visible is exactly the silent-lookahead failure that
// CHRONOS exists to expose. So a gap closes the frontier at the hole until the
// missing message is recovered (a later segment, a retransmission, a vendor
// replay).
//
// Cost: one hash entry per stream, one set entry per observed event. The set is
// what makes `is_visible(event)` O(1); for traces where memory matters, callers
// reset the frontier per decision window (see the autopsy command).

#pragma once

#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>

#include "chronos/event/event.hpp"

namespace chronos {

/// Tracks per-stream delivery and per-event visibility.
class VisibilityFrontier {
public:
    static constexpr std::uint64_t kNoSequence = ~std::uint64_t{0};

    /// Record that `header` was delivered at `interval`.
    void observe(const EventHeader& header, TimeInterval interval);

    /// True when this exact event was delivered through the replay.
    [[nodiscard]] bool is_visible(EventId id) const noexcept;

    /// True when the stream has a hole in its sequence at the frontier.
    [[nodiscard]] bool has_gap(StreamId stream) const noexcept;

    /// Highest sequence number with an unbroken chain, or 0 if none.
    [[nodiscard]] std::uint64_t contiguous_sequence(StreamId stream) const noexcept;

    /// Count of holes detected across all streams.
    [[nodiscard]] std::uint64_t gap_count() const noexcept { return gap_count_; }

    [[nodiscard]] std::size_t observed_events() const noexcept { return visible_.size(); }

    /// Latest `interval.latest` over every delivered event: the high-water mark
    /// of knowledge. `kNoObservation` when nothing has been delivered yet.
    [[nodiscard]] Nanoseconds latest_observation_ns() const noexcept { return latest_; }
    static constexpr Nanoseconds kNoObservation = std::numeric_limits<Nanoseconds>::min();

    /// Smallest interval covering everything delivered so far.
    [[nodiscard]] TimeInterval knowledge_bounds() const noexcept { return bounds_; }
    [[nodiscard]] bool empty() const noexcept { return visible_.empty(); }

    void reset();

private:
    struct StreamState {
        bool seen{false};
        std::uint64_t highest{0};
        std::uint64_t contiguous{0};
        std::uint64_t gaps{0};
    };

    std::unordered_map<StreamId, StreamState> streams_{};
    std::unordered_set<EventId> visible_{};
    std::uint64_t gap_count_{0};
    Nanoseconds latest_{kNoObservation};
    TimeInterval bounds_{};
    bool have_bounds_{false};
};

}  // namespace chronos
