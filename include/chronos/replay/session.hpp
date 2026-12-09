// replay/session.hpp
// ===================
//
// Deterministic replay over a trace, with the ordering policy made explicit.
//
// The central design decision
// ---------------------------
// There is no single "correct" order for a trace whose events live on different
// clocks. What there can be is an order that respects every relation the trace
// proves, plus an honest statement of what it did where nothing was proven.
// CHRONOS therefore has three policies and makes the caller choose:
//
//   captured        -- the order the capture wrote. This is what a naive replay
//                      tool does. It is order-of-the-observer, not order of the
//                      market, and it is the baseline you compare against, never
//                      the default for conclusions.
//
//   evidence_only   -- a topological order over proven edges (producer sequence
//                      and semantic references such as fill -> order), with a
//                      deterministic tie-break on the interval. Respects proof;
//                      where nothing is proven it still has to pick, and it
//                      counts how often it did.
//
//   conservative    -- earliest-first: an event is not delivered while any
//                      undelivered event has a chance of preceding it. This is
//                      the strictest defensible order and the right one when the
//                      question is "could this decision have been different?".
//
// Whatever is chosen is recorded in the run manifest, because two results that
// used different policies are not comparable, and a report that hides that fact
// is the overclaiming this project is against.
//
// Determinism
// -----------
// Same binary, same input, same policy, same target => byte-identical output.
// Ties are broken by (interval.latest, interval.earliest, event id); no hash
// iteration order or pointer value ever influences the order.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "chronos/causal/dependencies.hpp"
#include "chronos/causal/graph.hpp"
#include "chronos/causal/schedule.hpp"
#include "chronos/core/result.hpp"
#include "chronos/event/event.hpp"
#include "chronos/replay/frontier.hpp"
#include "chronos/time/clock.hpp"

namespace chronos {

/// How the scheduler chooses among events it cannot order by proof.
enum class OrderingPolicy : std::uint8_t {
    captured = 0,
    evidence_only = 1,
    conservative = 2,
};

[[nodiscard]] std::string_view to_string(OrderingPolicy policy) noexcept;
[[nodiscard]] bool parse_ordering_policy(std::string_view name, OrderingPolicy& out) noexcept;

/// Replay options.
struct ReplayPolicy {
    OrderingPolicy ordering{OrderingPolicy::evidence_only};

    /// Stop at the first target error instead of recording it and continuing.
    /// Default is to continue: one broken span should not hide the other nine.
    bool stop_on_target_error{false};

    /// Dispatch at most this many events (0 = no limit). Used by the tutorial
    /// and by triage on very large traces.
    std::uint64_t max_events{0};

    /// Refuse to replay an order that is a choice rather than a proof.
    ///
    /// When true, the first delivery whose predecessor is not joined by a
    /// proven edge stops the run with `Status::indeterminate` *before* the
    /// ambiguous event is dispatched, and the report names the two events. This
    /// is for questions of the form "what can I claim about this trace?" as
    /// opposed to "what would the strategy have done?" -- the second is a
    /// legitimate use of an assumed order, the first must not contain one.
    bool require_proven_order{false};
};

/// What happened during a replay.
/// One recorded choice, kept as an example in the report.
struct TieRecord {
    EventId chosen{0};
    EventId runner_up{0};  ///< The event that would have been taken instead.
    TieBasis basis{TieBasis::only_choice};
};

/// Why the scheduler resolved each tie, counted and (bounded) exemplified.
///
/// This is the "record why each tie was resolved" half of the proof account: a
/// replay that reports 9 assumed pairs is telling the analyst there were 9
/// choices without saying on what basis. A run dominated by `lower_id` is
/// ordered by capture identity alone -- defensible only as a stable convention,
/// never as evidence.
struct TieAccount {
    std::uint64_t only_choice{0};      ///< No tie: exactly one legal event.
    std::uint64_t proven_edge{0};      ///< Edge decided; the others were "later".
    std::uint64_t primary_stamp{0};    ///< First sort field (see CausalTieBreak).
    std::uint64_t secondary_stamp{0};  ///< Second sort field.
    std::uint64_t lower_id{0};         ///< Ids decided; weakest basis.

