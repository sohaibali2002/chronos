// adapters/itch.hpp
// =================
//
// NASDAQ TotalView-ITCH 5.0: a real market-data adapter.
//
// What ITCH is
// ------------
// A binary, big-endian, length-prefixed message stream. Each message describes
// one event in Nasdaq's *order-level* book: an order is added, executed,
// cancelled, deleted or replaced, and completed trades are printed. It carries
// no account identity and no sequence number inside the message body -- the
// per-day sequence number lives in the transport framing (MoldUDP64 over UDP,
// or SoupBinTCP over TCP) and Nasdaq's historical files are just the messages
// back to back with a two-byte length in front.
//
// The mapping problem, stated plainly
// -----------------------------------
// CHRONOS models the *price level* (`BookAdd`, `BookUpdate`, `BookDelete`), not
// individual orders. Emitting one `BookAdd` per ITCH "add order" message would
// be a lie: it would say a level appeared when in truth one order arrived at a
// level that may already hold a thousand. So this adapter does what a real feed
// handler does: it keeps the order references the wire gave it, computes the
// resulting level total from them, and emits **one event per level change**.
//
//   * An add whose price level was empty            -> `book_add`  (total)
//   * An add, execute, cancel or replace that
//     leaves the level populated                    -> `book_update` (new total)
//   * A message that empties the level              -> `book_delete`
//   * An execution that printed                    -> `trade` (and the level change)
//
// Consequences you can check, and the docs state rather than hide:
//   * One wire message can produce two events (execution: trade + level change;
//     replace: removal + insertion). `ImportReport::extra_events_from_one_record`
//     counts them.
//   * The emitted quantity is a *derived* level total. It is computed from bytes
//     on the wire, not invented, but it is not a field the venue published. The
//     manifest records this projection by name (`projection=level_aggregate`).
//   * Messages whose order reference is unknown -- a capture that starts mid-day,
//     or one with a gap -- are counted as `rejected`, never guessed at.
//
// What is *not* modelled
// ----------------------
// Stock directory (`R`), system events (`S`), trading actions (`H`), MWCB
// (`V`,`W`), IPO (`K`,`J`), LULD (`L`), Reg SHO (`Y`), Market Participant
// Position (`B`,`N`) and the cross-trade/NOII families. None of them change the
// book or print a trade, so they are counted in `by_type` and skipped. Nothing
// is discarded silently.
//
// Clock
// -----
// ITCH stamps every message with a 6-byte, nanosecond-resolution counter "since
// midnight". It is a *tape* counter, not a UTC time: it has no timezone, no
// leap-second handling and no date. The adapter therefore registers a domain
// named `itch-tape` with 1 ns resolution, and a single calibration that maps
// tick 0 to your `day_start_ns`. Set `day_start_ns` to the UTC nanoseconds of
// the session's midnight if you want trace times comparable with a FIX capture;
// leave it at 0 and the trace is a pure ordering (still fully verifiable).
// `tape_uncertainty_ns` is your statement about how well the tape's clock is
// disciplined on that day -- default 0 claims nothing beyond resolution.
//
// Formats implemented (TotalView-ITCH 5.0 message layouts, big-endian)
// -------------------------------------------------------------------
//   A Add Order (no MPID)        36 bytes: locate u16, tracking u16, ts u48,
//                                ref u64, side c, shares u32, stock 8s, price u32
//   F Add Order (MPID)           40 bytes: A + attribution 4s
//   E Order Executed             31 bytes: locate, tracking, ts, ref, shares u32,
//                                match u64
//   C Order Executed w/ Price    36 bytes: E + printable c, price u32
//   X Order Cancel               23 bytes: locate, tracking, ts, ref, shares u32
//   D Order Delete               19 bytes: locate, tracking, ts, ref
//   P Trade                      44 bytes: locate, tracking, ts, ref, side c,
//                                shares u32, stock 8s, price u32, match u64
//   U Order Replace              35 bytes: locate, tracking, ts, oldref u64,
//                                newref u64, shares u32, price u32
// Prices are u32 in units of 1/10000 of a dollar. The adapter stores them
// unscaled: a price is an integer on the venue's grid, never a float.
// `stock_locate` (u16) is used as the `InstrumentId` because it is the stable
// id the feed itself uses; the 8-byte symbol is deliberately *not* hashed into
// an id, which would make two different symbols collide under FNV-1a by chance.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

#include "chronos/adapters/import.hpp"
#include "chronos/core/result.hpp"
#include "chronos/time/clock.hpp"

namespace chronos {

struct ItchConfig {
    /// Logical stream. One capture file is one stream.
    StreamId stream{kItchTapeStream};
    SourceId source{kItchSource};

    /// Reference time (trace timescale, UTC ns since the epoch) that the tape's
    /// 00:00:00 corresponds to. Zero means "this trace is an ordering only".
    Nanoseconds day_start_ns{0};

    /// Half-width (ns) of the extra uncertainty you want on every tape stamp,
    /// on top of the 1 ns resolution the format provides.
    Nanoseconds tape_uncertainty_ns{0};

    /// True when the file is a MoldUDP64 packet capture rather than Nasdaq's
    /// plain length-prefixed file format. MoldUDP64 is the only framing that
    /// carries a real sequence number, so it is the only framing that lets the
    /// verifier detect a gap; with plain ITCH files every event's
    /// `source_sequence` is `kNoSequence` and gap detection has nothing to work
    /// with. Stated here so nobody mistakes "no gaps reported" for "no gaps".
    bool mold_udp64{false};

    /// Price scale of the wire format, recorded in the manifest. It is *not*
    /// applied: prices stay in the venue's integer units. 4 is ITCH 5.0's
    /// implied-decimals value and the only value Nasdaq has used.
    std::uint32_t price_decimals{4};

    /// Refuse to track more than this many live order references. A capture
    /// that exceeds it is either not an ITCH tape or is being parsed with the
    /// wrong framing; failing loudly beats exhausting memory.
    std::uint64_t max_tracked_orders{4'000'000};
};

/// Parse an ITCH tape held in memory.
///
/// Returns `corrupt_data` (with the byte offset in the message) when the
/// framing is damaged: a length that runs past the end of the buffer, a message
/// shorter than its declared body, or a message that is too short for its type.
/// Evidence defects inside well-framed messages (an unknown order reference, an
/// execution larger than the resting order) do not fail the import; they are
/// counted in `report.rejected` and named in `report.notes`.
[[nodiscard]] Result<ImportedTrace> parse_itch(std::span<const std::byte> bytes,
                                               const ItchConfig& config);

/// Parse and write in one step. Convenience for the CLI and the tests.
[[nodiscard]] Status import_itch(std::span<const std::byte> bytes, const ItchConfig& config,
                                 const std::filesystem::path& out_path,
                                 Manifest* provenance = nullptr, ImportReport* report = nullptr);

}  // namespace chronos
