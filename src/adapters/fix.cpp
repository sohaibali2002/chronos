// adapters/fix.cpp -- FIX 4.4 session capture ingestion.
//
// Structure mirrors itch.cpp: `parse_fix` is framing + validation, `FixParser`
// is the message-type mapping. The one difference is that FIX is text, so the
// framing layer here also owns the three structural checks (BodyLength,
// CheckSum, duplicate tags) that make a text capture trustworthy at all.

#include "chronos/adapters/fix.hpp"

#include <cctype>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "chronos/core/checksum.hpp"
#include "chronos/event/payload.hpp"

namespace chronos {
namespace {

// ---------------------------------------------------------------------------
// Small parsing helpers
// ---------------------------------------------------------------------------

[[nodiscard]] bool all_digits(std::string_view text) noexcept {
    if (text.empty()) return false;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

/// Parse a run of decimal digits. Overflow is a rejection, not a wrap.
[[nodiscard]] std::optional<std::uint64_t> parse_u64(std::string_view text) noexcept {
    if (!all_digits(text)) return std::nullopt;
    std::uint64_t value = 0;
    for (char c : text) {
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) return std::nullopt;
        value = value * 10 + digit;
    }
    return value;
}

/// Exact decimal -> integer at `scale` decimal places.
///
/// Exact or nothing: 100.1234 at scale 4 is 1001234, 100.12345 is rejected when
/// the fifth digit is non-zero. Rounding would change the price the order
/// carried, which is the one thing an evidence tool must not do.
[[nodiscard]] std::optional<std::int64_t> parse_scaled(std::string_view text,
                                                       std::uint32_t scale) noexcept {
    if (text.empty()) return std::nullopt;

    bool negative = false;
    std::size_t position = 0;
    if (text[0] == '-') {
        negative = true;
        position = 1;
    }
    if (position == text.size()) return std::nullopt;

    std::uint64_t whole = 0;
    std::size_t digits_before = 0;
    while (position < text.size() && text[position] != '.') {
        if (text[position] < '0' || text[position] > '9') return std::nullopt;
        if (whole > (UINT64_MAX / 10) - 9) return std::nullopt;
        whole = whole * 10 + static_cast<std::uint64_t>(text[position] - '0');
        ++position;
        ++digits_before;
    }
    if (digits_before == 0) return std::nullopt;

    std::uint64_t fraction = 0;
    std::uint32_t digits_after = 0;
    if (position < text.size() && text[position] == '.') {
        ++position;
        while (position < text.size()) {
            if (text[position] < '0' || text[position] > '9') return std::nullopt;
            const auto digit = static_cast<std::uint64_t>(text[position] - '0');
            if (digits_after < scale) {
                fraction = fraction * 10 + digit;
                ++digits_after;
            } else if (digit != 0) {
                return std::nullopt;  // cannot be represented on this grid
            }
            ++position;
        }
    }
    while (digits_after < scale) {
        fraction *= 10;
        ++digits_after;
    }

    std::uint64_t factor = 1;
    for (std::uint32_t i = 0; i < scale; ++i) factor *= 10;

    if (whole > static_cast<std::uint64_t>(INT64_MAX) / factor) return std::nullopt;
    const std::uint64_t magnitude = whole * factor + fraction;
    if (magnitude > static_cast<std::uint64_t>(INT64_MAX)) return std::nullopt;
    const auto signed_value = static_cast<std::int64_t>(magnitude);
    return negative ? -signed_value : signed_value;
}

/// Days since 1970-01-01 for a proleptic Gregorian date (Hinnant's algorithm).
///
/// Written out rather than using `<chrono>` because the C++20 calendar library
/// is not available in every toolchain CHRONOS targets, and this is twenty lines
/// that can be tested directly.
[[nodiscard]] std::int64_t days_from_civil(std::int64_t year, std::uint32_t month,
                                           std::uint32_t day) noexcept {
    year -= month <= 2 ? 1 : 0;
    const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    const auto year_of_era = static_cast<std::uint32_t>(year - era * 400);
    // January and February belong to the previous year, so the month index is
    // shifted: March is 0, February is 11.
    const std::int64_t shifted_month = static_cast<std::int64_t>(month) + (month > 2 ? -3 : 9);
    const std::uint32_t day_of_year =
        static_cast<std::uint32_t>((153 * shifted_month + 2) / 5 + static_cast<std::int64_t>(day) - 1);
    const std::uint32_t day_of_era =
        year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + static_cast<std::int64_t>(day_of_era) - 719468;
}

/// "YYYYMMDD-HH:MM:SS" with an optional ".sss" -> UTC nanoseconds since epoch.
///
/// FIX 4.4 specifies milliseconds; some implementations append more, so up to
/// nine fractional digits are accepted and the remainder is truncated toward the
/// earlier instant, which is what the interval width already covers.
[[nodiscard]] std::optional<std::int64_t> parse_fix_time(std::string_view text) noexcept {
    if (text.size() < 17) return std::nullopt;
    if (text[8] != '-' || text[11] != ':' || text[14] != ':') return std::nullopt;
    if (!all_digits(text.substr(0, 8)) || !all_digits(text.substr(9, 2)) ||
        !all_digits(text.substr(12, 2)) || !all_digits(text.substr(15, 2))) {
        return std::nullopt;
    }

    const auto number = [&](std::size_t offset, std::size_t length) {
        std::int64_t value = 0;
        for (std::size_t i = 0; i < length; ++i) {
            value = value * 10 + (text[offset + i] - '0');
        }
        return value;
    };

    const std::int64_t year = number(0, 4);
    const std::int64_t month = number(4, 2);
    const std::int64_t day = number(6, 2);
    const std::int64_t hour = number(9, 2);
    const std::int64_t minute = number(12, 2);
    const std::int64_t second = number(15, 2);

    if (month < 1 || month > 12 || day < 1 || day > 31) return std::nullopt;
    if (hour > 23 || minute > 59 || second > 60) return std::nullopt;  // 60 = leap second

    std::int64_t nanos = 0;
    if (text.size() > 17 && text[17] == '.') {
        std::size_t index = 18;
        std::uint32_t digits = 0;
        while (index < text.size() && digits < 9) {
            if (text[index] < '0' || text[index] > '9') return std::nullopt;
            nanos = nanos * 10 + (text[index] - '0');
            ++digits;
            ++index;
        }
        if (index != text.size()) return std::nullopt;
        for (; digits < 9; ++digits) nanos *= 10;
    } else if (text.size() != 17) {
        return std::nullopt;
    }

    constexpr std::int64_t kSecondsPerDay = 86'400;
    const std::int64_t days = days_from_civil(year, static_cast<std::uint32_t>(month),
                                              static_cast<std::uint32_t>(day));
    const std::int64_t seconds = days * kSecondsPerDay + hour * 3600 + minute * 60 + second;
    return seconds * 1'000'000'000 + nanos;
}

// ---------------------------------------------------------------------------
// Message structure
// ---------------------------------------------------------------------------

/// One structurally valid FIX message: tag -> value, plus where it started.
struct FixMessage {
    std::map<int, std::string> tags;
    std::size_t offset{0};

