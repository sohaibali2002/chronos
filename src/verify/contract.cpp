// verify/contract.cpp -- the contract checks.

#include "chronos/verify/contract.hpp"

#include <algorithm>
#include <cctype>
#include <string>

namespace chronos {

std::string_view to_string(Severity severity) noexcept {
    switch (severity) {
        case Severity::info:
            return "info";
        case Severity::warning:
            return "warning";
        case Severity::violation:
            return "violation";
    }
    return "unknown";
}

std::string_view to_string(ContractId contract) noexcept {
    switch (contract) {
        case ContractId::sequence_gap:
            return "sequence_gap";
        case ContractId::sequence_regression:
            return "sequence_regression";
        case ContractId::order_lifecycle:
            return "order_lifecycle";
        case ContractId::book_overflow:
            return "book_overflow";
        case ContractId::future_inputs:
            return "future_inputs";
        case ContractId::stale_inputs:
            return "stale_inputs";
        case ContractId::decision_without_inputs:
            return "decision_without_inputs";
        case ContractId::clock_regression:
            return "clock_regression";
        case ContractId::undecodable_payload:
            return "undecodable_payload";
    }
    return "unknown";
}

std::string_view contract_code(ContractId contract) noexcept {
    switch (contract) {
        case ContractId::sequence_gap:
            return "CF-01";
        case ContractId::sequence_regression:
            return "CF-02";
        case ContractId::order_lifecycle:
            return "CF-03";
        case ContractId::book_overflow:
            return "CF-04";
        case ContractId::future_inputs:
            return "CF-05";
        case ContractId::stale_inputs:
            return "CF-06";
        case ContractId::decision_without_inputs:
            return "CF-07";
        case ContractId::clock_regression:
            return "CF-08";
        case ContractId::undecodable_payload:
            return "CF-09";
    }
    return "CF-00";
}

bool parse_contract_code(std::string_view code, ContractId& out) noexcept {
    // Accept "CF-05", "cf-5", "CF05" and the bare number.
    int number = 0;
    bool saw_digit = false;
    for (const char c : code) {
        if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
            saw_digit = true;
            number = number * 10 + (c - '0');
            if (number > 99) return false;
        }
    }
    if (!saw_digit || number < 1 || number > 9) return false;
    out = static_cast<ContractId>(number - 1);
    return true;
}

Verifier::Verifier(ContractOptions options) : options_(options) {}

void Verifier::record(ContractId contract, Severity severity, const EventHeader& header,
                      std::string detail, Nanoseconds at_ns) {
    Violation violation;
    violation.contract = contract;
    violation.severity = severity;
    violation.event = header.id;
    violation.stream = header.stream;
    violation.at_ns = at_ns;
    violation.detail = std::move(detail);
    violations_.push_back(std::move(violation));
}

void Verifier::check_clock(const EventHeader& header, TimeInterval when) {
    auto it = last_stream_latest_.find(header.stream);
    if (it == last_stream_latest_.end()) {
        last_stream_latest_.emplace(header.stream, when.latest_ns);
        return;
    }
    // A regression is only a regression if it exceeds the uncertainty: a jitter
    // of one clock tick inside the interval is normal, not a clock bug.
    if (when.latest_ns + when.width() < it->second) {
        record(ContractId::clock_regression, Severity::warning, header,
               "stream timestamps moved backwards by more than their uncertainty",
               when.latest_ns);
    }
    it->second = std::max(it->second, when.latest_ns);
}

void Verifier::check_decision(const EventHeader& header, const Decision& decision,
                              TimeInterval when) {
    ++summary_.decisions;

    if (options_.enable_future_inputs &&
        max_delivered_earliest_ != VisibilityFrontier::kNoObservation &&
        max_delivered_earliest_ > when.latest_ns) {
        // The strategy acted on a message delivered before the decision whose
        // own timestamp is later than the decision. Under any reading of the
        // clocks, the decision used information it could not yet have had.
        record(ContractId::future_inputs, Severity::violation, header,
               "decision preceded, in time, evidence it was handed: lookahead",
               when.latest_ns);
    }

    const TimeInterval book = state_.last_book_interval();
    const bool have_book = state_.last_book_update_ns() != MarketState::kNoTimestamp;

    if (!have_book) {
        record(ContractId::decision_without_inputs,
               options_.require_book_for_decisions ? Severity::violation : Severity::warning,
               header, "decision taken before any book state was known", when.latest_ns);
    } else if (options_.enable_staleness) {
        const Nanoseconds age = when.earliest_ns - book.latest_ns;
        if (age > options_.max_staleness_ns) {
            record(ContractId::stale_inputs, Severity::warning, header,
                   "decision used book state older than max_staleness_ns", when.latest_ns);
        }
    }

    if (options_.enable_staleness && have_book && book.earliest_ns > when.latest_ns) {
        // Even with the decision's own clock, the newest book state it saw was
        // stamped after it: a second, independent witness for lookahead.
        record(ContractId::future_inputs, Severity::violation, header,
               "decision used book state stamped after the decision", when.latest_ns);
    }

    (void)decision;
}

