// profiling/histogram.cpp

#include "chronos/profiling/histogram.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>

namespace chronos {

Histogram::Histogram(std::uint32_t significant_bits) {
    // 5..12 bits is the practical range: below 5 the tail is useless, above 12
    // the memory cost explodes for no operational gain.
    significant_bits_ = std::clamp(significant_bits, 5u, 12u);
    sub_bucket_count_ = std::uint64_t{1} << significant_bits_;
    // 64 octaves (one per bit of a u64) times the sub-buckets per octave.
    counts_.assign(static_cast<std::size_t>(64u * sub_bucket_count_), 0);
}

std::size_t Histogram::index_of(std::uint64_t value) const noexcept {
    if (value == 0) return 0;
    const int bits = static_cast<int>(std::bit_width(value)) - 1;  // floor(log2)
    const int shift = bits - static_cast<int>(significant_bits_) + 1;
    const std::size_t bucket =
        shift <= 0 ? 0 : static_cast<std::size_t>(shift);  // == bits - sigbits + 1
    const std::uint64_t sub = shift <= 0 ? value : (value >> shift);
    return bucket * static_cast<std::size_t>(sub_bucket_count_) +
           static_cast<std::size_t>(sub);
}

std::uint64_t Histogram::lowest_of(std::size_t index) const noexcept {
    const std::size_t bucket = index / static_cast<std::size_t>(sub_bucket_count_);
    const std::uint64_t sub = index % sub_bucket_count_;
    if (bucket == 0) return sub;  // first octave is exact, one count per value
    // index_of() stored v >> bucket, so the bucket's lowest value is sub << bucket.
    return static_cast<std::uint64_t>(sub) << bucket;
}

std::uint64_t Histogram::width_of(std::size_t index) const noexcept {
    const std::size_t bucket = index / static_cast<std::size_t>(sub_bucket_count_);
    if (bucket == 0) return 1;
    return std::uint64_t{1} << bucket;
}

void Histogram::record(std::uint64_t value) noexcept {
    if (count_ == 0) {
        min_ = value;
        max_ = value;
    } else {
        min_ = std::min(min_, value);
        max_ = std::max(max_, value);
    }
    ++count_;
    sum_ += static_cast<long double>(value);
    ++counts_[index_of(value)];
}

std::uint64_t Histogram::percentile(double p) const noexcept {
    if (count_ == 0) return 0;
    const double clamped = std::clamp(p, 0.0, 100.0);
    // Nearest-rank: the smallest value whose cumulative count covers p%.
    auto target = static_cast<std::uint64_t>(
        std::ceil(clamped / 100.0 * static_cast<double>(count_)));
    if (target == 0) target = 1;

    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < counts_.size(); ++i) {
        if (counts_[i] == 0) continue;
        cumulative += counts_[i];
        if (cumulative >= target) {
            // Midpoint of the bucket, clamped to the observed range. Using the
            // midpoint rather than the lower bound halves the worst-case error
            // for a uniformly filled bucket, which is the documented contract.
            const std::uint64_t low = lowest_of(i);
            const std::uint64_t width = width_of(i);
            std::uint64_t estimate = low + width / 2;
            if (estimate < low) estimate = low;  // overflow guard (unreachable in practice)
            return std::min(estimate, max_);
        }
    }
    return max_;
}

double Histogram::percentile_rank(std::uint64_t value) const noexcept {
    if (count_ == 0) return 0.0;
    const std::size_t target = index_of(value);
    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < target && i < counts_.size(); ++i) {
        cumulative += counts_[i];
    }
    if (target < counts_.size()) cumulative += counts_[target];
    return 100.0 * static_cast<double>(cumulative) / static_cast<double>(count_);
}

void Histogram::merge(const Histogram& other) {
    if (other.significant_bits_ != significant_bits_) {
        // Merging different resolutions would silently change this histogram's
        // error bound, so it is refused rather than approximated.
        return;
    }
    if (other.count_ == 0) return;
    if (count_ == 0) {
        min_ = other.min_;
        max_ = other.max_;
    } else {
        min_ = std::min(min_, other.min_);
        max_ = std::max(max_, other.max_);
    }
    count_ += other.count_;
    sum_ += other.sum_;
    for (std::size_t i = 0; i < counts_.size(); ++i) counts_[i] += other.counts_[i];
}

void Histogram::reset() noexcept {
    std::fill(counts_.begin(), counts_.end(), 0);
    count_ = 0;
    min_ = 0;
    max_ = 0;
    sum_ = 0;
}

std::string Histogram::summary() const {
    std::string out;
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer),
                  "n=%llu min=%llu p50=%llu p99=%llu p99.9=%llu max=%llu",
                  static_cast<unsigned long long>(count_),
                  static_cast<unsigned long long>(min_),
                  static_cast<unsigned long long>(percentile(50.0)),
                  static_cast<unsigned long long>(percentile(99.0)),
                  static_cast<unsigned long long>(percentile(99.9)),
                  static_cast<unsigned long long>(max_));
    out.append(buffer);
    return out;
}

}  // namespace chronos