    std::vector<TieRecord> examples{};
    bool truncated{false};
    static constexpr std::size_t kMaxExamples = 64;
};

struct ReplayReport {
    Status outcome{Status::ok};
    std::string reason{};

    std::uint64_t events_dispatched{0};
    std::uint64_t timers_dispatched{0};
    std::uint64_t target_errors{0};

    /// Number of adjacent dispatched pairs whose intervals overlap: each is a
    /// place where the scheduler chose an order the evidence could not prove.
    /// A high count is not a bug in CHRONOS; it is a property of the clocks in
    /// the trace that the analyst must know about.
    std::uint64_t tie_break_decisions{0};

    /// Consecutive deliveries joined by a *direct* proven edge, and those that
    /// were not. The second is the scheduler's own admission: it picked the
    /// next event because it sorted first among legal choices, not because the
    /// trace said it came next. Checked only for proof-based orderings
    /// (`evidence_only`, `conservative`); a `captured` replay reports 0/0
    /// because it makes no ordering claim at all.
    std::uint64_t proven_pairs{0};
    std::uint64_t assumed_pairs{0};

    /// Steps at which more than one event was ready, and the largest ready set
    /// seen. `choice_points` counts decisions; `max_choice_width` says how wide
    /// the widest one was. A trace with `choice_points == 0` has exactly one
    /// admissible order and any replay of it is the same replay.
    std::uint64_t choice_points{0};
    std::uint64_t max_choice_width{0};

    /// Why each tie was resolved. Counters are exact; `examples` retains the
    /// first 64 choices so a report can name the events rather than allude to
    /// them.
    TieAccount ties{};
};

/// Consumer of a replay. Implementations must be deterministic and must not
/// read the trace directly: everything arrives through these two calls, in the
/// scheduled order, which is what makes a replay auditable.
class ReplayTarget {
public:
    virtual ~ReplayTarget() = default;

    /// Called once per event, in scheduled order.
    [[nodiscard]] virtual Status on_event(const EventView& view) = 0;

    /// Called for timer events (schema `timer`).
    [[nodiscard]] virtual Status on_timer(std::uint64_t timer_id) {
        (void)timer_id;
        return Status::ok;
    }
};

/// Owns a trace and replays it.
///
/// Constructing with a full trace is deliberate: building the causal graph needs
/// two passes, and a streaming API would either need a spool file or would force
/// the caller to give up proof-based ordering.
class ReplaySession {
public:
    ReplaySession(std::vector<EventRecord> trace, ClockDomainRegistry clocks);

    [[nodiscard]] const std::vector<EventRecord>& trace() const noexcept { return trace_; }
    [[nodiscard]] const ClockDomainRegistry& clocks() const noexcept { return clocks_; }

    /// The happens-before graph built from the trace. Built on first access.
    [[nodiscard]] const CausalGraph& graph() const;

    /// How the graph was built: edge counts by evidence kind, and every trace
    /// defect that kept an edge out (missing order origins, sequence holes, ...).
    /// Valid after `graph()` (or any call that builds it); empty before.
    [[nodiscard]] const DependencyReport& dependency_report() const;

    /// Compute the dispatch order as indices into `trace()`.
    [[nodiscard]] Result<std::vector<std::size_t>> schedule(OrderingPolicy policy) const;

    /// Dispatch the trace to `target` under `policy`.
    [[nodiscard]] ReplayReport run(ReplayTarget& target, const ReplayPolicy& policy = {}) const;

    /// Why graph construction failed, if it did (`Status::ok` otherwise).
    [[nodiscard]] Status graph_status() const noexcept { return graph_status_; }

private:
    void build_graph() const;

    std::vector<EventRecord> trace_{};
    ClockDomainRegistry clocks_{};
    mutable std::optional<CausalGraph> graph_{};
    mutable DependencyReport dependency_report_{};
    mutable Status graph_status_{Status::ok};

    struct SemanticLink {
        OrderId order{0};
        std::size_t index{0};
    };
    mutable std::vector<SemanticLink> semantic_links_{};
};

/// Build the causal graph for a trace without running it.
///
/// Exposed so the `inspect` command can report proof statistics, and so tests
/// can assert on graph shape directly.
[[nodiscard]] Result<CausalGraph> build_trace_graph(const std::vector<EventRecord>& trace);

}  // namespace chronos
