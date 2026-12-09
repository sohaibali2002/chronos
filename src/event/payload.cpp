// event/payload.cpp -- fixed-layout binary codecs for the shipped schemas.

#include "chronos/event/payload.hpp"

#include <array>

#include "chronos/core/codec.hpp"

namespace chronos {
namespace {

/// Decode a side byte, rejecting unknown values: a corrupt payload must not
/// become a silently defaulted "bid".
inline Result<Side> decode_side(std::uint8_t raw) {
    switch (raw) {
        case 0:
            return Side::bid;
        case 1:
            return Side::ask;
        case 2:
            return Side::unknown;
        default:
            return Error{Status::corrupt_data, "invalid side byte"};
    }
}

inline std::uint8_t encode_side(Side side) noexcept { return static_cast<std::uint8_t>(side); }

}  // namespace

std::vector<std::byte> encode(const BookAdd& payload) {
    ByteWriter writer(sizeof(BookAdd));
    writer.u32(payload.instrument);
    writer.u8(encode_side(payload.side));
    writer.i64(payload.price);
    writer.u64(payload.quantity);
    writer.u64(payload.level_hint);
    return writer.take();
}

std::vector<std::byte> encode(const BookUpdate& payload) {
    ByteWriter writer(sizeof(BookUpdate));
    writer.u32(payload.instrument);
    writer.u8(encode_side(payload.side));
    writer.i64(payload.price);
    writer.u64(payload.quantity);
    return writer.take();
}

std::vector<std::byte> encode(const BookDelete& payload) {
    ByteWriter writer(sizeof(BookDelete));
    writer.u32(payload.instrument);
    writer.u8(encode_side(payload.side));
    writer.i64(payload.price);
    return writer.take();
}

std::vector<std::byte> encode(const Trade& payload) {
    ByteWriter writer(sizeof(Trade));
    writer.u32(payload.instrument);
    writer.i64(payload.price);
    writer.u64(payload.quantity);
    writer.u8(encode_side(payload.aggressor));
    return writer.take();
}

std::vector<std::byte> encode(const OrderNew& payload) {
    ByteWriter writer(sizeof(OrderNew));
    writer.u64(payload.order);
    writer.u32(payload.instrument);
    writer.u8(encode_side(payload.side));
    writer.i64(payload.price);
    writer.u64(payload.quantity);
    return writer.take();
}

std::vector<std::byte> encode(const OrderAck& payload) {
    ByteWriter writer(sizeof(OrderAck));
    writer.u64(payload.order);
    writer.u64(payload.venue_order);
    return writer.take();
}

std::vector<std::byte> encode(const OrderFill& payload) {
    ByteWriter writer(sizeof(OrderFill));
    writer.u64(payload.order);
    writer.u64(payload.quantity);
    writer.i64(payload.price);
    return writer.take();
}

std::vector<std::byte> encode(const OrderCancel& payload) {
    ByteWriter writer(sizeof(OrderCancel));
    writer.u64(payload.order);
    writer.u64(payload.quantity);
    return writer.take();
}

std::vector<std::byte> encode(const OrderCancelAck& payload) {
    ByteWriter writer(sizeof(OrderCancelAck));
    writer.u64(payload.order);
    return writer.take();
}

std::vector<std::byte> encode(const Decision& payload) {
    ByteWriter writer(sizeof(Decision));
    writer.u32(payload.strategy);
    writer.u32(static_cast<std::uint32_t>(payload.action));
    writer.u64(payload.order);
    writer.i64(payload.price);
    writer.u64(payload.quantity);
    writer.u64(payload.inputs_hash);
    return writer.take();
}

std::vector<std::byte> encode(const TimerPayload& payload) {
    ByteWriter writer(sizeof(TimerPayload));
    writer.u64(payload.timer_id);
    return writer.take();
}

Result<Payload> decode_payload(SchemaId schema, std::span<const std::byte> bytes) {
    ByteReader reader(bytes);

    switch (schema) {
        case SchemaId::book_add: {
            CHRONOS_TRY(const auto instrument, reader.u32());
            CHRONOS_TRY(const auto side_raw, reader.u8());
            CHRONOS_TRY(const auto side, decode_side(side_raw));
            CHRONOS_TRY(const auto price, reader.i64());
            CHRONOS_TRY(const auto quantity, reader.u64());
            CHRONOS_TRY(const auto level_hint, reader.u64());
            return Payload{BookAdd{instrument, side, price, quantity, level_hint}};
        }
        case SchemaId::book_update: {
            CHRONOS_TRY(const auto instrument, reader.u32());
            CHRONOS_TRY(const auto side_raw, reader.u8());
            CHRONOS_TRY(const auto side, decode_side(side_raw));
            CHRONOS_TRY(const auto price, reader.i64());
            CHRONOS_TRY(const auto quantity, reader.u64());
            return Payload{BookUpdate{instrument, side, price, quantity}};
        }
        case SchemaId::book_delete: {
            CHRONOS_TRY(const auto instrument, reader.u32());
            CHRONOS_TRY(const auto side_raw, reader.u8());
            CHRONOS_TRY(const auto side, decode_side(side_raw));
            CHRONOS_TRY(const auto price, reader.i64());
            return Payload{BookDelete{instrument, side, price}};
        }
        case SchemaId::trade: {
            CHRONOS_TRY(const auto instrument, reader.u32());
            CHRONOS_TRY(const auto price, reader.i64());
            CHRONOS_TRY(const auto quantity, reader.u64());
            CHRONOS_TRY(const auto aggressor_raw, reader.u8());
            CHRONOS_TRY(const auto aggressor, decode_side(aggressor_raw));
            return Payload{Trade{instrument, price, quantity, aggressor}};
        }
        case SchemaId::order_new: {
            CHRONOS_TRY(const auto order, reader.u64());
            CHRONOS_TRY(const auto instrument, reader.u32());
            CHRONOS_TRY(const auto side_raw, reader.u8());
            CHRONOS_TRY(const auto side, decode_side(side_raw));
            CHRONOS_TRY(const auto price, reader.i64());
            CHRONOS_TRY(const auto quantity, reader.u64());
            return Payload{OrderNew{order, instrument, side, price, quantity}};
        }
        case SchemaId::order_ack: {
            CHRONOS_TRY(const auto order, reader.u64());
            CHRONOS_TRY(const auto venue_order, reader.u64());
            return Payload{OrderAck{order, venue_order}};
        }
        case SchemaId::order_fill: {
            CHRONOS_TRY(const auto order, reader.u64());
            CHRONOS_TRY(const auto quantity, reader.u64());
            CHRONOS_TRY(const auto price, reader.i64());
            return Payload{OrderFill{order, quantity, price}};
        }
        case SchemaId::order_cancel: {
            CHRONOS_TRY(const auto order, reader.u64());
            CHRONOS_TRY(const auto quantity, reader.u64());
            return Payload{OrderCancel{order, quantity}};
        }
        case SchemaId::order_cancel_ack: {
            CHRONOS_TRY(const auto order, reader.u64());
            return Payload{OrderCancelAck{order}};
        }
        case SchemaId::decision: {
            CHRONOS_TRY(const auto strategy, reader.u32());
            CHRONOS_TRY(const auto action_raw, reader.u32());
            CHRONOS_TRY(const auto order, reader.u64());
            CHRONOS_TRY(const auto price, reader.i64());
            CHRONOS_TRY(const auto quantity, reader.u64());
            CHRONOS_TRY(const auto inputs_hash, reader.u64());
            if (action_raw > static_cast<std::uint32_t>(Action::hold)) {
                return Error{Status::corrupt_data, "invalid decision action"};
            }
            return Payload{Decision{strategy, static_cast<Action>(action_raw), order, price,
                                    quantity, inputs_hash}};
        }
        case SchemaId::timer: {
            CHRONOS_TRY(const auto timer_id, reader.u64());
            return Payload{TimerPayload{timer_id}};
        }
        case SchemaId::none:
        default:
            // Vendor or future schema: pass through untouched, by design.
            return Payload{std::monostate{}};
    }
}

}  // namespace chronos