Status Verifier::on_event(const EventView& view) {
    if (view.header == nullptr) return Status::invalid_argument;
    const EventHeader& header = *view.header;
    ++summary_.events;

    auto payload = decode_payload(header.schema, view.payload);
    if (!payload.has_value()) {
        record(ContractId::undecodable_payload, Severity::violation, header,
               "payload does not match its declared schema", view.interval.latest_ns);
        frontier_.observe(header, view.interval);
        return Status::ok;
    }

    check_clock(header, view.interval);

    if (const auto* decision = std::get_if<Decision>(&payload.value())) {
        // A decision changes no market state, but its *delivery* is still
        // sequence evidence, and the checks must see the state as it was before
        // the decision itself.
        state_.observe_delivery(header);
        check_decision(header, *decision, view.interval);
        frontier_.observe(header, view.interval);
        return Status::ok;
    }

    const Status applied = state_.apply(header, payload.value(), view.interval);
    if (applied == Status::conflict) {
        record(ContractId::order_lifecycle, Severity::violation, header,
               "illegal order transition or overfill", view.interval.latest_ns);
    } else if (applied == Status::not_found) {
        record(ContractId::order_lifecycle, Severity::violation, header,
               "update for an order that was never submitted", view.interval.latest_ns);
    } else if (applied == Status::buffer_full) {
        record(ContractId::book_overflow, Severity::violation, header,
               "price-level book exceeded its capacity; state is truncated",
               view.interval.latest_ns);
    } else if (applied == Status::invalid_argument) {
        record(ContractId::undecodable_payload, Severity::warning, header,
               "payload failed state validation", view.interval.latest_ns);
    }

    if (options_.enable_sequence) {
        // The reducer counts gaps; the verifier attributes them to the event
        // that revealed the hole, which is what a reader needs.
        const auto before = stats_snapshot_;
        const auto after = state_.stats();
        if (after.sequence_gaps > before.sequence_gaps) {
            record(ContractId::sequence_gap, Severity::warning, header,
                   "producer sequence jumped: messages missing from the capture",
                   view.interval.latest_ns);
        }
        if (after.sequence_regressions > before.sequence_regressions) {
            record(ContractId::sequence_regression, Severity::warning, header,
                   "producer sequence did not increase: duplicate or reordering",
                   view.interval.latest_ns);
        }
        stats_snapshot_ = after;
    }

    if (view.interval.earliest_ns > max_delivered_earliest_ ||
        max_delivered_earliest_ == VisibilityFrontier::kNoObservation) {
        max_delivered_earliest_ = view.interval.earliest_ns;
    }

    frontier_.observe(header, view.interval);
    return Status::ok;
}

Status Verifier::on_timer(std::uint64_t timer_id) {
    (void)timer_id;
    // Timers carry no state in the reference model; they exist so strategy
    // scheduling loops can be replayed, and they never invalidate contracts.
    return Status::ok;
}

VerificationSummary Verifier::summary() const {
    VerificationSummary out = summary_;
    out.reducer = state_.stats();
    out.state_digest = state_.state_digest();
    out.knowledge_hash = state_.knowledge_hash();
    for (const Violation& violation : violations_) {
        switch (violation.severity) {
            case Severity::violation:
                ++out.violations;
                break;
            case Severity::warning:
                ++out.warnings;
                break;
            case Severity::info:
                ++out.infos;
                break;
        }
    }
    return out;
}

bool Verifier::has_at_least(Severity threshold) const noexcept {
    return std::any_of(violations_.begin(), violations_.end(),
                       [threshold](const Violation& violation) {
                           return violation.severity >= threshold;
                       });
}

std::size_t Verifier::acknowledge(const std::vector<ContractId>& allowed) {
    const auto before = violations_.size();
    violations_.erase(
        std::remove_if(violations_.begin(), violations_.end(),
                       [&allowed](const Violation& violation) {
                           if (violation.severity == Severity::violation) return false;
                           return std::find(allowed.begin(), allowed.end(), violation.contract) !=
                                  allowed.end();
                       }),
        violations_.end());
    return before - violations_.size();
}

}  // namespace chronos
