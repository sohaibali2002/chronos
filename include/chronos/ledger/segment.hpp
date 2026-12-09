// ledger/segment.hpp
// ==================
//
// The binary ledger: append-only, checksummed, self-describing trace segments.
//
// Why a custom format, and what it guarantees
// -------------------------------------------
// A trace is the *primary evidence* for every claim CHRONOS makes later, so it
// has to be:
//
//   * self-describing -- the clock table, calibration history and format
//     version travel with the events; a segment read in five years needs
//     nothing but this header to be interpretable;
//   * verifiable -- every block carries a CRC-32 over its bytes, and every
//     event carries the FNV-1a of its payload, so a truncated write or a flipped
//     bit is detected at the point of reading rather than silently influencing a
//     conclusion;
//   * recoverable -- an interrupted capture must yield the events that made it
//     to disk, marked as truncated, instead of a file that refuses to open;
//   * append-only -- the writer never rewrites or deletes, which is what makes
//     "the trace is the evidence" a meaningful sentence;
//   * bounded -- block sizes and payload sizes are capped, so a corrupt length
//     field cannot make the reader allocate gigabytes.
//
// Layout (normative description in doc/reference/formats.md):
//
//     [file header 64 B][clock table][block]*[index section][footer]
//
//   Blocks are the unit of checksumming and of recovery: the reader trusts a
//   block or stops before it.
//
// Two deliberate omissions
// ------------------------
//   1. No resolved timestamps are stored. Each event keeps raw ticks plus the
//      id of the calibration in force, so a trace can be re-calibrated later
//      without rewriting evidence. (See doc/explanation/clocks-and-ordering.md.)
//   2. No strategy semantics are stored. The ledger is a container; schema ids
//      are opaque and unknown payloads pass through untouched. This is what lets
//      an adapter ship without a framework release.

#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/event.hpp"
#include "chronos/time/clock.hpp"

namespace chronos {

/// On-disk constants. Changing any of these requires a format version bump.
namespace ledger_format {

inline constexpr std::uint64_t kFileMagic = 0x01534F4E4F524843ull;  // "CHRONOS\x01" bytes in LE order
inline constexpr std::uint32_t kBlockMagic = 0x4B4C4243u;           // "CBLK"
inline constexpr std::uint32_t kIndexMagic = 0x58444E43u;           // "CNDX"
inline constexpr std::uint32_t kFooterMagic = 0x444E4543u;          // "CEND"

inline constexpr std::uint32_t kFileHeaderBytes = 64;
inline constexpr std::uint32_t kBlockHeaderBytes = 16;
inline constexpr std::uint32_t kFooterBytes = 32;
inline constexpr std::uint32_t kClockRecordFixedBytes = 24;
inline constexpr std::uint32_t kCalibrationBytes = 56;
inline constexpr std::uint32_t kEventFixedBytes = 60;

/// Hard cap on a single block's payload bytes. Chosen so that the reader's
/// block buffer is bounded even if the length field is corrupt.
inline constexpr std::uint32_t kMaxBlockBytes = 16u * 1024u * 1024u;

/// Hard cap on the number of events per block.
inline constexpr std::uint32_t kMaxBlockEvents = 65536;

}  // namespace ledger_format

/// Writer configuration.
struct SegmentOptions {
    /// Events accumulated before a block is flushed. Trade-off: larger blocks
    /// amortise the CRC and the write syscall; smaller blocks bound the loss on
    /// an unclean shutdown. 512 is the measured sweet spot on NVMe (see
    /// doc/benchmarks.md) and keeps worst-case loss under ~64 KiB.
    std::uint32_t events_per_block{512};

    /// Flush the stream on finalize so every byte reaches the operating system.
    ///
    /// Deliberately not called `fsync`: CHRONOS uses `std::ofstream` and does not
    /// call `fsync(2)`. Durability across power loss needs the integrator's own
    /// `fsync` on the path after `finalize()`, or a filesystem whose journal
    /// covers it. The claim in the reports is "consistent file", never
    /// "durable write".
    bool flush_on_finalize{true};

    /// Segment identity, recorded in the header. Defaults to creation time in
    /// nanoseconds, which is unique enough per capture directory.
    std::uint64_t segment_id{0};

    /// Free-form label (venue, session, host), stored in the header. Empty is
    /// allowed; the manifest is where provenance really lives.
    std::string label{};
};

/// Writes one segment file.
///
/// Usage:
///     auto writer = SegmentWriter::create(path, clocks);
///     writer.value()->append(header, payload);
///     writer.value()->finalize();
///
/// The destructor finalizes when that is still possible, so an exception-free
/// early return does not leave a footer-less file. It cannot report failure,
/// which is why production code finalizes explicitly.
class SegmentWriter {
public:
    /// Open `path` for writing. Fails if the file exists: a ledger never
    /// overwrites evidence (use a new segment or remove the old file yourself).
    [[nodiscard]] static Result<std::unique_ptr<SegmentWriter>> create(
        const std::filesystem::path& path, const ClockDomainRegistry& clocks,
        const SegmentOptions& options = {});

    ~SegmentWriter();

    SegmentWriter(const SegmentWriter&) = delete;
    SegmentWriter& operator=(const SegmentWriter&) = delete;

