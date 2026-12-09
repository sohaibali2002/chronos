// state/book.cpp

#include "chronos/state/book.hpp"

#include <algorithm>

#include "chronos/core/checksum.hpp"

namespace chronos {

std::vector<PriceLevel>& OrderBook::side_levels(Side side) noexcept {
    return side == Side::ask ? asks_ : bids_;
}

const std::vector<PriceLevel>& OrderBook::side_levels(Side side) const noexcept {
    return side == Side::ask ? asks_ : bids_;
}

bool OrderBook::better(Side side, const PriceLevel& a, const PriceLevel& b) noexcept {
    return side == Side::ask ? a.price < b.price : a.price > b.price;
}

Status OrderBook::set_level(Side side, std::int64_t price, std::uint64_t quantity) {
    if (side == Side::unknown) return Status::invalid_argument;
    auto& levels = side_levels(side);

    const PriceLevel probe{price, 0};
    auto it = std::lower_bound(levels.begin(), levels.end(), probe,
                               [side](const PriceLevel& a, const PriceLevel& b) {
                                   return better(side, a, b);
                               });

    if (quantity == 0) {
        if (it != levels.end() && it->price == price) {
            levels.erase(it);
            ++version_;
        }
        return Status::ok;
    }

    if (it != levels.end() && it->price == price) {
        it->quantity = quantity;
        ++version_;
        return Status::ok;
    }
    if (levels.size() >= kMaxBookLevels) {
        return Status::buffer_full;
    }
    levels.insert(it, PriceLevel{price, quantity});
    ++version_;
    return Status::ok;
}

Status OrderBook::remove_level(Side side, std::int64_t price) {
    return set_level(side, price, 0);
}

Result<PriceLevel> OrderBook::best(Side side) const {
    const auto& levels = side_levels(side);
    if (levels.empty()) {
        return Error{Status::not_found, "book side is empty"};
    }
    return levels.front();
}

std::span<const PriceLevel> OrderBook::levels(Side side) const noexcept {
    return side_levels(side);
}

std::size_t OrderBook::level_count(Side side) const noexcept {
    return side_levels(side).size();
}

bool OrderBook::empty() const noexcept { return bids_.empty() && asks_.empty(); }

void OrderBook::clear() noexcept {
    bids_.clear();
    asks_.clear();
    version_ = 0;
}

std::uint64_t OrderBook::digest() const noexcept {
    // FNV-1a over a canonical little-endian encoding. Written by hand rather
    // than reinterpret_cast'ing the vector: padding bytes would make the digest
    // depend on the compiler, which would defeat its purpose.
    Fnv1a64 hash;
    const auto mix_u64 = [&hash](std::uint64_t value) {
        std::byte bytes[8];
        for (int i = 0; i < 8; ++i) {
            bytes[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
        }
        hash.update(std::span<const std::byte>(bytes, 8));
    };
    mix_u64(instrument_);
    mix_u64(version_);
    mix_u64(bids_.size());
    for (const PriceLevel& level : bids_) {
        mix_u64(static_cast<std::uint64_t>(level.price));
        mix_u64(level.quantity);
    }
    mix_u64(asks_.size());
    for (const PriceLevel& level : asks_) {
        mix_u64(static_cast<std::uint64_t>(level.price));
        mix_u64(level.quantity);
    }
    return hash.value();
}

}  // namespace chronos
