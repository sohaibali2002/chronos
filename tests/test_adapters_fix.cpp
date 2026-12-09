// tests/test_adapters_fix.cpp -- the FIX 4.4 capture adapter.
//
// The fixtures build real FIX messages: BodyLength and CheckSum are computed
// from the bytes rather than typed in, exactly as a gateway computes them, so a
// test that passes against them would also pass against a real session log. The
// corruption tests then break one byte on purpose and require the parser to say
// so instead of producing a plausible-looking event.

#include "harness.hpp"
#include "temp_path.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "chronos/adapters/fix.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/ledger/segment.hpp"

namespace {

using Bytes = std::vector<std::byte>;

/// Build a FIX message from an ordered field list, computing 9 and 10.
///
/// `separator` is SOH in real traffic; the tests also exercise '|' because every
/// published FIX example uses it and a capture from a test harness often does.
Bytes fix_message(const std::vector<std::pair<std::string, std::string>>& fields,
                  char separator = '\x01') {
    const auto add = [&](Bytes& out, const std::string& tag, const std::string& value) {
        const std::string field = tag + "=" + value;
        for (char c : field) out.push_back(std::byte{static_cast<unsigned char>(c)});
        out.push_back(std::byte{static_cast<unsigned char>(separator)});
    };

    Bytes body;
    for (const auto& [tag, value] : fields) add(body, tag, value);

    Bytes message;
    add(message, "8", "FIX.4.4");
    add(message, "9", std::to_string(body.size()));
    message.insert(message.end(), body.begin(), body.end());

    std::uint32_t sum = 0;
    for (std::byte byte : message) sum += std::to_integer<std::uint8_t>(byte);

    char digits[4] = {0, 0, 0, 0};
    const std::uint32_t checksum = sum & 0xFFu;
    digits[0] = static_cast<char>('0' + (checksum / 100) % 10);
    digits[1] = static_cast<char>('0' + (checksum / 10) % 10);
    digits[2] = static_cast<char>('0' + checksum % 10);
    add(message, "10", std::string(digits, 3));
    return message;
}

/// A session envelope every message carries: sequence number, sender, target,
/// and a UTC SendingTime with millisecond resolution.
std::vector<std::pair<std::string, std::string>> envelope(const std::string& type,
                                                          std::uint64_t sequence,
                                                          const std::string& sending_time) {
    return {{"35", type}, {"34", std::to_string(sequence)}, {"49", "OMS"}, {"56", "VENUE"},
            {"52", sending_time}};
}

Bytes new_order(std::uint64_t sequence, const std::string& cl_ord_id, const std::string& symbol,
                const std::string& side, const std::string& price, const std::string& quantity,
                const std::string& sending_time = "20260102-09:30:00.250",
                char separator = '\x01') {
    std::vector<std::pair<std::string, std::string>> fields =
        envelope("D", sequence, sending_time);
    fields.push_back({"11", cl_ord_id});
    fields.push_back({"55", symbol});
    fields.push_back({"54", side});
    if (!price.empty()) fields.push_back({"44", price});
    fields.push_back({"38", quantity});
    return fix_message(fields, separator);
}

Bytes execution_report(std::uint64_t sequence, const std::string& cl_ord_id,
                       const std::string& order_id, const std::string& exec_type,
                       const std::string& last_quantity = "", const std::string& last_price = "",
                       const std::string& sending_time = "20260102-09:30:00.300") {
    std::vector<std::pair<std::string, std::string>> fields =
        envelope("8", sequence, sending_time);
    fields.push_back({"37", order_id});
    fields.push_back({"11", cl_ord_id});
    fields.push_back({"150", exec_type});
    if (!last_quantity.empty()) fields.push_back({"32", last_quantity});
    if (!last_price.empty()) fields.push_back({"31", last_price});
    return fix_message(fields);
}

Bytes cancel_request(std::uint64_t sequence, const std::string& cl_ord_id,
                     const std::string& quantity) {
    std::vector<std::pair<std::string, std::string>> fields =
        envelope("F", sequence, "20260102-09:30:01.000");
    fields.push_back({"11", cl_ord_id});
    fields.push_back({"41", cl_ord_id});
    fields.push_back({"38", quantity});
    return fix_message(fields);
}

Bytes concatenate(const std::vector<Bytes>& messages) {
    Bytes out;
    for (const Bytes& message : messages) {
        out.insert(out.end(), message.begin(), message.end());
        out.push_back(std::byte{'\n'});
    }
    return out;
}

std::span<const std::byte> as_span(const Bytes& bytes) {
    return std::span<const std::byte>(bytes.data(), bytes.size());
}

chronos::FixConfig config_with(const std::vector<std::pair<std::string, chronos::InstrumentId>>&
                                   instruments = {}) {
    chronos::FixConfig config;
    config.instruments = instruments;
    return config;
}

}  // namespace

