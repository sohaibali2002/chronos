// execution/twin.cpp

#include "chronos/execution/twin.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace chronos {

std::string_view to_string(OutcomeClass value) noexcept {
    switch (value) {
        case OutcomeClass::observed:
            return "observed";
        case OutcomeClass::reconstructed:
            return "reconstructed";
        case OutcomeClass::modelled:
            return "modelled";
    }
    return "unknown";
}

EmpiricalLatency::EmpiricalLatency(std::vector<std::uint64_t> samples_ns)
    : samples_(std::move(samples_ns)) {
    std::sort(samples_.begin(), samples_.end());
}

Nanoseconds EmpiricalLatency::sample(Pcg32& rng) const {
    if (samples_.empty()) return 0;
    const auto index = rng.below(static_cast<std::uint32_t>(samples_.size()));
    return static_cast<Nanoseconds>(samples_[index]);
}

std::uint64_t EmpiricalLatency::percentile(double p) const noexcept {
    if (samples_.empty()) return 0;
    const double clamped = std::clamp(p, 0.0, 100.0);
    auto index = static_cast<std::size_t>(
        std::ceil(clamped / 100.0 * static_cast<double>(samples_.size())));
    if (index == 0) index = 1;
    if (index > samples_.size()) index = samples_.size();
    return samples_[index - 1];
}

std::uint64_t PriceTimeQueueModel::fill(std::uint64_t queue_ahead, std::uint64_t traded,
                                        std::uint64_t our_quantity) const {
    // Saturating arithmetic: queue_ahead + traded can overflow only with absurd
    // inputs, but a wrap would turn into a huge fill, so it is handled.
    const std::uint64_t consumed = std::min(traded, queue_ahead);
    const std::uint64_t remaining = traded - consumed;
    return std::min(remaining, our_quantity);
}

std::uint64_t PessimisticQueueModel::fill(std::uint64_t queue_ahead, std::uint64_t traded,
                                          std::uint64_t our_quantity) const {
    if (traded < queue_ahead) return 0;
    return std::min(traded - queue_ahead, our_quantity);
}

ExecutionTwin::ExecutionTwin(TwinConfig config)
    : config_(std::move(config)), rng_(config_.seed) {}

TwinFill ExecutionTwin::evaluate(std::uint64_t queue_ahead, std::uint64_t traded,
                                 std::uint64_t our_quantity) {
    TwinFill result;
    result.latency_ns = config_.latency ? config_.latency->sample(rng_) : 0;
    ++draws_;

    const std::uint64_t filled =
        config_.queue ? config_.queue->fill(queue_ahead, traded, our_quantity) : 0;
    result.filled = std::min(filled, our_quantity);
    result.fill_ratio =
        our_quantity == 0 ? 0.0
                          : static_cast<double>(result.filled) / static_cast<double>(our_quantity);
    result.outcome = OutcomeClass::modelled;

    result.label = "modelled:";
    result.label.append(config_.queue ? config_.queue->name() : "none");
    result.label.push_back('+');
    result.label.append(config_.latency ? config_.latency->name() : "none");
    return result;
}

}  // namespace chronos
