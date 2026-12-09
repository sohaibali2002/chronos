// core/codec.hpp
// ===============
//
// Bounds-checked little-endian binary encoding.
//
// The ledger format is little-endian explicitly, not "whatever the host does".
// That single decision is what lets a trace captured on an x86 capture box be
// read on an aarch64 analysis machine, or in a browser, byte for byte. All the
// arithmetic lives here so no other file has to remember the rule.
//
// `ByteReader` never throws and never reads out of bounds: every accessor
// returns a `Result` and a truncated buffer yields `Status::corrupt_data`. That
// property is exercised by a whole-file fuzz-style test in
// tests/test_codec.cpp, which truncates a valid record at every offset.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "chronos/core/result.hpp"
#include "chronos/core/types.hpp"

namespace chronos {

/// Growable little-endian output buffer.
///
/// Used by the ledger writer (assembling one block) and by the payload encoders.
/// `reserve` exists because the writer knows its block size up front and the
/// capture path may not allocate at all.
class ByteWriter {
public:
    explicit ByteWriter(std::size_t reserve_bytes = 0) {
        if (reserve_bytes != 0) buffer_.reserve(reserve_bytes);
    }

    void u8(std::uint8_t value) { buffer_.push_back(static_cast<std::byte>(value)); }

    void u16(std::uint16_t value) {
        buffer_.push_back(static_cast<std::byte>(value & 0xFFu));
        buffer_.push_back(static_cast<std::byte>((value >> 8) & 0xFFu));
    }

    void u32(std::uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) {
            buffer_.push_back(static_cast<std::byte>((value >> shift) & 0xFFu));
        }
    }

    void u64(std::uint64_t value) {
        for (int shift = 0; shift < 64; shift += 8) {
            buffer_.push_back(static_cast<std::byte>((value >> shift) & 0xFFu));
        }
    }

    void i64(std::int64_t value) { u64(static_cast<std::uint64_t>(value)); }

    void bytes(std::span<const std::byte> data) {
        buffer_.insert(buffer_.end(), data.begin(), data.end());
    }

    void zeros(std::size_t count) { buffer_.resize(buffer_.size() + count, std::byte{0}); }

    /// Overwrite four bytes already written, at `offset`.
    ///
    /// The ledger writer emits its header before it knows the block's checksum,
    /// so it patches fields afterwards. Returns false if the offset would run
    /// past the end (a bug in the caller, never in the input).
    bool patch_u32(std::size_t offset, std::uint32_t value) {
        if (offset + 4 > buffer_.size()) return false;
        for (int i = 0; i < 4; ++i) {
            buffer_[offset + static_cast<std::size_t>(i)] =
                static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
        }
        return true;
    }

    [[nodiscard]] std::size_t size() const noexcept { return buffer_.size(); }
    [[nodiscard]] std::span<const std::byte> data() const noexcept { return buffer_; }
    void clear() noexcept { buffer_.clear(); }

    [[nodiscard]] std::vector<std::byte> take() { return std::move(buffer_); }

private:
    std::vector<std::byte> buffer_;
};

/// Bounds-checked little-endian reader over a borrowed buffer.
///
/// Copyable and trivially cheap: it holds a span and an offset.
class ByteReader {
public:
    explicit ByteReader(std::span<const std::byte> data) noexcept : data_(data) {}

    [[nodiscard]] std::size_t remaining() const noexcept {
        return data_.size() - std::min(position_, data_.size());
    }
    [[nodiscard]] std::size_t position() const noexcept { return position_; }
    [[nodiscard]] bool empty() const noexcept { return remaining() == 0; }

    Result<std::uint8_t> u8() {
        auto raw = bytes(1);
        if (!raw.has_value()) return raw.error();
        return std::to_integer<std::uint8_t>(raw.value()[0]);
    }

    Result<std::uint16_t> u16() {
        auto raw = bytes(2);
        if (!raw.has_value()) return raw.error();
        return static_cast<std::uint16_t>(
            std::to_integer<std::uint8_t>(raw.value()[0]) |
            (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(raw.value()[1])) << 8));
    }

    Result<std::uint32_t> u32() {
        auto raw = bytes(4);
        if (!raw.has_value()) return raw.error();
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(raw.value()[static_cast<std::size_t>(i)]))
                     << (8 * i);
        }
        return value;
    }

    Result<std::uint64_t> u64() {
        auto raw = bytes(8);
        if (!raw.has_value()) return raw.error();
        std::uint64_t value = 0;
        for (int i = 0; i < 8; ++i) {
            value |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(raw.value()[static_cast<std::size_t>(i)]))
                     << (8 * i);
        }
        return value;
    }

    Result<std::int64_t> i64() {
        auto raw = u64();
        if (!raw.has_value()) return raw.error();
        return static_cast<std::int64_t>(raw.value());
    }

    /// Borrow `count` bytes and advance. The returned span aliases the input.
    Result<std::span<const std::byte>> bytes(std::size_t count) {
        if (count > remaining()) {
            return Error{Status::corrupt_data, "truncated record"};
        }
        auto slice = data_.subspan(position_, count);
        position_ += count;
        return slice;
    }

    /// Skip forward without inspecting (used for reserved fields).
    Status skip(std::size_t count) {
        if (count > remaining()) return Status::corrupt_data;
        position_ += count;
        return Status::ok;
    }

private:
    std::span<const std::byte> data_{};
    std::size_t position_{0};
};

}  // namespace chronos
