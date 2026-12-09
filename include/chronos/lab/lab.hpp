// lab/lab.hpp
// ============
//
// The counterfactual architecture lab: one trace, several architectures, one
// verdict per architecture.
//
// The question this answers
// -------------------------
// "Would this decision have survived a different implementation?" A backtest
// answers that question with a single architecture and a single number. The lab
// answers it with a *comparison*: the same recorded inputs are pushed through
// several declared variants of the system, and the differences are classified
// by cause rather than merely counted.
//
// What a variant is, and what it is not
// -------------------------------------
// A variant is a set of *assumptions*, not a second implementation. It changes
// the three things that decide how a deterministic replay behaves:
//
//   1. `ordering`  -- how events with no proven causal relationship are
//                     sequenced. This is the axis that changes what the strategy
//                     could have known at each moment, and it is the only axis
//                     that can change a decision's *inputs*.
//   2. `latency`   -- the modelled order-entry delay handed to the execution
//                     twin. It cannot change a recorded decision; it changes
//                     only what fill a decision is modelled to obtain.
//   3. `queue`     -- the queue-position model (price-time or pessimistic),
//                     together with the declared queue ahead and traded volume.
//                     Also modelled-only.
//
// The split matters, and the report states it plainly: an ordering variant can
// produce a genuine divergence in the decisions, while a latency or queue
// variant can only move the *modelled* execution attached to identical
// decisions. Mislabelling the second kind as the first is how counterfactual
// studies end up claiming "a faster system would have traded differently" when
// all that changed was the fill simulator.
//
// Semantic comparison, not numeric comparison
// -------------------------------------------
// `chronos compare` answers "are these two runs the same?". The lab answers the
// harder question "are these two runs the same *up to the tolerance the operator
// declared*?", because a reordering that moves a price by one tick is a
// different answer from one that moves it by a pound. Each variant therefore
// carries `price_tolerance` and `quantity_tolerance`; a decision that differs
// inside them is reported as `within_tolerance`, which is a pass, and anything
// outside them is `decision_divergence`, which is a failure for the run.
//
// Evidence discipline
// -------------------
// Nothing here manufactures market data. `queue_ahead` and `traded` are declared
// per variant, and their defaults describe an *empty tape* -- nothing traded, so
// nothing fills. That is deliberately useless rather than flattering: a variant
// that wants to test execution has to state the market it assumes, and the
// report repeats that assumption on the same line as the number. Every fill
// carries `OutcomeClass::modelled` from the twin. A stated assumption that is
// wrong is a bug the reader can see; an unstated one is not.
//
// Relationship to the other commands
// ----------------------------------
//   compare   two traces, one verdict, no tolerance, no execution model
//   scenario  one trace, deliberately damaged, contract expectations
//   lab       one trace, several architectures, semantic verdict + experiment
//             manifest
//
// Exit-code contract (used by the CLI)
// ------------------------------------
// A lab run fails when a variant does not preserve the semantics the trace
// exhibited, beyond the tolerance its variant declared. That is a violation of
// the property the operator asked to test, so it uses the same exit code as a
// contract violation (5), not a usage or I/O error.

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "chronos/core/manifest.hpp"
#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/event.hpp"
#include "chronos/experiment/compare.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/time/clock.hpp"

namespace chronos {

// ---------------------------------------------------------------------------
// Variants
// ---------------------------------------------------------------------------

/// Queue-position model selected by a variant.
///
/// The two models in the twin bound the fill from above and below, which is what
/// makes a queue variant a sensitivity test rather than a prediction:
///
///   * `price_time`  -- trades consume the queue in front first, so a resting
///                      order fills once traded volume exceeds `queue_ahead`.
///                      Optimistic, and the default.
///   * `pessimistic` -- fills nothing until traded volume exceeds the queue
///                      ahead, with no partial credit beyond that bound.
///
/// The names are part of the file format and are therefore stable.
enum class LabQueueModel : std::uint8_t {
    price_time = 0,
    pessimistic = 1,
};

[[nodiscard]] std::string_view to_string(LabQueueModel model) noexcept;
[[nodiscard]] bool parse_lab_queue_model(std::string_view text, LabQueueModel& out) noexcept;

/// One architecture under test.
///
/// Defaults are chosen so that a variant that declares nothing is the trace
/// played back exactly as captured: evidence-based ordering, no modelled
/// latency, price-time queue, exact tolerances. The execution defaults (zero
/// queue ahead, zero traded volume) describe an empty tape on purpose, so an
/// undeclared execution assumption shows up as "no modelled fill" rather than as
/// a flattering number nobody asked for.
struct VariantSpec {
    /// Short identifier, unique within the file, used in every report line and
    /// in the experiment manifest (`variant.<i>.name`).
    std::string name{"baseline"};

