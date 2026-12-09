// benchmarks/microbench.cpp
// ==========================
//
// Micro-benchmarks for the operations that sit on the capture path.
//
// What this measures, and what it does not
// ----------------------------------------
// It measures CHRONOS's own cost: hashing a payload, checksumming a block,
// writing records, recording a latency sample, building a proof graph. Those are
// the numbers that answer "what does capturing cost me?".
//
// It does NOT compare CHRONOS against other tools, and it does not claim a
// latency budget for anyone's system. A number from one machine at one moment is
// not a performance guarantee; re-run it on your hardware (doc/benchmarks
// explains the method and the machine).
//
// Method: warm-up loop, then time the steady-state loop with
// `std::chrono::steady_clock`, report ns/op and throughput. Every benchmark
// records into the same Histogram the framework uses for analysis, so the tail
// is visible rather than hidden by an average.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "chronos/causal/graph.hpp"
#include "chronos/core/checksum.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/ledger/segment.hpp"
#include "chronos/profiling/histogram.hpp"
#include "chronos/replay/session.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using namespace chronos;

template <class Fn>
void measure(const char* name, std::uint64_t iterations, Fn&& operation) {
    for (std::uint64_t i = 0; i < iterations / 20 + 1; ++i) operation();  // warm-up

    // Throughput: one clock read for the whole batch. Per-operation timing
    // would measure `steady_clock` as much as the operation.
    const auto batch_start = Clock::now();
    for (std::uint64_t i = 0; i < iterations; ++i) operation();
    const auto batch_end = Clock::now();
    const double total_ns =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(batch_end -
                                                                                batch_start)
                                .count());
    const double per_op = total_ns / static_cast<double>(iterations);

    // Jitter: sample per-operation timings for the distribution, on a subset so
    // the loop above stays cache-friendly. These include timer overhead
    // (~20-30 ns on this machine) and are labelled as such in the docs.
    Histogram samples(7);
    const std::uint64_t sample_count = std::max<std::uint64_t>(iterations / 10, 1000);
    for (std::uint64_t i = 0; i < sample_count; ++i) {
        const auto before = Clock::now();
        operation();
        const auto after = Clock::now();
        samples.record(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(after - before).count()));
    }

    std::printf("%-28s %10.1f ns/op  %9.2f Mops/s  jitter p50=%llu p99=%llu p99.9=%llu ns\n", name,
                per_op, 1e3 / per_op,
                static_cast<unsigned long long>(samples.percentile(50.0)),
                static_cast<unsigned long long>(samples.percentile(99.0)),
                static_cast<unsigned long long>(samples.percentile(99.9)));
}

ClockDomainRegistry make_clocks() {
    ClockDomainRegistry clocks;
    auto domain = clocks.add("bench", 1, 0);
    ClockCalibration calibration;
    calibration.id = 1;
    calibration.anchor_ticks = 0;
    calibration.anchor_ref_ns = 0;
    clocks.find(domain.value())->add_calibration(calibration);
    return clocks;
}

}  // namespace

int main() {
    std::printf("chronos micro-benchmarks\n");
    std::printf("note: one machine, one moment; not a service-level guarantee\n\n");

    // 1. Payload hashing: 32-byte market message, the capture path's hot loop.
    const auto message = encode(BookUpdate{1001, Side::bid, 123'456, 250});
    measure("fnv1a64 (32 B payload)", 2'000'000, [&message]() {
        volatile std::uint64_t sink = fnv1a64(std::span<const std::byte>(message));
        (void)sink;
    });

    // 2. Block checksum: 16 KiB, the writer's per-block cost for 512 events.
    std::vector<std::byte> block(16 * 1024, std::byte{0x5A});
    measure("crc32 (16 KiB block)", 200'000, [&block]() {
        volatile std::uint32_t sink = crc32(std::span<const std::byte>(block));
        (void)sink;
    });

    // 3. Histogram recording, used by every analysis report.
    Histogram scratch(7);
    std::uint64_t counter = 0;
    measure("histogram record", 2'000'000, [&scratch, &counter]() {
        scratch.record(++counter & 0xFFFFu);
    });

    // 4. Ledger append throughput, including interim block flushes.
    const auto path = std::filesystem::temp_directory_path() / "chronos-bench.chronos";
    std::error_code error;
    std::filesystem::remove(path, error);
    {
        const ClockDomainRegistry clocks = make_clocks();
        auto writer = SegmentWriter::create(path, clocks);
        if (!writer.has_value()) {
            std::fprintf(stderr, "benchmark: cannot create segment\n");
            return 1;
        }
        const auto start = Clock::now();
        const std::uint64_t count = 200'000;
        for (std::uint64_t i = 0; i < count; ++i) {
            EventHeader header;
            header.stream = 1;
            header.source_sequence = i;
            header.schema = SchemaId::book_update;
            header.clock_domain = 0;
            header.raw_ticks = static_cast<Ticks>(i);
            if (!writer.value()->append(header, message).has_value()) {
                std::fprintf(stderr, "benchmark: append failed\n");
                return 1;
            }
        }
        const Status finalized = writer.value()->finalize();
        const auto elapsed = Clock::now() - start;
        const double seconds =
            static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()) /
            1e9;
        std::printf("%-28s %10.1f ns/op  %9.2f Mevents/s  (%llu events, %llu bytes)\n",
                    "ledger append (32 B)", seconds * 1e9 / static_cast<double>(count),
                    static_cast<double>(count) / seconds / 1e6,
                    static_cast<unsigned long long>(count),
                    static_cast<unsigned long long>(writer.value()->bytes_written()));
        if (finalized != Status::ok) {
            std::fprintf(stderr, "benchmark: finalize failed\n");
            return 1;
        }
    }
    std::filesystem::remove(path, error);

    // 5. Causal graph build: 100k events on one stream, the ingest-side cost.
    std::vector<EventRecord> trace;
    trace.reserve(100'000);
    for (std::uint64_t i = 0; i < 100'000; ++i) {
        EventHeader header;
        header.id = i;
        header.stream = 1;
        header.source_sequence = i;
        header.schema = SchemaId::book_update;
        trace.emplace_back(header, TimeInterval::point(static_cast<Nanoseconds>(i)),
                           std::vector<std::byte>(message.begin(), message.end()));
    }
    {
        const auto start = Clock::now();
        auto graph = build_trace_graph(trace);
        const auto elapsed = Clock::now() - start;
        if (!graph.has_value()) {
            std::fprintf(stderr, "benchmark: graph build failed\n");
            return 1;
        }
        const double total_ms = static_cast<double>(
            std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()) / 1e3;
        std::printf("%-28s %10.2f ms total  (100k events, %llu edges)\n", "causal graph build",
                    total_ms, static_cast<unsigned long long>(graph.value().edge_count()));
    }

    std::printf("\ndone\n");
    return 0;
}