    [[nodiscard]] const std::string* find(int tag) const noexcept {
        const auto it = tags.find(tag);
        return it == tags.end() ? nullptr : &it->second;
    }
    [[nodiscard]] std::string_view value_of(int tag) const noexcept {
        const std::string* found = find(tag);
        return found == nullptr ? std::string_view{} : std::string_view(*found);
    }
    [[nodiscard]] bool has(int tag) const noexcept { return tags.find(tag) != tags.end(); }
};

/// Split a buffer into records and validate each one's structure.
///
/// Records are separated by a blank line (`\n`, `\r\n`) or by the next
/// `8=FIX` marker after a complete message, whichever comes first. A capture
/// written by `tee` usually has the newlines; one written by a logger may not.
Result<bool> split_messages(std::span<const std::byte> bytes, std::vector<FixMessage>& out) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        // Skip line endings and NUL padding between records.
        while (offset < bytes.size()) {
            const char c = static_cast<char>(bytes[offset]);
            if (c == '\n' || c == '\r' || c == '\0') {
                ++offset;
            } else {
                break;
            }
        }
        if (offset >= bytes.size()) break;

        // The record starts here. Find its end: the first newline that follows a
        // complete message, or the end of the buffer.
        std::size_t end = offset;
        std::size_t newlines = 0;
        for (; end < bytes.size(); ++end) {
            const char c = static_cast<char>(bytes[end]);
            if (c == '\n' || c == '\r') {
                ++newlines;
                break;
            }
        }
        // A record without a trailing newline runs to the next "8=FIX" that
        // follows at least one "10=xxx" field; otherwise to the end of buffer.
        if (newlines == 0) {
            const std::string_view rest(reinterpret_cast<const char*>(bytes.data() + offset),
                                        bytes.size() - offset);
            const std::size_t checksum = rest.find("10=");
            if (checksum == std::string_view::npos) {
                end = bytes.size();
            } else {
                const std::size_t next = rest.find("8=FIX", checksum);
                end = next == std::string_view::npos ? bytes.size() : offset + next;
            }
        }

