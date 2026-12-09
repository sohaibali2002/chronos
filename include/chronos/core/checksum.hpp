// core/checksum.hpp
// =================
//
// Integrity primitives used by the ledger and by content addressing.
//
// Two very different jobs:
//
//   * CRC-32 (IEEE 802.3 polynomial 0xEDB88320, reflected) detects accidental
//     corruption -- a torn write, a bad disk sector, a truncated file. It is
//     what the ledger's block and footer checks use. It is *not* an
//     authenticator and must not be presented as tamper evidence.
//
//   * FNV-1a 64 is a fast, well-specified 64-bit hash used for payload identity
//     and manifest fingerprints. It is deliberately simple so that independent
//     implementations agree bit for bit. Like CRC it is not cryptographic: a
//     trace whose integrity must resist a motivated adversary needs an HMAC or
//     a signature layered on top, which the manifest supports by hashing the
//     final artifact (see doc/explanation/limits.md).
//
// Both are `constexpr` and `noexcept`: they run inside the capture path, and
// tests can evaluate them at compile time to pin their exact values.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace chronos {

namespace detail {

/// Builds the reflected CRC-32 lookup table at compile time.
constexpr std::array<std::uint32_t, 256> make_crc32_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            // 0xEDB88320 is 0x04C11DB7 reflected, so the loop shifts right.
            crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
        }
        table[i] = crc;
    }
    return table;
}

inline constexpr std::array<std::uint32_t, 256> kCrc32Table = make_crc32_table();

/// FNV-1a 64-bit basis and prime, as published by Landon Curt Noll.
inline constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
inline constexpr std::uint64_t kFnvPrime = 1099511628211ull;

}  // namespace detail

/// Incremental CRC-32 (IEEE). The state carries the standard pre/post inversion,
/// so `Crc32{}.update(a).update(b).value()` equals a single pass over `a || b`.
class Crc32 {
public:
    Crc32() noexcept = default;

    Crc32& update(std::span<const std::byte> bytes) noexcept {
        std::uint32_t crc = state_ ^ 0xFFFFFFFFu;
        for (const std::byte b : bytes) {
            const auto index = static_cast<std::uint8_t>(
                (crc ^ static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(b))) & 0xFFu);
            crc = detail::kCrc32Table[index] ^ (crc >> 8);
        }
        state_ = crc ^ 0xFFFFFFFFu;
        return *this;
    }

    /// Raw 32-bit value. The standard check value: crc32("123456789") == 0xCBF43926.
    [[nodiscard]] std::uint32_t value() const noexcept { return state_; }

    void reset() noexcept { state_ = 0; }

private:
    std::uint32_t state_{0};
};

/// One-shot CRC-32 over a contiguous buffer.
[[nodiscard]] inline std::uint32_t crc32(std::span<const std::byte> bytes) noexcept {
    return Crc32{}.update(bytes).value();
}

/// One-shot FNV-1a 64. `constexpr` so constants can be pinned in tests.
[[nodiscard]] constexpr std::uint64_t fnv1a64(std::span<const std::byte> bytes) noexcept {
    std::uint64_t hash = detail::kFnvOffsetBasis;
    for (const std::byte b : bytes) {
        hash ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(b));
        hash *= detail::kFnvPrime;
    }
    return hash;
}

/// Incremental FNV-1a 64, for hashing a record assembled in pieces.
///
/// The seed is the *running* hash value, i.e. `offset_basis` at the start.
/// This matters for the ledger: the reader must be able to hash
/// header-then-payload identically to how the writer did it.
class Fnv1a64 {
public:
    explicit Fnv1a64(std::uint64_t seed = detail::kFnvOffsetBasis) noexcept : hash_(seed) {}

    Fnv1a64& update(std::span<const std::byte> bytes) noexcept {
        std::uint64_t hash = hash_;
        for (const std::byte b : bytes) {
            hash ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(b));
            hash *= detail::kFnvPrime;
        }
        hash_ = hash;
        return *this;
    }

    [[nodiscard]] std::uint64_t value() const noexcept { return hash_; }

private:
    std::uint64_t hash_;
};

}  // namespace chronos