// ---------------------------------------------------------------------------
// Order lifecycle
// ---------------------------------------------------------------------------

TEST(fix_new_order_maps_to_order_new_with_exact_price) {
    const Bytes capture = concatenate({new_order(1, "1001", "AAPL", "1", "150.25", "500")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    const auto& events = parsed.value().events;
    REQUIRE_EQ(events.size(), std::size_t{1});
    CHECK_EQ(events[0].header().schema, chronos::SchemaId::order_new);
    CHECK_EQ(events[0].header().source_sequence, std::uint64_t{1});

    auto payload = chronos::decode_payload(events[0].header().schema,
                                          std::span<const std::byte>(events[0].payload()));
    REQUIRE(payload.has_value());
    const auto& order = std::get<chronos::OrderNew>(payload.value());
    CHECK_EQ(order.order, chronos::OrderId{1001});
    CHECK_EQ(order.instrument, chronos::InstrumentId{7});
    CHECK_EQ(order.side, chronos::Side::bid);
    CHECK_EQ(order.price, std::int64_t{1'502'500});  // 150.25 at 4 decimals
    CHECK_EQ(order.quantity, std::uint64_t{500});
}

TEST(fix_market_order_without_price_is_order_new_at_zero) {
    const Bytes capture = concatenate({new_order(1, "1002", "AAPL", "2", "", "100")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});
    auto payload = chronos::decode_payload(parsed.value().events[0].header().schema,
                                           std::span<const std::byte>(parsed.value().events[0].payload()));
    REQUIRE(payload.has_value());
    const auto& order = std::get<chronos::OrderNew>(payload.value());
    CHECK_EQ(order.side, chronos::Side::ask);
    CHECK_EQ(order.price, std::int64_t{0});
}

TEST(fix_execution_report_new_is_an_ack_carrying_the_venue_id) {
    const Bytes capture = concatenate({new_order(1, "1001", "AAPL", "1", "150.25", "500"),
                                       execution_report(2, "1001", "5000123", "0")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{2});
    CHECK_EQ(parsed.value().events[1].header().schema, chronos::SchemaId::order_ack);

    auto payload = chronos::decode_payload(parsed.value().events[1].header().schema,
                                           std::span<const std::byte>(parsed.value().events[1].payload()));
    REQUIRE(payload.has_value());
    const auto& ack = std::get<chronos::OrderAck>(payload.value());
    CHECK_EQ(ack.order, chronos::OrderId{1001});
    CHECK_EQ(ack.venue_order, std::uint64_t{5000123});
}

TEST(fix_trade_execution_report_is_a_fill) {
    const Bytes capture = concatenate({execution_report(3, "1001", "5000123", "F", "200", "150.25")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});
    CHECK_EQ(parsed.value().events[0].header().schema, chronos::SchemaId::order_fill);

    auto payload = chronos::decode_payload(parsed.value().events[0].header().schema,
                                          std::span<const std::byte>(parsed.value().events[0].payload()));
    REQUIRE(payload.has_value());
    const auto& fill = std::get<chronos::OrderFill>(payload.value());
    CHECK_EQ(fill.order, chronos::OrderId{1001});
    CHECK_EQ(fill.quantity, std::uint64_t{200});
    CHECK_EQ(fill.price, std::int64_t{1'502'500});
}

TEST(fix_partial_fill_exec_type_is_also_a_fill) {
    const Bytes capture = concatenate({execution_report(3, "1001", "5000123", "1", "50", "150.25")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});
    CHECK_EQ(parsed.value().events[0].header().schema, chronos::SchemaId::order_fill);
}

TEST(fix_canceled_execution_report_is_a_cancel_ack) {
    const Bytes capture = concatenate({execution_report(4, "1001", "5000123", "4")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});
    CHECK_EQ(parsed.value().events[0].header().schema, chronos::SchemaId::order_cancel_ack);
}

TEST(fix_cancel_request_maps_to_order_cancel) {
    const Bytes capture = concatenate({cancel_request(5, "1001", "300")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});
    CHECK_EQ(parsed.value().events[0].header().schema, chronos::SchemaId::order_cancel);

    auto payload = chronos::decode_payload(parsed.value().events[0].header().schema,
                                          std::span<const std::byte>(parsed.value().events[0].payload()));
    REQUIRE(payload.has_value());
    const auto& cancel = std::get<chronos::OrderCancel>(payload.value());
    CHECK_EQ(cancel.order, chronos::OrderId{1001});
    CHECK_EQ(cancel.quantity, std::uint64_t{300});
}

// ---------------------------------------------------------------------------
// What is deliberately not an event
// ---------------------------------------------------------------------------

TEST(fix_rejected_order_is_skipped_not_claimed_as_a_cancel_ack) {
    // ExecType 8 = Rejected. CHRONOS has no payload that says "the venue refused
    // this", so inventing a cancel ack would state something untrue.
    const Bytes capture = concatenate({execution_report(6, "1001", "5000123", "8")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    CHECK_EQ(parsed.value().events.size(), std::size_t{0});
    CHECK_EQ(parsed.value().report.skipped, std::uint64_t{1});
    CHECK_EQ(parsed.value().report.rejected, std::uint64_t{0});
}

TEST(fix_session_messages_are_counted_and_skipped) {
    const Bytes heartbeat = fix_message({{"35", "0"}, {"34", "7"}, {"49", "OMS"},
                                         {"56", "VENUE"}, {"52", "20260102-09:30:00.000"}});
    auto parsed = chronos::parse_fix(as_span(concatenate({heartbeat})), config_with());
    REQUIRE(parsed.has_value());
    CHECK_EQ(parsed.value().events.size(), std::size_t{0});
    CHECK_EQ(parsed.value().report.by_type.at("0"), std::uint64_t{1});
    CHECK_EQ(parsed.value().report.skipped, std::uint64_t{1});
}

// ---------------------------------------------------------------------------
// Structural checks
// ---------------------------------------------------------------------------

TEST(fix_bad_checksum_is_corrupt_data) {
    Bytes capture = new_order(1, "1001", "AAPL", "1", "150.25", "500");
    // Flip the last checksum digit: every length still adds up, so only the
    // checksum can catch it. That is the point of the check.
    for (std::size_t i = capture.size(); i > 0; --i) {
        const char c = static_cast<char>(capture[i - 1]);
        if (c >= '0' && c <= '9') {
            capture[i - 1] = std::byte{static_cast<unsigned char>(c == '9' ? '0' : c + 1)};
            break;
        }
    }
    auto parsed = chronos::parse_fix(as_span(capture), config_with());
    REQUIRE(!parsed.has_value());
    CHECK_EQ(parsed.error().code, chronos::Status::corrupt_data);
}

TEST(fix_wrong_body_length_is_corrupt_data) {
    Bytes capture = new_order(1, "1001", "AAPL", "1", "150.25", "500");
    // Replace the BodyLength digits with a value that is one too large.
    const std::string text(reinterpret_cast<const char*>(capture.data()), capture.size());
    const std::size_t start = text.find("9=") + 2;
    const std::size_t end = text.find('\x01', start);
    const std::size_t declared = std::stoul(text.substr(start, end - start));
    const std::string wrong = std::to_string(declared + 1);
    REQUIRE_EQ(wrong.size(), end - start);  // same width keeps the offsets intact
    for (std::size_t i = 0; i < wrong.size(); ++i) {
        capture[start + i] = std::byte{static_cast<unsigned char>(wrong[i])};
    }

    auto parsed = chronos::parse_fix(as_span(capture), config_with());
    REQUIRE(!parsed.has_value());
    CHECK_EQ(parsed.error().code, chronos::Status::corrupt_data);
}

TEST(fix_duplicate_tag_is_corrupt_data) {
    const Bytes capture = fix_message({{"35", "D"}, {"34", "1"}, {"49", "OMS"}, {"56", "VENUE"},
                                       {"52", "20260102-09:30:00.000"}, {"11", "1"}, {"11", "2"},
                                       {"55", "AAPL"}, {"38", "100"}});
    auto parsed = chronos::parse_fix(as_span(capture), config_with());
    REQUIRE(!parsed.has_value());
    CHECK_EQ(parsed.error().code, chronos::Status::corrupt_data);
}

TEST(fix_message_without_a_checksum_is_corrupt_data) {
    // A truncated record: everything up to the body, no 10= field.
    const Bytes full = new_order(1, "1001", "AAPL", "1", "150.25", "500");
    Bytes capture(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(full.size() - 20));
    auto parsed = chronos::parse_fix(as_span(capture), config_with());
    REQUIRE(!parsed.has_value());
    CHECK_EQ(parsed.error().code, chronos::Status::corrupt_data);
}

// ---------------------------------------------------------------------------
// Semantics of the mapping
// ---------------------------------------------------------------------------

TEST(fix_price_with_more_decimals_than_declared_is_rejected_not_rounded) {
    const Bytes capture = concatenate({new_order(1, "1001", "AAPL", "1", "150.25001", "500")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());  // the capture is intact; one message is unusable
    CHECK_EQ(parsed.value().events.size(), std::size_t{0});
    CHECK_EQ(parsed.value().report.rejected, std::uint64_t{1});
}

TEST(fix_trailing_zero_beyond_the_scale_is_representable) {
    // 150.25000 is exactly 150.25; only non-zero digits beyond the scale are
    // refused, because those are the ones that change the value.
    const Bytes capture = concatenate({new_order(1, "1001", "AAPL", "1", "150.25000", "500")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});
    auto payload = chronos::decode_payload(parsed.value().events[0].header().schema,
                                           std::span<const std::byte>(parsed.value().events[0].payload()));
    REQUIRE(payload.has_value());
    CHECK_EQ(std::get<chronos::OrderNew>(payload.value()).price, std::int64_t{1'502'500});
}

TEST(fix_non_numeric_cl_ord_id_is_hashed_deterministically) {
    const Bytes capture = concatenate({
        new_order(1, "ORD-ALPHA-1", "AAPL", "1", "150.25", "500"),
        new_order(2, "ORD-ALPHA-1", "AAPL", "1", "150.25", "500"),
    });
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{2});

    const auto first = chronos::decode_payload(parsed.value().events[0].header().schema,
                                              std::span<const std::byte>(parsed.value().events[0].payload()));
    const auto second = chronos::decode_payload(parsed.value().events[1].header().schema,
                                               std::span<const std::byte>(parsed.value().events[1].payload()));
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    CHECK_EQ(std::get<chronos::OrderNew>(first.value()).order,
             std::get<chronos::OrderNew>(second.value()).order);
    CHECK_NE(std::get<chronos::OrderNew>(first.value()).order, chronos::OrderId{0});
}

TEST(fix_pipe_separator_is_accepted_like_soh) {
    const Bytes capture = concatenate(
        {new_order(1, "1001", "AAPL", "1", "150.25", "500", "20260102-09:30:00.250", '|')});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});
    CHECK_EQ(parsed.value().events[0].header().schema, chronos::SchemaId::order_new);
}

TEST(fix_sending_time_becomes_the_event_time) {
    // 2026-01-02T09:30:00.250Z -> 1767346200.25 s since the epoch.
    const Bytes capture = concatenate({new_order(1, "1001", "AAPL", "1", "150.25", "500")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed.value().events.size(), std::size_t{1});

    const chronos::TimeInterval& interval = parsed.value().events[0].interval();
    // The stamp resolves to 1 ms, so the interval is that wide around it.
    CHECK_EQ(interval.earliest_ns, chronos::Nanoseconds{1'767'346'200'250'000'000 - 1'000'000});
    CHECK_EQ(interval.latest_ns, chronos::Nanoseconds{1'767'346'200'250'000'000 + 1'000'000});
}

TEST(fix_events_are_ordered_by_message_sequence) {
    const Bytes capture = concatenate({new_order(1, "1001", "AAPL", "1", "150.25", "500"),
                                       execution_report(2, "1001", "5000123", "0"),
                                       execution_report(3, "1001", "5000123", "F", "200", "150.25"),
                                       execution_report(4, "1001", "5000123", "4")});
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    const auto& events = parsed.value().events;
    REQUIRE_EQ(events.size(), std::size_t{4});
    for (std::size_t i = 0; i < events.size(); ++i) {
        CHECK_EQ(events[i].header().source_sequence, static_cast<std::uint64_t>(i + 1));
    }
    CHECK_EQ(events[0].header().schema, chronos::SchemaId::order_new);
    CHECK_EQ(events[1].header().schema, chronos::SchemaId::order_ack);
    CHECK_EQ(events[2].header().schema, chronos::SchemaId::order_fill);
    CHECK_EQ(events[3].header().schema, chronos::SchemaId::order_cancel_ack);
}

TEST(fix_accounting_identity_holds_across_a_mixed_session) {
    const Bytes heartbeat = fix_message({{"35", "0"}, {"34", "0"}, {"49", "OMS"},
                                         {"56", "VENUE"}, {"52", "20260102-09:29:59.000"}});
    const Bytes capture = concatenate({
        heartbeat,
        new_order(1, "1001", "AAPL", "1", "150.25", "500"),
        execution_report(2, "1001", "5000123", "0"),
        execution_report(3, "1001", "5000123", "8"),  // rejected order: skipped
        execution_report(4, "1001", "5000123", "F", "200", "150.25"),
    });
    auto parsed = chronos::parse_fix(as_span(capture), config_with({{"AAPL", 7}}));
    REQUIRE(parsed.has_value());
    const chronos::ImportReport& report = parsed.value().report;
    CHECK_EQ(report.records_seen, std::uint64_t{5});
    CHECK_EQ(report.events_emitted, std::uint64_t{3});
    CHECK_EQ(report.skipped, std::uint64_t{2});   // heartbeat + rejected order
    CHECK_EQ(report.rejected, std::uint64_t{0});
    CHECK_EQ(report.records_seen + report.extra_events_from_one_record,
             report.events_emitted + report.skipped + report.rejected);
}

TEST(fix_written_segment_round_trips_and_records_provenance) {
    const Bytes capture = concatenate({new_order(1, "1001", "AAPL", "1", "150.25", "500"),
                                       execution_report(2, "1001", "5000123", "0")});
    chronos_test::TempDir scratch;
    const std::filesystem::path path = scratch / "fix.chr";

    chronos::Manifest provenance;
    REQUIRE(chronos::import_fix(as_span(capture), config_with({{"AAPL", 7}}), path,
                                &provenance) == chronos::Status::ok);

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
    CHECK_EQ(written, std::uint64_t{2});
    REQUIRE(provenance.get("adapter").has_value());
    CHECK_EQ(provenance.get("adapter").value(), std::string("fix"));
    REQUIRE(provenance.get("trace.clock_domains").has_value());
    CHECK_EQ(provenance.get("trace.clock_domains").value(), std::string("1"));

    // Domain ids start at zero: the first registered domain is id 0.
    const chronos::ClockDomain* domain = clocks.find(chronos::ClockDomainId{0});
    REQUIRE(domain != nullptr);
    CHECK_EQ(domain->name(), std::string("fix-session"));
    CHECK_EQ(domain->resolution_ns(), chronos::Nanoseconds{1'000'000});
}
