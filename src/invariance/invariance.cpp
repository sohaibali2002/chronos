// invariance/invariance.cpp -- replay several admissible orders, compare decisions.
//
// The header explains the question and the sampling scheme. This file is the
// mechanics, in the order they run:
//
//   1. one pass per variant: drive a fresh CausalSchedule, capture decisions
//      and apply book/order state so the final state can be compared;
//   2. compare every variant against variant 0, decision by decision;
//   3. report the first divergence per variant, or the absence of any.
//
// Two details are load-bearing and easy to get wrong:
//
//   * the inputs digest is taken *before* the decision event is folded in. The
//     decision did not see itself, and a digest that includes it would make two
//     identical decisions look different whenever a market-data event with the
//     same id landed between them -- a false positive;
//   * the state is applied for every schema MarketState understands, not only
//     the book. Orders matter: two variants that end with the same books but
//     different fills have produced different worlds.

#include "chronos/invariance/invariance.hpp"

#include <algorithm>
#include <string>
#include <unordered_map>

#include "chronos/causal/schedule.hpp"
#include "chronos/core/checksum.hpp"
#include "chronos/state/market.hpp"

namespace chronos {

std::string_view to_string(InvarianceVerdict verdict) noexcept {
    switch (verdict) {
        case InvarianceVerdict::invariant:
            return "invariant";
        case InvarianceVerdict::varies:
            return "varies";
        case InvarianceVerdict::blocked:
            return "blocked";
    }
    return "unknown";
}

namespace {

/// Folds a 64-bit value into a running FNV-1a hash as eight little-endian bytes,
/// so the inputs digest depends on the delivery order as well as the set.
void mix_u64(Fnv1a64& hash, std::uint64_t value) noexcept {
    std::byte bytes[8];
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
    }
    hash.update(std::span<const std::byte>(bytes, 8));
}

/// Replay target that records decisions and keeps market state for the final
/// digest. Deliberately not the Verifier: invariance asks what was decided, not
/// whether the contract held (verify does that, on one order, separately).
class CaptureTarget final : public ReplayTarget {
public:
    explicit CaptureTarget(std::uint32_t variant) : variant_(variant) {}

    Status on_event(const EventView& view) override {
        const EventHeader& header = *view.header;

        // Decisions first: the signature records the world as it stood before
        // the decision event itself was delivered.
        if (header.schema == SchemaId::decision) {
            const auto payload = decode_payload(header.schema, view.payload);
            if (payload.has_value()) {
                if (const auto* decision = std::get_if<Decision>(&payload.value())) {
                    DecisionSignature signature;
                    signature.ordinal = static_cast<std::uint64_t>(decisions.size());
                    signature.position = delivered;
                    signature.strategy = decision->strategy;
                    signature.action = decision->action;
                    signature.order = decision->order;
                    signature.price = decision->price;
                    signature.quantity = decision->quantity;
                    signature.inputs_hash = decision->inputs_hash;
                    signature.inputs_digest = inputs.value();
                    signature.inputs_count = delivered;
                    decisions.push_back(signature);
                }
            }
        }

        // Fold the event into the running digest and the delivery count, then
        // apply state. Decisions change no state but still occupy a position, so
        // they must be counted -- otherwise `position` would skip.
        mix_u64(inputs, header.id);
        ++delivered;

        const auto payload = decode_payload(header.schema, view.payload);
        if (payload.has_value() && !std::holds_alternative<std::monostate>(payload.value())) {
            const Status applied = state_.apply(header, payload.value(), view.interval);
            // `not_found` and `conflict` are lifecycle complaints the verifier
            // reports on its own; here they would mean the state itself depends
            // on the order, which is a divergence worth surfacing rather than
            // hiding. Record the first one and let the caller decide.
            if (applied != Status::ok && applied != Status::not_found &&
                applied != Status::conflict && !state_error) {
                state_error = true;
                state_error_code = applied;
            }
        }
        return Status::ok;
    }

    Status on_timer(std::uint64_t /*timer_id*/) override { return Status::ok; }

    [[nodiscard]] VariantResult finish() const {
        VariantResult result;
        result.variant = variant_;
        result.events_dispatched = delivered;
        result.state_digest = state_.state_digest();
        result.decisions = decisions;
        return result;
    }

    [[nodiscard]] bool had_state_error() const noexcept { return state_error; }
    [[nodiscard]] Status state_error_status() const noexcept { return state_error_code; }

private:
    std::uint32_t variant_{0};
    MarketState state_{};
    Fnv1a64 inputs{};
    std::uint64_t delivered{0};
    std::vector<DecisionSignature> decisions{};
    bool state_error{false};
    Status state_error_code{Status::ok};
};

/// Describe the first field that differs between two decisions.
std::string describe(const DecisionSignature& baseline, const DecisionSignature& other) {
    auto mismatch = [](std::string_view name) {
        return std::string(name) + " differs";
    };
    if (baseline.action != other.action) return mismatch("action");
    if (baseline.order != other.order) return mismatch("order");
    if (baseline.price != other.price) return mismatch("price");
    if (baseline.quantity != other.quantity) return mismatch("quantity");
    if (baseline.inputs_hash != other.inputs_hash) return mismatch("strategy inputs_hash");
    if (baseline.inputs_count != other.inputs_count) {
        return "inputs_count differs (" + std::to_string(baseline.inputs_count) + " vs " +
               std::to_string(other.inputs_count) + " events seen)";
    }
    if (baseline.inputs_digest != other.inputs_digest) return mismatch("inputs_digest (same count, different events)");
    if (baseline.position != other.position) return mismatch("dispatch position");
    return "identical signatures (internal inconsistency)";
}

}  // namespace

