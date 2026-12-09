// tests/test_adapters_itch.cpp -- the TotalView-ITCH 5.0 adapter.
//
// Every fixture below is built field by field from the published message
// layouts, in big-endian, exactly as the wire carries them. That is deliberate:
// a fixture written by the same code it tests proves nothing, so the builders
// here are independent of the parser and their field offsets are spelled out.
//
// The tests that matter most are the accounting ones. A parser that drops a
// message silently still "works"; what makes it trustworthy is that every
// record lands in a counter and the totals add up.

#include "harness.hpp"
#include "temp_path.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include "chronos/adapters/itch.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/ledger/segment.hpp"

namespace {

using Bytes = std::vector<std::byte>;

void put16(Bytes& out, std::uint16_t value) {
    out.push_back(static_cast<std::byte>((value >> 8) & 0xFF));
    out.push_back(static_cast<std::byte>(value & 0xFF));
}
void put32(Bytes& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xFF));
    }
}
void put48(Bytes& out, std::uint64_t value) {
    for (int shift = 40; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xFF));
    }
}
void put64(Bytes& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xFF));
    }
}
void put_symbol(Bytes& out, const char* symbol) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::byte>(symbol[i]));
}

// -- message builders (offsets as published in the ITCH 5.0 specification) ----

/// 'A' (36 bytes) / 'F' (40 bytes): type, locate u16, tracking u16, ts u48,
/// ref u64, side c, shares u32, stock 8s, price u32 [, attribution 4s].
Bytes itch_add(std::uint16_t locate, std::uint16_t tracking, std::uint64_t ts,
               std::uint64_t reference, char side, std::uint32_t shares, const char* symbol,
               std::uint32_t price, bool mpid = false) {
    Bytes body;
    body.push_back(std::byte{static_cast<unsigned char>(mpid ? 'F' : 'A')});
    put16(body, locate);
    put16(body, tracking);
    put48(body, ts);
    put64(body, reference);
    body.push_back(std::byte{static_cast<unsigned char>(side)});
    put32(body, shares);
    put_symbol(body, symbol);
    put32(body, price);
    if (mpid) {
        for (int i = 0; i < 4; ++i) body.push_back(std::byte{'M'});
    }
    return body;
}

/// 'E' (31 bytes): type, locate, tracking, ts, ref, executed u32, match u64.
Bytes itch_execute(std::uint16_t locate, std::uint64_t ts, std::uint64_t reference,
                   std::uint32_t shares) {
    Bytes body;
    body.push_back(std::byte{'E'});
    put16(body, locate);
    put16(body, 1);
    put48(body, ts);
    put64(body, reference);
    put32(body, shares);
    put64(body, 99);
    return body;
}

/// 'C' (36 bytes): as 'E' plus printable c and price u32.
Bytes itch_execute_at(std::uint16_t locate, std::uint64_t ts, std::uint64_t reference,
                      std::uint32_t shares, char printable, std::uint32_t price) {
    Bytes body;
    body.push_back(std::byte{'C'});
    put16(body, locate);
    put16(body, 1);
    put48(body, ts);
    put64(body, reference);
    put32(body, shares);
    put64(body, 98);
    body.push_back(std::byte{static_cast<unsigned char>(printable)});
    put32(body, price);
    return body;
}

/// 'X' (23 bytes): type, locate, tracking, ts, ref, cancelled u32.
Bytes itch_cancel(std::uint16_t locate, std::uint64_t ts, std::uint64_t reference,
                  std::uint32_t shares) {
    Bytes body;
    body.push_back(std::byte{'X'});
    put16(body, locate);
    put16(body, 1);
    put48(body, ts);
    put64(body, reference);
    put32(body, shares);
    return body;
}

/// 'D' (19 bytes): type, locate, tracking, ts, ref.
Bytes itch_delete(std::uint16_t locate, std::uint64_t ts, std::uint64_t reference) {
    Bytes body;
    body.push_back(std::byte{'D'});
    put16(body, locate);
    put16(body, 1);
    put48(body, ts);
    put64(body, reference);
    return body;
}

