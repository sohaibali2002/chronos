// scenario/scenario.hpp
// =====================
//
// Fault injection: deterministic, recorded damage.
//
// Why this module exists
// ----------------------
// A temporal contract is only credible if it has been shown to fire when the
// condition it names is actually present. A contract that passes every trace is
// indistinguishable from a contract that does nothing. This module manufactures
// the condition: it takes a faithful trace, damages it in one specified way, and
// writes the damaged copy as a new segment together with evidence of exactly
// what was done.
//
// Two properties make the damage useful rather than merely different:
//
//   * Determinism. The same base trace and the same scenario file produce the
//     same bytes, on every platform, forever. Nothing here reads the wall clock,
//     the environment or a random device. Where a fault needs a choice, it takes
//     it from a seeded PCG generator whose state is part of the record.
//
//   * Fidelity of the record. Every mutation sets the quality flag that names
//     it (`duplicated`, `reordered`, `truncated`) and every applied fault leaves
//     an entry in the evidence list. A damaged trace is therefore never mistaken
//     for captured evidence: `inspect` and every report carry the flags through.
//
// What is deliberately *not* done
// -------------------------------
// The module never edits a segment in place and never invents an event that the
// base trace did not contain (duplication repeats an existing record rather than
// synthesising one). Both would break the rule that a trace is evidence: an
// event either happened or the trace says it was manufactured.
//
// Relationship to `verify`
// ------------------------
// A scenario states its expectations in the same contract codes `verify` emits
// (`CF-01`, ...). `chronos scenario` runs the verifier over the damaged trace and
// compares the observed codes with the expected ones, so a fault-injection run
// is a pass/fail experiment rather than an eyeball exercise.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/event.hpp"
#include "chronos/time/clock.hpp"
#include "chronos/time/interval.hpp"
#include "chronos/verify/contract.hpp"

namespace chronos {

/// The faults the scenario language can inject.
///
/// Each kind names a failure the specification calls out as required: message
/// loss, duplicate delivery, delayed delivery, cross-stream reordering, a clock
/// step and a record cut short. The names are part of the file format, so they
/// are stable.
enum class FaultKind : std::uint8_t {
    /// Remove events. A sequenced stream then shows a hole at the next delivery.
    drop = 0,
    /// Deliver one event twice, second copy flagged `duplicated`.
    duplicate = 1,
    /// Move an event later in delivery order by `by` positions.
    delay = 2,
    /// Swap an event with its successor in delivery order.
    reorder = 3,
    /// Shift raw clock ticks, so the timestamps of later events move.
    clock_step = 4,
    /// Cut the last byte off a payload, so it no longer decodes.
    truncate_payload = 5,
    /// Move an event earlier in delivery order by `by` positions. This is the
    /// mirror of `delay`, and it is how a decision ends up in the capture before
    /// the book state it was supposedly taken from (CF-07).
    promote = 6,
};

/// Lower-case name, exactly as written in a scenario file.
[[nodiscard]] std::string_view to_string(FaultKind kind) noexcept;

/// Parse a fault name. Returns false for an unknown spelling.
[[nodiscard]] bool parse_fault_kind(std::string_view text, FaultKind& out) noexcept;

/// One line of a fault schedule: what to do, and to which events.
///
/// Index semantics: `at` is a 0-based position within the events of the selected
/// stream (or of the whole trace when no stream filter is given), counted in
/// delivery order *as the trace stands when this fault is applied*. Faults are
/// applied in file order, so an earlier `drop` shifts the positions a later
/// fault sees. This is stated plainly because it is the one thing about the
/// format that can surprise: the schedule is a sequence of edits, not a set of
/// independent edits against the original numbering.
struct FaultSpec {
    FaultKind kind{FaultKind::drop};

    /// Deliver only events from this stream. `nullopt` means every stream.
    std::optional<StreamId> stream{};

    /// Fixed starting position, or `kNoSequence` to choose positions with the
    /// scenario seed.
    std::uint64_t at{kNoSequence};

    /// How many events the fault touches (distinct events, for random choice).
    std::uint64_t count{1};

