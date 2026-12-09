// adapters/import.hpp
// ===================
//
// The common shape every *real* (non-synthetic) data adapter produces.
//
// Why this file exists
// --------------------
// `synthetic_feed.hpp` generates evidence from a seed. A real adapter reads
// bytes that came off a wire and turns them into the same thing the rest of
// CHRONOS consumes: a clock table plus an ordered list of `EventRecord`s.
// Without a shared vocabulary each adapter would invent its own return type and
// the CLI would need a branch per adapter. This header is that vocabulary, and
// it is deliberately small.
//
// What an adapter must NOT do
// ---------------------------
// * It must not invent a field the wire did not carry. When a mapping needs
//   data the protocol does not provide (an aggressor side, a level total), the
//   adapter either derives it from *other bytes it actually read* -- and says
//   so in its header comment and in the manifest -- or it emits no event.
// * It must not silently drop bytes. Every record the parser sees lands in
//   exactly one counter in `ImportReport`: emitted as an event, skipped by
//   design (a session message, a message type this framework has no model for),
//   or rejected (structurally unusable). `records_seen == events_emitted +
//   skipped + rejected + extra_events_from_one_record` is the accounting
//   identity each adapter maintains; tests assert it.
// * It must not continue past a corrupt record. A capture whose framing is
//   damaged cannot be re-synchronised without guessing where the next record
//   starts, and guessing is the failure mode CHRONOS exists to prevent. The
//   parsers therefore return `corrupt_data` with the byte offset.
//
// Time
// ----
// Every event carries a raw tick value on a named clock domain *and* the
// interval that tick value resolves to. Adapters never compute the interval
// themselves: they register a domain with an honest resolution and uncertainty,
// register a calibration that maps its ticks onto the trace's reference
// timescale, and ask the domain to resolve the observation. That way the
// uncertainty a protocol's timestamp format imposes (ITCH nanoseconds since
// midnight, FIX milliseconds since the epoch) shows up in the trace as interval
// width instead of being silently rounded away.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "chronos/core/manifest.hpp"
#include "chronos/core/result.hpp"
#include "chronos/event/event.hpp"
#include "chronos/time/clock.hpp"

namespace chronos {

// ---------------------------------------------------------------------------
// Result of one import
// ---------------------------------------------------------------------------

/// Accounting for what happened to every record the parser read.
///
/// The counts are the adapter's honesty statement: a report that says
/// "1200 events" while 400 book messages were quietly dropped is the kind of
/// overclaim the manifest exists to prevent. The manifest written by
/// `write_imported_segment` records all of these numbers verbatim.
struct ImportReport {
    /// Adapter name ("itch", "fix"), matching the CLI's `--adapter` value.
    std::string adapter{};

    /// Logical records examined: ITCH messages (including the ones inside a
    /// MoldUDP64 packet), FIX messages.
    std::uint64_t records_seen{0};

    /// Events written to the trace.
    std::uint64_t events_emitted{0};

    /// Records that produced no event by design: session/administrative
    /// messages, message types CHRONOS has no payload model for, trade prints
    /// the venue marked non-printable, and order-level messages that were
    /// absorbed into a level update.
    std::uint64_t skipped{0};

    /// Records that were structurally unusable (unknown order reference, an
    /// order reference already used, a quantity larger than the resting order).
    /// These are *evidence* defects: the capture is incomplete or out of order.
    /// They never abort the import, they are counted and named in `notes`.
    std::uint64_t rejected{0};

    /// Events beyond one per record. One wire message can be two facts: an
    /// execution both prints a trade and reduces the resting level, and a
    /// replace both removes one level entry and adds another. Keeping this
    /// separate is what makes the accounting identity checkable:
    ///   records_seen + extra_events_from_one_record
    ///     == events_emitted + skipped + rejected
    std::uint64_t extra_events_from_one_record{0};

    /// Count per wire message type (ITCH type byte, FIX MsgType), including the
    /// ones that were skipped. This is the first thing to look at when a trace
    /// has far fewer events than expected.
    std::map<std::string, std::uint64_t> by_type{};

    /// Human-readable observations, bounded to `kMaxImportNotes`. Notes are for
    /// the operator, not for control flow: nothing in the framework depends on
    /// their content, so they may change wording between versions.
    std::vector<std::string> notes{};

    /// Maximum number of notes kept; further notes are counted in
    /// `notes_suppressed` so a pathological capture cannot grow the report
    /// without bound.
    static constexpr std::size_t kMaxImportNotes = 64;
    std::uint64_t notes_suppressed{0};

    /// Append a note, or count it as suppressed past the bound.
    void note(std::string text);
};

/// A parsed capture: the clock table, the events, and the accounting.
struct ImportedTrace {
    ClockDomainRegistry clocks;
    std::vector<EventRecord> events;
    ImportReport report;
};

// ---------------------------------------------------------------------------
// Shared plumbing
// ---------------------------------------------------------------------------

/// One stream id per physical source is the rule; these are the defaults the
/// CLI and the tests use when nothing else is configured.
inline constexpr StreamId kItchTapeStream = 1;
inline constexpr StreamId kFixSessionStream = 1;

/// Source ids used in `EventHeader::source` so a trace can say which adapter
/// produced each event even when two adapters are concatenated into one file.
inline constexpr SourceId kItchSource = 60;
inline constexpr SourceId kFixSource = 61;

/// Read a whole file into memory.
///
/// Binary, exact length, no line-ending translation. A capture adapter needs
/// the bytes as they landed on disk; `std::ifstream` in text mode on Windows
/// would rewrite 0x0D0A and change every offset in the error messages.
///
/// Returns `io_error` with a message naming the path and the OS reason.
[[nodiscard]] Result<std::vector<std::byte>> read_file_bytes(const std::filesystem::path& path);

/// Write a parsed capture as a ledger segment and fill the provenance manifest.
///
/// `label` is stored in the segment header (the venue or session name, for
/// `chronos inspect`). When `provenance` is non-null it receives the adapter
/// accounting, the clock domains this adapter declared, and the trace's byte
/// size, so a run manifest can state where its evidence came from without
/// re-reading the segment.
[[nodiscard]] Status write_imported_segment(const ImportedTrace& trace,
                                            const std::filesystem::path& path,
                                            std::string_view label, Manifest* provenance = nullptr);

}  // namespace chronos
