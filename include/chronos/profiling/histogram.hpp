// profiling/histogram.hpp
// ========================
//
// A log-linear latency histogram with bounded relative error.
//
// The question a trading team actually asks is "what did the tail do?", and a
// mean answers the wrong question: at 10 million events a mean latency of 12 us
// with a 3 ms p99.9 is a system in trouble, and both numbers are true. So the
// framework records a full distribution, not a summary.
//
// Design: HdrHistogram-style, because the requirement is unusual -- record 10^8
// samples without unbounded memory, and report percentiles whose *relative*
// error is bounded (1/128 here) rather than absolute error. Exactness in the
// tail matters far more than exactness near zero, so the buckets widen
// geometrically: 7 significant bits, giving at most 1% relative error on any
// reported percentile, with a fixed 64 KiB footprint.
//
// What is exact: count, min, max, and mean (accumulated in long double).
// What is approximate: percentiles, within half a bucket width, which for any
// value v is at most v/128.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace chronos {

/// Log-linear histogram over 64-bit unsigned samples.
class Histogram {
public:
    /// `significant_bits` trades memory for resolution: 7 bits = 128 sub-buckets
    /// per octave, 8192 counters, ~1/128 relative error.
    explicit Histogram(std::uint32_t significant_bits = 7);

    /// Record one sample. Idempotent w.r.t. ordering; O(1).
    void record(std::uint64_t value) noexcept;

    [[nodiscard]] std::uint64_t count() const noexcept { return count_; }
    [[nodiscard]] std::uint64_t min() const noexcept { return min_; }
    [[nodiscard]] std::uint64_t max() const noexcept { return max_; }
    [[nodiscard]] double mean() const noexcept {
        return count_ == 0 ? 0.0 : static_cast<double>(sum_ / static_cast<long double>(count_));
    }

    /// Value at percentile `p` in [0, 100], nearest-rank definition.
    ///
    /// Returns 0 when empty. This is the standard "p99 <= x" reading: the
    /// smallest recorded value v such that at least p% of samples are <= v.
    [[nodiscard]] std::uint64_t percentile(double p) const noexcept;

    /// Fraction of samples <= `value`, in [0, 100].
    [[nodiscard]] double percentile_rank(std::uint64_t value) const noexcept;

    /// Merge another histogram (same resolution) into this one.
    void merge(const Histogram& other);

    void reset() noexcept;

    /// Human-readable one-line summary: "n=... min=... p50=... p99=... max=...".
    [[nodiscard]] std::string summary() const;

    /// Number of counters; exposed for tests that assert the memory bound.
    [[nodiscard]] std::size_t bucket_count() const noexcept { return counts_.size(); }

    [[nodiscard]] std::uint32_t significant_bits() const noexcept { return significant_bits_; }

private:
    [[nodiscard]] std::size_t index_of(std::uint64_t value) const noexcept;
    [[nodiscard]] std::uint64_t lowest_of(std::size_t index) const noexcept;
    [[nodiscard]] std::uint64_t width_of(std::size_t index) const noexcept;

    std::uint32_t significant_bits_{7};
    std::uint64_t sub_bucket_count_{128};
    std::vector<std::uint64_t> counts_{};
    std::uint64_t count_{0};
    std::uint64_t min_{0};
    std::uint64_t max_{0};
    long double sum_{0};
};

}  // namespace chronos