    /// Replay ordering policy for this variant. The only axis that can change
    /// which decisions are reached, in which order, and with which inputs.
    OrderingPolicy ordering{OrderingPolicy::evidence_only};

    /// Modelled order-entry latency, in nanoseconds, applied to every order the
    /// variant replays. Zero means "assume instant", which is the honest default
    /// for a variant that is not testing latency.
    Nanoseconds latency{0};

    /// Queue-position model used to turn `queue_ahead` / `traded` into a fill.
    LabQueueModel queue{LabQueueModel::price_time};

    /// Seed for the twin's random draws. Two variants that differ only in seed
    /// should produce identical modelled fills under a fixed latency and a
    /// deterministic queue model, and the tests assert exactly that.
    std::uint64_t twin_seed{0};

    /// Quantity resting ahead of us at our price when the order is submitted.
    /// Declared, never inferred: the trace does not record other participants'
    /// queues, and pretending it does would be fabricated evidence.
    std::uint64_t queue_ahead{0};

    /// Quantity printed at our price during the exposure window. Same rule.
    std::uint64_t traded{0};

    /// Absolute price difference tolerated before a decision counts as diverged,
    /// in the trace's own price units. Zero means exact.
    std::int64_t price_tolerance{0};

    /// Absolute quantity difference tolerated, in the same units as the order.
    /// Zero means exact.
    std::uint64_t quantity_tolerance{0};
};

/// A parsed lab file.
///
/// `variants.front()` is the baseline: every other variant is classified against
/// it. The parser enforces that a file contains at least one variant, so a run
/// always has a reference point.
struct LabSpec {
    /// Free-text experiment name, recorded in the manifest.
    std::string name{"lab"};

    /// Seed for any choice the lab itself has to make. The current
    /// implementation makes none, and propagates the value into each variant
    /// that does not override `twin_seed`. It is recorded anyway so that a
    /// future variant kind can draw on it without a format change.
    std::uint64_t seed{0};

    std::vector<VariantSpec> variants;
};

/// Bounds enforced by the parser. A lab file is operator input, so it is read
/// with explicit limits instead of through a general-purpose parser: a file that
/// blows a bound is a usage error with a line number, not a slow run.
inline constexpr std::uint64_t kMaxLabVariants = 16;
inline constexpr std::uint64_t kMaxLabBytes = 64 * 1024;
inline constexpr std::uint64_t kMaxLabLineBytes = 512;

/// Parse a lab document.
///
/// Grammar (one directive per line, `#` starts a comment, blank lines ignored):
///
///     name <free text>                 # experiment name (optional)
///     seed <unsigned integer>          # lab seed (optional)
///     variant <name>                   # begins a stanza; first one is baseline
///     ordering captured|evidence_only|conservative
///     latency <nanoseconds>            # non-negative
///     queue price_time|pessimistic
///     twin_seed <unsigned integer>
///     queue_ahead <unsigned integer>
///     traded <unsigned integer>
///     price_tolerance <integer>        # non-negative
///     quantity_tolerance <unsigned integer>
///
/// Directives before the first `variant` line other than `name` and `seed` are
/// rejected rather than applied to an implicit baseline: a stray `latency` line
/// that silently configured a variant nobody named would be a trap.
///
/// Every failure is `Status::invalid_argument` with the 1-based line number in
/// the detail string. Duplicate variant names, an empty file and a file with no
/// variant are rejected.
[[nodiscard]] Result<LabSpec> parse_lab(std::string_view text);

/// Read and parse a lab file. Enforces `kMaxLabBytes` before parsing, so a huge
/// file is refused without being slurped into memory.
[[nodiscard]] Result<LabSpec> load_lab(const std::filesystem::path& path);

// ---------------------------------------------------------------------------
// Outcomes
// ---------------------------------------------------------------------------

/// What the lab established about one variant, relative to the baseline.
///
/// The first three values are *passes*: the variant preserved the semantics the
/// baseline exhibited, either exactly (`identical`), up to timestamps
/// (`timing_only`) or up to the declared tolerance (`within_tolerance`). The
/// last four inherit their meaning from `DivergenceKind` and are failures.
enum class LabVerdict : std::uint8_t {
    /// Same decisions, same order, same inputs, same values, same timestamps.
    identical = 0,
    /// Same decisions and values in the same order; timestamps differ. This is
    /// what a different ordering policy usually produces on a clean trace, and
    /// it is not a semantic change.
    timing_only,
    /// Values differ, but every difference is inside the variant's declared
    /// tolerance. A judgement call the operator made, recorded as such.
    within_tolerance,
    /// The strategy's view of its inputs changed, so the decision cannot be
    /// attributed to the architecture difference alone.
    input_divergence,
    /// A decision's action, price or quantity changed beyond tolerance.
    decision_divergence,
    /// Both the inputs and the decisions changed: the two causes cannot be
    /// separated from this run.
    confounded,
    /// The number of decisions, or their order, changed.
    cardinality_divergence,
};

[[nodiscard]] std::string_view to_string(LabVerdict verdict) noexcept;

/// True for the three verdicts that count as a pass. Spelled as a function
/// rather than a comparison at each call site because "is identical a pass?"
/// is the one question every reader of this module asks.
[[nodiscard]] bool preserves_semantics(LabVerdict verdict) noexcept;

/// Modelled execution under one variant's assumptions.
///
/// Only decisions that carry an order (a non-zero quantity and price) are
/// evaluated, because an order that was never placed cannot fill. The totals
/// are sums of `OutcomeClass::modelled` results, not measurements.
struct LabExecution {
    /// Orders handed to the twin.
    std::uint64_t orders{0};
    /// Total quantity filled across those orders.
    std::uint64_t filled{0};
    /// Orders for which the model filled nothing at all.
    std::uint64_t unfilled{0};
    /// Total quantity requested across those orders.
    std::uint64_t requested{0};
    /// Label the twin attached to the last fill, e.g. "modelled:price_time+fixed".
    /// Repeated once here so a report can state its own provenance.
    std::string label{};
};

/// One variant's result.
struct VariantOutcome {
    VariantSpec spec{};

