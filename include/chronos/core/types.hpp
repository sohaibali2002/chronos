// CHRONOS -- causal execution verification for low-latency trading systems.
//
// core/types.hpp
// ==============
//
// The smallest vocabulary the whole framework shares: the identifier types, the
// time unit, and a handful of capacity constants. Nothing in this header
// depends on anything else in CHRONOS, which keeps it usable from every layer
// (and from an embedding application's hot path without pulling in the world).
//
// Design notes
// ------------
// * Identifiers are distinct typedefs, not bare integers, so that a compile-time
//   error rather than a silent mix-up catches `stream` passed where `event_id`
//   was expected. They are `using` aliases rather than strong structs because
//   the code is arithmetic-heavy and the aliases keep templates readable.
//
// * Every timestamp in CHRONOS is a signed 64-bit count of nanoseconds on a
//   *reference* timescale, not necessarily CLOCK_REALTIME. Which reference
//   timescale is a property of the trace, recorded in the ledger header, so an
//   analyst can tell whether `0` means 1970 or the start of a capture session.
//   Signed because differences and clock offsets are naturally signed.
//
// * `kNoSequence` is the explicit "the source gave me no sequence number"
//   marker. Sequence-based gap detection must never treat it as `0`, because
//   plenty of feeds legitimately start at zero.
//
// * Capacity constants are compile-time bounds chosen so that a malformed or
//   hostile trace file cannot make the reader allocate without limit. See
//   doc/explanation/design-decisions.md (the "no guessing" entries).

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace chronos {

// ---------------------------------------------------------------------------
// Identity
// ---------------------------------------------------------------------------

/// Stable identity of an event within one trace.
///
/// IMPORTANT: this is *identity*, never evidence of order. Ids are assigned in
/// capture-arrival order at one capture point, which is a property of the
/// observer, not of the observed system. `events are ordered by id` is exactly
/// the assumption CHRONOS exists to refuse; see doc/explanation/evidence-model.md.
using EventId = std::uint64_t;

/// Identity of an ordered stream: one feed, one adapter, one transport path.
/// Sequence numbers are only meaningful inside a single stream.
using StreamId = std::uint32_t;

/// Identity of a clock domain (exchange clock, NIC clock, TSC, ...).
using ClockDomainId = std::uint16_t;

/// Identity of a strategy instance inside a process.
using StrategyId = std::uint32_t;

/// Identity of a capture source (venue, process, adapter).
using SourceId = std::uint32_t;

/// Identity of an instrument, opaque to the framework.
using InstrumentId = std::uint32_t;

/// Identity of a client order, opaque to the framework.
using OrderId = std::uint64_t;

/// Sentinel for "this source does not provide sequence numbers".
inline constexpr std::uint64_t kNoSequence = std::numeric_limits<std::uint64_t>::max();

/// Sentinel for "unset identifier".
inline constexpr std::uint64_t kInvalidId = std::numeric_limits<std::uint64_t>::max();

// ---------------------------------------------------------------------------
// Time
// ---------------------------------------------------------------------------

/// Nanoseconds on the trace's reference timescale.
///
/// Signed 64 bits spans ~292 years, enough for any plausible trace and for
/// negative offsets produced when aligning clock domains.
using Nanoseconds = std::int64_t;

/// Raw ticks on a clock domain's own counter.
using Ticks = std::int64_t;

// ---------------------------------------------------------------------------
// Format and capacity constants
// ---------------------------------------------------------------------------

/// On-disk ledger format version. Bumped only for incompatible layout changes;
/// additive changes use the schema registry instead (see doc/reference/formats.md).
inline constexpr std::uint32_t kLedgerFormatVersion = 1;

/// Largest payload a single event record may carry, in bytes.
///
/// 4 KiB covers the largest realistic market-data message (ITCH add-with-attribution
/// is 40 bytes; FIX with a full order is a few hundred) while keeping the ledger's
/// per-block memory bounded: a writer never needs more than block_events * 4 KiB.
inline constexpr std::uint32_t kMaxPayloadBytes = 4096;

/// Largest number of clock domains one trace may declare.
inline constexpr std::uint16_t kMaxClockDomains = 64;

/// Largest number of price levels tracked per side in the reference order book.
/// The reducer reports overflow explicitly instead of silently dropping levels.
inline constexpr std::uint32_t kMaxBookLevels = 128;

}  // namespace chronos
