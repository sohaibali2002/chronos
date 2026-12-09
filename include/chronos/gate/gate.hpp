// gate/gate.hpp
// =============
//
// The acceptance gate: section 16.4 of the design document as an executable
// checklist.
//
// The problem this solves
// -----------------------
// Section 16.4 lists ten "minimum v1 gates" in prose. Prose drifts. A criterion
// that is written down but not executed is a claim nobody re-checks: the code
// can regress for months and the specification still reads as satisfied because
// the sentence has not changed. This module turns each criterion into a check
// that runs against the library itself and reports, per criterion, whether the
// property actually held in this build.
//
// What "met" means, and what it does not
// --------------------------------------
// `met == true` means: the check executed to completion in this process and the
// property it asserts was observed. It never means "the check could not run but
// probably would pass": a check that cannot execute (a missing document, an
// unreadable repository root) is reported as *unmet* with the reason, because a
// silent pass on unverified evidence is exactly the class of dishonesty this
// project exists to prevent.
//
// Two of the ten criteria are not properties of the running library:
//
//   * "documented capture overhead across at least two hardware configurations"
//     is a property of measured evidence produced on real machines. The gate can
//     only verify that the documentation contains those measurements. It says so
//     in its evidence line; it does not re-measure and it does not pretend to.
//   * "no Python dependency in the runtime path" is a property of the source
//     tree and the build files. The gate scans them.
//
// Both take their input from `GateConfig::repository_root`, so the gate is
// meaningful only when pointed at a repository (the CLI defaults to "."). The
// eight in-process checks are independent of the filesystem.
//
// Determinism
// -----------
// Every check builds its evidence from the synthetic generator or from payloads
// constructed here, with fixed seeds and fixed reference times. Two runs of the
// gate on the same build therefore produce the same verdicts and the same
// evidence strings, which is what lets the CLI write a manifest that can be
// cited and diffed.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "chronos/core/manifest.hpp"
#include "chronos/core/result.hpp"

namespace chronos {

/// One acceptance criterion from design document section 16.4, in the order the
/// document lists them.
///
/// The numeric value is the criterion's stable index: it appears in the code
/// (`G-01`..`G-10`), in the manifest (`gate.<i>.id`) and in the CLI output. Do
/// not renumber; add new criteria at the end if the v2 list ever grows.
enum class GateId : std::uint8_t {
    /// Deterministic replay of a fully specified trace.
    deterministic_replay = 0,
    /// Correct identification of injected sequence gaps and duplicates.
    gap_and_duplicate_detection = 1,
    /// No silent loss under queue or book overflow: the loss is marked.
    explicit_loss_under_overflow = 2,
    /// Strategy-visible state reconstruction for an instrumented sample
    /// strategy.
    state_reconstruction = 3,
    /// Differential comparison of two independent C++ implementations.
    differential_implementations = 4,
    /// Detection of the curated set of causality and order-state violations.
    causality_violations = 5,
    /// Reproducible experiment manifest: the same lab run cites identically.
    experiment_manifest = 6,
    /// Documented capture overhead across at least two hardware configurations.
    documented_overhead = 7,
    /// Clear separation of observed, reconstructed and modelled outcomes.
    outcome_separation = 8,
    /// No Python dependency anywhere in the runtime or build path.
    no_python_dependency = 9,
};

/// Number of criteria in the v1 gate. Kept as a named constant so the report
/// loop, the manifest and the tests cannot disagree about it.
inline constexpr std::size_t kAcceptanceGateCount = 10;

/// Stable short code for a criterion: `G-01`..`G-10`.
[[nodiscard]] std::string_view to_string(GateId id) noexcept;

/// The criterion as the design document states it, in one line. This text is
/// what the CLI prints next to the verdict, so a reader never has to hold the
/// numbering in their head.
[[nodiscard]] std::string_view gate_requirement(GateId id) noexcept;

/// Verdict and evidence for one criterion.
struct GateResult {
    GateId id{GateId::deterministic_replay};

    /// Stable code, e.g. `G-05`. Duplicated out of `id` because reports are
    /// serialised and a reader should not have to map integers back to names.
    std::string code{};

    /// The requirement text, copied so a report is self-contained.
    std::string requirement{};

    /// True only when the check ran and the property held.
    bool met{false};

    /// What was actually observed. For a met criterion this names the measured
    /// quantity (a digest, a count, a contract code); for an unmet one it says
    /// what was missing. An evidence string that says "ok" without a number is
    /// a bug: this field exists so a reviewer can see the basis of the verdict.
    std::string evidence{};
};

/// Where the gate gets the non-library evidence.
struct GateConfig {
    /// Repository root for the two filesystem criteria. Defaults to the current
    /// directory, which is what the CLI passes by default.
    std::filesystem::path repository_root{"."};

    /// How many documented hardware configurations criterion G-08 requires.
    /// The design document says "at least two"; it is a parameter only so the
    /// tests can prove the counting rule with one and with two, never so a
    /// release can lower the bar.
    std::size_t required_benchmark_configurations{2};
};

/// The whole gate run.
struct GateReport {
    std::vector<GateResult> results{};
    std::size_t met_count{0};
    bool all_met{false};

    /// One-paragraph summary, stable for a given report. This is the line the
    /// CLI prints and the changelog quotes.
    std::string summary{};
};

/// Run every criterion.
///
/// Returns an error only for a failure of the *framework* (an interior
/// invariant of the synthetic generator). A criterion that does not hold is a
/// `met == false` result, not an error: "the build does not satisfy the
/// specification" is a verdict, and the CLI must be able to print the whole
/// table before exiting non-zero.
[[nodiscard]] Result<GateReport> run_acceptance_gate(const GateConfig& config);

/// Render the report as the multi-line text the CLI prints. Stable for a given
/// report: same verdicts, same text.
[[nodiscard]] std::string render_gate_report(const GateReport& report);

/// Provenance record for the run.
///
/// Keys, all under a stable prefix so `grep` and `diff` work:
///
///     gate.met_count, gate.total, gate.all_met
///     gate.<i>.id, .requirement, .met, .evidence     (i = 0 .. total-1)
///     chronos.version, ledger.format_version
///
/// The manifest has no `fingerprint` field set; `Manifest::fingerprint()`
/// computes it, keeping the digest out of its own preimage.
[[nodiscard]] Manifest gate_manifest(const GateReport& report);

}  // namespace chronos
