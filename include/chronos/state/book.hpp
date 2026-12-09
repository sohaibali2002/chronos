// state/book.hpp
// ==============
//
// A bounded price-level order book: the reference state a replay maintains.
//
// Scope, stated plainly
// ---------------------
// This is deliberately *not* an order-by-order matching engine. CHRONOS verifies
// what a strategy could have known, and the published depth a strategy reacts to
// is a price-level view. Modelling individual resting orders would add state
// with no additional evidential value for that question, and would tempt the
// framework into claiming fill simulation it does not have.
//
// Representation
// --------------
// Two sorted vectors, best price first (bids descending, asks ascending). Level
// counts in a single instrument are small (tens), so a vector beats a tree on
// every axis that matters here: cache locality, search cost, and the ability to
// hash a deterministic byte image. Insertion is O(n) memmove, which is the right
// trade for n <= 128 and is bounded explicitly.
//
// Determinism
// -----------
// Every mutation bumps `version()`, and `digest()` produces a stable 64-bit
// fingerprint of the whole book. Two replays that reach the same book contents
// produce the same digest *and* the same version, so divergence detection can
// distinguish "different state" from "same state reached by different paths".

#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/payload.hpp"

namespace chronos {

/// One resting price level.
struct PriceLevel {
    std::int64_t price{0};
    std::uint64_t quantity{0};

    friend bool operator==(const PriceLevel&, const PriceLevel&) = default;
};

/// Book for a single instrument.
class OrderBook {
public:
    OrderBook() = default;
    explicit OrderBook(InstrumentId instrument) : instrument_(instrument) {}

    [[nodiscard]] InstrumentId instrument() const noexcept { return instrument_; }

    /// Insert or overwrite a level.
    ///
    /// A quantity of zero is a delete; treating zero as "present but empty"
    /// would leave ghost levels that change the best price. Capacity overflow
    /// is reported (`buffer_full`) rather than silently dropping a level,
    /// because a truncated book is a false statement about what was visible.
    Status set_level(Side side, std::int64_t price, std::uint64_t quantity);

    /// Remove a level; missing levels are not an error (feeds redeliver).
    Status remove_level(Side side, std::int64_t price);

    /// Best level, or `Status::not_found` when that side is empty.
    [[nodiscard]] Result<PriceLevel> best(Side side) const;

    /// Levels, best price first. The span is invalidated by any mutation.
    [[nodiscard]] std::span<const PriceLevel> levels(Side side) const noexcept;

    [[nodiscard]] std::size_t level_count(Side side) const noexcept;
    [[nodiscard]] bool empty() const noexcept;

    /// Number of mutations applied, including idempotent ones.
    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }

    /// Stable 64-bit fingerprint of instrument id, version and all levels.
    [[nodiscard]] std::uint64_t digest() const noexcept;

    void clear() noexcept;

private:
    [[nodiscard]] std::vector<PriceLevel>& side_levels(Side side) noexcept;
    [[nodiscard]] const std::vector<PriceLevel>& side_levels(Side side) const noexcept;
    [[nodiscard]] static bool better(Side side, const PriceLevel& a, const PriceLevel& b) noexcept;

    InstrumentId instrument_{0};
    std::vector<PriceLevel> bids_{};  // descending price
    std::vector<PriceLevel> asks_{};  // ascending price
    std::uint64_t version_{0};
};

}  // namespace chronos