        const std::span<const std::byte> record = bytes.subspan(offset, end - offset);

        // Separator: SOH in real traffic; '|' accepted because it is the
        // convention in every FIX test capture and documentation example, and
        // a single record never mixes the two.
        const bool soh = std::find(record.begin(), record.end(), std::byte{0x01}) != record.end();
        const char separator = soh ? '\x01' : '|';

        const std::string_view text(reinterpret_cast<const char*>(record.data()), record.size());
        std::vector<std::pair<std::size_t, std::string>> fields;  // (offset, field)
        std::size_t start = 0;
        while (start <= text.size()) {
            std::size_t stop = text.find(separator, start);
            if (stop == std::string_view::npos) stop = text.size();
            if (stop > start) fields.emplace_back(start, std::string(text.substr(start, stop - start)));
            if (stop == text.size()) break;
            start = stop + 1;
        }
        if (fields.empty()) {
            offset = end;
            continue;
        }

        FixMessage message;
        message.offset = offset;
        std::size_t checksum_offset = 0;
        std::size_t body_start = 0;
        std::size_t declared_length = 0;
        std::optional<std::uint32_t> checksum_value;

        for (const auto& [field_offset, field] : fields) {
            const std::size_t equals = field.find('=');
            if (equals == std::string::npos || equals == 0) {
                return Error{Status::corrupt_data,
                             "FIX field without '=' at byte " +
                                 std::to_string(offset + field_offset)};
            }
            const std::string_view tag_text(field.data(), equals);
            if (!all_digits(tag_text)) {
                return Error{Status::corrupt_data,
                             "FIX tag is not numeric at byte " +
                                 std::to_string(offset + field_offset)};
            }
            const int tag = static_cast<int>(*parse_u64(tag_text));

            if (tag == 10) {
                // CheckSum must be the final field; anything after it is either
                // a concatenated message or garbage.
                checksum_offset = offset + field_offset;
                const std::string_view value(field.data() + equals + 1, field.size() - equals - 1);
                if (value.size() != 3 || !all_digits(value)) {
                    return Error{Status::corrupt_data,
                                 "FIX CheckSum is not three digits at byte " +
                                     std::to_string(checksum_offset)};
                }
                checksum_value = static_cast<std::uint32_t>(*parse_u64(value));
                continue;
            }
            if (tag == 9) {
                const std::string_view value(field.data() + equals + 1, field.size() - equals - 1);
                auto length = parse_u64(value);
                if (!length.has_value()) {
                    return Error{Status::corrupt_data,
                                 "FIX BodyLength is not numeric at byte " +
                                     std::to_string(offset + field_offset)};
                }
                declared_length = static_cast<std::size_t>(*length);
                // The body begins after the delimiter that ends this field.
                body_start = offset + field_offset + field.size() + 1;
                continue;
            }
            if (!message.tags.emplace(tag, field.substr(equals + 1)).second) {
                return Error{Status::corrupt_data,
                             "FIX message at byte " + std::to_string(offset) +
                                 " repeats tag " + std::to_string(tag)};
            }
        }

