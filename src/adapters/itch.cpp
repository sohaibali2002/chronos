// adapters/itch.cpp -- NASDAQ TotalView-ITCH 5.0 ingestion.
//
// Two layers, kept apart on purpose:
//   * `parse_itch` is the framing layer: length prefixes, MoldUDP64 packets,
//     corruption detection. It knows nothing about books.
//   * `ItchParser` is the semantic layer: message type -> book and trade events.
//
// The split matters because the two kinds of problem are different. Damaged
// framing means "stop, the bytes are not interpretable". A well-framed message
// with no live order reference means "the capture is incomplete here" -- that is
// counted and named, and the import continues.

#include "chronos/adapters/itch.hpp"

#include <algorithm>
#include <map>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "chronos/event/payload.hpp"

namespace chronos {
namespace {

// ---------------------------------------------------------------------------
// Big-endian field access
// ---------------------------------------------------------------------------
//
// ITCH is big-endian on the wire; `ByteReader` in core/codec.hpp is
// little-endian because that is what the ledger format uses. Reusing it here
// would silently byte-swap every price, so these four helpers stay local.

[[nodiscard]] std::uint16_t be16(const std::byte* p) noexcept {
    return static_cast<std::uint16_t>((std::to_integer<std::uint16_t>(p[0]) << 8) |
                                      std::to_integer<std::uint16_t>(p[1]));
}

[[nodiscard]] std::uint32_t be32(const std::byte* p) noexcept {
    return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0])) << 24) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])) << 16) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2])) << 8) |
           static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[3]));
}

[[nodiscard]] std::uint64_t be48(const std::byte* p) noexcept {
    std::uint64_t value = 0;
    for (int i = 0; i < 6; ++i) {
        value = (value << 8) | std::to_integer<std::uint8_t>(p[i]);
    }
    return value;
}

[[nodiscard]] std::uint64_t be64(const std::byte* p) noexcept {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value = (value << 8) | std::to_integer<std::uint8_t>(p[i]);
    }
    return value;
}

// ---------------------------------------------------------------------------
// Book state
// ---------------------------------------------------------------------------

/// Identity of one side of one price level.
struct LevelKey {
    InstrumentId instrument{0};
    Side side{Side::bid};
    std::int64_t price{0};

    friend bool operator<(const LevelKey& a, const LevelKey& b) noexcept {
        if (a.instrument != b.instrument) return a.instrument < b.instrument;
        if (a.side != b.side) return a.side < b.side;
        return a.price < b.price;
    }
};

/// One live order reference exactly as the wire described it. `shares` is the
/// resting remainder, decremented by executions and cancels.
struct TrackedOrder {
    InstrumentId instrument{0};
    Side side{Side::bid};
    std::int64_t price{0};
    std::uint64_t shares{0};
};

[[nodiscard]] Side side_of(std::byte raw) noexcept {
    const char c = static_cast<char>(raw);
    if (c == 'B') return Side::bid;
    if (c == 'S') return Side::ask;
    return Side::unknown;
}

/// The side that took liquidity, given the side of the resting order.
[[nodiscard]] Side aggressor_against(Side resting) noexcept {
    if (resting == Side::bid) return Side::ask;
    if (resting == Side::ask) return Side::bid;
    return Side::unknown;
}

// ---------------------------------------------------------------------------
// The semantic layer
// ---------------------------------------------------------------------------
//
// One instance per capture. State is exactly what the wire implies: live order
// references and per-level totals. Nothing is pre-seeded; an unknown reference
// is an evidence defect, never a guess.

class ItchParser {
public:
    ItchParser(const ItchConfig& config, ImportedTrace& trace, ClockDomainId domain)
        : config_(config), trace_(trace), domain_(domain) {
        trace_.report.adapter = "itch";
        orders_.reserve(1024);
    }

    // -- record accounting ---------------------------------------------------
    //
    // One *record* is one message the framing layer handed over. Each record is
    // exactly one of: produced N events (N >= 1, extras counted), skipped by
    // design, or rejected. `end_record` closes the books on it, which is what
    // makes `records_seen + extra == emitted + skipped + rejected` checkable.

