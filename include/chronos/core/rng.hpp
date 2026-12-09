// core/rng.hpp
// ============
//
// A small, specified, reproducible random number generator.
//
// Every stochastic element in CHRONOS -- synthetic feeds, empirical latency
// sampling, scenario generation -- must be reproducible from a single integer,
// because a run that cannot be recreated is not evidence. PCG32 is used because
// it is tiny, fast, has a published reference implementation (O'Neill 2014), and
// passes the statistical batteries that matter here without a dependency.
//
// The stream is *fixed*: two processes seeded with the same value produce the
// same sequence, forever, on every platform. That is a stronger promise than
// `std::mt19937`'s output `distribution`s offer (their algorithms are
// implementation-defined and have differed between standard libraries).

#pragma once

#include <cmath>
#include <cstdint>

namespace chronos {

/// PCG-XSH-RR 64/32, the reference PCG32.
class Pcg32 {
public:
    /// `seed` alone is enough: `splitmix64` expands it into the 128-bit state.
    /// `stream` selects an independent sequence for the same seed.
    explicit Pcg32(std::uint64_t seed, std::uint64_t stream = 0xDA3E39CB94B95BDBull) noexcept {
        state_ = 0;
        inc_ = (stream << 1u) | 1u;
        next_u32();
        state_ += splitmix64(seed);
        next_u32();
    }

    /// Next 32 random bits.
    std::uint32_t next_u32() noexcept {
        const std::uint64_t old = state_;
        state_ = old * 6364136223846793005ull + inc_;
        const auto xorshifted =
            static_cast<std::uint32_t>(((old >> 18u) ^ old) >> 27u);
        const auto rot = static_cast<std::uint32_t>(old >> 59u);
        return (xorshifted >> rot) | (xorshifted << ((~rot + 1u) & 31u));
    }

    /// Uniform integer in [0, bound); `bound == 0` returns 0.
    ///
    /// Uses Lemire's multiply-shift rejection method: unbiased, and the loop
    /// runs at most twice except with negligible probability.
    std::uint32_t below(std::uint32_t bound) noexcept {
        if (bound == 0) return 0;
        std::uint64_t product = static_cast<std::uint64_t>(next_u32()) * bound;
        auto low = static_cast<std::uint32_t>(product);
        if (low < bound) {
            const std::uint32_t threshold = (0u - bound) % bound;
            while (low < threshold) {
                product = static_cast<std::uint64_t>(next_u32()) * bound;
                low = static_cast<std::uint32_t>(product);
            }
        }
        return static_cast<std::uint32_t>(product >> 32u);
    }

    /// Uniform integer in [low, high]; returns `low` when the range is empty.
    std::int64_t between(std::int64_t low, std::int64_t high) noexcept {
        if (high <= low) return low;
        const auto span = static_cast<std::uint64_t>(high - low) + 1ull;
        // For spans beyond 2^32, compose from two draws.
        if (span <= 0xFFFF'FFFFull) {
            return low + static_cast<std::int64_t>(below(static_cast<std::uint32_t>(span)));
        }
        const std::uint64_t draw = (static_cast<std::uint64_t>(next_u32()) << 32u) | next_u32();
        return low + static_cast<std::int64_t>(draw % span);
    }

    /// Uniform real in [0, 1) with 32 bits of resolution.
    double next_unit() noexcept {
        return static_cast<double>(next_u32()) * (1.0 / 4294967296.0);
    }

    /// Normal deviate via Box-Muller; `mean` and `stddev` in the caller's unit.
    double normal(double mean, double stddev) noexcept {
        const double u1 = next_unit() + 1e-12;  // avoid log(0)
        const double u2 = next_unit();
        const double z = std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
        return mean + stddev * z;
    }

    [[nodiscard]] std::uint64_t state() const noexcept { return state_; }

private:
    static std::uint64_t splitmix64(std::uint64_t value) noexcept {
        value += 0x9E3779B97F4A7C15ull;
        value = (value ^ (value >> 30u)) * 0xBF58476D1CE4E5B9ull;
        value = (value ^ (value >> 27u)) * 0x94D049BB133111EBull;
        return value ^ (value >> 31u);
    }

    std::uint64_t state_{0};
    std::uint64_t inc_{1};
};

}  // namespace chronos
