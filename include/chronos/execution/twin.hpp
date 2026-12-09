// execution/twin.hpp
// ===================
//
// The execution twin: counterfactual fills, labelled as counterfactual.
//
// The problem this solves, and the problem it refuses to solve
// ------------------------------------------------------------
// "Would this order have filled at that price?" is the question every
// latency-sensitivity claim rests on. It cannot be answered from a trace: the
// trace records what did happen, not what would have happened under a different
// latency. Any tool that prints a P&L number for a hypothetical fill is
// asserting market-microstructure truth it does not have.
//
// So CHRONOS's twin does exactly two things:
//   1. it computes a *bounded* estimate: queue position from published depth,
//      consumption from observed prints, fill only when the estimate can justify
//      it;
//   2. it labels every result `modelled` and reports the assumptions that
//      produced it, so no downstream report can quietly present it as fact.
//
// Calibration is deliberately absent. A queue model tuned on one venue's data is
// not a model of another's, and shipping "reasonable defaults" would be the
// overclaim this project exists against. The defaults here are conservative
// (pessimistic queue) and documented; integrators supply their own calibrated
// models through the interface.

#pragma once

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "chronos/core/rng.hpp"
#include "chronos/core/types.hpp"

namespace chronos {

/// How a number in a report was obtained. The order is the evidence ladder used
/// everywhere in CHRONOS.
enum class OutcomeClass : std::uint8_t {
    observed = 0,      ///< Directly in the trace.
    reconstructed = 1, ///< Derived from trace evidence (e.g. a fill seen in prints).
    modelled = 2,      ///< Produced by a simulator. Never evidence.
};

[[nodiscard]] std::string_view to_string(OutcomeClass value) noexcept;

/// Distribution of round-trip latency, in nanoseconds.
///
/// The interface is a sampler, not a table, so that a calibrated model (a
/// copula, a mixture) can plug in without changing the twin.
class LatencyModel {
public:
    virtual ~LatencyModel() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;

    /// One draw of order-entry latency. Must be deterministic given `rng`.
    [[nodiscard]] virtual Nanoseconds sample(Pcg32& rng) const = 0;
};

/// A degenerate model: every order takes exactly `latency_ns`.
///
/// Useful for sensitivity analysis and for tests that must not depend on a
/// distribution.
class FixedLatency final : public LatencyModel {
public:
    explicit FixedLatency(Nanoseconds latency_ns) : latency_ns_(latency_ns) {}
    [[nodiscard]] std::string_view name() const noexcept override { return "fixed"; }
    [[nodiscard]] Nanoseconds sample(Pcg32& rng) const override {
        (void)rng;
        return latency_ns_;
    }
    [[nodiscard]] Nanoseconds latency_ns() const noexcept { return latency_ns_; }

private:
    Nanoseconds latency_ns_;
};

/// Empirical model: inverse-CDF sampling over recorded latencies.
///
/// The samples are the *entire* model. No distribution is fitted, so the model
/// cannot smooth away the tail -- which is the part of the distribution that
/// decides whether a strategy is viable.
class EmpiricalLatency final : public LatencyModel {
public:
    explicit EmpiricalLatency(std::vector<std::uint64_t> samples_ns);

    [[nodiscard]] std::string_view name() const noexcept override { return "empirical"; }
    [[nodiscard]] Nanoseconds sample(Pcg32& rng) const override;

    [[nodiscard]] std::size_t size() const noexcept { return samples_.size(); }
    [[nodiscard]] std::uint64_t percentile(double p) const noexcept;

private:
    std::vector<std::uint64_t> samples_{};  // sorted ascending
};

/// Queue position model: how much of an order fills given observed prints.
class QueueModel {
public:
    virtual ~QueueModel() = default;
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;

    /// `queue_ahead` : quantity resting ahead of us at our price at submit time.
    /// `traded`      : quantity printed at our price during the exposure window.
    /// `our_quantity`: how much we asked for.
    ///
    /// Returns the modelled fill quantity, in [0, our_quantity].
    [[nodiscard]] virtual std::uint64_t fill(std::uint64_t queue_ahead, std::uint64_t traded,
                                             std::uint64_t our_quantity) const = 0;
};

/// Trades consume the queue in front first; only the remainder fills us.
///
/// This is the standard price-time-priority reading, and it is conservative:
/// it never assumes our order jumps ahead, and it ignores the (real) effect of
/// our own order being partially hidden.
class PriceTimeQueueModel final : public QueueModel {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "price_time"; }
    [[nodiscard]] std::uint64_t fill(std::uint64_t queue_ahead, std::uint64_t traded,
                                     std::uint64_t our_quantity) const override;
};

/// Fills nothing until the observed traded volume exceeds the queue ahead.
///
/// A strictly pessimistic variant used to bound the "best case" claim from
/// below: if a conclusion survives this model, it survives a worse one.
class PessimisticQueueModel final : public QueueModel {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "pessimistic"; }
    [[nodiscard]] std::uint64_t fill(std::uint64_t queue_ahead, std::uint64_t traded,
                                     std::uint64_t our_quantity) const override;
};

/// Twin configuration. Shared ownership so several twins can share one expensive
/// empirical model.
struct TwinConfig {
    std::shared_ptr<const LatencyModel> latency{std::make_shared<FixedLatency>(0)};
    std::shared_ptr<const QueueModel> queue{std::make_shared<PriceTimeQueueModel>()};
    std::uint64_t seed{0xC0FFEEull};
};

/// One modelled execution result.
struct TwinFill {
    std::uint64_t filled{0};
    /// Fraction of the requested quantity the model fills. A deterministic
    /// property of the inputs, not a probability; do not average it.
    double fill_ratio{0.0};
    OutcomeClass outcome{OutcomeClass::modelled};
    Nanoseconds latency_ns{0};
    /// Explicit label for reports: "modelled:price_time+empirical".
    std::string label{};
};

/// Evaluates counterfactual fills.
class ExecutionTwin {
public:
    explicit ExecutionTwin(TwinConfig config);

    /// Evaluate one order. Deterministic for a given twin seed and call order.
    [[nodiscard]] TwinFill evaluate(std::uint64_t queue_ahead, std::uint64_t traded,
                                    std::uint64_t our_quantity);

    [[nodiscard]] const TwinConfig& config() const noexcept { return config_; }
    [[nodiscard]] std::uint64_t draws() const noexcept { return draws_; }

private:
    TwinConfig config_;
    Pcg32 rng_;
    std::uint64_t draws_{0};
};

}  // namespace chronos
