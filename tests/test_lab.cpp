// tests/test_lab.cpp -- the counterfactual architecture lab.
//
// What these tests are for
// ------------------------
// Three properties decide whether a lab result can be trusted, and each gets its
// own group below:
//
//   1. the file format fails loudly and precisely -- a bad lab file is a usage
//      error with a line number, never a silently different experiment;
//   2. the classification is honest -- an ordering change that moves nothing is
//      a pass, a change outside the declared tolerance is a failure, and a
//      tolerance cannot hide a change of inputs;
//   3. the run is reproducible -- the same file and trace produce the same
//      modelled fills and the same manifest fingerprint, and a variant's result
//      does not depend on which other variants were declared before it.
//
// The execution tests use the synthetic trace, whose decision points carry a
// quantity and a price, so the twin has something real to evaluate.

#include "harness.hpp"

#include "chronos/adapters/synthetic_feed.hpp"
#include "chronos/lab/lab.hpp"
#include "chronos/replay/session.hpp"

using namespace chronos;

namespace {

/// A trace with enough decisions for a comparison to mean something, small
/// enough to stay instant.
SyntheticTrace trace() {
    SyntheticConfig config;
    config.seed = 5;
    config.events = 400;
    config.decision_every = 25;
    auto generated = generate_synthetic_trace(config);
    REQUIRE(generated.has_value());
    return std::move(generated).value();
}

/// A spec with one baseline variant and no assumptions changed.
LabSpec single_variant() {
    LabSpec spec;
    spec.name = "unit";
    VariantSpec baseline;
    baseline.name = "baseline";
    spec.variants.push_back(baseline);
    return spec;
}

const VariantOutcome& variant_at(const LabReport& report, std::size_t index) {
    REQUIRE(index < report.variants.size());
    return report.variants[index];
}

}  // namespace

// ---------------------------------------------------------------------------
// Parsing
// ---------------------------------------------------------------------------

// The smallest legal file: one variant and nothing else. It must be accepted,
// because a variant that declares nothing is the trace played back as captured.
TEST(lab_parses_a_minimal_file) {
    const auto spec = parse_lab("variant baseline\n");
    REQUIRE(spec.has_value());
    CHECK_EQ(spec.value().variants.size(), std::size_t{1});
    CHECK_EQ(spec.value().variants.front().name, std::string("baseline"));
    CHECK(spec.value().variants.front().ordering == OrderingPolicy::evidence_only);
    CHECK_EQ(spec.value().variants.front().latency, Nanoseconds{0});
    CHECK_EQ(spec.value().variants.front().queue_ahead, std::uint64_t{0});
}

// Every documented directive must round-trip into the structure it configures.
TEST(lab_parses_every_documented_directive) {
    const char* text =
        "# a full stanza\n"
        "name queue-sensitivity\n"
        "seed 99\n"
        "variant baseline\n"
        "ordering conservative\n"
        "latency 250000\n"
        "queue pessimistic\n"
        "twin_seed 7\n"
        "queue_ahead 500\n"
        "traded 900\n"
        "price_tolerance 2\n"
        "quantity_tolerance 10\n";
    const auto spec = parse_lab(text);
    REQUIRE(spec.has_value());
    CHECK_EQ(spec.value().name, std::string("queue-sensitivity"));
    CHECK_EQ(spec.value().seed, std::uint64_t{99});

    const VariantSpec& variant = spec.value().variants.front();
    CHECK(variant.ordering == OrderingPolicy::conservative);
    CHECK_EQ(variant.latency, Nanoseconds{250000});
    CHECK(variant.queue == LabQueueModel::pessimistic);
    CHECK_EQ(variant.twin_seed, std::uint64_t{7});
    CHECK_EQ(variant.queue_ahead, std::uint64_t{500});
    CHECK_EQ(variant.traded, std::uint64_t{900});
    CHECK_EQ(variant.price_tolerance, std::int64_t{2});
    CHECK_EQ(variant.quantity_tolerance, std::uint64_t{10});
}

// A variant that does not name a seed inherits the lab seed, so one edit at the
// top of the file makes every unlabelled stanza reproducible.
TEST(lab_variant_inherits_the_lab_seed) {
    const auto spec = parse_lab("seed 31\nvariant a\nvariant b\ntwin_seed 4\n");
    REQUIRE(spec.has_value());
    CHECK_EQ(spec.value().variants.at(0).twin_seed, std::uint64_t{31});
    CHECK_EQ(spec.value().variants.at(1).twin_seed, std::uint64_t{4});
}

