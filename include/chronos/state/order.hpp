// state/order.hpp
// =================
//
// The order lifecycle as an explicit state machine.
//
// Why a table instead of ad-hoc flags
// -----------------------------------
// Order state bugs are the most expensive class of trading bug, and they are
// almost always *illegal transitions*: a fill after a cancel, an ack for an
// order the strategy never sent, a cancel confirmation for an order that is
// still working. Encoding the legal set makes "this trace contains an
// impossible sequence" a checkable fact rather than an anecdote.
//
// The legal graph
// ---------------
//
//     pending_new --ack--> working
//     pending_new --reject--> rejected
//     pending_new --cancel_request--> pending_cancel
//     working --fill(q<qty)--> partially_filled
//     working --fill(q=qty)--> filled
//     working --cancel_request--> pending_cancel
//     partially_filled --fill(q<qty)--> partially_filled
//     partially_filled --fill(q=qty)--> filled
//     partially_filled --cancel_request--> pending_cancel
//     pending_cancel --fill(...)--> (filled | stays pending_cancel)
//     pending_cancel --cancel_ack--> canceled
//     any live --expire--> expired
//
// Notes on choices that matter:
//   * A fill may arrive while a cancel is in flight; venues do not offer an
//     atomicity guarantee between the two streams, so refusing it would flag
//     correct traces.
//   * `cancel_ack` without a preceding request is a conflict, not a warning:
//     the venue answered a question nobody asked, which means the trace's
//     request stream is missing.
//   * Terminal states accept nothing. A fill on a terminal order is the classic
//     "double counted fill" bug, and it is a violation, not something to paper
//     over.

#pragma once

#include <cstdint>
#include <string_view>
#include <unordered_map>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/payload.hpp"

namespace chronos {

/// Lifecycle position of one order.
enum class OrderState : std::uint8_t {
    unknown = 0,
    pending_new,
    working,
    partially_filled,
    filled,
    pending_cancel,
    canceled,
    rejected,
    expired,
};

[[nodiscard]] std::string_view to_string(OrderState state) noexcept;
[[nodiscard]] bool is_live(OrderState state) noexcept;
[[nodiscard]] bool is_terminal(OrderState state) noexcept;

/// Events that may move an order along the graph above.
enum class OrderTransition : std::uint8_t {
    ack = 0,
    fill,
    cancel_request,
    cancel_ack,
    reject,
    expire,
};

[[nodiscard]] std::string_view to_string(OrderTransition transition) noexcept;

/// One order and everything known about it.
struct Order {
    OrderId id{0};
    InstrumentId instrument{0};
    Side side{Side::bid};
    std::int64_t price{0};
    std::uint64_t quantity{0};
    std::uint64_t filled{0};
    OrderState state{OrderState::unknown};
    EventId last_event{0};

    /// Quantity still working; zero for terminal states.
    [[nodiscard]] std::uint64_t remaining() const noexcept {
        return filled >= quantity ? 0 : quantity - filled;
    }
};

/// Owns every order in a replay, keyed by strategy-side order id.
///
/// Not thread-safe. One registry per replay.
class OrderRegistry {
public:
    /// Register a submitted order. Duplicate ids are a conflict: two live orders
    /// with one id make every later fill ambiguous.
    [[nodiscard]] Status create(const OrderNew& order, EventId event);

    [[nodiscard]] const Order* find(OrderId id) const noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return orders_.size(); }
    [[nodiscard]] std::size_t live_count() const noexcept;

    /// Apply a transition. `quantity` is used by fills and cancel requests only.
    ///
    /// Returns `Status::not_found` for unknown orders and `Status::conflict` for
    /// an illegal transition or an overfill. The order is left untouched on
    /// every error path, so a replay can report the violation and carry on.
    [[nodiscard]] Status apply(OrderId id, OrderTransition transition, EventId event,
                               std::uint64_t quantity = 0);

    /// Total filled quantity across all orders; used by outcome reports.
    [[nodiscard]] std::uint64_t filled_volume() const noexcept;

    /// Stable fingerprint of every order's identity and terminal state.
    [[nodiscard]] std::uint64_t digest() const noexcept;

    [[nodiscard]] const std::unordered_map<OrderId, Order>& orders() const noexcept {
        return orders_;
    }

    void clear() noexcept { orders_.clear(); }

private:
    [[nodiscard]] static bool legal_transition(OrderState from, OrderTransition transition) noexcept;

    std::unordered_map<OrderId, Order> orders_{};
};

}  // namespace chronos