        if (!message.has(8)) {
            return Error{Status::corrupt_data,
                         "FIX record at byte " + std::to_string(offset) +
                             " does not begin with BeginString (8=)"};
        }
        if (!message.has(35)) {
            return Error{Status::corrupt_data,
                         "FIX record at byte " + std::to_string(offset) + " has no MsgType (35=)"};
        }
        if (!checksum_value.has_value()) {
            return Error{Status::corrupt_data,
                         "FIX record at byte " + std::to_string(offset) + " has no CheckSum (10=)"};
        }
        if (body_start == 0 || checksum_offset < body_start) {
            return Error{Status::corrupt_data,
                         "FIX record at byte " + std::to_string(offset) +
                             " has no usable BodyLength (9=)"};
        }

        // BodyLength covers everything from just after the `9=` delimiter up to
        // and including the delimiter before `10=`. That trailing delimiter is
        // part of the count in FIX 4.4 and is why this is `checksum_offset -
        // body_start` rather than `checksum_offset - 1 - body_start`.
        const std::size_t actual_length = checksum_offset - body_start;
        if (declared_length != actual_length) {
            return Error{Status::corrupt_data,
                         "FIX message at byte " + std::to_string(offset) + " declares " +
                             std::to_string(declared_length) + " body bytes but has " +
                             std::to_string(actual_length)};
        }

        // CheckSum: every byte before the `10=` field, mod 256.
        std::uint32_t sum = 0;
        for (std::size_t i = offset; i < checksum_offset; ++i) {
            sum += static_cast<std::uint8_t>(bytes[i]);
        }
        if ((sum & 0xFFu) != checksum_value.value()) {
            return Error{Status::corrupt_data,
                         "FIX message at byte " + std::to_string(offset) + " has CheckSum " +
                             std::to_string(checksum_value.value()) + " but its bytes sum to " +
                             std::to_string(sum & 0xFFu)};
        }

        out.push_back(std::move(message));
        offset = end;
    }
    return true;
}

// ---------------------------------------------------------------------------
// The semantic layer
// ---------------------------------------------------------------------------

class FixParser {
public:
    FixParser(const FixConfig& config, ImportedTrace& trace, ClockDomainId domain)
        : config_(config), trace_(trace), domain_(domain) {
        trace_.report.adapter = "fix";
    }

    void begin_record() noexcept { message_events_ = 0; }
    void end_record() {
        if (message_events_ == 0) {
            ++trace_.report.skipped;
        } else if (message_events_ > 1) {
            trace_.report.extra_events_from_one_record += message_events_ - 1;
        }
    }

    [[nodiscard]] Status on_message(const FixMessage& message);
    void finish();

private:
    [[nodiscard]] InstrumentId instrument_for(std::string_view symbol);
    [[nodiscard]] OrderId order_id_for(std::string_view text);
    [[nodiscard]] Result<std::int64_t> price_of(const FixMessage& message, int tag) const;
    void reject(std::string reason);
    [[nodiscard]] Status emit(SchemaId schema, std::uint64_t sequence, std::int64_t ticks,
                              std::vector<std::byte> payload);

    Status on_new_order(const FixMessage& message, std::uint64_t sequence, std::int64_t ticks);
    Status on_cancel_request(const FixMessage& message, std::uint64_t sequence,
                             std::int64_t ticks);
    Status on_execution_report(const FixMessage& message, std::uint64_t sequence,
                               std::int64_t ticks);