    void begin_record() noexcept {
        message_events_ = 0;
        record_rejected_ = false;
    }

    void end_record() {
        if (message_events_ == 0) {
            if (!record_rejected_) ++trace_.report.skipped;
        } else if (message_events_ > 1) {
            trace_.report.extra_events_from_one_record += message_events_ - 1;
        }
    }

    [[nodiscard]] Status on_message(std::span<const std::byte> body, std::uint64_t sequence);

    void finish() {
        trace_.report.note(config_.mold_udp64
                               ? "framing=mold_udp64 (sequence numbers come from the transport)"
                               : "framing=plain (the wire carries no sequence; gap detection "
                                 "has no input and will report nothing)");
        trace_.report.note(
            "projection=level_aggregate (book events carry level totals derived from the "
            "order-level messages, not a quantity the venue published)");
        trace_.report.note("price_scale=1e-" + std::to_string(config_.price_decimals) +
                           " (prices are stored unscaled, on the venue's integer grid)");
    }

private:
    [[nodiscard]] Status emit(SchemaId schema, std::uint64_t sequence, std::uint64_t ticks,
                              std::vector<std::byte> payload);
    [[nodiscard]] Status emit_level(const LevelKey& key, std::uint64_t before,
                                    std::uint64_t after, std::uint64_t sequence,
                                    std::uint64_t ticks);
    void reject(std::string reason);

    Status on_add(std::span<const std::byte> body, std::uint64_t sequence);
    Status on_execute(std::span<const std::byte> body, std::uint64_t sequence, bool with_price);
    Status on_cancel(std::span<const std::byte> body, std::uint64_t sequence);
    Status on_delete(std::span<const std::byte> body, std::uint64_t sequence);
    Status on_trade(std::span<const std::byte> body, std::uint64_t sequence);
    Status on_replace(std::span<const std::byte> body, std::uint64_t sequence);

    /// Reduce a tracked order's resting quantity and adjust its level.
    Status consume(TrackedOrder& order, std::uint64_t shares, std::uint64_t sequence,
                   std::uint64_t ticks);
    /// Remove an order's whole resting quantity from its level.
    Status consume_remove(const TrackedOrder& order, std::uint64_t sequence, std::uint64_t ticks);

    const ItchConfig& config_;
    ImportedTrace& trace_;
    ClockDomainId domain_;
    std::unordered_map<std::uint64_t, TrackedOrder> orders_;
    std::map<LevelKey, std::uint64_t> levels_;
    std::uint64_t message_events_{0};
    bool record_rejected_{false};
};

/// A record was structurally unusable: the capture is incomplete or out of
/// order here. Counted, named, and the parse continues -- an incomplete capture
/// is still evidence, and stopping would hide the part that *was* readable.
/// `record_rejected_` lets `end_record` file the record under `rejected`
/// instead of `skipped`, which is the difference between "no event by design"
/// and "no event because the bytes did not add up".
void ItchParser::reject(std::string reason) {
    ++trace_.report.rejected;
    record_rejected_ = true;
    trace_.report.note(std::move(reason));
}

/// The one place an event is born.
///
/// Every payload field came off the wire, so the event is `observed`. The one
/// derived number -- a level total -- is a documented projection (declared in
/// the manifest and in this file's header), not a provenance defect: the
/// quality flags describe where the event came from, and it came from the wire.
///
/// The interval is resolved through the clock registry rather than computed
/// inline, so the trace's time semantics (resolution, uncertainty, calibration)
/// live in exactly one place and are identical for every event.
Status ItchParser::emit(SchemaId schema, std::uint64_t sequence, std::uint64_t ticks,
                        std::vector<std::byte> payload) {
    EventHeader header;
    header.stream = config_.stream;
    header.source = config_.source;
    // Real only under MoldUDP64 framing; `kNoSequence` otherwise, which the
    // verifier reads as "gap detection has no input" rather than "no gaps".
    header.source_sequence = sequence;
    header.schema = schema;
    header.quality = Quality::observed;
    header.clock_domain = domain_;
    header.raw_ticks = static_cast<Ticks>(ticks);

    auto interval = trace_.clocks.interval_of(ClockObservation{domain_, header.raw_ticks, 0});
    if (!interval.has_value()) return interval.error().code;

    trace_.events.emplace_back(header, interval.value(), std::move(payload));
    ++trace_.report.events_emitted;
    ++message_events_;
    return Status::ok;
}

