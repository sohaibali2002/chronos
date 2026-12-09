// tests/test_payload.cpp -- schema codecs, including hostile truncation.

#include "harness.hpp"

#include <cstddef>
#include <span>
#include <variant>

#include "chronos/event/payload.hpp"

using namespace chronos;

TEST(payload_roundtrips_every_schema) {
    const BookAdd add{7, Side::ask, -12'345, 250, 3};
    const auto add_bytes = encode(add);
    const auto add_out = decode_payload(SchemaId::book_add, add_bytes);
    REQUIRE_TRUE(add_out);
    const auto* add_rt = std::get_if<BookAdd>(&add_out.value());
    REQUIRE(add_rt != nullptr);
    CHECK_EQ(add_rt->instrument, 7u);
    CHECK(add_rt->side == Side::ask);
    CHECK_EQ(add_rt->price, -12'345);
    CHECK_EQ(add_rt->quantity, 250u);

    const OrderNew order{99, 7, Side::bid, 1'000, 10};
    const auto order_out = decode_payload(SchemaId::order_new, encode(order));
    REQUIRE_TRUE(order_out);
    const auto* order_rt = std::get_if<OrderNew>(&order_out.value());
    REQUIRE(order_rt != nullptr);
    CHECK_EQ(order_rt->order, 99u);

    const Decision decision{3, Action::submit, 99, 1'000, 10, 0xABCDull};
    const auto decision_out = decode_payload(SchemaId::decision, encode(decision));
    REQUIRE_TRUE(decision_out);
    const auto* decision_rt = std::get_if<Decision>(&decision_out.value());
    REQUIRE(decision_rt != nullptr);
    CHECK(decision_rt->action == Action::submit);
    CHECK_EQ(decision_rt->inputs_hash, 0xABCDull);
}

TEST(payload_unknown_schema_passes_through_as_monostate) {
    const std::vector<std::byte> opaque{std::byte{1}, std::byte{2}};
    const auto decoded = decode_payload(static_cast<SchemaId>(9001), opaque);
    REQUIRE_TRUE(decoded);
    CHECK(std::holds_alternative<std::monostate>(decoded.value()));
}

TEST(payload_rejects_invalid_enum_bytes) {
    std::vector<std::byte> bytes = encode(BookUpdate{1, Side::bid, 5, 10});
    bytes[4] = std::byte{9};  // side byte
    CHECK_EQ(decode_payload(SchemaId::book_update, bytes).status(), Status::corrupt_data);
}

TEST(payload_every_truncation_is_rejected_not_read_out_of_bounds) {
    const auto bytes = encode(OrderNew{1, 2, Side::bid, 3, 4});
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        const std::span<const std::byte> prefix(bytes.data(), length);
        const auto decoded = decode_payload(SchemaId::order_new, prefix);
        CHECK(!decoded.has_value());
    }
    CHECK(decode_payload(SchemaId::order_new, bytes).has_value());
}

TEST(payload_ignores_trailing_bytes_for_forward_compatibility) {
    std::vector<std::byte> bytes = encode(OrderAck{5, 6});
    bytes.push_back(std::byte{0xAA});  // a future version's extra field
    const auto decoded = decode_payload(SchemaId::order_ack, bytes);
    REQUIRE_TRUE(decoded);
    const auto* ack = std::get_if<OrderAck>(&decoded.value());
    REQUIRE(ack != nullptr);
    CHECK_EQ(ack->order, 5u);
}