Result<InvarianceReport> check_invariance(const ReplaySession& session,
                                          const InvarianceOptions& options) {
    InvarianceReport report;

    if (options.variants == 0) {
        return Error{Status::invalid_argument, "variants must be at least 1 (the baseline)"};
    }

    auto schedule = CausalSchedule::create(session.graph(), options.tie);
    if (!schedule.has_value()) return schedule.error();
    // This first cursor is only used to reject a cyclic graph early; the
    // per-variant loop below rebuilds a fresh one, because a shared cursor would
    // make each variant start where the last one stopped.

    // Map event id -> trace index once; the graph and the trace share ids by
    // construction (build_dependency_graph indexes the same records).
    std::unordered_map<EventId, std::size_t> index_of;
    index_of.reserve(session.trace().size());
    for (std::size_t i = 0; i < session.trace().size(); ++i) {
        index_of.emplace(session.trace()[i].id(), i);
    }

    std::uint64_t widest = 0;
    std::vector<VariantResult> results;
    results.reserve(options.variants);

    for (std::uint32_t variant = 0; variant < options.variants; ++variant) {
        auto cursor = CausalSchedule::create(session.graph(), options.tie);
        if (!cursor.has_value()) return cursor.error();

        CaptureTarget target(variant);
        std::uint64_t dispatched = 0;

        while (!cursor.value().empty()) {
            if (options.max_events != 0 && dispatched >= options.max_events) break;

            const std::size_t width = cursor.value().width();
            if (width > widest) widest = width;
            // Rotation: variant 0 always takes the tie-break's first choice;
            // variant k takes the (k + position) % width-th choice. Positions
            // advance so the same variant does not make the same rank choice at
            // every step, which would explore far fewer extensions than the
            // count suggests.
            std::size_t rank = 0;
            if (variant != 0 && width > 1) {
                rank = static_cast<std::size_t>((variant + cursor.value().delivered()) % width);
            }
            const EventId next = cursor.value().take(rank);

            const auto found = index_of.find(next);
            if (found == index_of.end()) {
                report.verdict = InvarianceVerdict::blocked;
                report.reason = "scheduler produced an event absent from the trace";
                report.variants_run = variant;
                return report;
            }
            const EventRecord& record = session.trace()[found->second];
            if (target.on_event(record.view()) != Status::ok) {
                report.verdict = InvarianceVerdict::blocked;
                report.reason = "target rejected an event";
                report.variants_run = variant;
                return report;
            }
            ++dispatched;
        }

        if (target.had_state_error()) {
            report.verdict = InvarianceVerdict::blocked;
            report.reason = std::string("market state failed to apply an event (") +
                            std::string(to_string(target.state_error_status())) + ")";
            report.variants_run = variant + 1;
            return report;
        }

        results.push_back(target.finish());
        ++report.variants_run;

        // Exactly one order exists: no other variant can add information, and
        // running one would only repeat the same work.
        if (widest <= 1 && variant == 0) break;
    }

    if (results.empty()) {
        report.verdict = InvarianceVerdict::blocked;
        report.reason = "no variant completed";
        return report;
    }

    const VariantResult& baseline = results.front();
    report.baseline_decisions = static_cast<std::uint64_t>(baseline.decisions.size());
    report.exhaustive = report.variants_run == 1 && widest <= 1;

    for (std::size_t i = 1; i < results.size(); ++i) {
        const VariantResult& other = results[i];
        Divergence divergence;
        divergence.variant = other.variant;

        if (other.decisions.size() != baseline.decisions.size()) {
            divergence.ordinal = std::min(other.decisions.size(), baseline.decisions.size());
            divergence.detail = "produced " + std::to_string(other.decisions.size()) +
                                " decisions, baseline produced " +
                                std::to_string(baseline.decisions.size());
            report.divergences.push_back(std::move(divergence));
            continue;
        }

        bool differed = false;
        for (std::size_t d = 0; d < baseline.decisions.size(); ++d) {
            if (!(baseline.decisions[d] == other.decisions[d])) {
                divergence.ordinal = static_cast<std::uint64_t>(d);
                divergence.detail = describe(baseline.decisions[d], other.decisions[d]);
                report.divergences.push_back(std::move(divergence));
                differed = true;
                break;
            }
        }
        if (differed) continue;

        // Same decisions, same order; the state can still differ if the fills
        // interleaved differently against the book. That is a divergence too:
        // the same decision sequence producing two different worlds means the
        // state was order-dependent.
        if (other.state_digest != baseline.state_digest) {
            Divergence state_divergence;
            state_divergence.variant = other.variant;
            state_divergence.ordinal = static_cast<std::uint64_t>(baseline.decisions.size());
            state_divergence.detail = "identical decisions but a different final state digest";
            report.divergences.push_back(std::move(state_divergence));
        }
    }

    report.verdict = report.divergences.empty() ? InvarianceVerdict::invariant
                                                : InvarianceVerdict::varies;
    return report;
}

}  // namespace chronos