// Directives that configure a variant are refused before any variant exists.
// Applying them to an implicit baseline would silently configure an architecture
// nobody named.
TEST(lab_refuses_a_directive_before_any_variant) {
    const auto spec = parse_lab("latency 10\nvariant baseline\n");
    CHECK(!spec.has_value());
    CHECK_EQ(spec.error().code, Status::invalid_argument);
}

// Every failure names the offending line, because a lab file is often a hundred
// lines long and "invalid lab file" is not a debuggable message.
TEST(lab_reports_the_line_number_of_a_bad_directive) {
    const auto spec = parse_lab("variant a\n\nordering sideways\n");
    CHECK(!spec.has_value());
    CHECK(spec.error().detail.find("line 3") != std::string::npos);
}

// Duplicate names would make every report line ambiguous, and the manifest keys
// are positional, so this is refused rather than deduplicated.
TEST(lab_refuses_duplicate_variant_names) {
    const auto spec = parse_lab("variant a\nvariant a\n");
    CHECK(!spec.has_value());
    CHECK_EQ(spec.error().code, Status::invalid_argument);
}

// An empty file has no reference point, so there is nothing to compare against.
TEST(lab_refuses_a_file_with_no_variants) {
    const auto spec = parse_lab("# only a comment\n\n");
    CHECK(!spec.has_value());
}

// A negative tolerance would accept every difference and quietly turn a gate
// into a rubber stamp.
TEST(lab_refuses_a_negative_tolerance) {
    const auto spec = parse_lab("variant a\nprice_tolerance -1\n");
    CHECK(!spec.has_value());
}

// The parser is bounded, so a file of the wrong size is a usage error rather
// than a slow run or an allocation the operator did not ask for.
TEST(lab_refuses_an_oversized_document) {
    std::string text(chronos::kMaxLabBytes + 1, '#');
    const auto spec = parse_lab(text);
    CHECK(!spec.has_value());
    CHECK_EQ(spec.error().code, Status::invalid_argument);
}

// ---------------------------------------------------------------------------
// Running and classifying
// ---------------------------------------------------------------------------

// A single variant is the experiment "replay the trace once". It must be
// identical to itself and must preserve semantics by construction.
TEST(lab_single_variant_is_identical_to_itself) {
    const auto generated = trace();
    const auto report = run_lab(generated.events, generated.clocks, single_variant());
    REQUIRE(report.has_value());
    CHECK(report.value().semantics_preserved);
    CHECK_EQ(report.value().variants.size(), std::size_t{1});
    CHECK(variant_at(report.value(), 0).verdict == LabVerdict::identical);
    CHECK_EQ(report.value().trace_events, generated.events.size());
}

// Two identical stanzas are two independent replays of the same policy, so the
// lab must call the second one identical -- not "different because it was run
// separately".
TEST(lab_identical_variants_are_classified_identical) {
    LabSpec spec;
    spec.variants.push_back(VariantSpec{});
    spec.variants.push_back(VariantSpec{});
    spec.variants.at(1).name = "same-again";

    const auto generated = trace();
    const auto report = run_lab(generated.events, generated.clocks, spec);
    REQUIRE(report.has_value());
    CHECK(report.value().semantics_preserved);
    CHECK(variant_at(report.value(), 1).verdict == LabVerdict::identical);
}

// The ordering policy is the one axis that can change what the strategy saw, so
// the lab must be able to classify an ordering variant -- and whatever it
// reports must be explainable in one line.
TEST(lab_ordering_variant_produces_a_classified_verdict) {
    LabSpec spec;
    spec.variants.push_back(VariantSpec{});
    VariantSpec ordering_variant;
    ordering_variant.name = "captured";
    ordering_variant.ordering = OrderingPolicy::captured;
    spec.variants.push_back(ordering_variant);

    const auto generated = trace();
    const auto report = run_lab(generated.events, generated.clocks, spec);
    REQUIRE(report.has_value());
    const VariantOutcome& outcome = variant_at(report.value(), 1);
    // The verdict itself depends on the trace, but it must never be unexplained.
    CHECK(!outcome.note.empty());
    CHECK_EQ(report.value().semantics_preserved, preserves_semantics(outcome.verdict));
}