/// 'P' (44 bytes): type, locate, tracking, ts, ref, side c, shares u32,
/// stock 8s, price u32, match u64.
Bytes itch_trade(std::uint16_t locate, std::uint64_t ts, std::uint64_t reference, char side,
                 std::uint32_t shares, const char* symbol, std::uint32_t price) {
    Bytes body;
    body.push_back(std::byte{'P'});
    put16(body, locate);
    put16(body, 1);
    put48(body, ts);
    put64(body, reference);
    body.push_back(std::byte{static_cast<unsigned char>(side)});
    put32(body, shares);
    put_symbol(body, symbol);
    put32(body, price);
    put64(body, 77);
    return body;
}

/// 'U' (35 bytes): type, locate, tracking, ts, old ref u64, new ref u64,
/// shares u32, price u32.
Bytes itch_replace(std::uint16_t locate, std::uint64_t ts, std::uint64_t old_reference,
                   std::uint64_t new_reference, std::uint32_t shares, std::uint32_t price) {
    Bytes body;
    body.push_back(std::byte{'U'});
    put16(body, locate);
    put16(body, 1);
    put48(body, ts);
    put64(body, old_reference);
    put64(body, new_reference);
    put32(body, shares);
    put32(body, price);
    return body;
}

/// Prefix each message with its two-byte length, as Nasdaq's files do.
Bytes frame_all(const std::vector<Bytes>& messages) {
    Bytes out;
    for (const Bytes& message : messages) {
        put16(out, static_cast<std::uint16_t>(message.size()));
        out.insert(out.end(), message.begin(), message.end());
    }
    return out;
}

std::span<const std::byte> as_span(const Bytes& bytes) {
    return std::span<const std::byte>(bytes.data(), bytes.size());
}

constexpr std::uint32_t kPrice1 = 1'500'000;  ///< 150.0000 dollars, in 1e-4 units.
constexpr std::uint32_t kPrice2 = 1'500'100;  ///< 150.0100 dollars.

}  // namespace

// ---------------------------------------------------------------------------
// Book construction
// ---------------------------------------------------------------------------

TEST(itch_add_creates_a_level_with_the_order_quantity) {
    const Bytes tape = frame_all({itch_add(1, 1, 3'600'000'000'000ull, 42, 'B', 300, "AAPL    ",
                                           kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const chronos::ImportedTrace& trace = parsed.value();

    REQUIRE_EQ(trace.events.size(), std::size_t{1});
    CHECK_EQ(trace.events[0].header().schema, chronos::SchemaId::book_add);

    auto payload = chronos::decode_payload(trace.events[0].header().schema,
                                          std::span<const std::byte>(trace.events[0].payload()));
    REQUIRE(payload.has_value());
    const auto& add = std::get<chronos::BookAdd>(payload.value());
    CHECK_EQ(add.instrument, chronos::InstrumentId{1});  // stock_locate, not the symbol
    CHECK_EQ(add.side, chronos::Side::bid);
    CHECK_EQ(add.price, std::int64_t{1'500'000});  // unscaled 1e-4 units
    CHECK_EQ(add.quantity, std::uint64_t{300});
    CHECK_EQ(add.level_hint, std::uint64_t{0});  // the venue published no level index
}

TEST(itch_second_add_at_the_same_price_updates_the_level_total) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 1, 'B', 300, "AAPL    ", kPrice1),
                                  itch_add(1, 2, 11, 2, 'B', 200, "AAPL    ", kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const chronos::ImportedTrace& trace = parsed.value();

    REQUIRE_EQ(trace.events.size(), std::size_t{2});
    CHECK_EQ(trace.events[0].header().schema, chronos::SchemaId::book_add);

    // The second add must not claim a new level appeared: the level existed.
    CHECK_EQ(trace.events[1].header().schema, chronos::SchemaId::book_update);
    auto payload = chronos::decode_payload(trace.events[1].header().schema,
                                          std::span<const std::byte>(trace.events[1].payload()));
    REQUIRE(payload.has_value());
    CHECK_EQ(std::get<chronos::BookUpdate>(payload.value()).quantity, std::uint64_t{500});
}

TEST(itch_opposite_sides_at_the_same_price_are_separate_levels) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 1, 'B', 300, "AAPL    ", kPrice1),
                                  itch_add(1, 2, 11, 2, 'S', 400, "AAPL    ", kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    // The bid level and the ask level are distinct, so both are `book_add` and
    // neither quantity includes the other side.
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{2});
    CHECK_EQ(parsed.value().events[1].header().schema, chronos::SchemaId::book_add);
}

