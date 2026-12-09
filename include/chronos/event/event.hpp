// event/event.hpp
// ===============
//
// The unit of evidence: an event, its provenance, and its payload.
//
// What an event must answer
// -------------------------
// For CHRONOS to be useful, every event has to answer five questions without
// consulting anything outside the record:
//
//   1. What happened?              -> schema_id + payload
//   2. Where did it come from?     -> source, stream
//   3. In what order was it sent?  -> source_sequence (optional, per stream)
//   4. When, within what bounds?   -> clock domain + ticks + read uncertainty
//   5. How good is the evidence?   -> quality flags
//
// A timestamped log with only (1) and a wall-clock second is what conventional
// observability offers, and it is exactly what cannot reconstruct a strategy's
// knowledge. So the record is explicitly layered: `EventHeader` is fixed-layout
// provenance that the ledger stores verbatim; `payload` is a schema-tagged blob
// the reducers interpret; `TimeInterval` is *derived* at read time from the
// clock calibration, never stored, so re-calibrating a trace is possible
// without rewriting a single byte of it.
//
// Quality flags are not decoration
// --------------------------------
// The framework's output classes -- observed, reconstructed, inferred, modelled
// -- depend on whether an event was captured normal, recovered from a gap,
// synthesised by a simulator, or reconstructed from a sibling stream. Dropping
// the flags turns every report into a claim without a warrant, so they travel
// with the record and are surfaced in every JSON report.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/time/interval.hpp"

namespace chronos {

/// How the evidence behind an event was obtained.
///
/// The order is meaningful: lower values are stronger evidence. Reports sort and
/// aggregate by it, and the verifier refuses to draw "before" conclusions from
/// anything weaker than `recovered` unless explicitly configured to.
enum class EvidenceClass : std::uint8_t {
    observed = 0,      ///< Captured at the moment it happened, normal path.
    recovered = 1,     ///< Recovered from a gap using sequence numbers.
    reconstructed = 2, ///< Derived from another stream (e.g. fill from a print).
    inferred = 3,      ///< Deduced by a model, not present in the trace.
    modelled = 4,      ///< Produced by a simulator; exists only in counterfactuals.
};

[[nodiscard]] std::string_view to_string(EvidenceClass value) noexcept;

/// Bit flags describing the provenance defects and strengths of one event.
enum class Quality : std::uint32_t {
    none = 0,
    observed = 1u << 0,     ///< Arrived through the normal capture path.
    recovered = 1u << 1,    ///< Filled in from a detected gap.
    duplicated = 1u << 2,   ///< Same source sequence seen twice.
    gap_adjacent = 1u << 3, ///< Immediately follows a detected gap.
    clock_uncertain = 1u << 4, ///< Resolution is below the domain's floor (coarse clock).
    truncated = 1u << 5,    ///< Record was cut short; payload is partial.
    synthetic = 1u << 6,    ///< Injected by the simulator, never on the wire.
    reordered = 1u << 7,    ///< Arrival order contradicted proven causal order.
};

[[nodiscard]] constexpr Quality operator|(Quality a, Quality b) noexcept {
    return static_cast<Quality>(static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b));
}
[[nodiscard]] constexpr Quality operator&(Quality a, Quality b) noexcept {
    return static_cast<Quality>(static_cast<std::uint32_t>(a) & static_cast<std::uint32_t>(b));
}
constexpr Quality& operator|=(Quality& a, Quality b) noexcept { return a = a | b; }

[[nodiscard]] constexpr bool has_flag(Quality set, Quality flag) noexcept {
    return (set & flag) == flag;
}

/// Comma-separated flag names, for reports. Example: "observed,recovered".
[[nodiscard]] std::string quality_name(Quality quality);

/// Schema identifiers for payloads shipped with the framework.
///
/// An adapter is free to define its own ids above `vendor_base`; they are stored
/// as opaque integers, so a third-party schema needs no framework change.
enum class SchemaId : std::uint32_t {
    none = 0,
    book_add = 1,
    book_update = 2,
    book_delete = 3,
    trade = 4,
    order_new = 5,
    order_ack = 6,
    order_fill = 7,
    order_cancel = 8,
    order_cancel_ack = 9,
    decision = 10,
    timer = 11,
    vendor_base = 0x8000'0000u,
};

/// Fixed-layout provenance record. This is the thing the ledger stores.
///
/// Field order matters: `encode_event_header` writes it in declaration order,
/// and the on-disk format is documented in doc/reference/formats.md. Changing
/// the layout means bumping `kLedgerFormatVersion`.
struct EventHeader {
    /// Capture-assigned identity, monotonically increasing per segment.
    EventId id{0};

    /// Logical stream (feed, adapter, transport). Sequence numbers are per stream.
    StreamId stream{0};

    /// Origin of the data (venue id, process id).
    SourceId source{0};

    /// Producer sequence number, or `kNoSequence` when the feed does not number.
    std::uint64_t source_sequence{kNoSequence};

    /// Payload interpretation.
    SchemaId schema{SchemaId::none};

    /// Byte length of the payload that follows the header.
    std::uint32_t payload_size{0};

    /// FNV-1a 64 of the payload; detects payload/header mismatch on read.
    std::uint64_t payload_hash{0};

    /// Provenance flags; see `Quality`.
    Quality quality{Quality::none};

    /// Clock domain the raw stamp came from.
    ClockDomainId clock_domain{0};

    /// Calibration that was current when the event was captured (provenance).
    std::uint32_t calibration_id{0};

    /// Raw ticks as read. Kept raw so re-calibration is possible.
    Ticks raw_ticks{0};
};

/// Cheap borrowed view used by reducers and contracts: never owns memory.
struct EventView {
    const EventHeader* header{nullptr};
    std::span<const std::byte> payload{};
    TimeInterval interval{};
};

/// Owning record, as produced by the ledger reader and the simulator.
///
/// `payload` is heap-allocated because a trace is unbounded; the replay engine
/// hands out `EventView`s so downstream code never copies them.
class EventRecord {
public:
    EventRecord() = default;

    EventRecord(EventHeader header, TimeInterval interval, std::vector<std::byte> payload)
        : header_(header), interval_(interval), payload_(std::move(payload)) {}

    [[nodiscard]] const EventHeader& header() const noexcept { return header_; }
    [[nodiscard]] EventHeader& header() noexcept { return header_; }
    [[nodiscard]] const TimeInterval& interval() const noexcept { return interval_; }
    [[nodiscard]] TimeInterval& interval() noexcept { return interval_; }
    [[nodiscard]] const std::vector<std::byte>& payload() const noexcept { return payload_; }
    [[nodiscard]] EventId id() const noexcept { return header_.id; }
    [[nodiscard]] StreamId stream() const noexcept { return header_.stream; }

    /// Borrowed view of this record, valid while the record lives.
    [[nodiscard]] EventView view() const noexcept {
        return EventView{&header_, std::span<const std::byte>(payload_.data(), payload_.size()),
                         interval_};
    }

private:
    EventHeader header_{};
    TimeInterval interval_{};
    std::vector<std::byte> payload_{};
};

/// Evidence class implied by an event's quality flags.
///
/// Precedence is the honest one: an event that is both synthetic and recovered
/// is synthetic, because it never existed on the wire.
[[nodiscard]] EvidenceClass evidence_class_of(const EventHeader& header) noexcept;

}  // namespace chronos