/// The level changed from `before` to `after`: pick the truthful payload.
///
/// The three cases are not cosmetic. `book_add` states "this level appeared";
/// emitting it when the level already held liquidity would be a false claim
/// about the book, and downstream verification compares book *states*. Same for
/// `book_delete` versus a mere decrease. A no-op (a replace that nets to the
/// same total) emits nothing: recording it would fabricate an observation.
Status ItchParser::emit_level(const LevelKey& key, std::uint64_t before, std::uint64_t after,
                              std::uint64_t sequence, std::uint64_t ticks) {
    if (before == after) return Status::ok;  // the level did not move; nothing to record

    if (after == 0) {
        // The last share left: the level ceases to exist.
        BookDelete payload;
        payload.instrument = key.instrument;
        payload.side = key.side;
        payload.price = key.price;
        return emit(SchemaId::book_delete, sequence, ticks, encode(payload));
    }
    if (before == 0) {
        // The first share arrived: the level comes into existence.
        BookAdd payload;
        payload.instrument = key.instrument;
        payload.side = key.side;
        payload.price = key.price;
        payload.quantity = after;
        // ITCH publishes no level index: 0 means "the venue did not say".
        payload.level_hint = 0;
        return emit(SchemaId::book_add, sequence, ticks, encode(payload));
    }
    // Level exists before and after: a quantity change, nothing more.
    BookUpdate payload;
    payload.instrument = key.instrument;
    payload.side = key.side;
    payload.price = key.price;
    payload.quantity = after;
    return emit(SchemaId::book_update, sequence, ticks, encode(payload));
}

/// Reduce a tracked order by `shares` (an execution or a cancel) and move its
/// level total by the same amount.
///
/// The level total is derived by arithmetic on tracked orders, which is why an
/// over-large execution is a rejection and not a clamp: subtracting more than
/// the order holds would silently invent negative liquidity.
Status ItchParser::consume(TrackedOrder& order, std::uint64_t shares, std::uint64_t sequence,
                           std::uint64_t ticks) {
    if (shares > order.shares) {
        reject("execution or cancel larger than the resting quantity");
        return Status::ok;
    }
    const LevelKey key{order.instrument, order.side, order.price};
    const auto found = levels_.find(key);
    const std::uint64_t before = found == levels_.end() ? 0 : found->second;

    order.shares -= shares;
    const std::uint64_t after = before >= shares ? before - shares : 0;
    if (after == 0) {
        levels_.erase(key);  // an empty level is removed, not stored as zero
    } else {
        levels_[key] = after;
    }
    return emit_level(key, before, after, sequence, ticks);
}

/// Remove an order's whole resting quantity (a delete or the old leg of a
/// replace). Same arithmetic as `consume`, applied to everything the order had.
Status ItchParser::consume_remove(const TrackedOrder& order, std::uint64_t sequence,
                                  std::uint64_t ticks) {
    const LevelKey key{order.instrument, order.side, order.price};
    const auto found = levels_.find(key);
    const std::uint64_t before = found == levels_.end() ? 0 : found->second;
    const std::uint64_t after = before >= order.shares ? before - order.shares : 0;
    if (after == 0) {
        levels_.erase(key);
    } else {
        levels_[key] = after;
    }
    return emit_level(key, before, after, sequence, ticks);
}