// ---------------------------------------------------------------------------
// Executions
// ---------------------------------------------------------------------------

TEST(itch_execute_emits_the_book_change_and_the_print) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'B', 300, "AAPL    ", kPrice1),
                                  itch_execute(1, 20, 42, 100)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const chronos::ImportedTrace& trace = parsed.value();

    // Two facts from one wire message: the liquidity left, and a trade printed.
    REQUIRE_EQ(trace.events.size(), std::size_t{3});
    CHECK_EQ(trace.events[1].header().schema, chronos::SchemaId::book_update);
    CHECK_EQ(trace.events[2].header().schema, chronos::SchemaId::trade);

    auto book = chronos::decode_payload(trace.events[1].header().schema,
                                       std::span<const std::byte>(trace.events[1].payload()));
    REQUIRE(book.has_value());
    CHECK_EQ(std::get<chronos::BookUpdate>(book.value()).quantity, std::uint64_t{200});

    auto print = chronos::decode_payload(trace.events[2].header().schema,
                                        std::span<const std::byte>(trace.events[2].payload()));
    REQUIRE(print.has_value());
    const auto& trade = std::get<chronos::Trade>(print.value());
    CHECK_EQ(trade.quantity, std::uint64_t{100});
    // 'E' carries no price, so the resting order's price is the only truthful
    // value available for the print.
    CHECK_EQ(trade.price, std::int64_t{1'500'000});
    // A resting bid means the seller crossed: the ask side aggressed.
    CHECK_EQ(trade.aggressor, chronos::Side::ask);

    CHECK_EQ(trace.report.extra_events_from_one_record, std::uint64_t{1});
}

TEST(itch_execute_with_price_uses_the_wire_price_for_the_print) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'S', 300, "AAPL    ", kPrice2),
                                  itch_execute_at(1, 20, 42, 50, 'Y', kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const auto& events = parsed.value().events;
    REQUIRE_EQ(events.size(), std::size_t{3});
    auto print = chronos::decode_payload(events[2].header().schema,
                                        std::span<const std::byte>(events[2].payload()));
    REQUIRE(print.has_value());
    const auto& trade = std::get<chronos::Trade>(print.value());
    CHECK_EQ(trade.price, std::int64_t{1'500'000});  // price improvement, as printed
    CHECK_EQ(trade.aggressor, chronos::Side::bid);   // resting ask, buyer crossed
}

TEST(itch_non_printable_execution_does_not_appear_on_the_tape) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'B', 300, "AAPL    ", kPrice1),
                                  itch_execute_at(1, 20, 42, 100, 'N', kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const auto& events = parsed.value().events;
    // Book change only: a non-printable execution is real but is not a print.
    REQUIRE_EQ(events.size(), std::size_t{2});
    CHECK_EQ(events[1].header().schema, chronos::SchemaId::book_update);
}

TEST(itch_unknown_order_reference_is_rejected_not_guessed) {
    const Bytes tape = frame_all({itch_execute(1, 20, 999, 100)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());  // an incomplete capture is not a corrupt one
    CHECK_EQ(parsed.value().events.size(), std::size_t{0});
    CHECK_EQ(parsed.value().report.rejected, std::uint64_t{1});
    CHECK_EQ(parsed.value().report.records_seen, std::uint64_t{1});
}

TEST(itch_execute_larger_than_the_resting_order_is_rejected) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'B', 100, "AAPL    ", kPrice1),
                                  itch_execute(1, 20, 42, 500)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    CHECK_EQ(parsed.value().report.rejected, std::uint64_t{1});
    // The add is still an event; the impossible execution produced none.
    CHECK_EQ(parsed.value().events.size(), std::size_t{1});
}

