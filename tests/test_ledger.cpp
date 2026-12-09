// tests/test_ledger.cpp -- segment round-trip, corruption and recovery.

#include "harness.hpp"
#include "temp_path.hpp"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <cstring>
#include <iterator>
#include <vector>

#include "chronos/event/payload.hpp"
#include "chronos/ledger/segment.hpp"

using namespace chronos;

namespace {

ClockDomainRegistry make_clocks() {
    ClockDomainRegistry clocks;
    auto domain = clocks.add("venue", 10, 100);
    ClockCalibration cal;
    cal.id = 1;
    cal.anchor_ticks = 0;
    cal.anchor_ref_ns = 1'000'000'000;
    cal.uncertainty_ns = 50;
    clocks.find(domain.value())->add_calibration(cal);
    return clocks;
}

EventHeader make_header(StreamId stream, std::uint64_t sequence, SchemaId schema, Ticks ticks,
                        Quality quality = Quality::observed) {
    EventHeader header;
    header.stream = stream;
    header.source = 1;
    header.source_sequence = sequence;
    header.schema = schema;
    header.quality = quality;
    header.clock_domain = 0;
    header.raw_ticks = ticks;
    return header;
}

std::vector<std::byte> read_file(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    const std::vector<char> chars((std::istreambuf_iterator<char>(stream)),
                                  std::istreambuf_iterator<char>());
    std::vector<std::byte> bytes(chars.size());
    if (!chars.empty()) {
        std::memcpy(bytes.data(), chars.data(), chars.size());
    }
    return bytes;
}

void write_file(const std::filesystem::path& path, const std::vector<std::byte>& bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
}

}  // namespace

TEST(ledger_round_trips_events_and_clocks) {
    chronos_test::TempDir dir;
    const auto path = dir / "trace.chronos";
    const ClockDomainRegistry clocks = make_clocks();

    SegmentOptions options;
    options.label = "unit-test";
    options.events_per_block = 2;  // force several blocks
    auto writer = SegmentWriter::create(path, clocks, options);
    REQUIRE_TRUE(writer);

    for (std::uint64_t i = 0; i < 5; ++i) {
        const auto payload = encode(BookUpdate{1, Side::bid, 100 + static_cast<std::int64_t>(i), i});
        const auto id = writer.value()->append(make_header(1, i + 1, SchemaId::book_update, static_cast<Ticks>(i * 10)),
                                               payload);
        REQUIRE_TRUE(id);
        CHECK_EQ(id.value(), i);
    }
    CHECK_EQ(writer.value()->event_count(), 5u);
    REQUIRE(writer.value()->finalize() == Status::ok);
    // 5 events at 2 per block: two full blocks flushed on append, one on finalize.
    CHECK_EQ(writer.value()->block_count(), 3u);

    ClockDomainRegistry read_clocks;
    auto reader = SegmentReader::open(path, read_clocks);
    REQUIRE_TRUE(reader);
    CHECK_EQ(reader.value()->header().label, std::string("unit-test"));
    CHECK_EQ(read_clocks.size(), 1u);
    CHECK_EQ(read_clocks.find(0)->calibrations().size(), 1u);

    EventRecord record;
    std::uint64_t seen = 0;
    for (;;) {
        const auto next = reader.value()->next(record);
        REQUIRE_TRUE(next);
        if (!next.value()) break;
        CHECK_EQ(record.id(), seen);
        CHECK_EQ(record.header().source_sequence, seen + 1);
        CHECK_EQ(record.payload().size(), encode(BookUpdate{1, Side::bid, 100 + static_cast<std::int64_t>(seen), seen}).size());
        const auto decoded = decode_payload(record.header().schema, record.payload());
        REQUIRE_TRUE(decoded);
        const auto* update = std::get_if<BookUpdate>(&decoded.value());
        REQUIRE(update != nullptr);
        CHECK_EQ(update->price, 100 + static_cast<std::int64_t>(seen));
        // Interval is derived from the clock table, not stored.
        CHECK_EQ(record.interval().latest_ns - record.interval().earliest_ns,
                 2 * (100 + 50 + 10));
        ++seen;
    }
    CHECK_EQ(seen, 5u);
    CHECK(!reader.value()->stats().truncated);
    CHECK(!reader.value()->stats().footer_missing);

    // Rewind replays the same events.
    REQUIRE(reader.value()->rewind() == Status::ok);
    std::uint64_t again = 0;
    for (;;) {
        const auto next = reader.value()->next(record);
        REQUIRE_TRUE(next);
        if (!next.value()) break;
        ++again;
    }
    CHECK_EQ(again, 5u);
}

TEST(ledger_refuses_to_overwrite_evidence) {
    chronos_test::TempDir dir;
    const auto path = dir / "trace.chronos";
    const ClockDomainRegistry clocks = make_clocks();
    auto first = SegmentWriter::create(path, clocks);
    REQUIRE_TRUE(first);
    REQUIRE(first.value()->finalize() == Status::ok);

    auto second = SegmentWriter::create(path, clocks);
    CHECK_EQ(second.status(), Status::duplicate);
}