/// 'A' / 'F' -- Add Order. One order arrives at a price; the *level* total grows
/// by the same amount, and only the level is published as an event.
///
/// Offsets are from the ITCH 5.0 specification: type 0, stock locate 1-2,
/// tracking 3-4, timestamp 5-10, order ref 11-18, side 19, shares 20-23,
/// stock 24-31, price 32-35 ('F' appends a 4-byte attribution).
Status ItchParser::on_add(std::span<const std::byte> body, std::uint64_t sequence) {
    const std::uint16_t locate = be16(body.data() + 1);
    const std::uint64_t ticks = be48(body.data() + 5);
    const std::uint64_t reference = be64(body.data() + 11);
    const Side side = side_of(body[19]);
    const std::uint32_t shares = be32(body.data() + 20);
    const std::uint32_t price = be32(body.data() + 32);

    // Both rejections below are evidence defects, not framing damage: the bytes
    // are fine, the capture is missing the other side of the story. Counted and
    // named; the parse continues.
    if (side == Side::unknown) {
        reject("add order with an unknown side indicator");
        return Status::ok;
    }
    if (orders_.find(reference) != orders_.end()) {
        reject("add order for an order reference that is already live");
        return Status::ok;
    }
    // The memory bound is a correctness guard, not a resource limit: exceeding
    // it almost always means the framing was guessed wrong and random bytes are
    // being read as order references. Fail loudly rather than drift.
    if (orders_.size() >= config_.max_tracked_orders) {
        return Status::out_of_range;
    }

    const LevelKey key{locate, side, static_cast<std::int64_t>(price)};
    const auto level = levels_.find(key);
    const std::uint64_t before = level == levels_.end() ? 0 : level->second;
    const std::uint64_t after = before + shares;
    levels_[key] = after;

    orders_.emplace(reference,
                    TrackedOrder{locate, side, static_cast<std::int64_t>(price), shares});
    return emit_level(key, before, after, sequence, ticks);
}

/// 'E' / 'C' -- Order Executed. One wire message, two facts: liquidity left the
/// book, and (when printable) a trade printed. Both are emitted, book first, so
/// a replay sees the level move before the print lands on the tape.
///
/// Offsets: type 0, locate 1-2, tracking 3-4, timestamp 5-10, order ref 11-18,
/// shares 19-22, match number 23-30; 'C' appends Printable (31) and Execution
/// Price (32-35).
Status ItchParser::on_execute(std::span<const std::byte> body, std::uint64_t sequence,
                              bool with_price) {
    const std::uint64_t ticks = be48(body.data() + 5);
    const std::uint64_t reference = be64(body.data() + 11);
    const std::uint32_t executed = be32(body.data() + 19);
    // Printable = 'N' means the trade is not publicly disseminated. It still
    // happened and still consumed the order, but it must not be printed.
    const bool printable = with_price ? static_cast<char>(body[31]) != 'N' : true;
    const std::uint32_t wire_price = with_price ? be32(body.data() + 32) : 0;

    const auto found = orders_.find(reference);
    if (found == orders_.end()) {
        reject("execution for an order reference that is not live");
        return Status::ok;
    }
    TrackedOrder& order = found->second;
    if (executed > order.shares) {
        reject("execution larger than the resting quantity");
        return Status::ok;
    }

    // 'C' carries an execution price (price improvement); 'E' does not, and the
    // resting order's price is then the only truthful value available. Guessing
    // "probably traded at the mid" would invent a fact.
    const std::int64_t trade_price =
        with_price ? static_cast<std::int64_t>(wire_price) : order.price;
    // A resting bid was hit by a seller, and vice versa: the other side is the
    // aggressor. Captured, not assumed from order flow later.
    const Side aggressor = aggressor_against(order.side);
    const InstrumentId instrument = order.instrument;

    const Status status = consume(order, executed, sequence, ticks);
    if (status != Status::ok) return status;

    // The book change already went out; the print is the second fact. A
    // non-printable execution gets no `trade` event: it is real, but it is not
    // on the public tape, and pretending otherwise would fabricate evidence.
    if (!printable) {
        trace_.report.note("non-printable execution applied to the book, not printed");
        return Status::ok;
    }

    Trade trade;
    trade.instrument = instrument;
    trade.price = trade_price;
    trade.quantity = executed;
    trade.aggressor = aggressor;
    return emit(SchemaId::trade, sequence, ticks, encode(trade));
}

