// tests/test_gate.cpp -- the acceptance gate (design document section 16.4).
//
// What these tests are for
// ------------------------
// The gate is a claim about the whole project, so the tests are about the
// *claim*, not about the individual checks (those have their own suites):
//
//   1. the report covers every criterion, in the document's order, with stable
//      codes -- a missing or renumbered criterion is a silent spec regression;
//   2. verdicts are backed by evidence that names what was observed, and a
//      criterion with no evidence to read is unmet rather than quietly met;
//   3. the provenance manifest records every verdict and round-trips through its
//      own text format, so a gate run can be archived and re-read.
//
// The filesystem criteria (G-08 documentation, G-10 Python scan) are exercised
// against scratch trees, so the tests do not depend on the state of this
// repository -- and cannot be made green by editing this repository's docs.

#include "harness.hpp"
#include "temp_path.hpp"

#include <fstream>
#include <string>

#include "chronos/core/manifest.hpp"
#include "chronos/gate/gate.hpp"

using namespace chronos;
using chronos_test::TempDir;

namespace {

/// Write `text` to `path`, creating parent directories. Tests use this for the
/// scratch trees the filesystem criteria read.
void write_file(const std::filesystem::path& path, const std::string& text) {
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    REQUIRE(output.good());
    output << text;
    REQUIRE(output.good());
}

/// The result for one criterion. REQUIRE rather than a default-constructed
/// value: a missing criterion is exactly the regression these tests exist for.
const GateResult& result_for(const GateReport& report, GateId id) {
    for (const GateResult& result : report.results) {
        if (result.id == id) {
            return result;
        }
    }
    REQUIRE(false && "the gate report is missing a criterion");
    return report.results.front();  // unreachable; it keeps the return type total
}

GateReport run_on(const std::filesystem::path& root, std::size_t required_machines = 2) {
    GateConfig config;
    config.repository_root = root;
    config.required_benchmark_configurations = required_machines;
    auto report = run_acceptance_gate(config);
    REQUIRE(report.has_value());
    return std::move(report).value();
}

}  // namespace

// ---------------------------------------------------------------------------
// Shape of the report
// ---------------------------------------------------------------------------

TEST(gate_covers_every_criterion_in_document_order) {
    TempDir dir;
    const GateReport report = run_on(dir.path());

    REQUIRE_EQ(report.results.size(), kAcceptanceGateCount);
    for (std::size_t index = 0; index < report.results.size(); ++index) {
        // Position and identity must agree: the manifest, the CLI and the docs
        // all key off the index, so a result in the wrong slot is a lie about
        // which criterion was checked.
        CHECK_EQ(static_cast<std::size_t>(report.results[index].id), index);
        CHECK_EQ(report.results[index].code, std::string(to_string(static_cast<GateId>(index))));
        CHECK(!report.results[index].requirement.empty());
    }

    // The document's first and last criteria, written out so a reordering shows
    // up as a named failure rather than a shifted index.
    CHECK_EQ(report.results.front().code, std::string("G-01"));
    CHECK_EQ(report.results.back().code, std::string("G-10"));
}

TEST(gate_codes_are_stable_strings) {
    CHECK_EQ(to_string(GateId::deterministic_replay), std::string_view("G-01"));
    CHECK_EQ(to_string(GateId::causality_violations), std::string_view("G-06"));
    CHECK_EQ(to_string(GateId::documented_overhead), std::string_view("G-08"));
    CHECK_EQ(to_string(GateId::no_python_dependency), std::string_view("G-10"));
}

TEST(gate_counts_met_results_and_the_summary_agrees) {
    TempDir dir;
    const GateReport report = run_on(dir.path());

    std::size_t met = 0;
    for (const GateResult& result : report.results) {
        if (result.met) ++met;
        // Verdict and evidence must never contradict: a met criterion without
        // evidence is exactly the "silently green" failure the gate exists to
        // prevent.
        CHECK(!result.evidence.empty());
    }
    CHECK_EQ(report.met_count, met);
    CHECK_EQ(report.all_met, met == report.results.size());
    CHECK(report.summary.find(std::to_string(met)) != std::string::npos);
    CHECK(report.summary.find(std::to_string(report.results.size())) != std::string::npos);
}