    /// Append one event. `header.id` is assigned by the writer; the caller's
    /// value is ignored (returned, though, so the caller can record it).
    ///
    /// Rejects:
    ///   * payloads larger than `kMaxPayloadBytes` (invalid_argument);
    ///   * events whose clock domain is unknown or uncalibrated (not_found),
    ///     because a trace must be interpretable without the capture host;
    ///   * a payload hash that contradicts `header.payload_hash` when set
    ///     (corrupt_data) -- a caller-supplied hash is a claim we can check.
    [[nodiscard]] Result<EventId> append(const EventHeader& header,
                                         std::span<const std::byte> payload);

    /// Flush the final block, write the index and footer, optionally fsync.
    /// Idempotent; returns `io_error` if the stream is already bad.
    [[nodiscard]] Status finalize();

    [[nodiscard]] std::uint64_t event_count() const noexcept { return event_count_; }
    [[nodiscard]] std::uint64_t block_count() const noexcept { return block_count_; }
    [[nodiscard]] std::uint64_t bytes_written() const noexcept { return bytes_written_; }
    [[nodiscard]] bool finalized() const noexcept { return finalized_; }

private:
    SegmentWriter(std::ofstream stream, SegmentOptions options, ClockDomainRegistry clocks,
                  std::uint64_t segment_id, std::int64_t created_ns);

    [[nodiscard]] Status write_file_header();
    [[nodiscard]] Status flush_block();

    std::ofstream stream_{};
    SegmentOptions options_{};
    ClockDomainRegistry clocks_{};
    std::uint64_t segment_id_{0};
    std::int64_t created_ns_{0};

    std::vector<std::byte> block_buffer_{};
    std::uint32_t block_events_{0};
    std::uint64_t next_id_{0};
    std::uint64_t event_count_{0};
    std::uint64_t block_count_{0};
    std::uint64_t bytes_written_{0};

    struct IndexEntry {
        std::uint64_t first_event_id{0};
        std::uint64_t block_offset{0};
        std::uint32_t block_bytes{0};
        std::uint32_t event_count{0};
    };
    std::vector<IndexEntry> index_{};

    bool finalized_{false};
};

/// Metadata recovered from a segment's header.
struct SegmentHeader {
    std::uint32_t version{0};
    std::uint64_t segment_id{0};
    std::int64_t created_ns{0};
    std::string label{};
};

/// What a scan actually read, including damage.
struct ScanStats {
    std::uint64_t events_read{0};
    std::uint64_t blocks_read{0};
    std::uint64_t bytes_read{0};
    bool truncated{false};       ///< File ended inside a block or footer.
    bool checksum_failed{false}; ///< A block's CRC disagreed with its bytes.
    bool footer_missing{false};  ///< No valid footer: capture did not finalize.
    std::uint64_t first_bad_offset{0};
    std::string reason{};
};

/// Sequential reader over one segment.
///
/// Contract: `next()` yields events in *stored* order, which is capture-arrival
/// order. It never claims that this order is causal; see `ReplaySession`.
class SegmentReader {
public:
    /// Open and parse the header + clock table. The registry passed in is filled
    /// with the segment's clock domains, replacing its contents.
    [[nodiscard]] static Result<std::unique_ptr<SegmentReader>> open(
        const std::filesystem::path& path, ClockDomainRegistry& clocks);

    SegmentReader(const SegmentReader&) = delete;
    SegmentReader& operator=(const SegmentReader&) = delete;

    /// Read the next event. Returns `false` (in the Result) at a clean end.
    [[nodiscard]] Result<bool> next(EventRecord& out);

    /// Rewind to the first event; keeps the parsed header.
    [[nodiscard]] Status rewind();

    [[nodiscard]] const SegmentHeader& header() const noexcept { return header_; }
    [[nodiscard]] const ScanStats& stats() const noexcept { return stats_; }
    [[nodiscard]] const ClockDomainRegistry& clocks() const noexcept { return clocks_; }

    /// Reset the scan statistics (used between passes by the verifier).
    void reset_stats() noexcept { stats_ = ScanStats{}; }

private:
    SegmentReader(std::ifstream stream, ClockDomainRegistry clocks, SegmentHeader header,
                  std::uint64_t events_offset);

    [[nodiscard]] Status load_block();

    std::ifstream stream_{};
    ClockDomainRegistry clocks_{};
    SegmentHeader header_{};
    ScanStats stats_{};
    std::uint64_t events_offset_{0};

    std::vector<std::byte> block_{};
    std::size_t cursor_{0};
    std::uint32_t events_left_{0};
    bool eof_{false};
};

/// Encode one event (header + payload) in the ledger's record layout.
///
/// Exposed for tests and for tools that need to hash the exact bytes on disk;
/// not part of the stable adapter API.
[[nodiscard]] std::vector<std::byte> encode_event_record(const EventHeader& header,
                                                         std::span<const std::byte> payload);

/// Decode a record previously produced by `encode_event_record`.
[[nodiscard]] Result<EventHeader> decode_event_header(std::span<const std::byte> record);

/// Derived interval for an event, from the registry's calibration history.
[[nodiscard]] Result<TimeInterval> resolve_interval(const ClockDomainRegistry& clocks,
                                                    const EventHeader& header);

}  // namespace chronos