    /// `delay`: how many positions later to move. `promote`: how many positions
    /// earlier. Positive; 0 is a usage error.
    std::uint64_t by{0};

    /// `clock_step`: signed shift requested, in reference nanoseconds.
    Nanoseconds ns{0};
};

/// A parsed scenario file.
struct ScenarioSpec {
    /// Free-text name, recorded in the evidence and the output segment label.
    std::string name{"scenario"};
    /// Seed for every random choice in the schedule.
    std::uint64_t seed{0};
    std::vector<FaultSpec> faults;
    /// Contract codes the damaged trace is expected to produce.
    std::vector<ContractId> expected;
};

/// One event a fault touched.
struct AffectedEvent {
    /// Position in the trace at the moment the fault was applied.
    std::uint64_t position{0};
    /// Identity the event carried before injection.
    EventId source_id{0};
};

/// What one fault actually did.
struct FaultEvidence {
    /// 1-based position of the fault in the schedule.
    std::uint64_t ordinal{0};
    FaultKind kind{FaultKind::drop};
    /// Number of events changed; may be lower than `count` at the end of a trace.
    std::uint64_t affected{0};
    /// First few affected events (bounded, so a report cannot grow without limit).
    std::vector<AffectedEvent> events;
    /// `clock_step`: the shift actually achieved, in nanoseconds.
    Nanoseconds applied_ns{0};
    /// Human-readable one-liner for reports.
    std::string detail;
};

/// Result of applying a schedule.
struct ScenarioResult {
    std::vector<EventRecord> events;
    std::vector<FaultEvidence> evidence;
    std::uint64_t input_events{0};
};

/// Bounds enforced by the parser. A scenario file is operator input, so it is
/// read with explicit limits rather than through a general-purpose parser.
inline constexpr std::uint64_t kMaxScenarioFaults = 64;
inline constexpr std::uint64_t kMaxScenarioBytes = 64 * 1024;
inline constexpr std::uint64_t kMaxScenarioLineBytes = 512;
inline constexpr std::uint64_t kMaxEvidenceEvents = 32;

/// Parse a scenario document.
///
/// Grammar (one directive per line, `#` starts a comment):
///
///     name <free text>
///     seed <unsigned integer>
///     fault <kind> [stream=N] [at=N|random] [count=N] [by=N] [ns=N]
///     expect CF-0N
///
/// Returns `Status::invalid_argument` with a line number in the message for any
/// malformed line, unknown key, unknown fault kind or out-of-range value.
[[nodiscard]] Result<ScenarioSpec> parse_scenario(std::string_view text);

/// Read and parse a scenario file. Enforces `kMaxScenarioBytes`.
[[nodiscard]] Result<ScenarioSpec> load_scenario(const std::filesystem::path& path);

/// Apply a schedule to an in-memory trace.
///
/// `events` is consumed and returned damaged. `clocks` is needed because a clock
/// step changes raw ticks, and the interval each event carries must be recomputed
/// through the same calibration the reader would use -- otherwise the in-memory
/// verification and the written segment would disagree.
///
/// The function cannot fail on a well-parsed schedule: out-of-range positions
/// simply touch fewer events (or none), and the evidence says so. It returns
/// `Status::invalid_argument` only for a schedule `parse_scenario` would have
/// rejected.
[[nodiscard]] Result<ScenarioResult> apply_scenario(std::vector<EventRecord> events,
                                                   const ScenarioSpec& spec,
                                                   const ClockDomainRegistry& clocks);

/// Compare observed contract codes with a scenario's expectations.
///
/// `missing` holds expected codes the trace did not produce: those are failures,
/// because the experiment did not demonstrate what it claimed to demonstrate.
/// `extra` holds codes the trace produced that the scenario did not predict;
/// they are reported but do not fail the run, since one injected fault can
/// legitimately reveal more than one property (a lost message both opens a gap
/// and disturbs arrival order).
[[nodiscard]] bool expectations_met(std::span<const ContractId> observed,
                                    std::span<const ContractId> expected,
                                    std::vector<ContractId>* missing,
                                    std::vector<ContractId>* extra);

}  // namespace chronos