    const FixConfig& config_;
    ImportedTrace& trace_;
    ClockDomainId domain_;
    std::uint64_t message_events_{0};
    std::string session_identity_;
    bool hashed_id_noted_{false};
    bool hashed_instrument_noted_{false};
};

// -- per-message semantics --------------------------------------------------

void FixParser::reject(std::string reason) {
    ++trace_.report.rejected;
    trace_.report.note(std::move(reason));
}

/// Symbol (55) -> instrument id: the configured table first, else a hash.
///
/// The hash fallback keeps an ad-hoc capture importable without a table, but a
/// hashed id will not match ids from any other source, so the note is emitted
/// once per import (not once per message) and the manifest carries it forward.
InstrumentId FixParser::instrument_for(std::string_view symbol) {
    for (const auto& [name, id] : config_.instruments) {
        if (name == symbol) return id;
    }
    if (!hashed_instrument_noted_) {
        trace_.report.note(
            "symbol not in the instrument table; instrument ids are FNV-1a hashes of the "
            "symbol (supply FixConfig::instruments for ids that match another source)");
        hashed_instrument_noted_ = true;
    }
    const auto bytes = std::as_bytes(std::span<const char>(symbol.data(), symbol.size()));
    // The 0x8000'0000 bit marks "hash-derived" so a table id can never collide
    // with one by accident.
    return 0x8000'0000u | static_cast<InstrumentId>(fnv1a64(bytes) & 0x7FFF'FFFFull);
}

/// ClOrdID (11) / OrderID (37) -> order id. Numeric values pass through
/// verbatim -- the common case, and the only one that joins cleanly with other
/// systems. Free-text ids become their FNV-1a 64 hash: deterministic across
/// runs, and noted once so nobody assumes the number was on the wire.
OrderId FixParser::order_id_for(std::string_view text) {
    if (const auto numeric = parse_u64(text); numeric.has_value()) return *numeric;
    if (!hashed_id_noted_) {
        trace_.report.note("non-numeric ClOrdID/OrderID values are FNV-1a 64 hashes");
        hashed_id_noted_ = true;
    }
    const auto bytes = std::as_bytes(std::span<const char>(text.data(), text.size()));
    return fnv1a64(bytes);
}

/// Price at the configured scale: present, exactly representable, or an error.
///
/// There is no rounding path on purpose. 150.25001 at 4 decimals is not
/// representable; rounding it to 150.2500 would change what the order said, and
/// the price is the one field a reconciliation must never silently alter.
/// Callers convert the error into a rejection, and the rest of the capture
/// continues.
Result<std::int64_t> FixParser::price_of(const FixMessage& message, int tag) const {
    const std::string_view text = message.value_of(tag);
    if (text.empty()) {
        return Error{Status::not_found, "FIX message has no price tag " + std::to_string(tag)};
    }
    const auto scaled = parse_scaled(text, config_.price_decimals);
    if (!scaled.has_value()) {
        return Error{Status::invalid_argument,
                     "FIX price '" + std::string(text) + "' cannot be represented at " +
                         std::to_string(config_.price_decimals) + " decimals"};
    }
    return *scaled;
}

/// `emit` -- the one place an event is born, mirroring itch.cpp on purpose.
///
/// `ticks` arrives already in *domain ticks* (milliseconds for FIX): the
/// conversion happens once, at the call site, with the reason written there.
Status FixParser::emit(SchemaId schema, std::uint64_t sequence, std::int64_t ticks,
                       std::vector<std::byte> payload) {
    EventHeader header;
    header.stream = config_.stream;
    header.source = config_.source;
    header.source_sequence = sequence;
    header.schema = schema;
    header.quality = Quality::observed;
    header.clock_domain = domain_;
    // The domain resolves milliseconds, so its tick is the millisecond count.
    // Passing nanoseconds here would multiply by 1e6 inside `observe` and
    // overflow -- the reason this conversion is explicit and commented rather
    // than hidden in the header type.
    const Ticks milliseconds = static_cast<Ticks>(ticks / 1'000'000 -
                                                  (ticks % 1'000'000 < 0 ? 1 : 0));
    header.raw_ticks = milliseconds;

    auto interval = trace_.clocks.interval_of(ClockObservation{domain_, header.raw_ticks, 0});
    if (!interval.has_value()) return interval.error().code;

    trace_.events.emplace_back(header, interval.value(), std::move(payload));
    ++trace_.report.events_emitted;
    ++message_events_;
    return Status::ok;
}

