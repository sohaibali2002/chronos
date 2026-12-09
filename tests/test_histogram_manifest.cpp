// tests/test_histogram_manifest.cpp -- profiling and provenance primitives.

#include "harness.hpp"
#include "temp_path.hpp"

#include "chronos/core/manifest.hpp"
#include "chronos/core/rng.hpp"
#include "chronos/profiling/histogram.hpp"

using namespace chronos;

TEST(histogram_reports_percentiles_within_one_percent) {
    Histogram histogram;
    for (std::uint64_t value = 1; value <= 1000; ++value) histogram.record(value);

    CHECK_EQ(histogram.count(), 1000u);
    CHECK_EQ(histogram.min(), 1u);
    CHECK_EQ(histogram.max(), 1000u);
    CHECK_NEAR(histogram.mean(), 500.5, 0.5);

    // Relative error bound is 1/128 ≈ 0.8 %; 1.5 % tolerance is safe.
    CHECK_NEAR(static_cast<double>(histogram.percentile(50.0)), 500.0, 500.0 * 0.015);
    CHECK_NEAR(static_cast<double>(histogram.percentile(99.0)), 990.0, 990.0 * 0.015);
    CHECK_NEAR(static_cast<double>(histogram.percentile(0.0)), 1.0, 20.0);
    CHECK_EQ(histogram.percentile(100.0), 1000u);
}

TEST(histogram_is_bounded_in_memory) {
    Histogram histogram;
    CHECK_EQ(histogram.bucket_count(), 64u * 128u);
    for (std::uint64_t i = 0; i < 100'000; ++i) histogram.record(i * 37);
    CHECK_EQ(histogram.bucket_count(), 64u * 128u);
    CHECK_EQ(histogram.count(), 100'000u);
}

TEST(histogram_handles_zero_and_empty) {
    Histogram empty;
    CHECK_EQ(empty.percentile(99.0), 0u);
    CHECK_EQ(empty.count(), 0u);
    CHECK_NEAR(empty.mean(), 0.0, 1e-9);

    empty.record(0);
    CHECK_EQ(empty.min(), 0u);
    CHECK_EQ(empty.max(), 0u);
    CHECK_EQ(empty.percentile(50.0), 0u);
    CHECK_NEAR(empty.mean(), 0.0, 1e-9);
}

TEST(histogram_merge_combines_counts) {
    Histogram a;
    Histogram b;
    for (std::uint64_t i = 0; i < 500; ++i) a.record(i);
    for (std::uint64_t i = 500; i < 1000; ++i) b.record(i);
    a.merge(b);
    CHECK_EQ(a.count(), 1000u);
    CHECK_EQ(a.min(), 0u);
    CHECK_EQ(a.max(), 999u);
    CHECK_NEAR(static_cast<double>(a.percentile(50.0)), 500.0, 500.0 * 0.02);
}

TEST(manifest_round_trips_and_escapes) {
    Manifest manifest;
    manifest.set("trace.events", "1200");
    manifest.set("note", "key=value with \\ backslash and\nnewline");
    manifest.set("bad key!", "ignored");
    CHECK_EQ(manifest.size(), 2u);

    const auto parsed = Manifest::parse(manifest.serialize());
    REQUIRE_TRUE(parsed);
    CHECK_EQ(parsed.value().get("note").value(),
             std::string("key=value with \\ backslash and\nnewline"));
    CHECK_EQ(parsed.value().get("trace.events").value(), std::string("1200"));
    CHECK(!parsed.value().get("missing").has_value());
}

TEST(manifest_rejects_foreign_or_malformed_text) {
    CHECK_EQ(Manifest::parse("not-a-manifest\n").status(), Status::corrupt_data);
    CHECK_EQ(Manifest::parse("chronos-manifest 1\nbroken line\n").status(), Status::corrupt_data);
    CHECK_EQ(Manifest::parse("").status(), Status::corrupt_data);
}

TEST(manifest_fingerprint_ignores_its_own_field) {
    Manifest manifest;
    manifest.set("a", "1");
    manifest.set("b", "2");
    const std::string first = manifest.fingerprint();
    manifest.set("fingerprint", first);
    CHECK_EQ(manifest.fingerprint(), first);

    manifest.set("b", "3");
    CHECK(manifest.fingerprint() != first);
}

TEST(manifest_writes_and_reads) {
    chronos_test::TempDir dir;
    const auto path = dir / "run.manifest";
    Manifest manifest;
    manifest.set("chronos.version", "0.1.0");
    manifest.set("trace.events", "10");
    REQUIRE(manifest.write(path) == Status::ok);

    const auto loaded = Manifest::read(path);
    REQUIRE_TRUE(loaded);
    CHECK_EQ(loaded.value().get_or("trace.events", "x"), std::string("10"));
    CHECK_EQ(loaded.value().serialize(), manifest.serialize());
}

TEST(rng_is_reproducible_and_bounded) {
    Pcg32 a(1234);
    Pcg32 b(1234);
    for (int i = 0; i < 100; ++i) CHECK_EQ(a.next_u32(), b.next_u32());

    Pcg32 c(1234, 99);
    CHECK_NE(c.next_u32(), Pcg32(1234).next_u32());

    Pcg32 d(7);
    for (int i = 0; i < 1000; ++i) {
        const auto value = d.below(10);
        CHECK(value < 10u);
    }
    for (int i = 0; i < 1000; ++i) {
        const auto value = d.between(-5, 5);
        CHECK(value >= -5 && value <= 5);
    }
    for (int i = 0; i < 100; ++i) {
        const double unit = d.next_unit();
        CHECK(unit >= 0.0 && unit < 1.0);
    }
}