    /// The replay under this variant's ordering policy. Empty only when the
    /// replay failed, which is reported through the note and counts as a
    /// divergence.
    RunOutcome run{};

    /// Classification against the baseline. The baseline is `identical` to
    /// itself by construction, so a baseline line in a report always reads
    /// `identical`.
    LabVerdict verdict{LabVerdict::identical};

    /// Decisions that differ from the baseline's, before tolerance is applied.
    /// Reported even when the verdict is `within_tolerance`, so the operator can
    /// see how much slack the tolerance absorbed.
    std::uint64_t differing_decisions{0};

    /// Decisions identical in value but different in time.
    std::uint64_t timing_differences{0};

    /// Modelled execution under this variant's declared assumptions.
    LabExecution execution{};

    /// One-line human explanation, e.g. "3 decisions within +-1 price".
    std::string note{};
};

/// The whole experiment.
struct LabReport {
    /// Fingerprint of the baseline trace, so the experiment is citable.
    std::string trace_fingerprint{};

    /// Events in the baseline trace.
    std::uint64_t trace_events{0};

    std::string lab_name{"lab"};

    /// One entry per declared variant, baseline first.
    std::vector<VariantOutcome> variants;

    /// True when every variant preserved semantics. This, and not "the runs
    /// differ", is what the exit code follows.
    bool semantics_preserved{true};

    /// Summary paragraph for the CLI.
    std::string summary{};
};

/// Run every variant over one trace and classify the results.
///
/// Order of operations per variant:
///   1. replay the trace under the variant's ordering policy (`replay_outcome`),
///   2. classify against the baseline with the shared comparison engine,
///   3. apply the variant's tolerance to reclassify small differences,
///   4. model execution for every ordered decision with the twin.
///
/// Returns the replay failure of the *baseline* as an error: without a reference
/// point there is no experiment. A non-baseline variant that fails to replay is
/// recorded in `variants` with its note explaining the failure and counts as a
/// divergence, since a variant that cannot run has not preserved anything.
///
/// The trace is taken by const reference; the lab never modifies evidence.
[[nodiscard]] Result<LabReport> run_lab(const std::vector<EventRecord>& trace,
                                        const ClockDomainRegistry& clocks,
                                        const LabSpec& spec);

/// Render the report as a stable paragraph for the CLI. Same text every time for
/// the same report, so documentation can quote it.
[[nodiscard]] std::string render_lab_report(const LabReport& report);

// ---------------------------------------------------------------------------
// Experiment manifest (design document section 10.4)
// ---------------------------------------------------------------------------

/// Build the provenance record for a lab run.
///
/// The manifest is what makes a counterfactual claim citable: it names the
/// trace, the code, and -- decisively -- the assumptions each variant was given.
/// A result whose assumptions are not in the manifest is an anecdote.
///
/// Keys, all under a stable prefix so `grep` and `diff` work:
///
///     lab.name, lab.variants, lab.semantics_preserved
///     trace.fingerprint, trace.events
///     variant.<i>.name, .ordering, .latency_ns, .queue, .twin_seed,
///                     .queue_ahead, .traded, .price_tolerance,
///                     .quantity_tolerance, .verdict, .orders, .filled,
///                     .unfilled
///     chronos.version, ledger.format_version
///
/// The returned manifest has no `fingerprint` field set; `Manifest::fingerprint()`
/// computes it, which keeps the digest out of its own preimage.
[[nodiscard]] Manifest lab_manifest(const LabReport& report);

}  // namespace chronos
