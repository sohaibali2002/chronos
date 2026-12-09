// invariance/invariance.hpp
// =========================
//
// Decision invariance: does the evidence determine what the strategy decided?
//
// The question this answers
// -------------------------
// A replay has one order, but a trace rarely has one admissible order. Where the
// graph leaves two events unordered, the scheduler picks, and a different legal
// pick could in principle let the strategy see a different world at a decision
// point. So the honest question is not "is the replay reproducible?" (it is,
// byte for byte) but:
//
//   across every admissible ordering, does the strategy take the same decisions?
//
// If yes, the decision stream is a property of the evidence: cite it as a fact.
// If no, the decision depended on an ordering the trace did not prove, and the
// exact pair of orderings that produced the two answers is the thing to show a
// reviewer. Either answer is useful; only silence is not.
//
// How variants are generated
// --------------------------
// A variant is a legal linear extension of the proof graph, produced by the same
// incremental scheduler as any replay (causal/schedule.hpp). Variant 0 is the
// tie-break's own choice; variant k > 0 rotates the rank taken at every choice
// point by `k + delivered`, modulo the width of the ready set. That is a
// deterministic sample of the extension space, not a uniform one and not an
// exhaustive one: on a trace with w choice points of width 2 there are 2^w
// extensions, and this visits at most `variants` of them. The report says how
// many it ran, and the CLI refuses to call a non-exhaustive run a proof.
//
// Why "same decisions" is checked three ways
// ------------------------------------------
// A decision can differ in what it did (`action`, `order`, `price`, `quantity`),
// in what it saw (the evidence delivered before it), or in when it happened.
// Checking only the first would miss lookahead -- the same order size arrived at
// with a *larger* visible book is exactly the failure this project exists to
// find. So each captured decision carries:
//
//   * its payload (action, order, price, quantity, the strategy's own
//     `inputs_hash` of what it read);
//   * `inputs_digest`, a fingerprint of the exact event ids delivered before it
//     in this variant, and `inputs_count`, how many there were;
//   * `position`, its index in the dispatch order.
//
// Two variants agree on a decision when all of those agree. Position is
// included deliberately: the same decision taken after different events is not
// the same decision, even if the payload matches.
//
// What is *not* claimed
// ---------------------
// Invariance over a sample is not invariance over all extensions. The report
// carries `variants_run` and `exhaustive` (true only when the scheduler showed
// width 1 at every step, i.e. there was exactly one extension) so a caller can
// state which claim it has. Calling a sampled run "invariant" without that
// qualifier would be the overstatement this module exists to prevent.

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/event.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/time/clock.hpp"

namespace chronos {

/// One decision as it was seen during one variant.
struct DecisionSignature {
    /// Ordinal among decisions in this variant, from 0. Two variants that take
    /// the same decisions in the same order have equal ordinals at every step;
    /// a divergence is reported at the first ordinal where they differ.
    std::uint64_t ordinal{0};

    /// Dispatch position of the decision event. Differs from `ordinal` because
    /// market data between decisions also occupies positions.
    std::uint64_t position{0};

    StrategyId strategy{0};
    Action action{Action::hold};
    OrderId order{0};
    std::int64_t price{0};
    std::uint64_t quantity{0};

    /// The strategy's own hash of the inputs it read (from the payload). Kept
    /// because it is the strategy's claim about what it saw, which is worth
    /// comparing against the replay's account below.
    std::uint64_t inputs_hash{0};

    /// FNV-1a over the event ids delivered before this decision, and how many
    /// there were. Together they are "the exact input event set used by that
    /// decision" as the replay delivered it.
    std::uint64_t inputs_digest{0};
    std::uint64_t inputs_count{0};

    /// Value equality over everything above: two decisions agree only when what
    /// they did, what they saw and where they sat all match.
    [[nodiscard]] bool operator==(const DecisionSignature& other) const noexcept = default;
};

/// What one admissible ordering produced.
struct VariantResult {
    std::uint32_t variant{0};
    std::uint64_t events_dispatched{0};
    /// MarketState::state_digest() at the end: books and orders, path independent.
    std::uint64_t state_digest{0};
    std::vector<DecisionSignature> decisions{};
};

/// The answer to "do all admissible orderings agree?".
enum class InvarianceVerdict : std::uint8_t {
    /// Every variant produced the same decisions and the same final state.
    invariant = 0,
    /// Some variant produced a different decision or a different state.
    varies = 1,
    /// The question could not be answered: the graph failed to schedule, or the
    /// target reported an error while replaying.
    blocked = 2,
};

[[nodiscard]] std::string_view to_string(InvarianceVerdict verdict) noexcept;

/// The first place a variant disagreed with the baseline.
struct Divergence {
    std::uint32_t variant{0};       ///< Which variant diverged.
    std::uint64_t ordinal{0};       ///< Which decision (or the decision count).
    std::string detail;             ///< What differed, in concrete terms.
};

struct InvarianceOptions {
    /// How many orderings to try, baseline included. 1 asks only "what does the
    /// baseline do?" and can never find a divergence -- the report says so.
    std::uint32_t variants{8};

    /// Tie-break for the baseline and the rotation. `evidence` and `earliest`
    /// are the meaningful choices; `capture` is accepted because a caller may
    /// want "did the file's order agree with the others?".
    CausalTieBreak tie{CausalTieBreak::evidence};

    /// Optional cap on events per variant, for triage on large traces.
    std::uint64_t max_events{0};
};

struct InvarianceReport {
    InvarianceVerdict verdict{InvarianceVerdict::blocked};

    /// Variants actually run, including the baseline. Less than
    /// options.variants when the scheduler ran out of distinct choices early.
    std::uint32_t variants_run{0};

    /// True when the graph admitted exactly one order, which makes any statement
    /// about other variants vacuous but makes the invariance claim complete.
    bool exhaustive{false};

    /// Number of decisions observed under the baseline; the length every
    /// variant is compared against.
    std::uint64_t baseline_decisions{0};

    /// One entry per divergent variant (not per differing decision), so a
    /// report cannot grow quadratically on a trace with a thousand decisions.
    std::vector<Divergence> divergences{};

    /// Set when verdict is blocked; a human-readable reason.
    std::string reason{};
};

/// Replay the session under several admissible orderings and compare decisions.
///
/// The session is const: this function drives its own scheduler and target over
/// `session.trace()`, it never mutates the session's cached graph.
[[nodiscard]] Result<InvarianceReport> check_invariance(const ReplaySession& session,
                                                        const InvarianceOptions& options);

}  // namespace chronos