/// `35=D` -- NewOrderSingle: the strategy asks for liquidity.
///
/// Zero-quantity and a missing ClOrdID are rejections, not corruption: the
/// message parsed fine, the capture just does not support mapping it.
Status FixParser::on_new_order(const FixMessage& message, std::uint64_t sequence,
                               std::int64_t ticks) {
    const std::string_view cl_ord_id = message.value_of(11);
    if (cl_ord_id.empty()) {
        reject("NewOrderSingle without ClOrdID (11)");
        return Status::ok;
    }
    const std::string_view quantity_text = message.value_of(38);
    const auto quantity = parse_u64(quantity_text);
    if (!quantity.has_value()) {
        reject("NewOrderSingle with a missing or non-integer OrderQty (38)");
        return Status::ok;
    }

    // Tag 44 absent is a market order and legitimately carries no price -- that
    // is a fact about the order, not a defect, so it maps to 0 rather than a
    // rejection. A *present but unrepresentable* price is a rejection (see
    // `price_of`).
    std::int64_t price = 0;
    if (message.has(44)) {
        auto parsed = price_of(message, 44);
        if (!parsed.has_value()) {
            reject(parsed.error().detail);
            return Status::ok;
        }
        price = parsed.value();
    }

    OrderNew payload;
    payload.order = order_id_for(cl_ord_id);
    payload.instrument = instrument_for(message.value_of(55));
    // 54: 1 = Buy, 2 = Sell. Anything else (short-selling markers arrive as
    // separate tags in 4.x) has no mapping in the Side vocabulary.
    const std::string_view side_text = message.value_of(54);
    payload.side = side_text == "1" ? Side::bid : (side_text == "2" ? Side::ask : Side::unknown);
    payload.price = price;
    payload.quantity = *quantity;
    return emit(SchemaId::order_new, sequence, ticks, encode(payload));
}

/// `35=F` -- OrderCancelRequest: the strategy asks to pull liquidity back.
Status FixParser::on_cancel_request(const FixMessage& message, std::uint64_t sequence,
                                    std::int64_t ticks) {
    const std::string_view cl_ord_id = message.value_of(11);
    if (cl_ord_id.empty()) {
        reject("OrderCancelRequest without ClOrdID (11)");
        return Status::ok;
    }
    std::uint64_t quantity = 0;
    if (message.has(38)) {
        const auto parsed = parse_u64(message.value_of(38));
        if (!parsed.has_value()) {
            reject("OrderCancelRequest with a non-integer OrderQty (38)");
            return Status::ok;
        }
        quantity = *parsed;
    }

    OrderCancel payload;
    payload.order = order_id_for(cl_ord_id);
    payload.quantity = quantity;
    return emit(SchemaId::order_cancel, sequence, ticks, encode(payload));
}

