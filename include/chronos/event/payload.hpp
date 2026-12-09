// event/payload.hpp
// =================
//
// The payload schemas CHRONOS ships with, and their wire encoding.
//
// Why fixed-layout binary instead of JSON or protobuf?
//   * capture rate: a JSON encoder allocates and formats on the capture path,
//     which is precisely where the framework must not perturb latency;
//   * determinism: fixed offsets mean a byte-for-byte golden file can pin the
//     format in tests;
//   * zero dependencies: the core stays linkable into a trading process with no
//     protobuf, flatbuffers or JSON runtime.
//
// Every schema is versioned by *adding* rather than mutating: a new field goes
// at the end, unknown trailing bytes are ignored by decoders, and the length
// check is `>= expected` for forward compatibility. A decoder that sees a
// payload shorter than its minimum returns `Status::corrupt_data`.
//
// Unknown schemas are not an error: the ledger is a container, and an adapter
// may store vendor payloads CHRONOS does not interpret. `decode_payload`
// returns `std::monostate` for those and the replay engine passes them through
// untouched.

#pragma once

#include <cstdint>
#include <span>
#include <variant>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/event.hpp"

namespace chronos {

/// Aggressor side of a trade, or the side an order rests on.
enum class Side : std::uint8_t {
    bid = 0,
    ask = 1,
    unknown = 2,
};

[[nodiscard]] std::string_view to_string(Side side) noexcept;

/// A price level appears (or grows) in the book.
struct BookAdd {
    InstrumentId instrument{0};
    Side side{Side::bid};
    std::int64_t price{0}; ///< Integer ticks of the venue's price grid; never a float.
    std::uint64_t quantity{0};
    std::uint64_t level_hint{0}; ///< Venue's level index, if published.
};

/// A price level's quantity changes in place.
struct BookUpdate {
    InstrumentId instrument{0};
    Side side{Side::bid};
    std::int64_t price{0};
    std::uint64_t quantity{0};
};

/// A price level is removed.
struct BookDelete {
    InstrumentId instrument{0};
    Side side{Side::bid};
    std::int64_t price{0};
};

/// An execution printed by the venue.
struct Trade {
    InstrumentId instrument{0};
    std::int64_t price{0};
    std::uint64_t quantity{0};
    Side aggressor{Side::unknown};
};

/// The strategy submits a new order.
struct OrderNew {
    OrderId order{0};
    InstrumentId instrument{0};
    Side side{Side::bid};
    std::int64_t price{0};
    std::uint64_t quantity{0};
};

/// The venue acknowledges an order.
struct OrderAck {
    OrderId order{0};
    std::uint64_t venue_order{0};
};

/// The venue reports a (partial) fill.
struct OrderFill {
    OrderId order{0};
    std::uint64_t quantity{0};
    std::int64_t price{0};
};

/// The strategy requests cancellation.
struct OrderCancel {
    OrderId order{0};
    std::uint64_t quantity{0}; ///< Leaved quantity to cancel (0 = all).
};

/// The venue confirms cancellation.
struct OrderCancelAck {
    OrderId order{0};
};

/// What a strategy reacted with. This is the record the verifier uses to ask
/// "did the strategy act on information it could not yet have had?".
enum class Action : std::uint32_t {
    none = 0,
    submit = 1,
    cancel = 2,
    replace = 3,
    hold = 4,
};

/// A decision point: the strategy observed state and chose an action.
///
/// `inputs_hash` is the strategy's own fingerprint of the information it
/// believed it was reacting to. Comparing it across two replays is how
/// CHRONOS distinguishes "the code is non-deterministic" from "the evidence
/// was different" (see doc/how-to/compare-runs.md).
struct Decision {
    StrategyId strategy{0};
    Action action{Action::hold};
    OrderId order{0};
    std::int64_t price{0};
    std::uint64_t quantity{0};
    std::uint64_t inputs_hash{0};
};

/// A replay timer fired.
struct TimerPayload {
    std::uint64_t timer_id{0};
};

/// Decoded payload; `std::monostate` means "opaque to CHRONOS".
using Payload = std::variant<std::monostate, BookAdd, BookUpdate, BookDelete, Trade, OrderNew,
                             OrderAck, OrderFill, OrderCancel, OrderCancelAck, Decision,
                             TimerPayload>;

// Encoding. Each returns bytes with no header: the ledger adds the event header.
[[nodiscard]] std::vector<std::byte> encode(const BookAdd& payload);
[[nodiscard]] std::vector<std::byte> encode(const BookUpdate& payload);
[[nodiscard]] std::vector<std::byte> encode(const BookDelete& payload);
[[nodiscard]] std::vector<std::byte> encode(const Trade& payload);
[[nodiscard]] std::vector<std::byte> encode(const OrderNew& payload);
[[nodiscard]] std::vector<std::byte> encode(const OrderAck& payload);
[[nodiscard]] std::vector<std::byte> encode(const OrderFill& payload);
[[nodiscard]] std::vector<std::byte> encode(const OrderCancel& payload);
[[nodiscard]] std::vector<std::byte> encode(const OrderCancelAck& payload);
[[nodiscard]] std::vector<std::byte> encode(const Decision& payload);
[[nodiscard]] std::vector<std::byte> encode(const TimerPayload& payload);

/// Decode according to `schema`. Opaque schemas decode to `std::monostate`.
[[nodiscard]] Result<Payload> decode_payload(SchemaId schema, std::span<const std::byte> bytes);

}  // namespace chronos