/// 'X' -- Order Cancel, partial by nature: the message carries the cancelled
/// quantity, and the order survives with whatever is left.
Status ItchParser::on_cancel(std::span<const std::byte> body, std::uint64_t sequence) {
    const std::uint64_t ticks = be48(body.data() + 5);
    const std::uint64_t reference = be64(body.data() + 11);
    const std::uint32_t cancelled = be32(body.data() + 19);

    const auto found = orders_.find(reference);
    if (found == orders_.end()) {
        reject("cancel for an order reference that is not live");
        return Status::ok;
    }
    const Status status = consume(found->second, cancelled, sequence, ticks);
    if (status != Status::ok) return status;
    if (found->second.shares == 0) orders_.erase(found);
    return Status::ok;
}

/// 'D' -- Order Delete: the whole order leaves, unlike 'X' which removes part.
Status ItchParser::on_delete(std::span<const std::byte> body, std::uint64_t sequence) {
    const std::uint64_t ticks = be48(body.data() + 5);
    const std::uint64_t reference = be64(body.data() + 11);

    const auto found = orders_.find(reference);
    if (found == orders_.end()) {
        reject("delete for an order reference that is not live");
        return Status::ok;
    }
    // Copied before erasing: `consume_remove` reads the order's price and size.
    const TrackedOrder order = found->second;
    orders_.erase(found);
    return consume_remove(order, sequence, ticks);
}

/// 'P' -- Trade (non-order message). Unlike an execution, this print did not
/// necessarily consume displayed liquidity.
Status ItchParser::on_trade(std::span<const std::byte> body, std::uint64_t sequence) {
    const std::uint64_t ticks = be48(body.data() + 5);
    const std::uint64_t reference = be64(body.data() + 11);
    const Side side = side_of(body[19]);
    const std::uint32_t shares = be32(body.data() + 20);
    const std::uint32_t price = be32(body.data() + 32);

    // Reference 0 means the print came from a non-displayed order and the book
    // is unaffected; when it does name a tracked order, that resting liquidity
    // leaves the book as well, and the book event is emitted first.
    const auto found = orders_.find(reference);
    if (found != orders_.end()) {
        const Status status = consume(found->second, shares, sequence, ticks);
        if (status != Status::ok) return status;
        if (found->second.shares == 0) orders_.erase(found);
    }

    Trade trade;
    trade.instrument = be16(body.data() + 1);
    trade.price = static_cast<std::int64_t>(price);
    trade.quantity = shares;
    // The indicator is the side of the non-displayed order, which is the side
    // that crossed the spread: the aggressor.
    trade.aggressor = side;
    return emit(SchemaId::trade, sequence, ticks, encode(trade));
}

/// 'U' -- Order Replace: the venue retires one order reference and creates
/// another, possibly at a different price, in one atomic operation.
///
/// Atomicity is the whole subtlety. The level must be updated *net*: writing
/// the removal and the insertion as two events would publish an intermediate
/// book state that never existed on the wire -- a fabricated observation that
/// downstream verification would happily compare against.
Status ItchParser::on_replace(std::span<const std::byte> body, std::uint64_t sequence) {
    const std::uint64_t ticks = be48(body.data() + 5);
    const std::uint64_t old_reference = be64(body.data() + 11);
    const std::uint64_t new_reference = be64(body.data() + 19);
    const std::uint32_t shares = be32(body.data() + 27);
    const std::uint32_t price = be32(body.data() + 31);

    const auto found = orders_.find(old_reference);
    if (found == orders_.end()) {
        reject("replace for an order reference that is not live");
        return Status::ok;
    }
    if (orders_.find(new_reference) != orders_.end()) {
        reject("replace reuses a live order reference");
        return Status::ok;
    }
    if (orders_.size() >= config_.max_tracked_orders) return Status::out_of_range;

    const TrackedOrder previous = found->second;
    orders_.erase(found);
    orders_.emplace(new_reference, TrackedOrder{previous.instrument, previous.side,
                                                static_cast<std::int64_t>(price), shares});

    const LevelKey old_key{previous.instrument, previous.side, previous.price};
    const LevelKey new_key{previous.instrument, previous.side, static_cast<std::int64_t>(price)};

    const auto old_entry = levels_.find(old_key);
    const std::uint64_t old_before = old_entry == levels_.end() ? 0 : old_entry->second;
    const auto new_entry = levels_.find(new_key);
    const std::uint64_t new_before = new_entry == levels_.end() ? 0 : new_entry->second;

    if (old_key.instrument == new_key.instrument && old_key.side == new_key.side &&
        old_key.price == new_key.price) {
        // Same level: one net update, or nothing when the total is unchanged.
        const std::uint64_t after = old_before - previous.shares + shares;
        if (after == 0) {
            levels_.erase(old_key);
        } else {
            levels_[old_key] = after;
        }
        return emit_level(old_key, old_before, after, sequence, ticks);
    }

    // Different levels: the old one may empty (delete) and the new one may be
    // born (add), or both may merely change. Each level gets its own event.
    const std::uint64_t old_after = old_before - previous.shares;
    if (old_after == 0) {
        levels_.erase(old_key);
    } else {
        levels_[old_key] = old_after;
    }
    const std::uint64_t new_after = new_before + shares;
    levels_[new_key] = new_after;

    const Status removed = emit_level(old_key, old_before, old_after, sequence, ticks);
    if (removed != Status::ok) return removed;
    return emit_level(new_key, new_before, new_after, sequence, ticks);
}