/// `35=8` -- ExecutionReport, the venue speaking. Dispatched by `150=ExecType`;
/// each mapped type corresponds to a state transition the order state machine
/// already knows.
Status FixParser::on_execution_report(const FixMessage& message, std::uint64_t sequence,
                                      std::int64_t ticks) {
    const std::string_view exec_type = message.value_of(150);

    // The order this report is about: ClOrdID when present (the strategy's own
    // id is what a reconciliation joins on), else the venue's OrderID -- drop
    // copies and some cancel confirms carry only the latter.
    const std::string_view cl_ord_id = message.value_of(11);
    const std::string_view venue_id = message.value_of(37);
    if (cl_ord_id.empty() && venue_id.empty()) {
        reject("ExecutionReport with neither ClOrdID (11) nor OrderID (37)");
        return Status::ok;
    }
    const std::string_view order_text = cl_ord_id.empty() ? venue_id : cl_ord_id;

    if (exec_type == "0") {
        // New: the venue accepted the order. The venue's id is captured so a
        // later report that names only OrderID can still be joined.
        OrderAck payload;
        payload.order = order_id_for(order_text);
        payload.venue_order = venue_id.empty() ? 0 : order_id_for(venue_id);
        return emit(SchemaId::order_ack, sequence, ticks, encode(payload));
    }

    if (exec_type == "F" || exec_type == "1") {
        // Trade / Partial fill. LastQty (32) and LastPx (31) describe *this*
        // fill, not the order's remaining quantity -- using 38 or 151 here
        // would be the classic overfill bug, and the state machine would then
        // report a violation against a correct capture.
        const auto quantity = parse_u64(message.value_of(32));
        if (!quantity.has_value() || *quantity == 0) {
            reject("fill ExecutionReport without a positive LastQty (32)");
            return Status::ok;
        }
        auto price = price_of(message, 31);
        if (!price.has_value()) {
            reject(price.error().detail);
            return Status::ok;
        }
        OrderFill payload;
        payload.order = order_id_for(order_text);
        payload.quantity = *quantity;
        payload.price = price.value();
        return emit(SchemaId::order_fill, sequence, ticks, encode(payload));
    }

    if (exec_type == "4") {
        // Canceled. Note what this does *not* check: whether a `35=F` request
        // preceded it. A venue-initiated cancel (expiry, self-match prevention)
        // or a drop copy lacking the outbound leg will produce a CF-03 finding
        // during verification -- which is the truthful statement ("this trace's
        // request stream is missing") rather than something the adapter papers
        // over by inventing a request event.
        OrderCancelAck payload;
        payload.order = order_id_for(order_text);
        return emit(SchemaId::order_cancel_ack, sequence, ticks, encode(payload));
    }

    // Rejected (8), CancelPending (6), Replaced (5), Expired (C), or a type
    // this mapping does not claim. Counted as skipped, with a note: CHRONOS
    // has no payload that says "the venue refused this order", and re-using
    // cancel-ack would state that a cancel was confirmed when it was not.
    trace_.report.note("ExecutionReport with ExecType '" + std::string(exec_type) +
                       "' has no CHRONOS payload and is skipped");
    return Status::ok;
}

/// Dispatch one message after the split/validate stage.
///
/// Accounting (`records_seen`, `by_type`) is updated here for every record;
/// mapping helpers below only emit or reject, so a record can never vanish.
Status FixParser::on_message(const FixMessage& message) {
    const std::string_view type = message.value_of(35);
    ++trace_.report.records_seen;
    ++trace_.report.by_type[std::string(type)];

    // One file, one session. A change of SenderCompID/TargetCompID mid-file
    // means the capture concatenates two sessions; that is a defect the
    // operator must see, because their sequence numbers are independent and
    // interleaving them breaks gap detection. Noted, not failed: the messages
    // themselves are still valid evidence.
    const std::string identity = std::string(message.value_of(49)) + "->" +
                                 std::string(message.value_of(56));
    if (session_identity_.empty()) {
        session_identity_ = identity;
    } else if (identity != session_identity_) {
        trace_.report.note("capture switches FIX session from " + session_identity_ + " to " +
                           identity + " (sequence numbers are not comparable across sessions)");
        session_identity_ = identity;
    }

    // Time: SendingTime (52), else TransactTime (60). A message with no time
    // cannot be placed in a trace at all -- stamping it 0 would claim it
    // happened at the epoch -- so it is rejected and the parse continues.
    std::string_view time_text = message.value_of(52);
    if (time_text.empty()) time_text = message.value_of(60);
    const auto ticks = parse_fix_time(time_text);
    if (!ticks.has_value()) {
        reject("FIX message has no parseable SendingTime (52) or TransactTime (60)");
        return Status::ok;
    }

    // MsgSeqNum (34) is the transport's own counter and the verifier's gap
    // detection input. Absent is tolerable (a degraded capture); present but
    // non-numeric is a rejection, because a garbage sequence number is worse
    // than none: it would look like evidence of order.
    std::uint64_t sequence = kNoSequence;
    if (message.has(34)) {
        const auto parsed = parse_u64(message.value_of(34));
        if (!parsed.has_value()) {
            reject("FIX MsgSeqNum (34) is not an integer");
            return Status::ok;
        }
        sequence = *parsed;
    }

    if (type == "D") return on_new_order(message, sequence, *ticks);
    if (type == "F") return on_cancel_request(message, sequence, *ticks);
    if (type == "8") return on_execution_report(message, sequence, *ticks);

    // Session and administrative messages: Logon (A), Logout (5), Heartbeat (0),
    // TestRequest (1), ResendRequest (2), Reject (3), SequenceReset (4),
    // OrderCancelReject (9). They carry no market or order-lifecycle fact;
    // counted in `by_type`, skipped, and the identity stays exact.
    return Status::ok;
}

