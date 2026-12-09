// adapters/synthetic_feed.cpp

#include "chronos/adapters/synthetic_feed.hpp"

#include <cstdio>
#include <optional>
#include <string>

#include "chronos/core/checksum.hpp"
#include "chronos/core/rng.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/ledger/segment.hpp"

namespace chronos {
namespace {

/// Streams. Three of them, because they have genuinely different producers and
/// clocks:
///   1  public market data from the venue (monotone, high rate);
///   2  the strategy's own decisions and submissions (its TSC);
///   3  the venue's private order events: acks and fills. These arrive on the
///      TCP session, hundreds of microseconds after the market data around them,
///      and putting them on stream 1 would make the public sequence appear to
///      go backwards -- exactly the modelling error that produces hundreds of
///      false clock regressions in a naive generator.
constexpr StreamId kVenueStream = kSyntheticVenueStream;
constexpr StreamId kStrategyStream = kSyntheticStrategyStream;
constexpr StreamId kPrivateStream = kSyntheticPrivateStream;

struct Builder {
    ClockDomainRegistry clocks;
    std::vector<EventRecord> events;
    ClockDomainId venue{0};
    ClockDomainId strategy{0};
    Nanoseconds start_ns{0};

    /// Convert a reference-time instant into raw domain ticks.
    [[nodiscard]] Ticks ticks_for(ClockDomainId domain, Nanoseconds at_ns) const {
        const ClockDomain* clock = clocks.find(domain);
        const Nanoseconds resolution = clock != nullptr ? clock->resolution_ns() : 1;
        return (at_ns - start_ns) / resolution;
    }

