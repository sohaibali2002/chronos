// tests/test_state.cpp -- order lifecycle and reducer behaviour.

#include "harness.hpp"

#include <vector>

#include "chronos/event/payload.hpp"
#include "chronos/state/market.hpp"
#include "chronos/state/order.hpp"

using namespace chronos;

TEST(order_lifecycle_accepts_the_documented_path) {
    OrderRegistry registry;
    REQUIRE(registry.create(OrderNew{1, 10, Side::bid, 500, 100}, 0) == Status::ok);
    CHECK_EQ(registry.find(1)->state, OrderState::pending_new);
    REQUIRE(registry.apply(1, OrderTransition::ack, 1) == Status::ok);
    CHECK_EQ(registry.find(1)->state, OrderState::working);
    REQUIRE(registry.apply(1, OrderTransition::fill, 2, 40) == Status::ok);
    CHECK_EQ(registry.find(1)->state, OrderState::partially_filled);
    CHECK_EQ(registry.find(1)->remaining(), 60u);
    REQUIRE(registry.apply(1, OrderTransition::fill, 3, 60) == Status::ok);
    CHECK_EQ(registry.find(1)->state, OrderState::filled);
    CHECK_EQ(registry.find(1)->remaining(), 0u);
    CHECK_EQ(registry.live_count(), 0u);
    CHECK_EQ(registry.filled_volume(), 100u);
}

TEST(order_lifecycle_rejects_overfill_without_clamping) {
    OrderRegistry registry;
    REQUIRE(registry.create(OrderNew{1, 10, Side::bid, 500, 100}, 0) == Status::ok);
    REQUIRE(registry.apply(1, OrderTransition::ack, 1) == Status::ok);
    REQUIRE(registry.apply(1, OrderTransition::fill, 2, 60) == Status::ok);
    CHECK_EQ(registry.apply(1, OrderTransition::fill, 3, 60), Status::conflict);
    // State untouched by the rejected transition.
    CHECK_EQ(registry.find(1)->filled, 60u);
    CHECK_EQ(registry.find(1)->state, OrderState::partially_filled);
}

TEST(order_lifecycle_rejects_ack_after_terminal_state) {
    OrderRegistry registry;
    REQUIRE(registry.create(OrderNew{1, 10, Side::bid, 500, 10}, 0) == Status::ok);
    REQUIRE(registry.apply(1, OrderTransition::reject, 1) == Status::ok);
    CHECK_EQ(registry.find(1)->state, OrderState::rejected);
    CHECK_EQ(registry.apply(1, OrderTransition::ack, 2), Status::conflict);
}

TEST(order_lifecycle_allows_a_fill_racing_a_cancel) {
    OrderRegistry registry;
    REQUIRE(registry.create(OrderNew{1, 10, Side::bid, 500, 10}, 0) == Status::ok);
    REQUIRE(registry.apply(1, OrderTransition::ack, 1) == Status::ok);
    REQUIRE(registry.apply(1, OrderTransition::cancel_request, 2) == Status::ok);
    CHECK_EQ(registry.find(1)->state, OrderState::pending_cancel);
    // The venue may report a fill before it confirms the cancel.
    REQUIRE(registry.apply(1, OrderTransition::fill, 3, 4) == Status::ok);
    CHECK_EQ(registry.find(1)->state, OrderState::pending_cancel);
    CHECK_EQ(registry.find(1)->filled, 4u);
    REQUIRE(registry.apply(1, OrderTransition::cancel_ack, 4) == Status::ok);
    CHECK_EQ(registry.find(1)->state, OrderState::canceled);
}

TEST(order_registry_rejects_duplicate_ids_and_unknown_orders) {
    OrderRegistry registry;
    REQUIRE(registry.create(OrderNew{1, 10, Side::bid, 500, 10}, 0) == Status::ok);
    CHECK_EQ(registry.create(OrderNew{1, 10, Side::bid, 500, 10}, 1), Status::conflict);
    CHECK_EQ(registry.apply(999, OrderTransition::ack, 2), Status::not_found);
}

