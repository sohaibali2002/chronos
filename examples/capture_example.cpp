// examples/capture_example.cpp
// =============================
//
// The smallest complete embedding of CHRONOS in a trading process.
//
// What it shows:
//   1. declare the clock domains the process actually has;
//   2. calibrate them against one reference;
//   3. open a segment and append observed events, in the order they were seen;
//   4. write a run manifest with the trace's fingerprint.
//
// What it deliberately does not do: simulate a market, invent timestamps, or
// claim the trace is complete. It records what it was given.
//
// Build:  cmake --build build --target chronos_example
// Run:    ./build/chronos_example /tmp/example.chronos
//
// The output is a valid segment file; `chronos inspect` and `chronos verify`
// read it back like any other capture.

#include <cstdio>
#include <string>
#include <vector>

#include "chronos/core/manifest.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/ledger/segment.hpp"

namespace {

using namespace chronos;

/// One observed market event, as an adapter would produce it.
struct Observed {
    SchemaId schema;
    std::uint64_t sequence;
    Ticks ticks;
    std::vector<std::byte> payload;
};

}  // namespace

int main(int argc, char** argv) {
    const std::string path = argc > 1 ? argv[1] : "example.chronos";

    // 1. Clock domains. A real process has at least two: the venue's publish
    //    stamp and its own. Here: a venue stream with 100 ns resolution and a
    //    software timestamp taken on the strategy side.
    ClockDomainRegistry clocks;
    const auto venue = clocks.add("venue-publish", 100, /*base uncertainty*/ 500);
    const auto local = clocks.add("strategy-clock", 1, /*base uncertainty*/ 50);
    if (!venue.has_value() || !local.has_value()) {
        std::fprintf(stderr, "cannot register clock domains\n");
        return 1;
    }

    // 2. Calibration. In production this comes from your PTP/PPS discipline
    //    loop; the numbers below are illustrative and must not be copied.
    constexpr Nanoseconds kReferenceStart = 1'700'000'000'000'000'000;
    ClockCalibration venue_calibration;
    venue_calibration.id = 1;
    venue_calibration.anchor_ticks = 0;
    venue_calibration.anchor_ref_ns = kReferenceStart;
    venue_calibration.uncertainty_ns = 250;
    venue_calibration.drift_ppb = 15;
    clocks.find(venue.value())->add_calibration(venue_calibration);

    ClockCalibration local_calibration;
    local_calibration.id = 1;
    local_calibration.anchor_ticks = 0;
    local_calibration.anchor_ref_ns = kReferenceStart;
    local_calibration.uncertainty_ns = 80;
    local_calibration.drift_ppb = 2;
    clocks.find(local.value())->add_calibration(local_calibration);

    // 3. The segment. `create` refuses to overwrite an existing file: a ledger
    //    never destroys evidence.
    SegmentOptions options;
    options.label = "capture-example";
    auto writer = SegmentWriter::create(path, clocks, options);
    if (!writer.has_value()) {
        std::fprintf(stderr, "cannot create %s\n", path.c_str());
        return 1;
    }

    // Market data: three book updates on the venue stream, sequences 1..3.
    const InstrumentId instrument = 1001;
    const Observed observed[] = {
        {SchemaId::book_add, 1, 0, encode(BookAdd{instrument, Side::bid, 99'990, 25, 0})},
        {SchemaId::book_add, 2, 1'000, encode(BookAdd{instrument, Side::ask, 100'010, 30, 0})},
        {SchemaId::book_update, 3, 2'000, encode(BookUpdate{instrument, Side::bid, 99'990, 10})},
    };
    for (const Observed& event : observed) {
        EventHeader header;
        header.stream = 1;
        header.source = 42;
        header.source_sequence = event.sequence;
        header.schema = event.schema;
        header.clock_domain = venue.value();
        header.raw_ticks = event.ticks;
        const auto appended = writer.value()->append(header, event.payload);
        if (!appended.has_value()) {
            std::fprintf(stderr, "append failed: %s\n",
                         std::string(to_string(appended.error().code)).c_str());
            return 1;
        }
    }

    // The strategy's own decision, on its own stream and clock. This is the
    // record that lets `chronos verify` ask what it could have known.
    Decision decision;
    decision.strategy = 7;
    decision.action = Action::hold;
    decision.price = 100'000;
    decision.inputs_hash = 0;  // no stable input fingerprint in this example
    {
        EventHeader header;
        header.stream = 2;
        header.source = 43;
        header.source_sequence = 1;
        header.schema = SchemaId::decision;
        header.clock_domain = local.value();
        header.raw_ticks = 3'200;  // 3.2 us after the reference start
        const auto appended = writer.value()->append(header, encode(decision));
        if (!appended.has_value()) return 1;
    }

    if (writer.value()->finalize() != Status::ok) {
        std::fprintf(stderr, "finalize failed\n");
        return 1;
    }

    // 4. Provenance. A trace without a manifest is an anonymous file.
    Manifest manifest;
    manifest.set("chronos.version", std::string(library_version()));
    manifest.set("trace.path", path);
    manifest.set("trace.events", std::to_string(writer.value()->event_count()));
    manifest.set("trace.blocks", std::to_string(writer.value()->block_count()));
    manifest.set("trace.bytes", std::to_string(writer.value()->bytes_written()));
    manifest.set("capture.example", "true");
    manifest.set("manifest.fingerprint", manifest.fingerprint());

    std::printf("wrote %s (%llu events, %llu bytes)\n", path.c_str(),
                static_cast<unsigned long long>(writer.value()->event_count()),
                static_cast<unsigned long long>(writer.value()->bytes_written()));
    std::printf("%s", manifest.serialize().c_str());
    return 0;
}
