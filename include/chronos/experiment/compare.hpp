// experiment/compare.hpp
// =======================
//
// Comparing two runs, and saying what kind of difference it is.
//
// The question this answers
// -------------------------
// "The backtest said 4.2 bps, live did 1.1. Why?" A diff of the two runs is
// only useful if it distinguishes:
//
//   * identical            -- same decisions from the same evidence;
//   * timing_only          -- same decisions, different times: latency model or
//                             clock difference, not a strategy difference;
//   * input_divergence     -- same actions, different inputs: the evidence that
//                             reached the strategy differed (ordering, gaps, feed);
//   * decision_divergence  -- different actions, same evidence: the code or its
//                             configuration changed;
//   * confounded           -- different actions *and* different evidence: the
//                             change cannot be attributed. Replay both runs
//                             against one trace before drawing a conclusion;
//   * cardinality_divergence -- different numbers of decisions: the runs are not
//                             comparable until the trace coverage is fixed.
//
// Critically, `input_divergence` versus `decision_divergence` is decided by the
// strategy's own inputs hash, not by guesswork. That makes the classification a
// fact about the runs rather than an opinion about the code.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "chronos/event/event.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/time/clock.hpp"
#include "chronos/time/interval.hpp"

namespace chronos {

/// One decision as observed during a run.
struct DecisionPoint {
    EventId event{0};
    StrategyId strategy{0};
    std::uint64_t action{0};
    OrderId order{0};
    std::int64_t price{0};
    std::uint64_t quantity{0};
    std::uint64_t inputs_hash{0};
    TimeInterval when{};
};

/// Everything a comparison needs from one run.
struct RunOutcome {
    std::string trace_fingerprint{};
    OrderingPolicy ordering{OrderingPolicy::evidence_only};
    std::uint64_t events{0};
    std::uint64_t state_digest{0};
    std::uint64_t knowledge_hash{0};
    std::vector<DecisionPoint> decisions{};
};

/// What kind of difference two runs have.
enum class DivergenceKind : std::uint8_t {
    identical = 0,
    timing_only,
    input_divergence,
    decision_divergence,
    confounded,
    cardinality_divergence,
};

[[nodiscard]] std::string_view to_string(DivergenceKind kind) noexcept;

struct CompareReport {
    DivergenceKind verdict{DivergenceKind::identical};
    std::size_t first_divergence{0};
    std::uint64_t differing_decisions{0};
    std::uint64_t timing_differences{0};
    std::string summary{};
};

/// Replay a trace and collect the decision record. Uses the same state reducer
/// as verification, so "same inputs" means the same thing in both.
[[nodiscard]] Result<RunOutcome> replay_outcome(const std::vector<EventRecord>& trace,
                                                const ClockDomainRegistry& clocks,
                                                OrderingPolicy policy);

/// Classify the difference between two outcomes.
[[nodiscard]] CompareReport compare_runs(const RunOutcome& baseline,
                                         const RunOutcome& candidate);

/// Render the report as a stable, digestible paragraph for the CLI.
[[nodiscard]] std::string render_comparison(const CompareReport& report);

}  // namespace chronos
