// verify/contract.hpp
// ====================
//
// Temporal contracts: the checks that turn a trace into findings.
//
// A contract is a statement the trace must satisfy to be a faithful record of
// what the strategy could know. Each one is deliberately narrow and named, and
// each carries a stable code (`CF-01`, ...) so that an accepted exception can be
// recorded as "CF-07 acknowledged for this run" rather than by disabling the
// check for everyone.
//
// The contracts, and why each exists
// ----------------------------------
//   CF-01 sequence_gap          A stream lost messages; state after the hole is
//                               unverified. Severity: warning (recoverable).
//   CF-02 sequence_regression   A stream went backwards: duplicate or reordering
//                               at the source. Severity: warning.
//   CF-03 order_lifecycle       An impossible order transition was observed, e.g.
//                               a fill on a filled order. Severity: violation.
//   CF-04 book_overflow         The book exceeded its capacity; the state is now
//                               a truncation, not a view. Severity: violation.
//   CF-05 future_inputs         A decision was delivered after evidence stamped
//                               later than the decision itself: classic
//                               lookahead. Severity: violation.
//   CF-06 stale_inputs          A decision used book state older than the
//                               configured bound. Severity: warning.
//   CF-07 decision_without_inputs A decision fired before any book state was
//                               known. Severity: warning (violation when
//                               `require_book_for_decisions`).
//   CF-08 clock_regression      A stream's timestamps moved backwards beyond the
//                               uncertainty. Severity: warning.
//   CF-09 undecodable_payload   A payload did not match its schema. Severity:
//                               violation, because state built past it is wrong.
//
// Severity is not decoration: the CLI exit code depends on it (contract
// violation => exit 5, warnings only => exit 0 with a warning count), and the
// `--allow` flag can only acknowledge warnings. Exit 4 is reserved for a trace
// that could not be read faithfully at all.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/event/event.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/replay/frontier.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/state/market.hpp"

namespace chronos {

/// How badly a finding affects conclusions drawn from the trace.
enum class Severity : std::uint8_t {
    info = 0,
    warning = 1,
    violation = 2,
};

[[nodiscard]] std::string_view to_string(Severity severity) noexcept;

/// The contract identifiers, in the order they appear above.
enum class ContractId : std::uint8_t {
    sequence_gap = 0,
    sequence_regression,
    order_lifecycle,
    book_overflow,
    future_inputs,
    stale_inputs,
    decision_without_inputs,
    clock_regression,
    undecodable_payload,
};

[[nodiscard]] std::string_view to_string(ContractId contract) noexcept;

/// Stable short code, e.g. "CF-05". Used by `--allow`.
[[nodiscard]] std::string_view contract_code(ContractId contract) noexcept;

/// Parse "CF-05" (case-insensitive) into an id.
[[nodiscard]] bool parse_contract_code(std::string_view code, ContractId& out) noexcept;

/// One finding.
struct Violation {
    ContractId contract{ContractId::sequence_gap};
    Severity severity{Severity::warning};
    EventId event{0};
    StreamId stream{0};
    Nanoseconds at_ns{0};
    std::string detail{};
};

/// Thresholds and switches. Everything with a numeric default is documented in
/// doc/reference/contracts.md; changing a default is a behaviour change.
struct ContractOptions {
    /// CF-06 bound: a decision reacting to book state older than this is flagged.
    /// 250 us is generous for a colocated strategy and catches the "we read the
    /// cache" class of bug without flagging ordinary tick-to-trade latency.
    Nanoseconds max_staleness_ns{250'000};

    /// When true, a decision with no prior book state is a violation, not a
    /// warning. Set for strategies that cannot legally trade blind.
    bool require_book_for_decisions{false};

    /// Disable individual contracts. Only warnings may be disabled by the CLI;
    /// the API allows anything, because embedding applications know better.
    bool enable_future_inputs{true};
    bool enable_staleness{true};
    bool enable_sequence{true};
};

/// Aggregate of a verification pass.
struct VerificationSummary {
    std::uint64_t events{0};
    std::uint64_t decisions{0};
    std::uint64_t violations{0};
    std::uint64_t warnings{0};
    std::uint64_t infos{0};
    ReducerStats reducer{};
    std::uint64_t state_digest{0};
    std::uint64_t knowledge_hash{0};
};

/// Replay target that applies state and checks every contract.
///
/// Usage: construct, run a `ReplaySession` with it as the target, then read
/// `violations()` and `summary()`.
class Verifier final : public ReplayTarget {
public:
    explicit Verifier(ContractOptions options = {});

    [[nodiscard]] Status on_event(const EventView& view) override;
    [[nodiscard]] Status on_timer(std::uint64_t timer_id) override;

    [[nodiscard]] const MarketState& state() const noexcept { return state_; }
    [[nodiscard]] const VisibilityFrontier& frontier() const noexcept { return frontier_; }
    [[nodiscard]] const std::vector<Violation>& violations() const noexcept { return violations_; }
    [[nodiscard]] const ContractOptions& options() const noexcept { return options_; }
    [[nodiscard]] VerificationSummary summary() const;

    /// True when at least one finding is at or above `threshold`.
    [[nodiscard]] bool has_at_least(Severity threshold) const noexcept;

    /// Remove violated warnings the caller has acknowledged, returning how many
    /// were dropped. Violations are never removed: acknowledgement is for noise,
    /// not for unsound evidence.
    std::size_t acknowledge(const std::vector<ContractId>& allowed);

private:
    void record(ContractId contract, Severity severity, const EventHeader& header,
                std::string detail, Nanoseconds at_ns = 0);
    void check_decision(const EventHeader& header, const Decision& decision,
                        TimeInterval when);
    void check_clock(const EventHeader& header, TimeInterval when);

    ContractOptions options_;
    MarketState state_;
    VisibilityFrontier frontier_;
    std::vector<Violation> violations_;
    VerificationSummary summary_;

    /// Latest `interval.earliest` over non-decision events delivered so far.
    /// A decision delivered after an event stamped later than itself is the
    /// observable signature of lookahead under this ordering.
    Nanoseconds max_delivered_earliest_{VisibilityFrontier::kNoObservation};

    std::unordered_map<StreamId, Nanoseconds> last_stream_latest_{};
    ReducerStats stats_snapshot_{};
};

}  // namespace chronos
