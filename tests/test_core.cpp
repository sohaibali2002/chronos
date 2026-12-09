// tests/test_core.cpp -- Result, checksums, codec primitives.

#include "harness.hpp"

#include <span>
#include <string>
#include <vector>

#include "chronos/core/checksum.hpp"
#include "chronos/core/codec.hpp"
#include "chronos/core/result.hpp"

using namespace chronos;

TEST(result_holds_value_or_error) {
    Result<int> good = 7;
    REQUIRE_TRUE(good);
    CHECK_EQ(good.value(), 7);
    CHECK(good.status() == Status::ok);

    Result<int> bad = Error{Status::io_error, "disk"};
    CHECK(!bad.has_value());
    CHECK_EQ(std::string(to_string(bad.error().code)), std::string("io_error"));
    CHECK_EQ(bad.value_or(3), 3);
}

TEST(result_propagates_with_try_macro) {
    const auto parse = [](bool ok) -> Result<int> {
        auto helper = [](bool succeed) -> Result<int> {
            if (!succeed) return Error{Status::corrupt_data, "bad"};
            return 11;
        };
        CHRONOS_TRY(auto first, helper(ok));
        CHRONOS_TRY(auto second, helper(true));
        return first + second;
    };
    REQUIRE_TRUE(parse(true));
    CHECK_EQ(parse(true).value(), 22);
    CHECK_EQ(parse(false).status(), Status::corrupt_data);
}

TEST(crc32_matches_the_standard_check_value) {
    const std::string text = "123456789";
    const auto bytes = std::as_bytes(std::span<const char>(text));
    CHECK_EQ(crc32(bytes), 0xCBF43926u);
}

TEST(crc32_is_incremental) {
    const std::string a = "1234";
    const std::string b = "56789";
    const std::string whole = a + b;
    Crc32 incremental;
    incremental.update(std::as_bytes(std::span<const char>(a)));
    incremental.update(std::as_bytes(std::span<const char>(b)));
    CHECK_EQ(incremental.value(), crc32(std::as_bytes(std::span<const char>(whole))));
}

TEST(fnv1a64_empty_is_the_offset_basis) {
    CHECK_EQ(fnv1a64(std::span<const std::byte>()), detail::kFnvOffsetBasis);
}

TEST(fnv1a64_incremental_matches_one_shot) {
    const std::string text = "chronos-evidence";
    const auto whole = std::as_bytes(std::span<const char>(text));
    Fnv1a64 hash;
    hash.update(whole.subspan(0, 3));
    hash.update(whole.subspan(3));
    CHECK_EQ(hash.value(), fnv1a64(whole));
}

TEST(codec_roundtrips_every_width) {
    ByteWriter writer;
    writer.u8(0xA5);
    writer.u16(0xBEEF);
    writer.u32(0xDEADBEEF);
    writer.u64(0x0123456789ABCDEFull);
    writer.i64(-42);
    writer.bytes(std::as_bytes(std::span<const char>(std::string_view("tail"))));

    ByteReader reader(writer.data());
    CHECK_EQ(reader.u8().value(), 0xA5u);
    CHECK_EQ(reader.u16().value(), 0xBEEFu);
    CHECK_EQ(reader.u32().value(), 0xDEADBEEFu);
    const auto wide = reader.u64();
    REQUIRE_TRUE(wide);
    CHECK_EQ(wide.value(), 0x0123456789ABCDEFull);
    CHECK_EQ(reader.i64().value(), -42);
    const auto tail = reader.bytes(4);
    REQUIRE_TRUE(tail);
    CHECK_EQ(std::string(reinterpret_cast<const char*>(tail.value().data()), 4),
             std::string("tail"));
    CHECK(reader.empty());
}

TEST(codec_rejects_overrun) {
    ByteWriter writer;
    writer.u32(1);
    ByteReader reader(writer.data());
    CHECK_EQ(reader.u32().status(), Status::ok);
    CHECK_EQ(reader.u32().status(), Status::corrupt_data);
    CHECK_EQ(reader.bytes(1).status(), Status::corrupt_data);
}

TEST(codec_patch_writes_in_place) {
    ByteWriter writer;
    writer.u32(0);
    writer.u32(0);
    CHECK(writer.patch_u32(4, 0x11223344u));
    CHECK(!writer.patch_u32(6, 0));
    ByteReader reader(writer.data());
    CHECK_EQ(reader.u32().value(), 0u);
    CHECK_EQ(reader.u32().value(), 0x11223344u);
}
