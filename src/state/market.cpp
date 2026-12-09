// state/market.cpp

#include "chronos/state/market.hpp"

#include <algorithm>
#include <utility>

#include "chronos/core/checksum.hpp"

namespace chronos {

OrderBook& MarketState::book_for(InstrumentId instrument) {
    auto it = books_.find(instrument);
    if (it != books_.end()) return it->second;
    auto inserted = books_.emplace(instrument, OrderBook(instrument));
    return inserted.first->second;
}

const OrderBook* MarketState::book(InstrumentId instrument) const noexcept {
    auto it = books_.find(instrument);
    return it == books_.end() ? nullptr : &it->second;
}

void MarketState::observe_delivery(const EventHeader& header) {
    // Streams that legitimately carry no sequence contribute no ordering
    // evidence and must not create false gaps.
    if (header.source_sequence == kNoSequence) return;

    StreamTrack& track = streams_[header.stream];
    const std::uint64_t sequence = header.source_sequence;

    if (!track.seen) {
        // A stream may be joined mid-session; its first observed number defines
        // the origin rather than implying everything before it was lost.
        track.seen = true;
        track.high = sequence;
        return;
    }

    if (sequence == track.high + 1) {
        track.high = sequence;
        return;
    }
    if (sequence > track.high + 1) {
        track.holes.emplace_back(track.high + 1, sequence - 1);
        track.high = sequence;
        ++stats_.sequence_gaps;
        return;
    }

    // Older or duplicate number: it may close a hole (late delivery).
    for (auto it = track.holes.begin(); it != track.holes.end(); ++it) {
        if (sequence < it->first || sequence > it->second) continue;
        if (it->first == sequence) {
            ++it->first;
        } else if (it->second == sequence) {
            --it->second;
        } else {
            const std::uint64_t upper = it->second;
            it->second = sequence - 1;
            track.holes.insert(it + 1, {sequence + 1, upper});
        }
        if (it->first > it->second) track.holes.erase(it);
        ++stats_.sequence_recovered;
        return;
    }
    ++stats_.sequence_regressions;
}

void MarketState::mix_knowledge(const EventHeader& header) {
    Fnv1a64 hash(knowledge_hash_);
    std::byte bytes[8];
    const auto mix = [&hash, &bytes](std::uint64_t value) {
        for (int i = 0; i < 8; ++i) bytes[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
        hash.update(std::span<const std::byte>(bytes, 8));
    };
    mix(header.id);
    mix(static_cast<std::uint64_t>(header.schema));
    mix(header.payload_hash);
    knowledge_hash_ = hash.value();
}

Status MarketState::apply(const EventHeader& header, const Payload& payload, TimeInterval when) {
    observe_delivery(header);

    const auto touch_book = [this, when]() {
        last_book_ns_ = when.latest_ns;
        last_book_interval_ = when;
    };

    Status status = Status::ok;

    if (const auto* add = std::get_if<BookAdd>(&payload)) {
        status = book_for(add->instrument).set_level(add->side, add->price, add->quantity);
        if (status == Status::ok) touch_book();
        if (status == Status::buffer_full) ++stats_.book_overflows;
    } else if (const auto* update = std::get_if<BookUpdate>(&payload)) {
        status = book_for(update->instrument).set_level(update->side, update->price, update->quantity);
        if (status == Status::ok) touch_book();
        if (status == Status::buffer_full) ++stats_.book_overflows;
    } else if (const auto* remove = std::get_if<BookDelete>(&payload)) {
        status = book_for(remove->instrument).remove_level(remove->side, remove->price);
        if (status == Status::ok) touch_book();
    } else if (const auto* order = std::get_if<OrderNew>(&payload)) {
        status = orders_.create(*order, header.id);
        if (status == Status::conflict) ++stats_.illegal_transitions;
    } else if (const auto* ack = std::get_if<OrderAck>(&payload)) {
        status = orders_.apply(ack->order, OrderTransition::ack, header.id);
    } else if (const auto* fill = std::get_if<OrderFill>(&payload)) {
        status = orders_.apply(fill->order, OrderTransition::fill, header.id, fill->quantity);
        if (status == Status::conflict) ++stats_.illegal_transitions;
    } else if (const auto* cancel = std::get_if<OrderCancel>(&payload)) {
        status = orders_.apply(cancel->order, OrderTransition::cancel_request, header.id);
        if (status == Status::conflict) ++stats_.illegal_transitions;
    } else if (const auto* cancel_ack = std::get_if<OrderCancelAck>(&payload)) {
        status = orders_.apply(cancel_ack->order, OrderTransition::cancel_ack, header.id);
        if (status == Status::conflict) ++stats_.illegal_transitions;
    } else if (const auto* timer = std::get_if<TimerPayload>(&payload)) {
        (void)timer;
        ++stats_.events_ignored;  // timers are dispatched by the session, not the reducer
    } else if (std::holds_alternative<Decision>(payload) ||
               std::holds_alternative<Trade>(payload)) {
        // Decisions change no state; trades are not applied to depth, because the
        // depth feed is authoritative and applying both would double-count size.
        ++stats_.events_ignored;
    } else {
        ++stats_.events_ignored;  // opaque or vendor payload
    }

    if (status == Status::not_found) {
        ++stats_.unknown_orders;
    }
    if (status == Status::ok) {
        ++stats_.events_applied;
        mix_knowledge(header);
    }
    return status;
}

bool MarketState::stream_had_gap(StreamId stream) const noexcept {
    auto it = streams_.find(stream);
    return it != streams_.end() && !it->second.holes.empty();
}

std::size_t MarketState::gap_stream_count() const noexcept {
    std::size_t count = 0;
    for (const auto& entry : streams_) {
        if (!entry.second.holes.empty()) ++count;
    }
    return count;
}

std::uint64_t MarketState::missing_messages() const noexcept {
    std::uint64_t missing = 0;
    for (const auto& entry : streams_) {
        for (const auto& hole : entry.second.holes) {
            missing += hole.second - hole.first + 1;
        }
    }
    return missing;
}

std::uint64_t MarketState::state_digest() const noexcept {
    std::vector<InstrumentId> instruments;
    instruments.reserve(books_.size());
    for (const auto& entry : books_) instruments.push_back(entry.first);
    std::sort(instruments.begin(), instruments.end());

    Fnv1a64 hash;
    const auto mix = [&hash](std::uint64_t value) {
        std::byte bytes[8];
        for (int i = 0; i < 8; ++i) bytes[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
        hash.update(std::span<const std::byte>(bytes, 8));
    };
    for (const InstrumentId instrument : instruments) {
        mix(instrument);
        mix(books_.at(instrument).digest());
    }
    mix(orders_.digest());
    return hash.value();
}

void MarketState::clear() {
    books_.clear();
    orders_.clear();
    streams_.clear();
    stats_ = ReducerStats{};
    knowledge_hash_ = 14695981039346656037ull;
    last_book_ns_ = kNoTimestamp;
    last_book_interval_ = TimeInterval{};
}

}  // namespace chronos
