// lab/lab.cpp
// ============
//
// Implementation of the counterfactual architecture lab.
//
// Reading order for this file
// ---------------------------
//   1. parsing        -- a bounded line parser, so a bad file is a usage error
//                        with a line number rather than a slow run;
//   2. classification -- turning the shared comparison verdict into a lab
//                        verdict, with the variant's tolerance applied;
//   3. execution      -- feeding each ordered decision to the twin;
//   4. rendering      -- the stable paragraph printed by the CLI;
//   5. manifest       -- the provenance record.
//
// The parser is deliberately not shared with `scenario`: the two formats answer
// different questions, and a shared parser would have to grow a mode flag for
// each one. What *is* shared is the shape of the failures -- `Status::
// invalid_argument`, message containing "line N:" -- so an operator who has
// debugged one file can debug the other.

#include "chronos/lab/lab.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <utility>

#include "chronos/execution/twin.hpp"

namespace chronos {
namespace {

// ---------------------------------------------------------------------------
// Small text helpers
// ---------------------------------------------------------------------------

/// Trim ASCII spaces and tabs from both ends. Lab files are written by hand, so
/// trailing whitespace is normal rather than suspicious.
[[nodiscard]] std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    return text;
}

/// Split off the first whitespace-delimited token.
///
/// `rest` receives everything after the whitespace that followed it, already
/// trimmed. A line with no remainder yields an empty `rest`, which the caller
/// treats as "directive with no argument".
[[nodiscard]] std::string_view split_token(std::string_view line, std::string_view& rest) noexcept {
    const std::size_t space = line.find_first_of(" \t");
    if (space == std::string_view::npos) {
        rest = {};
        return line;
    }
    rest = trim(line.substr(space + 1));
    return line.substr(0, space);
}

/// Build the uniform "line N: message" failure.
[[nodiscard]] Error line_error(std::size_t line_number, std::string_view message) {
    std::string detail = "line ";
    detail += std::to_string(line_number);
    detail += ": ";
    detail += message;
    return Error{Status::invalid_argument, detail};
}

/// Parse an unsigned 64-bit integer exactly: no sign, no whitespace, no suffix.
/// Rejects overflow rather than wrapping, because a wrapped seed turns a
/// reproducible experiment into an unreproducible one.
[[nodiscard]] bool parse_u64(std::string_view text, std::uint64_t& out) noexcept {
    if (text.empty()) return false;
    std::uint64_t value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return false;
        const std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;  // overflow
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

/// Parse a non-negative signed 64-bit integer. Tolerances are signed so that a
/// price tolerance can be written naturally next to signed prices, but a
/// negative tolerance would accept everything, so it is refused here.
[[nodiscard]] bool parse_non_negative_i64(std::string_view text, std::int64_t& out) noexcept {
    std::uint64_t magnitude = 0;
    if (!parse_u64(text, magnitude)) return false;
    if (magnitude > static_cast<std::uint64_t>(INT64_MAX)) return false;
    out = static_cast<std::int64_t>(magnitude);
    return true;
}

// ---------------------------------------------------------------------------
// Classification
// ---------------------------------------------------------------------------

/// Is `candidate` the same decision as `baseline` up to the declared tolerance?
///
/// Identity of the *inputs* is not negotiable: a decision taken on different
/// information is a different decision however close its price, and treating it
/// as within tolerance would be exactly the silent approximation this module
/// exists to prevent. Tolerance covers the outputs (price and quantity) only.
///
/// The order identifier is likewise not subject to tolerance -- a different
/// order is a different order -- but a decision that never placed one has
/// `order == 0` in both runs and compares equal.
[[nodiscard]] bool within_tolerance(const DecisionPoint& baseline, const DecisionPoint& candidate,
                                    const VariantSpec& spec) noexcept {
    if (baseline.inputs_hash != candidate.inputs_hash) return false;
    if (baseline.event != candidate.event) return false;
    if (baseline.strategy != candidate.strategy) return false;
    if (baseline.action != candidate.action) return false;
    if (baseline.order != candidate.order) return false;

    const std::int64_t price_delta =
        candidate.price >= baseline.price ? candidate.price - baseline.price
                                          : baseline.price - candidate.price;
    if (price_delta > spec.price_tolerance) return false;

    const std::uint64_t quantity_delta = candidate.quantity >= baseline.quantity
                                             ? candidate.quantity - baseline.quantity
                                             : baseline.quantity - candidate.quantity;
    return quantity_delta <= spec.quantity_tolerance;
}

/// Decide whether every decision in the candidate is within tolerance of the
/// baseline's decision at the same index.
///
/// A size mismatch is never within tolerance: the reordering changed *how many*
/// decisions were taken, which no per-decision tolerance can excuse.
[[nodiscard]] bool all_within_tolerance(const RunOutcome& baseline, const RunOutcome& candidate,
                                        const VariantSpec& spec) noexcept {
    if (baseline.decisions.size() != candidate.decisions.size()) return false;
    for (std::size_t i = 0; i < baseline.decisions.size(); ++i) {
        if (!within_tolerance(baseline.decisions[i], candidate.decisions[i], spec)) return false;
    }
    return true;
}

/// Map the shared comparison verdict onto a lab verdict, applying tolerance.
///
/// Only `decision_divergence` can be rescued by tolerance. `confounded` and
/// `input_divergence` are left alone on purpose: when the strategy's inputs
/// moved, the operator needs to see that, not a tolerance that hides it.
[[nodiscard]] LabVerdict classify(const RunOutcome& baseline, const RunOutcome& candidate,
                                  const VariantSpec& spec, const CompareReport& comparison) {
    switch (comparison.verdict) {
        case DivergenceKind::identical:
            return LabVerdict::identical;
        case DivergenceKind::timing_only:
            return LabVerdict::timing_only;
        case DivergenceKind::decision_divergence:
            return all_within_tolerance(baseline, candidate, spec) ? LabVerdict::within_tolerance
                                                                  : LabVerdict::decision_divergence;
        case DivergenceKind::input_divergence:
            return LabVerdict::input_divergence;
        case DivergenceKind::confounded:
            return LabVerdict::confounded;
        case DivergenceKind::cardinality_divergence:
            return LabVerdict::cardinality_divergence;
    }
    // Unreachable for a well-formed enum, but a missing case must never fall
    // through to "identical": that would turn an unknown classification into a
    // pass.
    return LabVerdict::confounded;
}

/// One human sentence explaining a verdict, with the numbers that produced it.
[[nodiscard]] std::string describe_verdict(const VariantOutcome& outcome) {
    std::string note;
    switch (outcome.verdict) {
        case LabVerdict::identical:
            note = "identical to baseline";
            break;
        case LabVerdict::timing_only:
            note = "same decisions, " + std::to_string(outcome.timing_differences) +
                   " timing difference(s)";
            break;
        case LabVerdict::within_tolerance:
            note = std::to_string(outcome.differing_decisions) +
                   " decision(s) differ, all within declared tolerance";
            break;
        case LabVerdict::input_divergence:
            note = "strategy inputs changed (" + std::to_string(outcome.differing_decisions) +
                   " decision(s) affected)";
            break;
        case LabVerdict::decision_divergence:
            note = std::to_string(outcome.differing_decisions) +
                   " decision(s) differ beyond tolerance";
            break;
        case LabVerdict::confounded:
            note = "inputs and decisions both changed; causes not separable";
            break;
        case LabVerdict::cardinality_divergence:
            note = "decision count or order changed";
            break;
    }
    return note;
}

/// Model execution for every ordered decision under one variant's assumptions.
///
/// The twin is constructed per variant, never shared: its RNG advances with each
/// call, so a shared twin would make a variant's result depend on how many
/// variants were declared before it. Fresh-per-variant is what makes the report
/// reproducible for any subset of the file.
[[nodiscard]] LabExecution model_execution(const RunOutcome& run, const VariantSpec& spec) {
    TwinConfig config;
    config.latency = std::make_shared<const FixedLatency>(spec.latency);
    config.queue = spec.queue == LabQueueModel::pessimistic
                       ? std::shared_ptr<const QueueModel>(std::make_shared<const PessimisticQueueModel>())
                       : std::shared_ptr<const QueueModel>(std::make_shared<const PriceTimeQueueModel>());
    config.seed = spec.twin_seed;

    ExecutionTwin twin(config);
    LabExecution execution;
    for (const DecisionPoint& decision : run.decisions) {
        // A decision with no order placed is not an execution event. Both a
        // zero quantity and a zero price are impossible for a real order, so
        // requiring both keeps the rule conservative.
        if (decision.quantity == 0 || decision.price == 0) continue;
        const TwinFill fill = twin.evaluate(spec.queue_ahead, spec.traded, decision.quantity);
        ++execution.orders;
        execution.requested += decision.quantity;
        execution.filled += fill.filled;
        if (fill.filled == 0) ++execution.unfilled;
        execution.label = fill.label;
    }
    return execution;
}

}  // namespace

// ---------------------------------------------------------------------------
// Enum text
// ---------------------------------------------------------------------------

std::string_view to_string(LabQueueModel model) noexcept {
    switch (model) {
        case LabQueueModel::price_time:
            return "price_time";
        case LabQueueModel::pessimistic:
            return "pessimistic";
    }
    return "price_time";
}

bool parse_lab_queue_model(std::string_view text, LabQueueModel& out) noexcept {
    if (text == "price_time") {
        out = LabQueueModel::price_time;
        return true;
    }
    if (text == "pessimistic") {
        out = LabQueueModel::pessimistic;
        return true;
    }
    return false;
}

std::string_view to_string(LabVerdict verdict) noexcept {
    switch (verdict) {
        case LabVerdict::identical:
            return "identical";
        case LabVerdict::timing_only:
            return "timing_only";
        case LabVerdict::within_tolerance:
            return "within_tolerance";
        case LabVerdict::input_divergence:
            return "input_divergence";
        case LabVerdict::decision_divergence:
            return "decision_divergence";
        case LabVerdict::confounded:
            return "confounded";
        case LabVerdict::cardinality_divergence:
            return "cardinality_divergence";
    }
    return "confounded";
}

bool preserves_semantics(LabVerdict verdict) noexcept {
    return verdict == LabVerdict::identical || verdict == LabVerdict::timing_only ||
           verdict == LabVerdict::within_tolerance;
}

// ---------------------------------------------------------------------------
// Parsing
// ---------------------------------------------------------------------------

Result<LabSpec> parse_lab(std::string_view text) {
    if (text.size() > kMaxLabBytes) {
        return fail<LabSpec>(Status::invalid_argument, "lab file exceeds the 64 KiB limit");
    }

    LabSpec spec;
    bool have_variant = false;
    std::size_t line_number = 0;
    std::size_t offset = 0;

    while (offset <= text.size()) {
        const std::size_t newline = text.find('\n', offset);
        const std::string_view raw =
            newline == std::string_view::npos ? text.substr(offset) : text.substr(offset, newline - offset);
        offset = newline == std::string_view::npos ? text.size() + 1 : newline + 1;
        ++line_number;

        if (raw.size() > kMaxLabLineBytes) {
            return fail<LabSpec>(Status::invalid_argument,
                                 "line " + std::to_string(line_number) + ": exceeds 512 bytes");
        }

        std::string_view line = trim(raw);
        // A trailing carriage return comes from a CRLF file; accept it silently
        // rather than failing a file that looks correct in every editor.
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;

        std::string_view rest;
        const std::string_view directive = split_token(line, rest);

        if (directive == "name") {
            if (rest.empty()) return line_error(line_number, "name requires text");
            spec.name = std::string(rest);
            continue;
        }
        if (directive == "seed") {
            std::uint64_t value = 0;
            if (!parse_u64(rest, value)) return line_error(line_number, "seed requires an integer");
            spec.seed = value;
            continue;
        }
        if (directive == "variant") {
            if (rest.empty()) return line_error(line_number, "variant requires a name");
            if (spec.variants.size() >= kMaxLabVariants) {
                return line_error(line_number, "too many variants (limit 16)");
            }
            for (const VariantSpec& existing : spec.variants) {
                if (existing.name == rest) {
                    return line_error(line_number, "duplicate variant name '" + std::string(rest) + "'");
                }
            }
            VariantSpec variant;
            variant.name = std::string(rest);
            // A variant that does not override its seed inherits the lab seed,
            // so `seed 7` at the top of a file makes every unlabelled stanza
            // reproducible with one edit.
            variant.twin_seed = spec.seed;
            spec.variants.push_back(std::move(variant));
            have_variant = true;
            continue;
        }

        // Everything below configures the variant currently open. A directive
        // before the first `variant` line is a mistake worth naming.
        if (!have_variant) {
            return line_error(line_number, "'" + std::string(directive) +
                                               "' must follow a variant line");
        }
        VariantSpec& current = spec.variants.back();

        if (directive == "ordering") {
            OrderingPolicy policy{};
            if (!parse_ordering_policy(rest, policy)) {
                return line_error(line_number, "ordering must be captured, evidence_only or conservative");
            }
            current.ordering = policy;
        } else if (directive == "latency") {
            std::int64_t value = 0;
            if (!parse_non_negative_i64(rest, value)) {
                return line_error(line_number, "latency requires a non-negative nanosecond count");
            }
            current.latency = value;
        } else if (directive == "queue") {
            LabQueueModel model{};
            if (!parse_lab_queue_model(rest, model)) {
                return line_error(line_number, "queue must be price_time or pessimistic");
            }
            current.queue = model;
        } else if (directive == "twin_seed") {
            std::uint64_t value = 0;
            if (!parse_u64(rest, value)) return line_error(line_number, "twin_seed requires an integer");
            current.twin_seed = value;
        } else if (directive == "queue_ahead") {
            std::uint64_t value = 0;
            if (!parse_u64(rest, value)) {
                return line_error(line_number, "queue_ahead requires an integer");
            }
            current.queue_ahead = value;
        } else if (directive == "traded") {
            std::uint64_t value = 0;
            if (!parse_u64(rest, value)) return line_error(line_number, "traded requires an integer");
            current.traded = value;
        } else if (directive == "price_tolerance") {
            std::int64_t value = 0;
            if (!parse_non_negative_i64(rest, value)) {
                return line_error(line_number, "price_tolerance requires a non-negative integer");
            }
            current.price_tolerance = value;
        } else if (directive == "quantity_tolerance") {
            std::uint64_t value = 0;
            if (!parse_u64(rest, value)) {
                return line_error(line_number, "quantity_tolerance requires an integer");
            }
            current.quantity_tolerance = value;
        } else {
            return line_error(line_number, "unknown directive '" + std::string(directive) + "'");
        }
    }

    if (spec.variants.empty()) {
        return fail<LabSpec>(Status::invalid_argument, "lab file declares no variants");
    }
    return spec;
}

Result<LabSpec> load_lab(const std::filesystem::path& path) {
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        return fail<LabSpec>(Status::io_error, "cannot stat " + path.string());
    }
    if (size > kMaxLabBytes) {
        return fail<LabSpec>(Status::invalid_argument,
                             path.string() + " exceeds the 64 KiB lab-file limit");
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return fail<LabSpec>(Status::io_error, "cannot open " + path.string());
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    if (!in.good() && !in.eof()) {
        return fail<LabSpec>(Status::io_error, "cannot read " + path.string());
    }
    return parse_lab(buffer.str());
}

// ---------------------------------------------------------------------------
// Running the experiment
// ---------------------------------------------------------------------------

Result<LabReport> run_lab(const std::vector<EventRecord>& trace, const ClockDomainRegistry& clocks,
                          const LabSpec& spec) {
    if (spec.variants.empty()) {
        return fail<LabReport>(Status::invalid_argument, "lab spec has no variants");
    }

    // The baseline comes first by construction, so its replay is also the
    // experiment's precondition: no baseline, no comparison.
    auto baseline_run = replay_outcome(trace, clocks, spec.variants.front().ordering);
    if (!baseline_run.has_value()) return baseline_run.error();

    LabReport report;
    report.trace_fingerprint = baseline_run.value().trace_fingerprint;
    report.trace_events = baseline_run.value().events;
    report.lab_name = spec.name;

    for (std::size_t index = 0; index < spec.variants.size(); ++index) {
        const VariantSpec& variant = spec.variants[index];
        VariantOutcome outcome;
        outcome.spec = variant;

        if (index == 0) {
            // The baseline is identical to itself; running the comparison would
            // compare a value with itself and can only confirm what we already
            // know, so it is stated rather than computed.
            outcome.run = baseline_run.value();
            outcome.verdict = LabVerdict::identical;
        } else {
            auto candidate = replay_outcome(trace, clocks, variant.ordering);
            if (!candidate.has_value()) {
                // A variant that cannot replay has preserved nothing. It is
                // recorded rather than dropped, because silently shrinking the
                // experiment is how a partial result becomes a false claim.
                outcome.verdict = LabVerdict::cardinality_divergence;
                outcome.note = "replay failed: " + candidate.error().detail;
                report.semantics_preserved = false;
                report.variants.push_back(std::move(outcome));
                continue;
            }
            outcome.run = std::move(candidate).value();
            const CompareReport comparison = compare_runs(baseline_run.value(), outcome.run);
            outcome.differing_decisions = comparison.differing_decisions;
            outcome.timing_differences = comparison.timing_differences;
            outcome.verdict = classify(baseline_run.value(), outcome.run, variant, comparison);
        }

        outcome.execution = model_execution(outcome.run, variant);
        if (outcome.note.empty()) outcome.note = describe_verdict(outcome);
        if (!preserves_semantics(outcome.verdict)) report.semantics_preserved = false;
        report.variants.push_back(std::move(outcome));
    }

    std::size_t passed = 0;
    for (const VariantOutcome& outcome : report.variants) {
        if (preserves_semantics(outcome.verdict)) ++passed;
    }
    report.summary = report.semantics_preserved
                         ? std::to_string(passed) + " of " + std::to_string(report.variants.size()) +
                               " variant(s) preserve semantics"
                         : std::to_string(report.variants.size() - passed) + " of " +
                               std::to_string(report.variants.size()) + " variant(s) diverge";
    return report;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

std::string render_lab_report(const LabReport& report) {
    std::string out;
    out += "lab: " + report.lab_name + "\n";
    out += "trace: " + report.trace_fingerprint + " (" + std::to_string(report.trace_events) +
           " events)\n";

    // Column width is fixed so that two reports can be diffed line by line; the
    // variant name is the only field whose length the operator controls.
    for (const VariantOutcome& outcome : report.variants) {
        std::string name = outcome.spec.name;
        if (name.size() < 20) name.append(20 - name.size(), ' ');
        out += "  " + name + " " + std::string(to_string(outcome.verdict)) + "\n";
        out += "    ordering " + std::string(to_string(outcome.spec.ordering)) + ", latency " +
               std::to_string(outcome.spec.latency) + " ns, queue " +
               std::string(to_string(outcome.spec.queue)) + ", queue_ahead " +
               std::to_string(outcome.spec.queue_ahead) + ", traded " +
               std::to_string(outcome.spec.traded) + "\n";
        out += "    decisions " + std::to_string(outcome.run.decisions.size()) + ", modelled orders " +
               std::to_string(outcome.execution.orders) + ", filled " +
               std::to_string(outcome.execution.filled) + "/" +
               std::to_string(outcome.execution.requested) + " (" +
               (outcome.execution.label.empty() ? std::string("not modelled")
                                                : outcome.execution.label) +
               ")\n";
        out += "    " + outcome.note + "\n";
    }

    out += "verdict: " + report.summary + "\n";
    return out;
}

// ---------------------------------------------------------------------------
// Experiment manifest
// ---------------------------------------------------------------------------

Manifest lab_manifest(const LabReport& report) {
    Manifest manifest;
    manifest.set("chronos.version", std::string(library_version()));
    manifest.set("ledger.format_version", std::to_string(kLedgerFormatVersion));

    manifest.set("lab.name", report.lab_name);
    manifest.set("lab.variants", std::to_string(report.variants.size()));
    manifest.set("lab.semantics_preserved", report.semantics_preserved ? "true" : "false");

    manifest.set("trace.fingerprint", report.trace_fingerprint);
    manifest.set("trace.events", std::to_string(report.trace_events));

    for (std::size_t index = 0; index < report.variants.size(); ++index) {
        const VariantOutcome& outcome = report.variants[index];
        const std::string prefix = "variant." + std::to_string(index) + ".";
        manifest.set(prefix + "name", outcome.spec.name);
        manifest.set(prefix + "ordering", std::string(to_string(outcome.spec.ordering)));
        manifest.set(prefix + "latency_ns", std::to_string(outcome.spec.latency));
        manifest.set(prefix + "queue", std::string(to_string(outcome.spec.queue)));
        manifest.set(prefix + "twin_seed", std::to_string(outcome.spec.twin_seed));
        manifest.set(prefix + "queue_ahead", std::to_string(outcome.spec.queue_ahead));
        manifest.set(prefix + "traded", std::to_string(outcome.spec.traded));
        manifest.set(prefix + "price_tolerance", std::to_string(outcome.spec.price_tolerance));
        manifest.set(prefix + "quantity_tolerance", std::to_string(outcome.spec.quantity_tolerance));
        manifest.set(prefix + "verdict", std::string(to_string(outcome.verdict)));
        manifest.set(prefix + "orders", std::to_string(outcome.execution.orders));
        manifest.set(prefix + "filled", std::to_string(outcome.execution.filled));
        manifest.set(prefix + "unfilled", std::to_string(outcome.execution.unfilled));
    }
    return manifest;
}

}  // namespace chronos