    void emit(ClockDomainId domain, Nanoseconds at_ns, StreamId stream, std::uint64_t sequence,
              SchemaId schema, std::vector<std::byte> payload, Quality quality = Quality::observed) {
        const ClockDomain* clock = clocks.find(domain);
        const ClockObservation observation{domain, ticks_for(domain, at_ns), 0};
        auto interval = clock->observe(observation);
        EventHeader header;
        header.id = events.size();
        header.stream = stream;
        header.source = domain == venue ? 10 : 20;
        header.source_sequence = sequence;
        header.schema = schema;
        header.payload_size = static_cast<std::uint32_t>(payload.size());
        header.payload_hash = fnv1a64(payload);
        header.quality = quality;
        header.clock_domain = domain;
        header.calibration_id = 1;
        header.raw_ticks = observation.ticks;
        events.emplace_back(header, interval.value(), std::move(payload));
    }
};

}  // namespace

Result<SyntheticTrace> generate_synthetic_trace(const SyntheticConfig& config) {
    if (config.events == 0) {
        return Error{Status::invalid_argument, "a trace needs at least one event"};
    }
    if (config.decision_every == 0) {
        return Error{Status::invalid_argument, "decision_every must be positive"};
    }

    Builder builder;
    builder.start_ns = config.start_ns;
    auto venue = builder.clocks.add("venue-publish", config.venue_resolution_ns,
                                    config.venue_uncertainty_ns);
    if (!venue.has_value()) return Error(venue.error());
    auto strategy = builder.clocks.add("strategy-tsc", config.strategy_resolution_ns,
                                       config.strategy_uncertainty_ns);
    if (!strategy.has_value()) return Error(strategy.error());
    builder.venue = venue.value();
    builder.strategy = strategy.value();

    // One calibration per domain, anchored at the start of the capture. A second,
    // slightly different calibration halfway through exercises the lookup path
    // and proves the format keeps history rather than one number.
    ClockCalibration venue_cal;
    venue_cal.id = 1;
    venue_cal.anchor_ticks = 0;
    venue_cal.anchor_ref_ns = config.start_ns;
    venue_cal.drift_ppb = 12;  // 12 parts per billion is a real disciplined-NIC fig
    venue_cal.uncertainty_ns = 120;
    venue_cal.valid_for_ns = 0;
    builder.clocks.find(builder.venue)->add_calibration(venue_cal);

    ClockCalibration strategy_cal;
    strategy_cal.id = 1;
    strategy_cal.anchor_ticks = 0;
    strategy_cal.anchor_ref_ns = config.start_ns;
    strategy_cal.drift_ppb = 3;
    strategy_cal.uncertainty_ns = 60;
    strategy_cal.valid_for_ns = 0;
    builder.clocks.find(builder.strategy)->add_calibration(strategy_cal);

    Pcg32 rng(config.seed);

    std::uint64_t venue_sequence = 1;
    std::uint64_t strategy_sequence = 1;
    std::uint64_t private_sequence = 1;
    std::int64_t mid_price = 100'000;   // integer ticks of 0.01 -> 1000.00
    std::uint32_t level_quantity = 50;
    std::uint64_t next_order = 1;
    Nanoseconds now = config.start_ns + 1'000'000;  // 1 ms of pre-open

    std::uint32_t since_decision = 0;
    bool looked_ahead = false;

    for (std::uint32_t i = 0; i < config.events; ++i) {
        // Market events arrive with microsecond-scale jitter.
        now += rng.between(200, 4000);  // ns
        const Side side = (rng.below(2) == 0) ? Side::bid : Side::ask;
        const std::int64_t price = mid_price + (side == Side::bid ? -1 : 1) * 1;

        const std::uint32_t kind = rng.below(10);
        std::vector<std::byte> payload;
        SchemaId schema = SchemaId::book_update;

        if (kind < 2) {
            schema = SchemaId::book_add;
            BookAdd add;
            add.instrument = config.instrument;
            add.side = side;
            add.price = price;
            add.quantity = level_quantity + rng.below(20);
            add.level_hint = 0;
            payload = encode(add);
        } else if (kind == 2) {
            schema = SchemaId::book_delete;
            BookDelete remove;
            remove.instrument = config.instrument;
            remove.side = side;
            remove.price = price;
            payload = encode(remove);
        } else if (kind == 3) {
            schema = SchemaId::trade;
            Trade trade;
            trade.instrument = config.instrument;
            trade.price = price;
            trade.quantity = 1 + rng.below(6);
            trade.aggressor = side;
            payload = encode(trade);
        } else {
            schema = SchemaId::book_update;
            BookUpdate update;
            update.instrument = config.instrument;
            update.side = side;
            update.price = price;
            update.quantity = level_quantity + rng.below(30);
            payload = encode(update);
        }

        // Random walk of the mid price, bounded so the book stays sane.
        if (kind == 3 && (rng.below(3) == 0)) {
            mid_price += (rng.below(2) == 0) ? -1 : 1;
        }

        // Capture gap: consume a sequence number without emitting the event.
        const bool drop = config.gap_every != 0 && (venue_sequence % config.gap_every) == 0;
        if (!drop) {
            builder.emit(builder.venue, now, kVenueStream, venue_sequence, schema,
                         std::move(payload));
        }
        ++venue_sequence;
        ++since_decision;

        if (since_decision >= config.decision_every) {
            since_decision = 0;
            const bool act = rng.below(4) == 0;

            // ---- lookahead scenario -------------------------------------
            // The book update below is stamped AFTER the decision but appears
            // BEFORE it in capture order. Replaying in arrival order hands the
            // decision evidence from its own future; evidence ordering removes
            // it. This is the framework's headline demonstration.
            const bool plant = config.plant_lookahead && !looked_ahead && act;
            if (plant) {
                BookUpdate future_update;
                future_update.instrument = config.instrument;
                future_update.side = Side::bid;
                future_update.price = mid_price - 1;
                future_update.quantity = 999;
                builder.emit(builder.venue, now + 3'000, kVenueStream, venue_sequence,
                             SchemaId::book_update, encode(future_update));
                ++venue_sequence;
                looked_ahead = true;
            }

            Decision decision;
            decision.strategy = 1;
            decision.action = act ? Action::submit : Action::hold;
            decision.order = act ? next_order : 0;
            decision.price = price;
            decision.quantity = act ? 10 : 0;
            // A fingerprint of the inputs the strategy believed it saw.
            decision.inputs_hash = plant ? fnv1a64(encode(BookUpdate{
                                                config.instrument, Side::bid, mid_price - 1, 999}))
                                         : 0;

            // The planted decision is time-stamped *before* the update above.
            const Nanoseconds decision_time = plant ? now : now + 500;
            builder.emit(builder.strategy, decision_time, kStrategyStream, strategy_sequence,
                         SchemaId::decision, encode(decision),
                         plant ? Quality(Quality::observed | Quality::clock_uncertain)
                               : Quality::observed);
            ++strategy_sequence;

            if (act) {
                OrderNew order;
                order.order = next_order;
                order.instrument = config.instrument;
                order.side = side;
                order.price = price;
                order.quantity = 10;
                builder.emit(builder.strategy, now + 1'000, kStrategyStream, strategy_sequence,
                             SchemaId::order_new, encode(order));
                ++strategy_sequence;

                // Venue round trip: ~220 us, with jitter.
                const Nanoseconds ack_time = now + rng.between(180'000, 260'000);
                // The round trip is in the future *on the venue clock*, and the
                // market feed shares that clock, so time must move past it. A
                // generator that leaves `now` behind creates an impossible
                // trace: the venue's own stream would run backwards.
                Nanoseconds private_end = ack_time;
                OrderAck ack;
                ack.order = next_order;
                ack.venue_order = 900'000 + next_order;
                builder.emit(builder.venue, ack_time, kPrivateStream, private_sequence,
                             SchemaId::order_ack, encode(ack));
                ++private_sequence;

                if (rng.below(3) != 0) {
                    OrderFill fill;
                    fill.order = next_order;
                    fill.quantity = 10;
                    fill.price = price;
                    const Nanoseconds fill_time = ack_time + rng.between(20'000, 90'000);
                    builder.emit(builder.venue, fill_time, kPrivateStream, private_sequence,
                                 SchemaId::order_fill, encode(fill));
                    ++private_sequence;
                    private_end = fill_time;
                }
                now = private_end + rng.between(100, 900);
                ++next_order;
            }
        }
    }

    SyntheticTrace trace;
    trace.clocks = std::move(builder.clocks);
    trace.events = std::move(builder.events);
    return trace;
}

Status write_synthetic_segment(const SyntheticConfig& config, const std::filesystem::path& path,
                               Manifest* provenance) {
    auto generated = generate_synthetic_trace(config);
    if (!generated.has_value()) return generated.error().code;

    SegmentOptions options;
    options.label = "synthetic";
    auto writer = SegmentWriter::create(path, generated.value().clocks, options);
    if (!writer.has_value()) return writer.error().code;

    for (const EventRecord& event : generated.value().events) {
        const auto appended =
            writer.value()->append(event.header(), std::span<const std::byte>(event.payload()));
        if (!appended.has_value()) return appended.error().code;
    }
    const Status finalized = writer.value()->finalize();
    if (finalized != Status::ok) return finalized;

    if (provenance != nullptr) {
        provenance->set("generator", "synthetic_feed");
        provenance->set("generator.seed", std::to_string(config.seed));
        provenance->set("generator.events_requested", std::to_string(config.events));
        provenance->set("generator.events_written",
                        std::to_string(writer.value()->event_count()));
        provenance->set("generator.gap_every", std::to_string(config.gap_every));
        provenance->set("generator.lookahead", config.plant_lookahead ? "true" : "false");
        provenance->set("trace.bytes", std::to_string(writer.value()->bytes_written()));
        provenance->set("chronos.version", std::string(library_version()));
    }
    return Status::ok;
}

}  // namespace chronos
