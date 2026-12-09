// tests/test_invariance.cpp -- does every admissible order produce the same decisions?
//
// The module's value is in the negative case as much as the positive one: a
// trace whose decisions do not depend on the ordering it was replayed under is
// a fact you can cite, and a trace whose decisions *do* depend on it is a fact
// you must cite. These tests pin both, and pin the honest labelling of a sample
// as a sample.
//
// The traces are built by hand rather than generated, because the property
// under test is the *shape* of the partial order: one decision strictly after
// its inputs (invariant), versus a decision concurrent with its inputs (varies
// with the order).

#include "harness.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "chronos/causal/dependencies.hpp"
#include "chronos/event/event.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/invariance/invariance.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/time/clock.hpp"
#include "chronos/time/interval.hpp"

using namespace chronos;

namespace {

EventRecord record(EventId id, StreamId stream, std::uint64_t sequence, SchemaId schema,
                   std::vector<std::byte> payload, Nanoseconds at) {
    EventHeader header{};
    header.id = id;
    header.stream = stream;
    header.source_sequence = sequence;
    header.schema = schema;
    header.payload_size = static_cast<std::uint32_t>(payload.size());
    return EventRecord{header, TimeInterval::point(at), std::move(payload)};
}

EventRecord decision(EventId id, StreamId stream, std::uint64_t sequence, OrderId order,
                     Nanoseconds at) {
    return record(id, stream, sequence, SchemaId::decision,
                  encode(Decision{1, Action::submit, order, 100, 10, 0xABCDEF}), at);
}
EventRecord trade(EventId id, StreamId stream, std::uint64_t sequence, Nanoseconds at) {
    // A trade with no book is still a state event; MarketState ignores the
    // missing level and the digest still reflects "nothing changed".
    return record(id, stream, sequence, SchemaId::trade, encode(Trade{1001, 100, 5, Side::bid}), at);
}

}  // namespace

// A chain whose only decision strictly follows two events. There is exactly one
// admissible order, so the sampler runs the baseline once and says so.
TEST(chain_with_one_decision_is_invariant_and_exhaustive) {
    std::vector<EventRecord> trace;
    trace.push_back(trade(10, 1, 1, 10));
    trace.push_back(trade(11, 1, 2, 20));
    trace.push_back(decision(12, 1, 3, 7, 30));
    ClockDomainRegistry clocks;

    ReplaySession session(trace, clocks);
    InvarianceOptions options;
    options.variants = 4;

    const auto report = check_invariance(session, options);
    REQUIRE_TRUE(report);

    const InvarianceReport& result = report.value();
    CHECK(result.verdict == InvarianceVerdict::invariant);
    CHECK(result.exhaustive);
    CHECK_EQ(result.variants_run, std::uint32_t{1});
    CHECK_EQ(result.baseline_decisions, std::uint64_t{1});
    CHECK(result.divergences.empty());
}

// The decision is on its own stream and the market data on another, so nothing
// orders them against each other. One variant delivers the two events first,
// another delivers the decision first: the same decision payload is reached with
// a different visible event count, which is exactly the divergence the report
// exists to surface.
TEST(decision_concurrent_with_its_inputs_varies) {
    std::vector<EventRecord> trace;
    trace.push_back(trade(10, 1, 1, 10));
    trace.push_back(trade(11, 1, 2, 20));
    trace.push_back(decision(12, 2, 1, 7, 15));
    ClockDomainRegistry clocks;

    ReplaySession session(trace, clocks);
    InvarianceOptions options;
    options.variants = 4;

    const auto report = check_invariance(session, options);
    REQUIRE_TRUE(report);

    const InvarianceReport& result = report.value();
    CHECK(result.verdict == InvarianceVerdict::varies);
    CHECK(!result.exhaustive);
    CHECK(result.variants_run >= 2);
    CHECK(!result.divergences.empty());
    // The first decision is the one that differs, and the reason is what it saw.
    CHECK_EQ(result.divergences.front().ordinal, std::uint64_t{0});
    CHECK(result.divergences.front().detail.find("inputs_count") != std::string::npos);
}

// With one variant there is nothing to compare, so the verdict is invariant and
// the report must not pretend that means "all orders agree". exhaustive is the
// field that distinguishes the two, and it must be false here.
TEST(a_single_variant_claims_only_what_it_ran) {
    std::vector<EventRecord> trace;
    trace.push_back(trade(10, 1, 1, 10));
    trace.push_back(trade(11, 1, 2, 20));
    trace.push_back(decision(12, 2, 1, 7, 15));
    ClockDomainRegistry clocks;

    ReplaySession session(trace, clocks);
    InvarianceOptions options;
    options.variants = 1;

    const auto report = check_invariance(session, options);
    REQUIRE_TRUE(report);
    CHECK(report.value().verdict == InvarianceVerdict::invariant);
    CHECK(!report.value().exhaustive);
    CHECK_EQ(report.value().variants_run, std::uint32_t{1});
}

// The same replay sampled twice must give the same variants and the same
// verdict: the sampler rotates by (variant + delivered) % width, which is a
// function of the trace and the variant index only.
TEST(variant_generation_is_deterministic) {
    std::vector<EventRecord> trace;
    trace.push_back(trade(10, 1, 1, 10));
    trace.push_back(trade(11, 1, 2, 20));
    trace.push_back(decision(12, 2, 1, 7, 15));
    ClockDomainRegistry clocks;

    ReplaySession session(trace, clocks);
    InvarianceOptions options;
    options.variants = 3;

    const auto first = check_invariance(session, options);
    const auto second = check_invariance(session, options);
    REQUIRE_TRUE(first);
    REQUIRE_TRUE(second);

    CHECK(first.value().verdict == second.value().verdict);
    CHECK_EQ(first.value().variants_run, second.value().variants_run);
    CHECK_EQ(first.value().divergences.size(), second.value().divergences.size());
    CHECK_EQ(first.value().divergences.front().detail, second.value().divergences.front().detail);
}