TEST(gate_render_is_stable_and_names_every_criterion) {
    TempDir dir;
    const GateReport report = run_on(dir.path());

    const std::string first = render_gate_report(report);
    const std::string second = render_gate_report(report);
    CHECK_EQ(first, second);

    for (const GateResult& result : report.results) {
        CHECK(first.find(result.code) != std::string::npos);
        CHECK(first.find(result.requirement) != std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// G-08: documentation-only evidence, counted honestly
// ---------------------------------------------------------------------------

TEST(documented_overhead_counts_one_machine_line_per_run) {
    TempDir dir;
    const std::filesystem::path doc = dir / "doc" / "benchmarks.md";

    write_file(doc, "# Benchmarks\n\nNo reference run yet.\n");
    CHECK(!result_for(run_on(dir.path()), GateId::documented_overhead).met);

    write_file(doc, "# Benchmarks\n\nmachine: one box, gcc 12\n\nnumbers\n");
    const GateResult one = result_for(run_on(dir.path()), GateId::documented_overhead);
    CHECK(!one.met);  // the document says "at least two"
    CHECK(one.evidence.find("1 documented hardware configuration") != std::string::npos);

    write_file(doc,
               "# Benchmarks\n\nmachine: one box, gcc 12\n\nnumbers\n\nmachine: another box, clang\n");
    const GateResult two = result_for(run_on(dir.path()), GateId::documented_overhead);
    CHECK(two.met);
    CHECK(two.evidence.find("2 documented hardware configuration") != std::string::npos);
    CHECK(two.evidence.find("one box") != std::string::npos);
    CHECK(two.evidence.find("another box") != std::string::npos);
}

TEST(documented_overhead_is_met_when_the_configured_count_is_reached) {
    // The count is a parameter so the rule itself can be proven; a release may
    // not lower it, but the test may.
    TempDir dir;
    write_file(dir / "doc" / "benchmarks.md", "machine: only one box\n");
    CHECK(result_for(run_on(dir.path(), 1), GateId::documented_overhead).met);
    CHECK(!result_for(run_on(dir.path(), 2), GateId::documented_overhead).met);
}

TEST(documented_overhead_without_a_document_is_unmet_and_says_why) {
    TempDir dir;
    const GateResult result = result_for(run_on(dir.path()), GateId::documented_overhead);
    CHECK(!result.met);
    CHECK(result.evidence.find("missing") != std::string::npos);
    CHECK(result.evidence.find("benchmarks.md") != std::string::npos);
}

// ---------------------------------------------------------------------------
// G-10: the Python scan reads artefacts and build entry points
// ---------------------------------------------------------------------------

TEST(python_source_artefact_makes_the_scan_unmet) {
    TempDir dir;
    write_file(dir / "CMakeLists.txt", "project(clean CXX)\n");
    write_file(dir / "src" / "tool.py", "print('legacy')\n");

    const GateResult result = result_for(run_on(dir.path()), GateId::no_python_dependency);
    CHECK(!result.met);
    CHECK(result.evidence.find("tool.py") != std::string::npos);
    CHECK(result.evidence.find("1 Python source artefact") != std::string::npos);
}

TEST(python_reference_in_a_build_file_makes_the_scan_unmet) {
    // A .py file can be deleted; a build step that shells out to `python3` is
    // the dependency the criterion actually forbids.
    TempDir dir;
    write_file(dir / "CMakeLists.txt", "project(x CXX)\nadd_custom_target(t ALL COMMAND python3 gen.py)\n");

    const GateResult result = result_for(run_on(dir.path()), GateId::no_python_dependency);
    CHECK(!result.met);
    CHECK(result.evidence.find("CMakeLists.txt:2") != std::string::npos);
}

TEST(a_clean_tree_passes_the_python_scan) {
    TempDir dir;
    write_file(dir / "CMakeLists.txt", "project(clean CXX)\n");
    write_file(dir / "src" / "main.cpp", "int main() { return 0; }\n");

    const GateResult result = result_for(run_on(dir.path()), GateId::no_python_dependency);
    CHECK(result.met);
    CHECK(result.evidence.find("0 Python source artefact") != std::string::npos);
}

TEST(skipped_directories_do_not_count_as_python_artefacts) {
    // Build outputs and virtualenvs are not part of the shipped tree; counting
    // them would make the criterion impossible to hold on any working copy.
    TempDir dir;
    write_file(dir / "CMakeLists.txt", "project(clean CXX)\n");
    write_file(dir / "build" / "generated.py", "print('output')\n");

    const GateResult result = result_for(run_on(dir.path()), GateId::no_python_dependency);
    CHECK(result.met);
}

// ---------------------------------------------------------------------------
// Provenance manifest
// ---------------------------------------------------------------------------

TEST(gate_manifest_records_every_criterion_and_round_trips) {
    TempDir dir;
    const GateReport report = run_on(dir.path());
    const Manifest manifest = gate_manifest(report);

    CHECK_EQ(manifest.get_or("gate.total", ""), std::to_string(report.results.size()));
    CHECK_EQ(manifest.get_or("gate.met_count", ""), std::to_string(report.met_count));
    CHECK_EQ(manifest.get_or("gate.all_met", ""), report.all_met ? std::string("true")
                                                                 : std::string("false"));
    for (std::size_t index = 0; index < report.results.size(); ++index) {
        const std::string prefix = "gate." + std::to_string(index) + ".";
        CHECK_EQ(manifest.get_or(prefix + "id", ""), report.results[index].code);
        CHECK_EQ(manifest.get_or(prefix + "met", ""),
                 report.results[index].met ? std::string("true") : std::string("false"));
        CHECK_EQ(manifest.get_or(prefix + "evidence", ""), report.results[index].evidence);
    }

    // The digest is computed, never stored: a stored fingerprint is a claim the
    // preimage could be tampered to match.
    CHECK(!manifest.get("fingerprint").has_value());

    auto parsed = Manifest::parse(manifest.serialize());
    REQUIRE(parsed.has_value());
    CHECK_EQ(std::move(parsed).value().serialize(), manifest.serialize());
    CHECK_EQ(manifest.fingerprint(), gate_manifest(report).fingerprint());
}

TEST(gate_manifest_fingerprint_changes_with_a_verdict) {
    // Two reports that differ in one verdict must not share a fingerprint, or
    // an archived run could be confused with a different one.
    TempDir empty;
    TempDir documented;
    write_file(documented / "doc" / "benchmarks.md", "machine: one box\nmachine: two box\n");

    const Manifest without = gate_manifest(run_on(empty.path()));
    const Manifest with = gate_manifest(run_on(documented.path()));
    CHECK_EQ(without.get_or("gate.total", ""), with.get_or("gate.total", ""));
    CHECK_NE(without.fingerprint(), with.fingerprint());
}