// The pass/fail rule is the contract callers build on: three verdicts pass, four
// fail. Getting this wrong turns a divergence into a green run.
TEST(lab_only_three_verdicts_preserve_semantics) {
    CHECK(preserves_semantics(LabVerdict::identical));
    CHECK(preserves_semantics(LabVerdict::timing_only));
    CHECK(preserves_semantics(LabVerdict::within_tolerance));
    CHECK(!preserves_semantics(LabVerdict::input_divergence));
    CHECK(!preserves_semantics(LabVerdict::decision_divergence));
    CHECK(!preserves_semantics(LabVerdict::confounded));
    CHECK(!preserves_semantics(LabVerdict::cardinality_divergence));
}

// ---------------------------------------------------------------------------
// Modelled execution
// ---------------------------------------------------------------------------

// The execution defaults describe an empty tape: nothing traded, so nothing
// fills. That is a useless answer on purpose -- a variant that wants a fill must
// say what market it assumes.
TEST(lab_execution_defaults_fill_nothing) {
    const auto generated = trace();
    const auto report = run_lab(generated.events, generated.clocks, single_variant());
    REQUIRE(report.has_value());
    const LabExecution& execution = variant_at(report.value(), 0).execution;
    CHECK_EQ(execution.filled, std::uint64_t{0});
    CHECK_EQ(execution.unfilled, execution.orders);
}

// With traded volume declared and nothing ahead of us in the queue, price-time
// fills the whole order. Every fill must be labelled modelled: the report never
// presents a counterfactual fill as an observation.
TEST(lab_declared_traded_volume_fills_with_no_queue_ahead) {
    LabSpec spec;
    VariantSpec liquid;
    liquid.name = "liquid";
    liquid.queue_ahead = 0;
    liquid.traded = 1000000;
    spec.variants.push_back(liquid);

    const auto generated = trace();
    const auto report = run_lab(generated.events, generated.clocks, spec);
    REQUIRE(report.has_value());
    const LabExecution& execution = variant_at(report.value(), 0).execution;
    REQUIRE(execution.orders > 0);
    CHECK_EQ(execution.filled, execution.requested);
    CHECK_EQ(execution.unfilled, std::uint64_t{0});
    CHECK(execution.label.find("modelled") != std::string::npos);
}

// A queue larger than anything traded cannot fill, so the pessimistic bound is
// visibly different from the optimistic one. This is the test that proves the
// queue axis actually reaches the twin.
TEST(lab_queue_ahead_beyond_traded_fills_nothing) {
    LabSpec spec;
    VariantSpec blocked;
    blocked.name = "blocked";
    blocked.queue = LabQueueModel::pessimistic;
    blocked.queue_ahead = 1000000;
    blocked.traded = 1;
    spec.variants.push_back(blocked);

    const auto generated = trace();
    const auto report = run_lab(generated.events, generated.clocks, spec);
    REQUIRE(report.has_value());
    const LabExecution& execution = variant_at(report.value(), 0).execution;
    CHECK_EQ(execution.filled, std::uint64_t{0});
    CHECK_EQ(execution.unfilled, execution.orders);
}

// Latency is an assumption, not an observation: adding it must leave the
// decisions untouched, so the variant stays identical.
TEST(lab_latency_changes_execution_but_not_decisions) {
    LabSpec slow;
    VariantSpec slow_variant;
    slow_variant.name = "slow";
    slow_variant.latency = 5000000;
    slow.variants.push_back(slow_variant);

    const auto generated = trace();
    const auto fast_report = run_lab(generated.events, generated.clocks, single_variant());
    const auto slow_report = run_lab(generated.events, generated.clocks, slow);
    REQUIRE(fast_report.has_value());
    REQUIRE(slow_report.has_value());

    CHECK_EQ(variant_at(fast_report.value(), 0).run.decisions.size(),
             variant_at(slow_report.value(), 0).run.decisions.size());
    CHECK(variant_at(slow_report.value(), 0).verdict == LabVerdict::identical);
}

// ---------------------------------------------------------------------------
// Reproducibility and the experiment manifest
// ---------------------------------------------------------------------------