// ---------------------------------------------------------------------------
// Cancels, deletes, replaces
// ---------------------------------------------------------------------------

TEST(itch_delete_that_empties_the_level_emits_book_delete) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'B', 300, "AAPL    ", kPrice1),
                                  itch_delete(1, 20, 42)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{2});
    CHECK_EQ(parsed.value().events[1].header().schema, chronos::SchemaId::book_delete);
}

TEST(itch_partial_cancel_updates_the_level_without_deleting_it) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'B', 300, "AAPL    ", kPrice1),
                                  itch_add(1, 2, 11, 43, 'B', 100, "AAPL    ", kPrice1),
                                  itch_cancel(1, 20, 43, 100)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const auto& events = parsed.value().events;
    REQUIRE_EQ(events.size(), std::size_t{3});
    CHECK_EQ(events[2].header().schema, chronos::SchemaId::book_update);
    auto payload = chronos::decode_payload(events[2].header().schema,
                                          std::span<const std::byte>(events[2].payload()));
    REQUIRE(payload.has_value());
    CHECK_EQ(std::get<chronos::BookUpdate>(payload.value()).quantity, std::uint64_t{300});
}

TEST(itch_replace_moves_quantity_to_the_new_price) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'B', 300, "AAPL    ", kPrice1),
                                  itch_replace(1, 20, 42, 43, 250, kPrice2)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const auto& events = parsed.value().events;
    // Old level emptied, new level appeared.
    REQUIRE_EQ(events.size(), std::size_t{3});
    CHECK_EQ(events[1].header().schema, chronos::SchemaId::book_delete);
    CHECK_EQ(events[2].header().schema, chronos::SchemaId::book_add);
    auto payload = chronos::decode_payload(events[2].header().schema,
                                          std::span<const std::byte>(events[2].payload()));
    REQUIRE(payload.has_value());
    CHECK_EQ(std::get<chronos::BookAdd>(payload.value()).quantity, std::uint64_t{250});
}

TEST(itch_replace_that_keeps_the_level_non_empty_updates_it) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 41, 'B', 100, "AAPL    ", kPrice1),
                                  itch_add(1, 2, 11, 42, 'B', 300, "AAPL    ", kPrice1),
                                  itch_replace(1, 20, 42, 43, 250, kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const auto& events = parsed.value().events;
    // Replace at the same price: the total goes 400 -> 350 in one update.
    REQUIRE_EQ(events.size(), std::size_t{3});
    CHECK_EQ(events[2].header().schema, chronos::SchemaId::book_update);
    auto payload = chronos::decode_payload(events[2].header().schema,
                                          std::span<const std::byte>(events[2].payload()));
    REQUIRE(payload.has_value());
    CHECK_EQ(std::get<chronos::BookUpdate>(payload.value()).quantity, std::uint64_t{350});
}

