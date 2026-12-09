// state/order.cpp -- transition table enforcement and registry.

#include "chronos/state/order.hpp"

#include <algorithm>

#include "chronos/core/checksum.hpp"

namespace chronos {

std::string_view to_string(OrderState state) noexcept {
    switch (state) {
        case OrderState::unknown:
            return "unknown";
        case OrderState::pending_new:
            return "pending_new";
        case OrderState::working:
            return "working";
        case OrderState::partially_filled:
            return "partially_filled";
        case OrderState::filled:
            return "filled";
        case OrderState::pending_cancel:
            return "pending_cancel";
        case OrderState::canceled:
            return "canceled";
        case OrderState::rejected:
            return "rejected";
        case OrderState::expired:
            return "expired";
    }
    return "unknown";
}

std::string_view to_string(OrderTransition transition) noexcept {
    switch (transition) {
        case OrderTransition::ack:
            return "ack";
        case OrderTransition::fill:
            return "fill";
        case OrderTransition::cancel_request:
            return "cancel_request";
        case OrderTransition::cancel_ack:
            return "cancel_ack";
        case OrderTransition::reject:
            return "reject";
        case OrderTransition::expire:
            return "expire";
    }
    return "unknown";
}

bool is_live(OrderState state) noexcept {
    return state == OrderState::pending_new || state == OrderState::working ||
           state == OrderState::partially_filled || state == OrderState::pending_cancel;
}

bool is_terminal(OrderState state) noexcept {
    return state == OrderState::filled || state == OrderState::canceled ||
           state == OrderState::rejected || state == OrderState::expired;
}

bool OrderRegistry::legal_transition(OrderState from, OrderTransition transition) noexcept {
    // The table from the header comment, encoded once. Kept as a switch so the
    // compiler can warn if a new enum value is added without a decision here.
    switch (transition) {
        case OrderTransition::ack:
            return from == OrderState::pending_new;
        case OrderTransition::reject:
            return from == OrderState::pending_new;
        case OrderTransition::cancel_request:
            return from == OrderState::pending_new || from == OrderState::working ||
                   from == OrderState::partially_filled;
        case OrderTransition::fill:
            return from == OrderState::working || from == OrderState::partially_filled ||
                   from == OrderState::pending_cancel;
        case OrderTransition::cancel_ack:
            return from == OrderState::pending_cancel;
        case OrderTransition::expire:
            return is_live(from);
    }
    return false;
}

Status OrderRegistry::create(const OrderNew& order, EventId event) {
    if (order.quantity == 0) {
        return Status::invalid_argument;
    }
    if (orders_.find(order.order) != orders_.end()) {
        return Status::conflict;
    }
    Order record;
    record.id = order.order;
    record.instrument = order.instrument;
    record.side = order.side;
    record.price = order.price;
    record.quantity = order.quantity;
    record.filled = 0;
    record.state = OrderState::pending_new;
    record.last_event = event;
    orders_.emplace(order.order, record);
    return Status::ok;
}

const Order* OrderRegistry::find(OrderId id) const noexcept {
    auto it = orders_.find(id);
    return it == orders_.end() ? nullptr : &it->second;
}

std::size_t OrderRegistry::live_count() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(orders_.begin(), orders_.end(),
                      [](const auto& entry) { return is_live(entry.second.state); }));
}

Status OrderRegistry::apply(OrderId id, OrderTransition transition, EventId event,
                            std::uint64_t quantity) {
    auto it = orders_.find(id);
    if (it == orders_.end()) return Status::not_found;
    Order& order = it->second;

    if (!legal_transition(order.state, transition)) {
        return Status::conflict;
    }

    switch (transition) {
        case OrderTransition::ack:
            order.state = OrderState::working;
            break;
        case OrderTransition::reject:
            order.state = OrderState::rejected;
            break;
        case OrderTransition::cancel_request:
            order.state = OrderState::pending_cancel;
            break;
        case OrderTransition::cancel_ack:
            order.state = OrderState::canceled;
            break;
        case OrderTransition::expire:
            order.state = OrderState::expired;
            break;
        case OrderTransition::fill: {
            if (quantity == 0) return Status::invalid_argument;
            if (order.filled + quantity > order.quantity) {
                // Overfill is the signature of a double-counted execution. It is
                // never clamped: clamping would hide the bug the trace records.
                return Status::conflict;
            }
            order.filled += quantity;
            if (order.filled == order.quantity) {
                order.state = OrderState::filled;
            } else if (order.state != OrderState::pending_cancel) {
                // A cancel is still outstanding, so the order has not settled:
                // keeping it in pending_cancel is what makes the later
                // cancel_ack legal.
                order.state = OrderState::partially_filled;
            }
            break;
        }
    }

    order.last_event = event;
    return Status::ok;
}

std::uint64_t OrderRegistry::filled_volume() const noexcept {
    std::uint64_t total = 0;
    for (const auto& entry : orders_) total += entry.second.filled;
    return total;
}

std::uint64_t OrderRegistry::digest() const noexcept {
    // Order-independent: hash a sorted list of ids so that two registries with
    // equal contents agree regardless of insertion order.
    std::vector<OrderId> ids;
    ids.reserve(orders_.size());
    for (const auto& entry : orders_) ids.push_back(entry.first);
    std::sort(ids.begin(), ids.end());

    Fnv1a64 hash;
    const auto mix_u64 = [&hash](std::uint64_t value) {
        std::byte bytes[8];
        for (int i = 0; i < 8; ++i) {
            bytes[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
        }
        hash.update(std::span<const std::byte>(bytes, 8));
    };
    for (const OrderId id : ids) {
        const Order& order = orders_.at(id);
        mix_u64(order.id);
        mix_u64(order.instrument);
        mix_u64(static_cast<std::uint64_t>(order.side));
        mix_u64(static_cast<std::uint64_t>(order.price));
        mix_u64(order.quantity);
        mix_u64(order.filled);
        mix_u64(static_cast<std::uint64_t>(order.state));
    }
    return hash.value();
}

}  // namespace chronos
