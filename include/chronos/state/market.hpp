// state/market.hpp
// =================
//
// The reference reducer: what the strategy could see, reconstructed.
//
// A reducer applies decoded payloads to a state object in the order the replay
// scheduler chose. State here means exactly two things -- public book state per
// instrument, and this strategy's order registry -- because those are what a
// post-trade question ("could the strategy have known the level was gone?")
// depends on.
//
// Sequence handling is evidence, not control flow
// -----------------------------------------------
// Per stream the reducer tracks the highest producer sequence seen. A jump is a
// *gap*: some messages never reached the capture, so the state may be wrong
// between the hole and the next confirmed message. CHRONOS records it and keeps
// going -- refusing to replay would discard the rest of a perfectly good trace,
// and papers over the very fact an operator needs to know. Everything derived
// from a state that was ever behind a gap is reported with that caveat.
//
// The reducer never guesses. An order fill for an unknown order returns
// `not_found` and increments a counter; it does not synthesise the order. That
// distinction is the difference between a verification tool and a log faker.

#pragma once

#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/event.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/state/book.hpp"
#include "chronos/state/order.hpp"
#include "chronos/time/interval.hpp"

namespace chronos {

/// Counters describing what a reducer saw and could not use.
struct ReducerStats {
    std::uint64_t events_applied{0};
    std::uint64_t events_ignored{0};      ///< Opaque schemas, decisions, timers.
    std::uint64_t sequence_gaps{0};       ///< Holes opened in a stream's sequence.
    std::uint64_t sequence_recovered{0};  ///< Holes closed by a late delivery.
    std::uint64_t sequence_regressions{0};///< Duplicates or deliveries older than a hole.
    std::uint64_t unknown_orders{0};      ///< Update for an order never submitted.
    std::uint64_t illegal_transitions{0}; ///< Lifecycle violations.
    std::uint64_t book_overflows{0};      ///< Instrument exceeded kMaxBookLevels.
};

/// Reconstructed state for one replay.
class MarketState {
public:
    /// Record that an event was delivered, for sequence accounting only.
    ///
    /// Every event must pass through this, including ones that change no state
    /// (decisions, trades). Skipping those would make a contiguous producer
    /// sequence look like it has holes.
    void observe_delivery(const EventHeader& header);

    /// Apply one decoded payload.
    ///
    /// Returns `Status::conflict` for a lifecycle violation, `not_found` for an
    /// unknown order, `buffer_full` when a book hit its capacity. On any error
    /// the state is unchanged for that event; the caller decides whether to stop.
    [[nodiscard]] Status apply(const EventHeader& header, const Payload& payload,
                               TimeInterval when);

    [[nodiscard]] const OrderBook* book(InstrumentId instrument) const noexcept;
    [[nodiscard]] const OrderRegistry& orders() const noexcept { return orders_; }
    [[nodiscard]] std::size_t instrument_count() const noexcept { return books_.size(); }

    [[nodiscard]] const ReducerStats& stats() const noexcept { return stats_; }

    /// Rolling fingerprint of every applied event, in application order.
    ///
    /// Comparing this across two replays answers "did they see the same
    /// evidence in the same order?" independently of what they decided.
    [[nodiscard]] std::uint64_t knowledge_hash() const noexcept { return knowledge_hash_; }

    /// Timestamp of the most recent book mutation; used for staleness contracts.
    /// `kNoTimestamp` when no book update has been applied yet.
    [[nodiscard]] Nanoseconds last_book_update_ns() const noexcept { return last_book_ns_; }

    /// Interval of the most recent book mutation, uncertainty included. This is
    /// what the lookahead contract compares a decision against, because a point
    /// estimate would hide exactly the ambiguity that matters.
    [[nodiscard]] TimeInterval last_book_interval() const noexcept { return last_book_interval_; }

    static constexpr Nanoseconds kNoTimestamp = std::numeric_limits<Nanoseconds>::min();

    [[nodiscard]] bool stream_had_gap(StreamId stream) const noexcept;
    [[nodiscard]] std::size_t gap_stream_count() const noexcept;

    /// Total number of producer sequence numbers known to be missing.
    ///
    /// Order-independent by construction: holes are tracked as ranges and close
    /// when the missing message finally arrives, so a replay in any policy
    /// reports the same number for the same trace. That is the number to quote;
    /// `ReducerStats::sequence_gaps` counts *hole events* and is diagnostic only.
    [[nodiscard]] std::uint64_t missing_messages() const noexcept;

    /// Stable fingerprint of the *state* (books and orders), independent of path.
    [[nodiscard]] std::uint64_t state_digest() const noexcept;

    void clear();

private:
    [[nodiscard]] OrderBook& book_for(InstrumentId instrument);
    void mix_knowledge(const EventHeader& header);

    std::unordered_map<InstrumentId, OrderBook> books_{};
    OrderRegistry orders_{};
    /// Per-stream sequence coverage. Holes are inclusive ranges of numbers not
    /// yet seen; a late delivery splits or shrinks one.
    struct StreamTrack {
        bool seen{false};
        std::uint64_t high{0};
        std::vector<std::pair<std::uint64_t, std::uint64_t>> holes{};
    };
    std::unordered_map<StreamId, StreamTrack> streams_{};
    ReducerStats stats_{};
    std::uint64_t knowledge_hash_{14695981039346656037ull};
    Nanoseconds last_book_ns_{kNoTimestamp};
    TimeInterval last_book_interval_{};
};

}  // namespace chronos