TEST(ledger_refuses_events_from_an_uncalibrated_clock) {
    chronos_test::TempDir dir;
    ClockDomainRegistry clocks;
    REQUIRE_TRUE(clocks.add("bare", 1, 0));
    auto writer = SegmentWriter::create(dir / "trace.chronos", clocks);
    REQUIRE_TRUE(writer);
    const auto payload = encode(TimerPayload{1});
    const auto appended = writer.value()->append(make_header(1, 1, SchemaId::timer, 0), payload);
    CHECK_EQ(appended.status(), Status::not_found);
}

TEST(ledger_detects_a_corrupted_block) {
    chronos_test::TempDir dir;
    const auto path = dir / "trace.chronos";
    const ClockDomainRegistry clocks = make_clocks();
    auto writer = SegmentWriter::create(path, clocks);
    REQUIRE_TRUE(writer);
    for (std::uint64_t i = 0; i < 4; ++i) {
        REQUIRE_TRUE(writer.value()->append(make_header(1, i + 1, SchemaId::trade, static_cast<Ticks>(i)),
                                            encode(Trade{1, 100, 5, Side::bid})));
    }
    REQUIRE(writer.value()->finalize() == Status::ok);

    std::vector<std::byte> bytes = read_file(path);
    REQUIRE(bytes.size() > 120);
    // Flip a bit deep inside the first block's payload.
    bytes[bytes.size() / 2] = static_cast<std::byte>(
        std::to_integer<unsigned char>(bytes[bytes.size() / 2]) ^ 0x40);
    write_file(path, bytes);

    ClockDomainRegistry read_clocks;
    auto reader = SegmentReader::open(path, read_clocks);
    REQUIRE_TRUE(reader);

    EventRecord record;
    bool saw_error = false;
    for (;;) {
        const auto next = reader.value()->next(record);
        if (!next.has_value()) {
            saw_error = true;
            break;
        }
        if (!next.value()) break;
    }
    CHECK(saw_error);
    CHECK(reader.value()->stats().truncated);
}

TEST(ledger_recovers_the_events_before_a_truncated_block) {
    chronos_test::TempDir dir;
    const auto path = dir / "trace.chronos";
    const auto truncated_path = dir / "truncated.chronos";
    const ClockDomainRegistry clocks = make_clocks();

    SegmentOptions options;
    options.events_per_block = 8;
    auto writer = SegmentWriter::create(path, clocks, options);
    REQUIRE_TRUE(writer);
    for (std::uint64_t i = 0; i < 8; ++i) {
        REQUIRE_TRUE(writer.value()->append(make_header(1, i + 1, SchemaId::book_add, static_cast<Ticks>(i)),
                                            encode(BookAdd{1, Side::bid, 100, 1, 0})));
    }
    REQUIRE(writer.value()->finalize() == Status::ok);

    std::vector<std::byte> bytes = read_file(path);
    // Keep the header, clock table and block header, then cut inside the block.
    const std::size_t cut = bytes.size() - 200;
    bytes.resize(cut);
    write_file(truncated_path, bytes);

    ClockDomainRegistry read_clocks;
    auto reader = SegmentReader::open(truncated_path, read_clocks);
    REQUIRE_TRUE(reader);

    EventRecord record;
    std::uint64_t complete = 0;
    bool error_seen = false;
    for (;;) {
        const auto next = reader.value()->next(record);
        if (!next.has_value()) {
            error_seen = true;
            break;
        }
        if (!next.value()) break;
        ++complete;
    }
    // The block is one unit of integrity: either it is whole or it is not read.
    CHECK(error_seen);
    CHECK(reader.value()->stats().truncated);
    CHECK_EQ(complete, 0u);
}

TEST(ledger_header_carries_format_version_and_magic) {
    chronos_test::TempDir dir;
    const auto path = dir / "trace.chronos";
    const ClockDomainRegistry clocks = make_clocks();
    auto writer = SegmentWriter::create(path, clocks);
    REQUIRE_TRUE(writer);
    REQUIRE(writer.value()->finalize() == Status::ok);

    const std::vector<std::byte> bytes = read_file(path);
    REQUIRE(bytes.size() >= ledger_format::kFileHeaderBytes);
    CHECK_EQ(std::to_integer<unsigned char>(bytes[0]), static_cast<unsigned char>('C'));
    CHECK_EQ(std::to_integer<unsigned char>(bytes[1]), static_cast<unsigned char>('H'));
    CHECK_EQ(std::to_integer<unsigned char>(bytes[7]), 1u);
    const auto version = std::to_integer<unsigned char>(bytes[8]) |
                         (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[9])) << 8);
    CHECK_EQ(version, kLedgerFormatVersion);
}

TEST(ledger_rejects_a_foreign_file) {
    chronos_test::TempDir dir;
    const auto path = dir / "not-a-trace.chronos";
    write_file(path, std::vector<std::byte>(128, std::byte{0x7F}));
    ClockDomainRegistry clocks;
    const auto reader = SegmentReader::open(path, clocks);
    CHECK_EQ(reader.status(), Status::corrupt_data);
}