/// Closing notes: what clock this trace is on, which session, which price
/// scale. Written last so they summarise what actually happened.
void FixParser::finish() {
    trace_.report.note("clock=fix-session (SendingTime, UTC, 1 ms resolution, sender-side)");
    if (!session_identity_.empty()) {
        trace_.report.note("session=" + session_identity_);
    }
    trace_.report.note("price_scale=1e-" + std::to_string(config_.price_decimals) +
                       " (decimal text converted exactly or the message is rejected)");
}

}  // namespace

Result<ImportedTrace> parse_fix(std::span<const std::byte> bytes, const FixConfig& config) {
    std::vector<FixMessage> messages;
    auto split = split_messages(bytes, messages);
    if (!split.has_value()) return split.error();

    ImportedTrace trace;

    // FIX 4.4 SendingTime is milliseconds, so the domain resolution is 1 ms and
    // every event interval is at least that wide. The calibration is the
    // identity: FIX timestamps are already on the trace's UTC timescale.
    auto domain = trace.clocks.add("fix-session", 1'000'000, 0);
    if (!domain.has_value()) return domain.error();

    ClockCalibration calibration;
    calibration.id = 1;
    calibration.anchor_ticks = 0;
    calibration.anchor_ref_ns = 0;
    calibration.uncertainty_ns = 0;
    ClockDomain* clock = trace.clocks.find(domain.value());
    if (clock == nullptr) return Error{Status::not_found, "fix-session domain disappeared"};
    clock->add_calibration(calibration);

    FixParser parser(config, trace, domain.value());
    for (const FixMessage& message : messages) {
        parser.begin_record();
        const Status status = parser.on_message(message);
        if (status != Status::ok) {
            // Only out_of_range (the order-table bound) reaches here; semantic
            // defects reject inside the parser and the parse continues. The
            // byte offset comes from the split stage, so the operator lands on
            // the exact message.
            return Error{status, "FIX message at byte " + std::to_string(message.offset) +
                                     " could not be converted (" + std::string(to_string(status)) +
                                     ")"};
        }
        parser.end_record();
    }
    parser.finish();
    return trace;
}

Status import_fix(std::span<const std::byte> bytes, const FixConfig& config,
                  const std::filesystem::path& out_path, Manifest* provenance,
                  ImportReport* report) {
    auto parsed = parse_fix(bytes, config);
    if (!parsed.has_value()) return parsed.error().code;

    const Status written = write_imported_segment(parsed.value(), out_path, "fix", provenance);
    if (written != Status::ok) return written;

    if (report != nullptr) *report = parsed.value().report;
    return Status::ok;
}

}  // namespace chronos