TEST(order_registry_digest_is_order_independent) {
    OrderRegistry a;
    OrderRegistry b;
    REQUIRE(a.create(OrderNew{1, 10, Side::bid, 500, 10}, 0) == Status::ok);
    REQUIRE(a.create(OrderNew{2, 10, Side::ask, 501, 20}, 0) == Status::ok);
    REQUIRE(b.create(OrderNew{2, 10, Side::ask, 501, 20}, 0) == Status::ok);
    REQUIRE(b.create(OrderNew{1, 10, Side::bid, 500, 10}, 0) == Status::ok);
    CHECK_EQ(a.digest(), b.digest());
}

namespace {

EventHeader header_for(std::uint64_t id, StreamId stream, std::uint64_t sequence, SchemaId schema) {
    EventHeader header;
    header.id = id;
    header.stream = stream;
    header.source = 1;
    header.source_sequence = sequence;
    header.schema = schema;
    header.clock_domain = 0;
    return header;
}

}  // namespace

TEST(reducer_applies_book_and_orders_and_records_knowledge) {
    MarketState state;
    const TimeInterval when = TimeInterval::point(1'000);

    REQUIRE(state.apply(header_for(0, 1, 1, SchemaId::book_add),
                        Payload{BookAdd{1, Side::bid, 99, 5, 0}}, when) == Status::ok);
    REQUIRE(state.apply(header_for(1, 1, 2, SchemaId::order_new),
                        Payload{OrderNew{7, 1, Side::bid, 99, 5}}, when) == Status::ok);
    REQUIRE(state.apply(header_for(2, 1, 3, SchemaId::order_ack), Payload{OrderAck{7, 700}}, when) ==
            Status::ok);

    CHECK_EQ(state.stats().events_applied, 3u);
    CHECK(state.state_digest() != 0u);
    CHECK(state.knowledge_hash() != 0u);
    CHECK_EQ(state.last_book_update_ns(), 1'000);
    REQUIRE(state.book(1) != nullptr);
    CHECK_EQ(state.book(1)->best(Side::bid).value().quantity, 5u);
    CHECK(state.book(2) == nullptr);
}

TEST(reducer_records_a_sequence_gap_without_stopping) {
    MarketState state;
    const TimeInterval when = TimeInterval::point(0);
    REQUIRE(state.apply(header_for(0, 1, 1, SchemaId::trade), Payload{Trade{1, 100, 1, Side::bid}},
                        when) == Status::ok);
    REQUIRE(state.apply(header_for(1, 1, 5, SchemaId::trade), Payload{Trade{1, 100, 1, Side::bid}},
                        when) == Status::ok);
    CHECK_EQ(state.stats().sequence_gaps, 1u);
    CHECK(state.stream_had_gap(1));
    CHECK_EQ(state.gap_stream_count(), 1u);
}

TEST(reducer_reports_unknown_order_instead_of_inventing_it) {
    MarketState state;
    const Status status = state.apply(header_for(0, 1, 1, SchemaId::order_fill),
                                      Payload{OrderFill{42, 5, 100}}, TimeInterval::point(0));
    CHECK_EQ(status, Status::not_found);
    CHECK_EQ(state.stats().unknown_orders, 1u);
    CHECK(state.orders().find(42) == nullptr);
}

TEST(reducer_treats_gaps_as_holes_that_closed_messages_repair) {
    MarketState state;
    const TimeInterval when = TimeInterval::point(0);
    REQUIRE(state.apply(header_for(0, 1, 1, SchemaId::trade), Payload{Trade{1, 100, 1, Side::bid}},
                        when) == Status::ok);
    REQUIRE(state.apply(header_for(1, 1, 4, SchemaId::trade), Payload{Trade{1, 100, 1, Side::bid}},
                        when) == Status::ok);
    CHECK_EQ(state.missing_messages(), 2u);  // 2 and 3 are missing
    CHECK(state.stream_had_gap(1));

    // A late delivery of 3 shrinks the hole; of 2 closes it.
    REQUIRE(state.apply(header_for(2, 1, 3, SchemaId::trade), Payload{Trade{1, 100, 1, Side::bid}},
                        when) == Status::ok);
    CHECK_EQ(state.missing_messages(), 1u);
    REQUIRE(state.apply(header_for(3, 1, 2, SchemaId::trade), Payload{Trade{1, 100, 1, Side::bid}},
                        when) == Status::ok);
    CHECK_EQ(state.missing_messages(), 0u);
    CHECK(!state.stream_had_gap(1));
    CHECK_EQ(state.stats().sequence_recovered, 2u);
}
