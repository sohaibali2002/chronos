// tests/test_graph.cpp -- causal graph and order book invariants.

#include "harness.hpp"

#include <vector>

#include "chronos/causal/graph.hpp"
#include "chronos/state/book.hpp"

using namespace chronos;

TEST(graph_relations_follow_reachability) {
    CausalGraph graph;
    graph.add_node(1, TimeInterval::point(10));
    graph.add_node(2, TimeInterval::point(20));
    graph.add_node(3, TimeInterval::point(30));
    graph.add_node(4, TimeInterval::point(25));

    REQUIRE(graph.add_edge(1, 2) == Status::ok);
    REQUIRE(graph.add_edge(2, 3) == Status::ok);

    CHECK(graph.relation(1, 3) == CausalRelation::before);
    CHECK(graph.relation(3, 1) == CausalRelation::after);
    CHECK(graph.relation(1, 4) == CausalRelation::concurrent);
    CHECK(graph.relation(1, 1) == CausalRelation::same);
    CHECK(graph.relation(1, 999) == CausalRelation::unknown);
    CHECK_EQ(graph.edge_count(), 2u);
}

TEST(graph_duplicate_edge_is_idempotent) {
    CausalGraph graph;
    graph.add_node(1, TimeInterval::point(0));
    graph.add_node(2, TimeInterval::point(1));
    REQUIRE(graph.add_edge(1, 2) == Status::ok);
    REQUIRE(graph.add_edge(1, 2) == Status::ok);
    CHECK_EQ(graph.edge_count(), 1u);
}

TEST(graph_refuses_an_edge_to_a_missing_node) {
    CausalGraph graph;
    graph.add_node(1, TimeInterval::point(0));
    CHECK_EQ(graph.add_edge(1, 2), Status::not_found);
}

TEST(graph_checked_edge_detects_cycles) {
    CausalGraph graph;
    graph.add_node(1, TimeInterval::point(0));
    graph.add_node(2, TimeInterval::point(1));
    graph.add_node(3, TimeInterval::point(2));
    REQUIRE(graph.add_edge_checked(1, 2) == Status::ok);
    REQUIRE(graph.add_edge_checked(2, 3) == Status::ok);
    CHECK_EQ(graph.add_edge_checked(3, 1), Status::cycle_detected);

    std::vector<EventId> cycle;
    CHECK_EQ(graph.find_cycle(cycle), Status::ok);
    CHECK(graph.find_cycle(cycle) == Status::ok);

    CausalGraph cyclic;
    cyclic.add_node(1, TimeInterval::point(0));
    cyclic.add_node(2, TimeInterval::point(1));
    REQUIRE(cyclic.add_edge(1, 2) == Status::ok);
    REQUIRE(cyclic.add_edge(2, 1) == Status::ok);
    const auto order = cyclic.topological_order();
    CHECK_EQ(order.status(), Status::cycle_detected);
    CHECK_EQ(cyclic.find_cycle(cycle), Status::cycle_detected);
    CHECK_EQ(cycle.front(), 1u);
    CHECK_EQ(cycle.back(), 1u);
}

TEST(graph_topological_order_respects_edges_and_is_deterministic) {
    CausalGraph graph;
    graph.add_node(10, TimeInterval::point(100));
    graph.add_node(11, TimeInterval::point(101));
    graph.add_node(12, TimeInterval::point(102));
    REQUIRE(graph.add_edge(10, 12) == Status::ok);
    REQUIRE(graph.add_edge(11, 12) == Status::ok);

    const auto first = graph.topological_order();
    const auto second = graph.topological_order();
    REQUIRE_TRUE(first);
    REQUIRE_TRUE(second);
    CHECK_EQ(first.value(), second.value());
    // 12 must be last; 10 and 11 are ordered by their intervals.
    CHECK_EQ(first.value().back(), 12u);
    CHECK_EQ(first.value().front(), 10u);
}

TEST(book_orders_levels_best_first) {
    OrderBook book(1);
    REQUIRE(book.set_level(Side::bid, 100, 5) == Status::ok);
    REQUIRE(book.set_level(Side::bid, 101, 7) == Status::ok);
    REQUIRE(book.set_level(Side::bid, 99, 3) == Status::ok);
    REQUIRE(book.set_level(Side::ask, 102, 4) == Status::ok);
    REQUIRE(book.set_level(Side::ask, 103, 6) == Status::ok);

    const auto best_bid = book.best(Side::bid);
    REQUIRE_TRUE(best_bid);
    CHECK_EQ(best_bid.value().price, 101);
    const auto best_ask = book.best(Side::ask);
    REQUIRE_TRUE(best_ask);
    CHECK_EQ(best_ask.value().price, 102);

    const auto bids = book.levels(Side::bid);
    CHECK_EQ(bids.size(), 3u);
    CHECK_EQ(bids[0].price, 101);
    CHECK_EQ(bids[2].price, 99);
}

TEST(book_zero_quantity_deletes_the_level) {
    OrderBook book(1);
    REQUIRE(book.set_level(Side::bid, 100, 5) == Status::ok);
    const auto version_before = book.version();
    REQUIRE(book.set_level(Side::bid, 100, 0) == Status::ok);
    CHECK(book.levels(Side::bid).empty());
    CHECK(book.version() > version_before);
    // Removing a missing level is not an error but is not a mutation either.
    REQUIRE(book.remove_level(Side::bid, 999) == Status::ok);
    CHECK_EQ(book.version(), version_before + 1);
}

TEST(book_digest_distinguishes_contents_and_paths) {
    OrderBook a(1);
    OrderBook b(1);
    REQUIRE(a.set_level(Side::bid, 100, 5) == Status::ok);
    REQUIRE(b.set_level(Side::bid, 100, 5) == Status::ok);
    // Same contents, same mutation count: same digest.
    CHECK_EQ(a.digest(), b.digest());

    REQUIRE(b.set_level(Side::bid, 100, 6) == Status::ok);
    CHECK(a.digest() != b.digest());
}

TEST(book_reports_capacity_instead_of_dropping_levels) {
    OrderBook book(1);
    bool saw_full = false;
    for (std::uint32_t i = 0; i < kMaxBookLevels + 10; ++i) {
        const Status status = book.set_level(Side::bid, 1000 - static_cast<std::int64_t>(i), 1);
        if (status == Status::buffer_full) {
            saw_full = true;
            break;
        }
        REQUIRE(status == Status::ok);
    }
    CHECK(saw_full);
    CHECK_EQ(book.level_count(Side::bid), static_cast<std::size_t>(kMaxBookLevels));
}