/// Dispatch one message by its type byte.
///
/// This is the semantic layer's only entry point, and it owns the accounting:
/// `records_seen` and `by_type` are updated here so *every* record is counted,
/// including the ones that produce no event.
Status ItchParser::on_message(std::span<const std::byte> body, std::uint64_t sequence) {
    if (body.empty()) {
        // A zero-length element in a MoldUDP64 packet is a keep-alive, not a
        // message; it is not counted in `records_seen` because it is not one.
        trace_.report.note("zero-length transport element skipped");
        return Status::ok;
    }

    const char type = static_cast<char>(body[0]);
    ++trace_.report.records_seen;
    ++trace_.report.by_type[std::string(1, type)];

    // Exact size per message type: ITCH 5.0 has one layout per type, so a
    // mismatch is corruption (something shifted or the framing was guessed
    // wrong), not an unknown variant. Falling through to the error at the
    // bottom keeps every `case` a one-line dispatch.
    const auto sized = [&](std::size_t expected) { return body.size() == expected; };

    switch (type) {
        case 'A':
            if (!sized(36)) break;
            return on_add(body, sequence);
        case 'F':
            if (!sized(40)) break;
            return on_add(body, sequence);
        case 'E':
            if (!sized(31)) break;
            return on_execute(body, sequence, false);
        case 'C':
            if (!sized(36)) break;
            return on_execute(body, sequence, true);
        case 'X':
            if (!sized(23)) break;
            return on_cancel(body, sequence);
        case 'D':
            if (!sized(19)) break;
            return on_delete(body, sequence);
        case 'P':
            if (!sized(44)) break;
            return on_trade(body, sequence);
        case 'U':
            if (!sized(35)) break;
            return on_replace(body, sequence);
        default:
            // Not modelled by CHRONOS: system event, stock directory, MWCB,
            // Reg SHO, LULD, cross trades, ... Counted in `by_type`, skipped.
            return Status::ok;
    }

    return Status::corrupt_data;  // `handle` turns this into a named, located error
}

// ---------------------------------------------------------------------------
// The framing layer
// ---------------------------------------------------------------------------

/// Run one message through the semantics and close its accounting.
///
/// The error names the byte and the message: an operator fixing a capture needs
/// "type 'A' with 35 bytes at byte 4096", not "parse failed".
Result<bool> handle(ItchParser& parser, std::span<const std::byte> body, std::uint64_t sequence,
                    std::size_t offset) {
    parser.begin_record();
    const Status status = parser.on_message(body, sequence);
    if (status != Status::ok) {
        const std::string type =
            body.empty() ? std::string("?") : std::string(1, static_cast<char>(body[0]));
        return Error{status, "ITCH message type '" + type + "' (" + std::to_string(body.size()) +
                                 " bytes) at byte " + std::to_string(offset) + " is unusable"};
    }
    parser.end_record();
    return true;
}