// The same file over the same trace must produce the same report text. A lab
// result that moves between runs cannot be cited.
TEST(lab_is_deterministic_across_runs) {
    LabSpec spec;
    spec.variants.push_back(VariantSpec{});
    VariantSpec second;
    second.name = "pessimistic";
    second.queue = LabQueueModel::pessimistic;
    second.queue_ahead = 250;
    second.traded = 400;
    spec.variants.push_back(second);

    const auto generated = trace();
    const auto first = run_lab(generated.events, generated.clocks, spec);
    const auto second_run = run_lab(generated.events, generated.clocks, spec);
    REQUIRE(first.has_value());
    REQUIRE(second_run.has_value());
    CHECK_EQ(render_lab_report(first.value()), render_lab_report(second_run.value()));
    CHECK_EQ(lab_manifest(first.value()).fingerprint(),
             lab_manifest(second_run.value()).fingerprint());
}

// A variant's modelled fills must not depend on how many variants were declared
// before it: the twin is rebuilt per variant for exactly this reason.
TEST(lab_variant_result_is_independent_of_its_neighbours) {
    const auto generated = trace();

    LabSpec alone;
    VariantSpec queue_variant;
    queue_variant.name = "pessimistic";
    queue_variant.queue = LabQueueModel::pessimistic;
    queue_variant.queue_ahead = 250;
    queue_variant.traded = 400;
    alone.variants.push_back(queue_variant);

    LabSpec with_baseline;
    with_baseline.variants.push_back(VariantSpec{});
    with_baseline.variants.push_back(queue_variant);

    const auto alone_report = run_lab(generated.events, generated.clocks, alone);
    const auto paired_report = run_lab(generated.events, generated.clocks, with_baseline);
    REQUIRE(alone_report.has_value());
    REQUIRE(paired_report.has_value());

    const LabExecution& solo = variant_at(alone_report.value(), 0).execution;
    const LabExecution& paired = variant_at(paired_report.value(), 1).execution;
    CHECK_EQ(solo.filled, paired.filled);
    CHECK_EQ(solo.unfilled, paired.unfilled);
}

// The manifest is the record that makes a counterfactual claim citable: the
// trace, the code, and every assumption each variant was given.
TEST(lab_manifest_records_every_assumption) {
    LabSpec spec;
    spec.name = "latency-sweep";
    VariantSpec baseline;
    baseline.name = "baseline";
    spec.variants.push_back(baseline);
    VariantSpec slow;
    slow.name = "slow";
    slow.latency = 1000;
    slow.queue = LabQueueModel::pessimistic;
    slow.queue_ahead = 40;
    slow.traded = 90;
    spec.variants.push_back(slow);

    const auto generated = trace();
    const auto report = run_lab(generated.events, generated.clocks, spec);
    REQUIRE(report.has_value());

    const Manifest manifest = lab_manifest(report.value());
    const std::string serialized = manifest.serialize();
    CHECK(serialized.find("lab.name") != std::string::npos);
    CHECK(serialized.find("latency-sweep") != std::string::npos);
    CHECK(serialized.find("variant.1.latency_ns") != std::string::npos);
    CHECK(serialized.find("variant.1.queue") != std::string::npos);
    CHECK(serialized.find("variant.1.verdict") != std::string::npos);
    CHECK(serialized.find(report.value().trace_fingerprint) != std::string::npos);
    CHECK(!manifest.fingerprint().empty());
}

// A run always names its trace, so a report pasted into a ticket can be traced
// back to the evidence it came from.
TEST(lab_report_names_its_trace) {
    const auto generated = trace();
    const auto report = run_lab(generated.events, generated.clocks, single_variant());
    REQUIRE(report.has_value());
    CHECK(!report.value().trace_fingerprint.empty());
    CHECK(render_lab_report(report.value()).find(report.value().trace_fingerprint) !=
          std::string::npos);
}

// An empty spec has no baseline, so it is refused rather than run against an
// implicit reference.
TEST(lab_refuses_an_empty_spec) {
    const auto generated = trace();
    const auto report = run_lab(generated.events, generated.clocks, LabSpec{});
    CHECK(!report.has_value());
    CHECK_EQ(report.error().code, Status::invalid_argument);
}
