// adapters/synthetic_feed.hpp
// ===========================
//
// A deterministic trace generator, including a deliberately planted lookahead.
//
// Two jobs
// --------
// 1. It is the tutorial's data. A new user needs a trace with realistic
//    properties -- two clocks with different resolutions, sequence numbers,
//    order lifecycle events, a capture gap -- without needing venue access.
// 2. It is a *regression fixture* for the verifier. The `plant_lookahead` option
//    emits a decision stamped before the book update that informed it, in
//    capture order. That is the exact failure CHRONOS is built to catch, and it
//    must be caught every run, on every platform, forever. A test asserts it.
//
// Determinism: everything derives from `seed` through `Pcg32`; the same config
// produces byte-identical events, so the golden-file test is meaningful.
//
// This is not a market simulator and does not claim to be one. It produces
// structurally valid evidence, not plausible prices.

#pragma once

#include <filesystem>
#include <vector>

#include "chronos/core/manifest.hpp"
#include "chronos/core/result.hpp"
#include "chronos/event/event.hpp"
#include "chronos/time/clock.hpp"

namespace chronos {

/// Logical streams the generator writes to.
///
/// Exported because a fault schedule, a gate fixture or a tutorial has to name
/// the stream it damages, and hard-coding `1` at every call site is how one of
/// them silently stops matching the generator.
inline constexpr StreamId kSyntheticVenueStream = 1;
inline constexpr StreamId kSyntheticStrategyStream = 2;
inline constexpr StreamId kSyntheticPrivateStream = 3;

/// Generation parameters. All inert fields are deliberately boring defaults;
/// the interesting ones are opts-in, so a trace is never surprising.
struct SyntheticConfig {
    std::uint64_t seed{42};
    std::uint32_t events{1200};
    InstrumentId instrument{1001};

    /// Reference time of the first event. Fixed rather than "now" so that
    /// generated traces are reproducible across days.
    Nanoseconds start_ns{1'700'000'000'000'000'000};

    /// Plant one missing sequence number every N venue events (0 disables).
    /// The trace then contains a genuine hole for the gap contract to find.
    std::uint32_t gap_every{0};

    /// Plant the lookahead described above. Exactly one decision is affected.
    bool plant_lookahead{false};

    /// Clock properties. The venue clock is coarse (10 ns) and less certain; the
    /// strategy's TSC is finer. This asymmetry is what makes interval ordering
    /// interesting, and is typical of real captures.
    Nanoseconds venue_resolution_ns{10};
    Nanoseconds venue_uncertainty_ns{400};
    Nanoseconds strategy_resolution_ns{1};
    Nanoseconds strategy_uncertainty_ns{150};

    /// How often the strategy acts, in venue events.
    std::uint32_t decision_every{40};
};

/// A generated trace: the events and the clock table they reference.
struct SyntheticTrace {
    ClockDomainRegistry clocks;
    std::vector<EventRecord> events;
};

/// Generate the trace in memory. Deterministic for a given config.
[[nodiscard]] Result<SyntheticTrace> generate_synthetic_trace(const SyntheticConfig& config);

/// Generate and write a segment file. When `provenance` is non-null it is filled
/// with the manifest fields describing the generator (seed, counts, version).
[[nodiscard]] Status write_synthetic_segment(const SyntheticConfig& config,
                                             const std::filesystem::path& path,
                                             Manifest* provenance = nullptr);

}  // namespace chronos