TEST(itch_replace_of_an_unknown_order_is_rejected) {
    const Bytes tape = frame_all({itch_replace(1, 20, 7, 8, 10, kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    CHECK_EQ(parsed.value().report.rejected, std::uint64_t{1});
    CHECK_EQ(parsed.value().events.size(), std::size_t{0});
}

// ---------------------------------------------------------------------------
// Trade prints
// ---------------------------------------------------------------------------

TEST(itch_trade_print_is_a_trade_with_the_indicator_as_aggressor) {
    const Bytes tape = frame_all({itch_trade(1, 20, 0, 'B', 500, "AAPL    ", kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});
    auto payload = chronos::decode_payload(parsed.value().events[0].header().schema,
                                          std::span<const std::byte>(parsed.value().events[0].payload()));
    REQUIRE(payload.has_value());
    const auto& trade = std::get<chronos::Trade>(payload.value());
    CHECK_EQ(trade.instrument, chronos::InstrumentId{1});
    CHECK_EQ(trade.price, std::int64_t{1'500'000});
    CHECK_EQ(trade.quantity, std::uint64_t{500});
    CHECK_EQ(trade.aggressor, chronos::Side::bid);
}

TEST(itch_trade_referencing_a_live_order_also_reduces_the_level) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'S', 300, "AAPL    ", kPrice1),
                                  itch_trade(1, 20, 42, 'B', 120, "AAPL    ", kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const auto& events = parsed.value().events;
    REQUIRE_EQ(events.size(), std::size_t{3});
    auto book = chronos::decode_payload(events[1].header().schema,
                                       std::span<const std::byte>(events[1].payload()));
    REQUIRE(book.has_value());
    CHECK_EQ(std::get<chronos::BookUpdate>(book.value()).quantity, std::uint64_t{180});
    CHECK_EQ(events[2].header().schema, chronos::SchemaId::trade);
}

// ---------------------------------------------------------------------------
// Framing, corruption and accounting
// ---------------------------------------------------------------------------

TEST(itch_unknown_message_type_is_counted_and_skipped) {
    Bytes system_event;
    system_event.push_back(std::byte{'S'});  // system event, not modelled
    for (int i = 0; i < 11; ++i) system_event.push_back(std::byte{0});
    const Bytes tape = frame_all({system_event});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    CHECK_EQ(parsed.value().events.size(), std::size_t{0});
    CHECK_EQ(parsed.value().report.by_type.at("S"), std::uint64_t{1});
    CHECK_EQ(parsed.value().report.records_seen, std::uint64_t{1});
    CHECK_EQ(parsed.value().report.skipped, std::uint64_t{1});
}

TEST(itch_truncated_length_prefix_is_corrupt_data) {
    Bytes tape = frame_all({itch_delete(1, 20, 42)});
    tape.pop_back();  // one byte short
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(!parsed.has_value());
    CHECK_EQ(parsed.error().code, chronos::Status::corrupt_data);
}

TEST(itch_message_shorter_than_its_type_requires_is_corrupt_data) {
    Bytes body;
    body.push_back(std::byte{'A'});
    for (int i = 0; i < 10; ++i) body.push_back(std::byte{0});  // 11 bytes, 'A' needs 36
    auto parsed = chronos::parse_itch(as_span(frame_all({body})), chronos::ItchConfig{});
    REQUIRE(!parsed.has_value());
    CHECK_EQ(parsed.error().code, chronos::Status::corrupt_data);
}

TEST(itch_mold_udp64_framing_supplies_real_sequence_numbers) {
    // [session 10][sequence u64 = 1000][count u16 = 2] then two elements.
    Bytes tape;
    for (int i = 0; i < 10; ++i) tape.push_back(std::byte{'S'});
    put64(tape, 1000);
    put16(tape, 2);
    const Bytes first = itch_add(1, 1, 10, 42, 'B', 100, "AAPL    ", kPrice1);
    const Bytes second = itch_add(1, 2, 11, 43, 'S', 100, "AAPL    ", kPrice1);
    put16(tape, static_cast<std::uint16_t>(first.size()));
    tape.insert(tape.end(), first.begin(), first.end());
    put16(tape, static_cast<std::uint16_t>(second.size()));
    tape.insert(tape.end(), second.begin(), second.end());

    chronos::ItchConfig config;
    config.mold_udp64 = true;
    auto parsed = chronos::parse_itch(as_span(tape), config);
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{2});
    // The second element of a packet is the first's sequence + 1.
    CHECK_EQ(parsed.value().events[0].header().source_sequence, std::uint64_t{1000});
    CHECK_EQ(parsed.value().events[1].header().source_sequence, std::uint64_t{1001});
}

TEST(itch_plain_framing_has_no_sequence_number) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'B', 100, "AAPL    ", kPrice1)});
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});
    CHECK_EQ(parsed.value().events[0].header().source_sequence, chronos::kNoSequence);
}

