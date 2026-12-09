// adapters/fix.hpp
// =================
//
// FIX 4.4: a real *private* (order/session) adapter.
//
// What FIX is
// -----------
// A text protocol. Each message is a sequence of `tag=value` fields separated
// by SOH (0x01), with three structural fields every implementation can check:
//
//   8=BeginString       "FIX.4.4"
//   9=BodyLength        byte count of the body (see the check below)
//   35=MsgType          what the message means
//   34=MsgSeqNum        per-session sequence number
//   52=SendingTime      UTC, millisecond resolution, "YYYYMMDD-HH:MM:SS.sss"
//   10=CheckSum         three digits, sum of every preceding byte mod 256
//
// This adapter reads *captured* FIX traffic -- a gateway's session log, a
// tee from the order management system -- and turns it into the order-lifecycle
// events CHRONOS already models. It does not speak the protocol: it never sends,
// acknowledges or retransmits anything, and it does not implement session
// recovery. A Resend Request is read as an administrative message and skipped.
//
// What is mapped
// --------------
//   35=D  NewOrderSingle        -> order_new     (11 order, 55 symbol, 54 side,
//                                                44 price, 38 quantity)
//   35=F  OrderCancelRequest    -> order_cancel  (11 order id, 38 quantity)
//   35=8  ExecutionReport, 150=:
//         0 (New)               -> order_ack
//         F (Trade), 1 (Partial)-> order_fill    (32 LastQty, 31 LastPx)
//         4 (Canceled)          -> order_cancel_ack
//
// What verification will say about such a capture
// -----------------------------------------------
// `150=4` maps to `order_cancel_ack`, and CHRONOS's order state machine treats an
// ack with no preceding `order_cancel` as a conflict (`CF-03`). That is deliberate
// and it is the right answer: a drop copy that contains execution reports but not
// the outbound cancel requests has a missing request leg. The adapter does not
// paper over it by inventing a cancel request, so expect `CF-03` on such a capture
// and capture both legs if you want the lifecycle to close. Venue-initiated
// cancels (expiry, self-match prevention) land in the same place: the framework
// has no payload that says "the venue ended this order on its own".
//
// Everything else is counted and skipped: session messages (0 Heartbeat,
// 1 TestRequest, 2 Resend Request, 4 SequenceReset, 5 Logout, A Logon),
// 9 OrderCancelReject, 8 Rejected/CancelPending/Replaced/Expired execution
// reports. That last group is the one worth being explicit about: a rejected
// order has no lifecycle payload in CHRONOS's vocabulary, and inventing an
// `order_cancel_ack` for it would claim the venue confirmed a cancel that never
// happened. It is reported as skipped instead, with the count visible.
//
// The three structural checks are enforced, and they are real:
//   * BodyLength must equal the bytes from just after the `9=` field's
//     delimiter up to and including the delimiter before `10=`. This catches
//     truncation and concatenation, the two ways a text capture goes wrong.
//   * CheckSum must equal the sum of all preceding bytes mod 256. This catches
//     bit flips and encoding damage that leave the lengths intact.
//   * Duplicate tags are rejected. FIX forbids them, and taking "last one wins"
//     is how a capture with a spliced field reads as plausible nonsense.
// A violation returns `corrupt_data` with the byte offset: the parser does not
// resynchronise, because guessing where the next message starts is exactly the
// guessing CHRONOS exists to prevent.
//
// Clock
// -----
// `52=SendingTime` is an absolute UTC timestamp at millisecond resolution. The
// adapter registers a `fix-session` domain with 1 ms resolution (so every event
// interval is at least +/-1 ms, which is honest about the format's truncation)
// and a calibration mapping wall-clock nanoseconds directly. It is the *sender's*
// stamp: it says when the message was written, not when it arrived. A capture
// with a receive-side timestamp would be a second domain and a second
// calibration; that requires bytes this adapter does not have, so it is not
// claimed here.
//
// Identifiers
// -----------
// `ClOrdID` (11) and `OrderID` (37) are free text. A numeric value is used as
// the order id verbatim; a non-numeric one becomes its FNV-1a 64 hash. That is
// deterministic and stable across runs, and collisions between two distinct
// 64-bit hashes are not a practical risk -- but it *is* a hash, so the manifest
// notes it once when it happens rather than pretending an id was on the wire.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "chronos/adapters/import.hpp"
#include "chronos/core/result.hpp"
#include "chronos/time/clock.hpp"

namespace chronos {

struct FixConfig {
    /// Logical stream. One capture file is one FIX session; mixing two sessions
    /// in one file would produce interleaved sequence numbers, which is a real
    /// defect the session check reports rather than repairs.
    StreamId stream{kFixSessionStream};
    SourceId source{kFixSource};

    /// Decimal places prices are stored at. FIX carries decimal text, so the
    /// adapter converts *exactly* or rejects the message: a price with more
    /// significant decimals than this cannot be represented on the declared grid
    /// and silently rounding it would change what the order was.
    std::uint32_t price_decimals{4};

    /// Symbol (55) -> instrument id. Anything not listed falls back to
    /// `0x8000'0000 | (fnv1a32(symbol) & 0x7FFF'FFFF)`, which is stable across
    /// runs but is a hash; supply a table when you need ids that match another
    /// source.
    std::vector<std::pair<std::string, InstrumentId>> instruments{};
};

/// Parse a captured FIX session held in memory.
///
/// Returns `corrupt_data` (naming the byte offset) for a message that fails the
/// structural checks. A *semantic* defect -- an execution report for an order
/// this capture never saw, an unparseable price -- is counted in
/// `report.rejected` and named in `report.notes`, because a capture can be
/// partial without being damaged.
[[nodiscard]] Result<ImportedTrace> parse_fix(std::span<const std::byte> bytes,
                                              const FixConfig& config);

/// Parse and write in one step.
[[nodiscard]] Status import_fix(std::span<const std::byte> bytes, const FixConfig& config,
                                const std::filesystem::path& out_path,
                                Manifest* provenance = nullptr, ImportReport* report = nullptr);

}  // namespace chronos