/// Nasdaq's plain file format: [u16 length][body] repeated. No sequence number
/// exists on the wire, so every event carries `kNoSequence`.
Result<bool> read_plain(std::span<const std::byte> bytes, ItchParser& parser) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        if (bytes.size() - offset < 2) {
            return Error{Status::corrupt_data,
                         "truncated length prefix at byte " + std::to_string(offset)};
        }
        const std::uint16_t length = be16(bytes.data() + offset);
        const std::size_t body_offset = offset + 2;
        if (bytes.size() - body_offset < length) {
            return Error{Status::corrupt_data,
                         "message at byte " + std::to_string(offset) + " declares " +
                             std::to_string(length) + " bytes, " +
                             std::to_string(bytes.size() - body_offset) + " available"};
        }
        auto step = handle(parser, bytes.subspan(body_offset, length), kNoSequence, offset);
        if (!step.has_value()) return step.error();
        offset = body_offset + length;
    }
    return true;
}

/// MoldUDP64: [session 10][sequence u64][count u16] then `count` elements of
/// [u16 length][body]. The sequence number belongs to the *first* element of the
/// packet; each following element is the previous + 1, which is what makes the
/// contract's gap detection meaningful.
Result<bool> read_mold_udp64(std::span<const std::byte> bytes, ItchParser& parser) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        if (bytes.size() - offset < 20) {
            return Error{Status::corrupt_data,
                         "truncated MoldUDP64 header at byte " + std::to_string(offset)};
        }
        const std::uint64_t sequence = be64(bytes.data() + offset + 10);
        const std::uint16_t count = be16(bytes.data() + offset + 18);
        offset += 20;

        for (std::uint16_t index = 0; index < count; ++index) {
            if (bytes.size() - offset < 2) {
                return Error{Status::corrupt_data,
                             "truncated MoldUDP64 element at byte " + std::to_string(offset)};
            }
            const std::uint16_t length = be16(bytes.data() + offset);
            const std::size_t body_offset = offset + 2;
            if (bytes.size() - body_offset < length) {
                return Error{Status::corrupt_data,
                             "MoldUDP64 element at byte " + std::to_string(offset) +
                                 " declares " + std::to_string(length) + " bytes, " +
                                 std::to_string(bytes.size() - body_offset) + " available"};
            }
            auto step = handle(parser, bytes.subspan(body_offset, length), sequence + index,
                               offset);
            if (!step.has_value()) return step.error();
            offset = body_offset + length;
        }
    }
    return true;
}

}  // namespace

Result<ImportedTrace> parse_itch(std::span<const std::byte> bytes, const ItchConfig& config) {
    ImportedTrace trace;

    // One tape clock: 1 ns resolution is what the 6-byte field provides; the
    // calibration maps tick 0 onto the caller's day start. There is no second
    // calibration, because ITCH has no second time source to disagree with.
    auto domain = trace.clocks.add("itch-tape", 1, config.tape_uncertainty_ns);
    if (!domain.has_value()) return domain.error();

    ClockCalibration calibration;
    calibration.id = 1;
    calibration.anchor_ticks = 0;
    calibration.anchor_ref_ns = config.day_start_ns;
    // The declared uncertainty is the domain's floor; repeating it here would
    // add it to every interval twice.
    calibration.uncertainty_ns = 0;
    ClockDomain* clock = trace.clocks.find(domain.value());
    if (clock == nullptr) return Error{Status::not_found, "itch-tape domain disappeared"};
    clock->add_calibration(calibration);

    ItchParser parser(config, trace, domain.value());
    auto framed = config.mold_udp64 ? read_mold_udp64(bytes, parser) : read_plain(bytes, parser);
    if (!framed.has_value()) {
        // The trace is not returned: a partial parse is not evidence, and
        // handing one back invites a caller to use it.
        return framed.error();
    }
    parser.finish();
    return trace;
}

Status import_itch(std::span<const std::byte> bytes, const ItchConfig& config,
                   const std::filesystem::path& out_path, Manifest* provenance,
                   ImportReport* report) {
    auto parsed = parse_itch(bytes, config);
    if (!parsed.has_value()) return parsed.error().code;

    const Status written =
        write_imported_segment(parsed.value(), out_path, "itch", provenance);
    if (written != Status::ok) return written;

    if (report != nullptr) *report = parsed.value().report;
    return Status::ok;
}

}  // namespace chronos