TEST(itch_accounting_identity_holds_on_a_mixed_tape) {
    const Bytes tape = frame_all({
        itch_add(1, 1, 10, 42, 'B', 300, "AAPL    ", kPrice1),
        itch_execute(1, 20, 42, 100),          // 2 events
        itch_execute(1, 21, 999, 50),          // rejected: unknown reference
        itch_add(1, 3, 30, 43, 'B', 100, "AAPL    ", kPrice1),
        itch_cancel(1, 40, 43, 100),           // 1 event
    });
    auto parsed = chronos::parse_itch(as_span(tape), chronos::ItchConfig{});
    REQUIRE(parsed.has_value());
    const chronos::ImportReport& report = parsed.value().report;

    CHECK_EQ(report.records_seen, std::uint64_t{5});
    CHECK_EQ(report.rejected, std::uint64_t{1});
    // Every record is exactly one of: emitted, skipped, rejected -- with the
    // extra event from the execution counted separately.
    CHECK_EQ(report.records_seen + report.extra_events_from_one_record,
             report.events_emitted + report.skipped + report.rejected);
    CHECK_EQ(report.events_emitted, std::uint64_t{5});
}

TEST(itch_clock_interval_widens_with_the_declared_tape_uncertainty) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'B', 100, "AAPL    ", kPrice1)});
    chronos::ItchConfig config;
    config.tape_uncertainty_ns = 500;
    config.day_start_ns = 1'000'000'000;
    auto parsed = chronos::parse_itch(as_span(tape), config);
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});

    const chronos::TimeInterval& interval = parsed.value().events[0].interval();
    // Tick 10, mapped onto the declared day start, widened by the 1 ns
    // resolution the format provides and the 500 ns the caller declared.
    CHECK_EQ(interval.earliest_ns, chronos::Nanoseconds{1'000'000'000 + 10 - 501});
    CHECK_EQ(interval.latest_ns, chronos::Nanoseconds{1'000'000'000 + 10 + 501});
}

TEST(itch_import_is_deterministic) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'B', 300, "AAPL    ", kPrice1),
                                  itch_execute(1, 20, 42, 100)});
    chronos::ItchConfig config;

    // The segment header records the wall-clock creation time, so two files are
    // not byte-identical by design. What must be identical is the evidence: the
    // same bytes must produce the same events, tick for tick, payload for
    // payload.
    auto first = chronos::parse_itch(as_span(tape), config);
    auto second = chronos::parse_itch(as_span(tape), config);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    REQUIRE_EQ(first.value().events.size(), second.value().events.size());
    CHECK(!first.value().events.empty());

    for (std::size_t i = 0; i < first.value().events.size(); ++i) {
        const chronos::EventRecord& left = first.value().events[i];
        const chronos::EventRecord& right = second.value().events[i];
        CHECK_EQ(left.header().schema, right.header().schema);
        CHECK_EQ(left.header().raw_ticks, right.header().raw_ticks);
        CHECK_EQ(left.header().source_sequence, right.header().source_sequence);
        CHECK_EQ(left.header().payload_hash, right.header().payload_hash);
        CHECK(left.payload() == right.payload());
    }
}

TEST(itch_written_segment_reads_back_with_the_same_events) {
    const Bytes tape = frame_all({itch_add(1, 1, 10, 42, 'S', 300, "AAPL    ", kPrice2),
                                  itch_execute_at(1, 20, 42, 100, 'Y', kPrice1)});
    chronos_test::TempDir scratch;
    const std::filesystem::path path = scratch / "itch_roundtrip.chr";

    chronos::Manifest provenance;
    chronos::ItchConfig config;
    REQUIRE(chronos::import_itch(as_span(tape), config, path, &provenance) == chronos::Status::ok);

    chronos::ClockDomainRegistry clocks;
    auto reader = chronos::SegmentReader::open(path, clocks);
    REQUIRE(reader.has_value());
    std::uint64_t written = 0;
    chronos::EventRecord record;
    while (true) {
        auto more = reader.value()->next(record);
        REQUIRE(more.has_value());
        if (!more.value()) break;
        ++written;
    }
    CHECK_EQ(written, std::uint64_t{3});
    // The manifest states what happened to the bytes, not only what was kept.
    REQUIRE(provenance.get("adapter").has_value());
    CHECK_EQ(provenance.get("adapter").value(), std::string("itch"));
    REQUIRE(provenance.get("adapter.records_seen").has_value());
    CHECK_EQ(provenance.get("adapter.records_seen").value(), std::string("2"));
    REQUIRE(provenance.get("trace.events").has_value());
    CHECK_EQ(provenance.get("trace.events").value(), std::string("3"));
}
