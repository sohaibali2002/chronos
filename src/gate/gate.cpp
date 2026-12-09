// gate/gate.cpp -- the acceptance gate implemented.
//
// Reading order
// -------------
// Each `gate_*` function is one criterion from design document section 16.4 and
// is meant to be read on its own: it builds the evidence it needs, runs the
// real library path, and fills a `GateResult` whose `evidence` field names the
// quantity it measured. There is no shared scratch state between criteria, so a
// change to one cannot make another pass or fail for the wrong reason.
//
// Deliberate rules followed throughout
// ------------------------------------
//   1. Evidence, not assertions about internal state. Every criterion observes
//      an outcome produced by the same code path an operator would run: a replay,
//      a contract finding, a lab manifest fingerprint, a reconstruction diff.
//   2. A check that cannot execute is a failure. `met` is never defaulted true
//      and never inferred from "the code compiles".
//   3. Fixtures are constructed here with fixed seeds and a fixed reference time
//      (the same instant the synthetic generator uses) so two runs of the gate
//      produce identical reports, byte for byte.
//   4. The two filesystem criteria say in their evidence line exactly what they
//      inspected. The capture-overhead criterion is a *documentation* check; it
//      does not claim to have re-measured anything on any machine.

#include "chronos/gate/gate.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chronos/adapters/synthetic_feed.hpp"
#include "chronos/core/checksum.hpp"
#include "chronos/core/types.hpp"
#include "chronos/event/event.hpp"
#include "chronos/event/payload.hpp"
#include "chronos/execution/twin.hpp"
#include "chronos/experiment/compare.hpp"
#include "chronos/lab/lab.hpp"
#include "chronos/replay/session.hpp"
#include "chronos/scenario/scenario.hpp"
#include "chronos/state/book.hpp"
#include "chronos/state/market.hpp"
#include "chronos/time/clock.hpp"
#include "chronos/verify/contract.hpp"

namespace chronos {
namespace {

// The synthetic generator's own reference instant. Repeating it here keeps every
// fixture in this file on the same timeline, so interval arithmetic behaves the
// way it does in a real trace instead of starting at zero.
constexpr Nanoseconds kReferenceNs = 1'700'000'000'000'000'000;

// Extensions that would put a Python interpreter in the runtime or build path.
constexpr std::array<std::string_view, 4> kPythonSuffixes{".py", ".pyc", ".pyo", ".ipynb"};

// Directories that never count for the dependency scan: build output, VCS
// metadata, virtual environments and tool state. A `.py` inside `build/` is a
// leftover of a test run, not a dependency of the shipped binary.
constexpr std::array<std::string_view, 5> kSkippedDirectories{".git", "build", ".venv", "node_modules", ".mlai"};

bool is_python_suffix(std::string_view name) {
    for (const std::string_view suffix : kPythonSuffixes) {
        if (name.size() > suffix.size() && name.substr(name.size() - suffix.size()) == suffix) {
            return true;
        }
    }
    return false;
}

bool is_skipped_directory(std::string_view name) {
    for (const std::string_view skipped : kSkippedDirectories) {
        if (name == skipped) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Verification fixture
// ---------------------------------------------------------------------------

/// What a verifier run observed, reduced to what the gate reasons about.
///
/// Two lists, because the framework deliberately separates them:
///
///   * `codes` holds *every* finding, whatever its severity. A sequence gap is
///     a warning by design (the missing message may still arrive), but the
///     acceptance criterion asks whether the gap was *identified*, and a finding
///     of any severity answers that.
///   * `violations` holds findings the framework calls violations. Criteria that
///     ask whether a trace was *rejected* must use this list; one that used
///     `codes` would pass on a warning and overstate what happened.
struct Verification {
    std::vector<ContractId> codes{};
    std::vector<ContractId> violations{};
    VerificationSummary summary{};

    [[nodiscard]] bool has(ContractId contract) const noexcept {
        return std::find(codes.begin(), codes.end(), contract) != codes.end();
    }

    [[nodiscard]] bool has_violation(ContractId contract) const noexcept {
        return std::find(violations.begin(), violations.end(), contract) != violations.end();
    }

    /// Stable, sorted, duplicate-free code list for an evidence line.
    [[nodiscard]] std::string codes_text() const {
        std::vector<std::string> names;
        names.reserve(codes.size());
        for (const ContractId contract : codes) {
            names.emplace_back(to_string(contract));
        }
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        std::string text;
        for (std::size_t index = 0; index < names.size(); ++index) {
            if (index != 0) {
                text += ",";
            }
            text += names[index];
        }
        return text;
    }
};

/// Replay `trace` through the reference verifier and collect its violations.
///
/// The same function is used by eight of the ten criteria, which is the point:
/// the gate checks the library's real verification path, not a reimplementation
/// of it.
Verification verify_trace(const std::vector<EventRecord>& trace, const ClockDomainRegistry& clocks,
                          OrderingPolicy policy) {
    Verification result{};
    ReplaySession session(trace, clocks);
    Verifier verifier;
    ReplayPolicy replay_policy;
    replay_policy.ordering = policy;
    // The report carries dispatch counts the gate does not need here; discard it
    // explicitly rather than leaving a `[[nodiscard]]` value unread.
    const ReplayReport report = session.run(verifier, replay_policy);
    (void)report;
    for (const Violation& finding : verifier.violations()) {
        result.codes.push_back(finding.contract);
        if (finding.severity == Severity::violation) {
            result.violations.push_back(finding.contract);
        }
    }
    result.summary = verifier.summary();
    return result;
}

// ---------------------------------------------------------------------------
// Trace construction helper
// ---------------------------------------------------------------------------

/// A minimal clock table plus event sink for the fixtures that need payloads the
/// synthetic generator does not produce (a book past capacity, an impossible
/// order lifecycle).
///
/// It mirrors `synthetic_feed.cpp`'s private `Builder` deliberately: the two are
/// small, and sharing it would couple the gate's fixtures to a generator that is
/// free to evolve. A change there cannot silently weaken a criterion here.
struct LocalTrace {
    ClockDomainRegistry clocks{};
    std::vector<EventRecord> events{};
    ClockDomainId venue{0};
    std::uint64_t sequence{1};

    /// Create the venue clock domain and anchor its calibration at the
    /// reference instant. Returns false only if the clock table rejects the
    /// domain, which a fixture would treat as a broken environment.
    bool init() {
        auto created = clocks.add("gate-venue", 10, 400);
        if (!created.has_value()) {
            return false;
        }
        venue = created.value();
        ClockDomain* clock = clocks.find(venue);
        if (clock == nullptr) {
            return false;
        }
        ClockCalibration calibration;
        calibration.id = 1;
        calibration.anchor_ticks = 0;
        calibration.anchor_ref_ns = kReferenceNs;
        calibration.drift_ppb = 0;
        calibration.uncertainty_ns = 400;
        calibration.valid_for_ns = 0;
        return clock->add_calibration(calibration) == Status::ok;
    }

    void emit(Nanoseconds at_ns, StreamId stream, SchemaId schema, std::vector<std::byte> payload,
              Quality quality = Quality::observed) {
        const ClockDomain* clock = clocks.find(venue);
        if (clock == nullptr) {
            return;
        }
        const Nanoseconds resolution = clock->resolution_ns();
        const ClockObservation observation{venue, (at_ns - kReferenceNs) / resolution, 0};
        auto interval = clock->observe(observation);
        if (!interval.has_value()) {
            return;
        }
        EventHeader header;
        header.id = events.size();
        header.stream = stream;
        header.source = 10;
        header.source_sequence = sequence;
        header.schema = schema;
        header.payload_size = static_cast<std::uint32_t>(payload.size());
        header.payload_hash = fnv1a64(payload);
        header.quality = quality;
        header.clock_domain = venue;
        header.calibration_id = 1;
        header.raw_ticks = observation.ticks;
        ++sequence;
        events.emplace_back(header, interval.value(), std::move(payload));
    }
};

/// The first instrument the trace books levels for, or 0 when it books none.
InstrumentId first_booked_instrument(const std::vector<EventRecord>& trace) {
    for (const EventRecord& record : trace) {
        auto decoded = decode_payload(record.header().schema, record.payload());
        if (!decoded.has_value()) {
            continue;
        }
        if (const auto* add = std::get_if<BookAdd>(&decoded.value())) {
            return add->instrument;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// G-01 deterministic replay
// ---------------------------------------------------------------------------

/// Two independent questions, because "deterministic" has two halves:
///
///   * the same configuration produces the same bytes (the generator is a
///     function of its inputs, not of the clock or the allocator);
///   * the same bytes replay to the same knowledge hash, state digest and
///     decision list (the engine does not depend on address ordering or map
///     iteration order).
///
/// A run that satisfied only the first would still be unusable: a capture is
/// deterministic to produce and could still replay differently on two machines.
GateResult gate_deterministic_replay() {
    GateResult result;
    result.id = GateId::deterministic_replay;

    SyntheticConfig config;
    config.seed = 20241209;
    config.events = 900;
    config.decision_every = 30;
    config.gap_every = 0;

    auto first = generate_synthetic_trace(config);
    auto second = generate_synthetic_trace(config);
    if (!first.has_value() || !second.has_value()) {
        result.evidence = "fixture generation failed";
        return result;
    }

    bool bytes_match = first.value().events.size() == second.value().events.size();
    if (bytes_match) {
        for (std::size_t index = 0; index < first.value().events.size(); ++index) {
            const EventRecord& left = first.value().events[index];
            const EventRecord& right = second.value().events[index];
            if (left.header().payload_size != right.header().payload_size ||
                left.header().payload_hash != right.header().payload_hash ||
                left.header().schema != right.header().schema ||
                left.header().source_sequence != right.header().source_sequence ||
                left.payload() != right.payload()) {
                bytes_match = false;
                break;
            }
        }
    }

    auto run_a = replay_outcome(first.value().events, first.value().clocks, OrderingPolicy::evidence_only);
    auto run_b = replay_outcome(first.value().events, first.value().clocks, OrderingPolicy::evidence_only);
    auto run_c = replay_outcome(second.value().events, second.value().clocks, OrderingPolicy::evidence_only);
    if (!run_a.has_value() || !run_b.has_value() || !run_c.has_value()) {
        result.evidence = "replay failed, which is itself a gate failure";
        return result;
    }

    const bool identical_hash = run_a.value().knowledge_hash == run_b.value().knowledge_hash &&
                                run_a.value().knowledge_hash == run_c.value().knowledge_hash;
    const bool identical_state = run_a.value().state_digest == run_b.value().state_digest &&
                                 run_a.value().state_digest == run_c.value().state_digest;
    const bool identical_decisions = run_a.value().decisions.size() == run_b.value().decisions.size() &&
                                     run_a.value().decisions.size() == run_c.value().decisions.size();

    bool identical_decision_content = identical_decisions;
    if (identical_decision_content) {
        for (std::size_t index = 0; index < run_a.value().decisions.size(); ++index) {
            const DecisionPoint& left = run_a.value().decisions[index];
            const DecisionPoint& right = run_b.value().decisions[index];
            if (left.event != right.event || left.inputs_hash != right.inputs_hash ||
                left.price != right.price || left.quantity != right.quantity) {
                identical_decision_content = false;
                break;
            }
        }
    }

    result.met = bytes_match && identical_hash && identical_state && identical_decision_content;

    std::ostringstream evidence;
    evidence << first.value().events.size() << " events regenerate "
             << (bytes_match ? "byte-identically" : "differently") << "; knowledge_hash="
             << run_a.value().knowledge_hash << " state_digest=" << run_a.value().state_digest << " over "
             << run_a.value().decisions.size() << " decisions, "
             << (identical_decision_content ? "identical" : "different") << " across 3 replays";
    result.evidence = evidence.str();
    return result;
}

// ---------------------------------------------------------------------------
// G-02 gaps and duplicates
// ---------------------------------------------------------------------------

GateResult gate_gap_and_duplicate() {
    GateResult result;
    result.id = GateId::gap_and_duplicate_detection;

    // (a) A trace with a genuinely missing sequence number. The generator skips
    // the number without renumbering later events, so this is the same hole a
    // dropped UDP message leaves.
    SyntheticConfig gap_config;
    gap_config.seed = 7001;
    gap_config.events = 500;
    gap_config.gap_every = 37;
    gap_config.decision_every = 25;
    auto gapped = generate_synthetic_trace(gap_config);
    if (!gapped.has_value()) {
        result.evidence = "gapped fixture generation failed";
        return result;
    }
    const Verification gap_run =
        verify_trace(gapped.value().events, gapped.value().clocks, OrderingPolicy::captured);

    // (b) A clean trace with a deliberate duplicate. Injecting it through the
    // scenario layer means the fault is applied by the same code path an
    // operator would use, not by hand-editing the vector.
    SyntheticConfig clean_config;
    clean_config.seed = 7002;
    clean_config.events = 500;
    clean_config.gap_every = 0;
    clean_config.decision_every = 25;
    auto clean = generate_synthetic_trace(clean_config);
    if (!clean.has_value()) {
        result.evidence = "clean fixture generation failed";
        return result;
    }

    ScenarioSpec duplicate_spec;
    duplicate_spec.name = "gate-duplicate";

    FaultSpec duplicate_fault;
    duplicate_fault.kind = FaultKind::duplicate;
    duplicate_fault.stream = kSyntheticVenueStream;
    duplicate_fault.at = 60;
    duplicate_fault.count = 1;
    duplicate_spec.faults.push_back(duplicate_fault);

    auto duplicated = apply_scenario(clean.value().events, duplicate_spec, clean.value().clocks);
    if (!duplicated.has_value()) {
        result.evidence = "scenario could not apply the duplicate fault";
        return result;
    }
    const Verification duplicate_run =
        verify_trace(duplicated.value().events, clean.value().clocks, OrderingPolicy::captured);

    // (c) The same trace with a deliberate loss. A gap detector that only fires
    // on the generator's planted hole would be tuned to its fixture; this proves
    // it fires on an injected drop as well.
    ScenarioSpec drop_spec;
    drop_spec.name = "gate-drop";
    FaultSpec drop_fault;
    drop_fault.kind = FaultKind::drop;
    drop_fault.stream = kSyntheticVenueStream;
    drop_fault.at = 90;
    drop_fault.count = 1;
    drop_spec.faults.push_back(drop_fault);

    auto dropped = apply_scenario(clean.value().events, drop_spec, clean.value().clocks);
    if (!dropped.has_value()) {
        result.evidence = "scenario could not apply the drop fault";
        return result;
    }
    const Verification drop_run =
        verify_trace(dropped.value().events, clean.value().clocks, OrderingPolicy::captured);

    const bool gap_seen = gap_run.has(ContractId::sequence_gap);
    const bool duplicate_seen = duplicate_run.has(ContractId::sequence_regression);
    const bool drop_seen = drop_run.has(ContractId::sequence_gap);
    result.met = gap_seen && duplicate_seen && drop_seen;

    std::ostringstream evidence;
    evidence << "planted gap -> " << (gap_seen ? "sequence_gap" : "NOT detected") << " (missing="
             << gap_run.summary.reducer.sequence_gaps << "); duplicated message -> "
             << (duplicate_seen ? "sequence_regression" : "NOT detected") << "; dropped message -> "
             << (drop_seen ? "sequence_gap" : "NOT detected");
    result.evidence = evidence.str();
    return result;
}

// ---------------------------------------------------------------------------
// G-03 explicit loss under overflow
// ---------------------------------------------------------------------------

/// The requirement is "no silent loss": an order book that overflows must say
/// so. The fixture books `kMaxBookLevels + 16` distinct bid prices, so at least
/// sixteen additions are refused by capacity rather than by input error.
///
/// Three things are checked, and all three matter:
///   * the contract fires (`book_overflow`), so the operator sees it;
///   * the reducer counts it (`stats.book_overflows`), so a report can total it;
///   * the book stops growing exactly at capacity, so the state is bounded
///     rather than silently dropping the far side of the ladder.
GateResult gate_explicit_loss_under_overflow() {
    GateResult result;
    result.id = GateId::explicit_loss_under_overflow;

    LocalTrace local;
    if (!local.init()) {
        result.evidence = "fixture clock table could not be built";
        return result;
    }

    constexpr InstrumentId kInstrument = 4004;
    const std::size_t levels = static_cast<std::size_t>(kMaxBookLevels) + 16;
    for (std::size_t index = 0; index < levels; ++index) {
        BookAdd add;
        add.instrument = kInstrument;
        add.side = Side::bid;
        add.price = static_cast<std::int64_t>(1000 + index);
        add.quantity = 1;
        local.emit(kReferenceNs + static_cast<Nanoseconds>(index) * 1000, kSyntheticVenueStream,
                   SchemaId::book_add, encode(add));
    }

    ReplaySession session(local.events, local.clocks);
    Verifier verifier;
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::captured;
    const ReplayReport replay = session.run(verifier, policy);
    (void)replay;

    // A second pass through the shared helper, so the finding list comes from
    // the same reduction the CLI's `verify` command uses.
    const Verification findings = verify_trace(local.events, local.clocks, OrderingPolicy::captured);
    const OrderBook* book = verifier.state().book(kInstrument);
    const std::size_t book_levels = book != nullptr ? book->level_count(Side::bid) : 0;
    const std::uint64_t overflows = verifier.state().stats().book_overflows;

    const bool marked = findings.has(ContractId::book_overflow);
    const bool counted = overflows >= 16;
    const bool bounded = book_levels == kMaxBookLevels;
    result.met = marked && counted && bounded;

    std::ostringstream evidence;
    evidence << levels << " bid levels fed into a " << kMaxBookLevels << "-level book: contract "
             << (marked ? "book_overflow fired" : "did NOT fire") << ", book_overflows=" << overflows
             << ", book kept " << book_levels << " levels";
    result.evidence = evidence.str();
    return result;
}

// ---------------------------------------------------------------------------
// G-04 strategy-visible state reconstruction
// ---------------------------------------------------------------------------

/// A sample strategy is instrumented by wrapping the reference reducer. At every
/// decision it records the state digest it can see and whether the top of book
/// is present.
///
/// The criterion is met when:
///   * the trace contains decisions (the fixture is not vacuous);
///   * every decision saw a two-sided book (a strategy acting on an empty ladder
///     would be acting on nothing);
///   * the probe's final state digest equals the verifier's (the probe and the
///     verifier agree about the state the strategy could see);
///   * two runs produce the same snapshot sequence (the instrumentation does not
///     perturb what it observes).
class StateProbe final : public ReplayTarget {
public:
    struct Snapshot {
        EventId event{0};
        std::uint64_t digest{0};
        bool book_visible{false};

        friend bool operator==(const Snapshot&, const Snapshot&) = default;
    };

    explicit StateProbe(InstrumentId instrument) : instrument_(instrument) {}

    [[nodiscard]] Status on_event(const EventView& view) override {
        if (view.header == nullptr) {
            return Status::ok;
        }
        state_.observe_delivery(*view.header);
        auto decoded = decode_payload(view.header->schema, view.payload);
        if (decoded.has_value() && !std::holds_alternative<std::monostate>(decoded.value())) {
            // A rejected payload is the verifier's finding to report; the probe
            // records what was applied and keeps going so one bad span does not
            // empty the evidence.
            (void)state_.apply(*view.header, decoded.value(), view.interval);
        }
        if (view.header->schema == SchemaId::decision) {
            const OrderBook* book = state_.book(instrument_);
            const bool visible = book != nullptr && book->best(Side::bid).has_value() &&
                                 book->best(Side::ask).has_value();
            snapshots_.push_back(Snapshot{view.header->id, state_.state_digest(), visible});
        }
        return Status::ok;
    }

    [[nodiscard]] const std::vector<Snapshot>& snapshots() const noexcept { return snapshots_; }
    [[nodiscard]] std::uint64_t state_digest() const noexcept { return state_.state_digest(); }

private:
    InstrumentId instrument_{0};
    MarketState state_{};
    std::vector<Snapshot> snapshots_{};
};

std::uint64_t verified_digest(const std::vector<EventRecord>& trace, const ClockDomainRegistry& clocks);

std::vector<StateProbe::Snapshot> probe_trace(const std::vector<EventRecord>& trace,
                                              const ClockDomainRegistry& clocks, InstrumentId instrument,
                                              std::uint64_t* final_digest) {
    StateProbe probe(instrument);
    ReplaySession session(trace, clocks);
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::captured;
    const ReplayReport replay = session.run(probe, policy);
    (void)replay;
    *final_digest = probe.state_digest();
    return probe.snapshots();
}

GateResult gate_state_reconstruction() {
    GateResult result;
    result.id = GateId::state_reconstruction;

    SyntheticConfig config;
    config.seed = 4404;
    config.events = 800;
    config.decision_every = 40;
    auto trace = generate_synthetic_trace(config);
    if (!trace.has_value()) {
        result.evidence = "fixture generation failed";
        return result;
    }
    const InstrumentId instrument = first_booked_instrument(trace.value().events);
    if (instrument == 0) {
        result.evidence = "fixture books no levels, so no decision has a visible book";
        return result;
    }

    std::uint64_t digest_a = 0;
    std::uint64_t digest_b = 0;
    const auto first = probe_trace(trace.value().events, trace.value().clocks, instrument, &digest_a);
    const auto second = probe_trace(trace.value().events, trace.value().clocks, instrument, &digest_b);

    const Verification verified =
        verify_trace(trace.value().events, trace.value().clocks, OrderingPolicy::captured);

    const bool has_decisions = !first.empty();
    bool all_visible = has_decisions;
    for (const auto& snapshot : first) {
        if (!snapshot.book_visible) {
            all_visible = false;
        }
    }
    const bool reproducible = first == second && digest_a == digest_b;
    const bool agrees_with_verifier = digest_a == verified_digest(trace.value().events, trace.value().clocks);

    result.met = has_decisions && all_visible && reproducible && agrees_with_verifier;

    std::ostringstream evidence;
    evidence << first.size() << " decisions probed; "
             << (all_visible ? "every one saw a two-sided book" : "at least one saw an incomplete book")
             << "; probe state_digest=" << digest_a << " reproduced=" << (reproducible ? "yes" : "no")
             << " verifier state_digest=" << verified_digest(trace.value().events, trace.value().clocks)
             << " agree=" << (agrees_with_verifier ? "yes" : "no");
    result.evidence = evidence.str();
    return result;
}

/// The verifier's own final state digest for a trace, computed through the
/// public path (the same one `verify` uses). Kept separate from `verify_trace`
/// because that helper intentionally discards the state.
std::uint64_t verified_digest(const std::vector<EventRecord>& trace, const ClockDomainRegistry& clocks) {
    ReplaySession session(trace, clocks);
    Verifier verifier;
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::captured;
    const ReplayReport replay = session.run(verifier, policy);
    (void)replay;
    return verifier.state().state_digest();
}

// ---------------------------------------------------------------------------
// G-05 differential implementations
// ---------------------------------------------------------------------------

/// Two independent C++ reconstructions of the same book.
///
/// The library's `OrderBook` keeps a bounded, side-split vector tuned for the
/// hot path. The gate reconstructs the same book with a `std::map` keyed by
/// (side, price) -- the obvious implementation, written differently, with no
/// capacity limit and no incremental sorting. If the two disagree on the final
/// ladder, one of them is wrong; the gate does not need to know which to fail.
///
/// Both consume the events in the *verifier's* delivery order, taken from the
/// session schedule, so the comparison is about arithmetic and bookkeeping, not
/// about ordering policy.
GateResult gate_differential_implementations() {
    GateResult result;
    result.id = GateId::differential_implementations;

    SyntheticConfig config;
    config.seed = 5505;
    config.events = 600;
    config.decision_every = 20;
    auto trace = generate_synthetic_trace(config);
    if (!trace.has_value()) {
        result.evidence = "fixture generation failed";
        return result;
    }
    const InstrumentId instrument = first_booked_instrument(trace.value().events);
    if (instrument == 0) {
        result.evidence = "fixture books no levels";
        return result;
    }

    // Reference implementation: the library reducer, through the verifier.
    ReplaySession session(trace.value().events, trace.value().clocks);
    Verifier verifier;
    ReplayPolicy policy;
    policy.ordering = OrderingPolicy::captured;
    const ReplayReport replay = session.run(verifier, policy);
    (void)replay;
    const OrderBook* reference = verifier.state().book(instrument);
    if (reference == nullptr) {
        result.evidence = "reference book missing after replay";
        return result;
    }

    // Independent implementation: a std::map ladder applied in schedule order.
    //
    // The schedule is the replay engine's own decision about delivery order, so
    // the comparison isolates the book arithmetic: both implementations see the
    // same events in the same sequence, and only their bookkeeping differs.
    std::map<std::pair<int, std::int64_t>, std::uint64_t> ladder;
    auto schedule = session.schedule(OrderingPolicy::captured);
    if (!schedule.has_value()) {
        result.evidence = "replay session could not produce a schedule";
        return result;
    }
    const std::vector<std::size_t>& order = schedule.value();
    std::uint64_t applied = 0;
    for (const std::size_t index : order) {
        const EventRecord& record = trace.value().events[index];
        auto decoded = decode_payload(record.header().schema, record.payload());
        if (!decoded.has_value()) {
            continue;
        }
        const auto side_key = [](Side side) { return side == Side::bid ? 0 : 1; };
        if (const auto* add = std::get_if<BookAdd>(&decoded.value())) {
            if (add->instrument == instrument) {
                // `BookAdd` *sets* a level, exactly like `BookUpdate`: the
                // library's `set_level` replaces the quantity and erases on zero.
                // Accumulating here would compare two different data models and
                // report a mismatch that is the gate's own bug.
                auto& slot = ladder[{side_key(add->side), add->price}];
                if (add->quantity == 0) {
                    ladder.erase({side_key(add->side), add->price});
                } else {
                    slot = add->quantity;
                }
                ++applied;
            }
        } else if (const auto* update = std::get_if<BookUpdate>(&decoded.value())) {
            if (update->instrument == instrument) {
                if (update->quantity == 0) {
                    ladder.erase({side_key(update->side), update->price});
                } else {
                    ladder[{side_key(update->side), update->price}] = update->quantity;
                }
                ++applied;
            }
        } else if (const auto* remove = std::get_if<BookDelete>(&decoded.value())) {
            if (remove->instrument == instrument) {
                ladder.erase({side_key(remove->side), remove->price});
                ++applied;
            }
        }
    }

    // Compare level sets, sorted by price. `OrderBook::levels` is best-first; the
    // map is key-ordered. Sorting both makes the comparison independent of the
    // presentation order of either implementation.
    bool agree = true;
    std::size_t compared = 0;
    for (const Side side : {Side::bid, Side::ask}) {
        const std::span<const PriceLevel> reference_levels = reference->levels(side);
        std::vector<PriceLevel> expected(reference_levels.begin(), reference_levels.end());
        std::vector<PriceLevel> actual;
        for (const auto& [key, quantity] : ladder) {
            if (key.first == (side == Side::bid ? 0 : 1)) {
                actual.push_back(PriceLevel{key.second, quantity});
            }
        }
        std::sort(expected.begin(), expected.end(),
                  [](const PriceLevel& a, const PriceLevel& b) { return a.price < b.price; });
        std::sort(actual.begin(), actual.end(),
                  [](const PriceLevel& a, const PriceLevel& b) { return a.price < b.price; });
        if (expected != actual) {
            agree = false;
        }
        compared += expected.size();
    }

    // A comparison over an empty book would pass trivially; require actual depth.
    result.met = agree && compared > 0 && applied > 0;

    std::ostringstream evidence;
    evidence << applied << " book events applied by both implementations; compared " << compared
             << " levels on instrument " << instrument << ": "
             << (agree ? "identical" : "MISMATCH");
    if (!agree) {
        evidence << " (vector-backed reference vs map-backed reconstruction)";
    }
    result.evidence = evidence.str();
    return result;
}

// ---------------------------------------------------------------------------
// G-06 curated causality and order-state violations
// ---------------------------------------------------------------------------

/// Four planted faults, four contract codes. The set is "curated" in the same
/// sense as the specification: one per class of failure the framework claims to
/// detect, not every code the contract table can emit.
///
///   * lookahead           -> future_inputs       (CF-05)
///   * clock stepping back -> a clock contract    (CF-08 family)
///   * truncated payload   -> a decode contract   (CF-09 family)
///   * fill after full fill-> order_lifecycle     (CF-03)
GateResult gate_causality_violations() {
    GateResult result;
    result.id = GateId::causality_violations;

    const auto contains_family = [](const Verification& run, ContractId contract) {
        return run.has(contract);
    };

    // (a) The planted lookahead.
    SyntheticConfig lookahead_config;
    lookahead_config.seed = 6606;
    lookahead_config.events = 400;
    lookahead_config.decision_every = 40;
    lookahead_config.plant_lookahead = true;
    auto lookahead = generate_synthetic_trace(lookahead_config);
    if (!lookahead.has_value()) {
        result.evidence = "lookahead fixture generation failed";
        return result;
    }
    const Verification lookahead_run =
        verify_trace(lookahead.value().events, lookahead.value().clocks, OrderingPolicy::captured);

    // (b) and (c): scenario-injected clock step and payload truncation.
    SyntheticConfig clean_config;
    clean_config.seed = 6607;
    clean_config.events = 400;
    clean_config.decision_every = 40;
    auto clean = generate_synthetic_trace(clean_config);
    if (!clean.has_value()) {
        result.evidence = "clean fixture generation failed";
        return result;
    }

    // Where a fault lands is a property of the trace, not a constant to guess:
    // the strategy stream carries one event every `decision_every` events, so a
    // hard-coded position ran off the end of the stream and the plant became a
    // no-op. Count the stream and aim at its middle instead.
    const auto stream_size = [](const std::vector<EventRecord>& events, StreamId stream) {
        std::size_t n = 0;
        for (const EventRecord& event : events) {
            if (event.stream() == stream) ++n;
        }
        return n;
    };
    const std::size_t strategy_events = stream_size(clean.value().events, kSyntheticStrategyStream);
    if (strategy_events < 3) {
        result.evidence = "strategy stream too small to carry a clock-step plant";
        return result;
    }

    ScenarioSpec clock_spec;
    clock_spec.name = "gate-clock-step";
    FaultSpec clock_fault;
    clock_fault.kind = FaultKind::clock_step;
    clock_fault.stream = kSyntheticStrategyStream;
    clock_fault.at = strategy_events / 2;
    clock_fault.count = 1;
    // Step the strategy clock five milliseconds backwards: a real strategy that
    // timestamps its decisions on a broken clock produces exactly this.
    clock_fault.ns = -5'000'000;
    clock_spec.faults.push_back(clock_fault);
    auto stepped = apply_scenario(clean.value().events, clock_spec, clean.value().clocks);
    if (!stepped.has_value()) {
        result.evidence = "scenario could not apply the clock step";
        return result;
    }
    // A plant that changed no event proves nothing about detection: the run
    // below would be a clean trace and "no finding" would be correct. Record
    // whether each fault actually landed, and let that gate the criterion.
    const auto planted = [](const ScenarioResult& run) {
        for (const FaultEvidence& fault : run.evidence) {
            if (fault.affected > 0) return true;
        }
        return false;
    };
    const bool clock_planted = planted(stepped.value());

    const Verification clock_run =
        verify_trace(stepped.value().events, clean.value().clocks, OrderingPolicy::captured);

    ScenarioSpec truncate_spec;
    truncate_spec.name = "gate-truncate";
    FaultSpec truncate_fault;
    truncate_fault.kind = FaultKind::truncate_payload;
    truncate_fault.stream = kSyntheticVenueStream;
    truncate_fault.at = 150;
    truncate_fault.count = 1;
    truncate_spec.faults.push_back(truncate_fault);
    auto truncated = apply_scenario(clean.value().events, truncate_spec, clean.value().clocks);
    if (!truncated.has_value()) {
        result.evidence = "scenario could not apply the truncation";
        return result;
    }
    const bool truncate_planted = planted(truncated.value());
    const Verification truncate_run =
        verify_trace(truncated.value().events, clean.value().clocks, OrderingPolicy::captured);

    // (d) An impossible order lifecycle, built payload by payload: acknowledge a
    // 10-lot, fill it in full, then fill the same order again. A registry that
    // tracks state must refuse the second fill; one that does not would report
    // twenty filled lots from a ten-lot order.
    LocalTrace local;
    if (!local.init()) {
        result.evidence = "lifecycle fixture clock table could not be built";
        return result;
    }
    constexpr InstrumentId kInstrument = 6608;
    constexpr OrderId kOrder = 9001;

    OrderNew new_order;
    new_order.order = kOrder;
    new_order.instrument = kInstrument;
    new_order.side = Side::bid;
    new_order.price = 1010;
    new_order.quantity = 10;
    local.emit(kReferenceNs, kSyntheticStrategyStream, SchemaId::order_new, encode(new_order));

    OrderAck ack;
    ack.order = kOrder;
    local.emit(kReferenceNs + 1000, kSyntheticPrivateStream, SchemaId::order_ack, encode(ack));

    OrderFill full_fill;
    full_fill.order = kOrder;
    full_fill.quantity = 10;
    full_fill.price = 1010;
    local.emit(kReferenceNs + 2000, kSyntheticPrivateStream, SchemaId::order_fill, encode(full_fill));

    OrderFill oversell = full_fill;
    oversell.quantity = 5;
    local.emit(kReferenceNs + 3000, kSyntheticPrivateStream, SchemaId::order_fill, encode(oversell));

    const Verification lifecycle_run =
        verify_trace(local.events, local.clocks, OrderingPolicy::captured);

    // The clock family and the payload family are asserted by the codes their
    // contracts declare, not by guessing at implementation detail: a clock step
    // must produce a finding whose contract name starts with "clock", and a
    // truncated payload one whose name mentions payload or decode.
    const auto any_code_containing = [](const Verification& run, std::string_view needle) {
        for (const ContractId contract : run.codes) {
            if (to_string(contract).find(needle) != std::string_view::npos) {
                return true;
            }
        }
        return false;
    };

    const bool lookahead_seen = contains_family(lookahead_run, ContractId::future_inputs);
    const bool clock_seen = any_code_containing(clock_run, "clock");
    const bool payload_seen =
        any_code_containing(truncate_run, "payload") || any_code_containing(truncate_run, "decode");
    const bool lifecycle_seen = contains_family(lifecycle_run, ContractId::order_lifecycle);

    // Detection only counts when the damage was really there to detect.
    result.met = lookahead_seen && clock_planted && clock_seen && truncate_planted && payload_seen &&
                 lifecycle_seen;

    std::ostringstream evidence;
    evidence << "lookahead -> " << (lookahead_seen ? "future_inputs" : "NOT detected")
             << " [" << lookahead_run.codes_text() << "]; clock step -> "
             << (clock_seen ? "detected" : "NOT detected") << " [" << clock_run.codes_text() << "]"
             << ", plant " << (clock_planted ? "landed" : "changed no event")
             << " at strategy position " << clock_fault.at << " of " << strategy_events
             << "; truncated payload -> " << (payload_seen ? "detected" : "NOT detected") << " ["
             << truncate_run.codes_text() << "], plant "
             << (truncate_planted ? "landed" : "changed no event") << "; fill past full -> "
             << (lifecycle_seen ? "order_lifecycle" : "NOT detected") << " ["
             << lifecycle_run.codes_text() << "]";
    result.evidence = evidence.str();
    return result;
}

// ---------------------------------------------------------------------------
// G-07 reproducible experiment manifest
// ---------------------------------------------------------------------------

/// A lab experiment is run twice from the same in-memory specification. The
/// criterion is met when the two manifests fingerprint identically and the
/// manifest carries the declared assumptions of every variant -- an experiment
/// whose manifest omits the queue model is not reproducible, it is a rumour with
/// a timestamp.
GateResult gate_experiment_manifest() {
    GateResult result;
    result.id = GateId::experiment_manifest;

    SyntheticConfig config;
    config.seed = 7707;
    config.events = 600;
    config.decision_every = 60;
    auto trace = generate_synthetic_trace(config);
    if (!trace.has_value()) {
        result.evidence = "fixture generation failed";
        return result;
    }

    LabSpec spec;
    spec.name = "gate-lab";
    spec.variants.push_back(VariantSpec{"baseline"});
    VariantSpec latency_variant{"latency-5us"};
    latency_variant.latency = 5000;
    spec.variants.push_back(latency_variant);
    VariantSpec pessimistic{"pessimistic-queue"};
    pessimistic.queue = LabQueueModel::pessimistic;
    pessimistic.queue_ahead = 100;
    pessimistic.traded = 300;
    spec.variants.push_back(pessimistic);

    auto first = run_lab(trace.value().events, trace.value().clocks, spec);
    auto second = run_lab(trace.value().events, trace.value().clocks, spec);
    if (!first.has_value() || !second.has_value()) {
        result.evidence = "lab run failed, which is itself a gate failure";
        return result;
    }

    const Manifest first_manifest = lab_manifest(first.value());
    const Manifest second_manifest = lab_manifest(second.value());
    const std::string first_fingerprint = first_manifest.fingerprint();
    const std::string second_fingerprint = second_manifest.fingerprint();

    const std::string rendered = first_manifest.serialize();
    const bool assumptions_present = rendered.find("variant.0.queue") != std::string::npos &&
                                     rendered.find("variant.2.queue") != std::string::npos &&
                                     rendered.find("variant.2.latency_ns") != std::string::npos &&
                                     rendered.find("variant.2.twin_seed") != std::string::npos;
    const bool semantics_preserved = first.value().semantics_preserved;
    const bool reproducible = first_fingerprint == second_fingerprint;

    result.met = reproducible && assumptions_present && semantics_preserved;

    std::ostringstream evidence;
    evidence << spec.variants.size() << " variants; manifest fingerprint " << first_fingerprint
             << (reproducible ? " reproduced" : " DIFFERED") << " on the second run; declared assumptions "
             << (assumptions_present ? "present" : "MISSING") << "; semantics_preserved="
             << (semantics_preserved ? "true" : "false");
    result.evidence = evidence.str();
    return result;
}

// ---------------------------------------------------------------------------
// G-08 documented capture overhead
// ---------------------------------------------------------------------------

/// This criterion is about *evidence produced elsewhere*. The gate cannot measure
/// a second machine's overhead from inside this process, so it verifies the
/// documentation's structure and says so.
///
/// Rule, documented in doc/how-to/run-the-acceptance-gate.md so an author can
/// satisfy it deliberately: every reference run in `doc/benchmarks.md` opens with
/// a line beginning `machine:` naming the hardware and toolchain profile. The
/// criterion counts those lines.
GateResult gate_documented_overhead(const GateConfig& config) {
    GateResult result;
    result.id = GateId::documented_overhead;

    const std::filesystem::path path = config.repository_root / "doc" / "benchmarks.md";
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        result.evidence = "cannot read " + path.string() +
                          ": the capture-overhead evidence is a document, and the document is missing";
        return result;
    }

    std::vector<std::string> machines;
    std::string line;
    while (std::getline(input, line)) {
        const std::size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos) {
            continue;
        }
        if (line.compare(first, 8, "machine:") == 0) {
            std::string description = line.substr(first + 8);
            const std::size_t text = description.find_first_not_of(" \t");
            description = text == std::string::npos ? std::string{} : description.substr(text);
            machines.push_back(std::move(description));
        }
    }

    const std::size_t required = config.required_benchmark_configurations;
    result.met = machines.size() >= required;

    std::ostringstream evidence;
    evidence << machines.size() << " documented hardware configuration(s) in " << path.string()
             << " (rule: one 'machine:' line per reference run), " << required << " required";
    if (!machines.empty()) {
        evidence << ": ";
        for (std::size_t index = 0; index < machines.size(); ++index) {
            if (index != 0) {
                evidence << "; ";
            }
            evidence << machines[index];
        }
    }
    if (!result.met) {
        evidence << " -- this verifies documentation only; it does not re-measure any machine";
    }
    result.evidence = evidence.str();
    return result;
}

// ---------------------------------------------------------------------------
// G-09 observed / reconstructed / modelled separation
// ---------------------------------------------------------------------------

/// Three provenance classes must be distinguishable at every boundary where a
/// number is produced:
///
///   * the twin's fills are `modelled` and say which models produced them;
///   * the lab carries that label into its execution totals;
///   * an event's header maps to the class its quality implies (a captured event
///     is observed evidence; a simulated one is modelled).
///
/// A system that mixed these would let a counterfactual fill be quoted as a
/// measurement, which is the single most damaging failure mode in this domain.
GateResult gate_outcome_separation() {
    GateResult result;
    result.id = GateId::outcome_separation;

    TwinConfig twin_config;
    twin_config.latency = std::make_shared<FixedLatency>(250000);
    twin_config.queue = std::make_shared<PriceTimeQueueModel>();
    ExecutionTwin twin(twin_config);
    const TwinFill fill = twin.evaluate(100, 300, 50);

    const bool twin_labelled =
        fill.outcome == OutcomeClass::modelled && fill.label.rfind("modelled:", 0) == 0;

    SyntheticConfig config;
    config.seed = 9909;
    config.events = 300;
    config.decision_every = 60;
    auto trace = generate_synthetic_trace(config);
    if (!trace.has_value()) {
        result.evidence = "fixture generation failed";
        return result;
    }

    LabSpec spec;
    spec.name = "gate-separation";
    spec.variants.push_back(VariantSpec{"baseline"});
    auto lab = run_lab(trace.value().events, trace.value().clocks, spec);
    if (!lab.has_value()) {
        result.evidence = "lab run failed";
        return result;
    }
    const bool lab_labelled = !lab.value().variants.empty() &&
                              lab.value().variants.front().execution.label.rfind("modelled:", 0) == 0;

    // Header quality -> evidence class. The captured trace's events were emitted
    // as observed; the same header marked synthetic must map to modelled.
    bool captured_is_observed = false;
    bool synthetic_is_modelled = false;
    for (const EventRecord& record : trace.value().events) {
        if (record.header().schema == SchemaId::book_add) {
            EventHeader copy = record.header();
            captured_is_observed = evidence_class_of(copy) == EvidenceClass::observed;
            copy.quality = Quality::synthetic;
            synthetic_is_modelled = evidence_class_of(copy) == EvidenceClass::modelled;
            break;
        }
    }

    const bool classes_distinct = to_string(OutcomeClass::observed) != to_string(OutcomeClass::modelled) &&
                                  to_string(OutcomeClass::reconstructed) != to_string(OutcomeClass::modelled);

    result.met = twin_labelled && lab_labelled && captured_is_observed && synthetic_is_modelled &&
                 classes_distinct;

    std::ostringstream evidence;
    evidence << "twin fill label '" << fill.label << "' (filled=" << fill.filled << "/50); lab execution label '"
             << (lab.value().variants.empty() ? std::string{} : lab.value().variants.front().execution.label)
             << "'; captured header -> "
             << (captured_is_observed ? "observed" : "NOT observed") << ", synthetic header -> "
             << (synthetic_is_modelled ? "modelled" : "NOT modelled") << "; outcome classes "
             << (classes_distinct ? "distinct" : "COLLIDE");
    result.evidence = evidence.str();
    return result;
}

// ---------------------------------------------------------------------------
// G-10 no Python dependency
// ---------------------------------------------------------------------------

/// Scans the source tree for Python artefacts and the build entry points for a
/// Python invocation. The build files exist precisely so that the runtime path
/// is describable in one place; checking both the code and the build is what
/// makes the claim "no Python in the runtime path" verifiable rather than
/// aspirational.
GateResult gate_no_python_dependency(const GateConfig& config) {
    GateResult result;
    result.id = GateId::no_python_dependency;

    std::error_code error;
    if (!std::filesystem::exists(config.repository_root, error)) {
        result.evidence = "repository root " + config.repository_root.string() + " does not exist";
        return result;
    }

    std::vector<std::string> python_files;
    const auto options = std::filesystem::directory_options::skip_permission_denied;
    for (std::filesystem::recursive_directory_iterator it(config.repository_root, options, error), end;
         !error && it != end; it.increment(error)) {
        const std::filesystem::path& path = it->path();
        if (it->is_directory(error)) {
            if (is_skipped_directory(path.filename().string())) {
                it.disable_recursion_pending();
            }
            continue;
        }
        const std::string name = path.filename().string();
        if (is_python_suffix(name)) {
            python_files.push_back(std::filesystem::relative(path, config.repository_root, error).string());
        }
    }

    // Build entry points: the top-level build files and every CI workflow.
    std::vector<std::filesystem::path> build_files{config.repository_root / "CMakeLists.txt",
                                                   config.repository_root / "Makefile"};
    const std::filesystem::path workflows = config.repository_root / ".github" / "workflows";
    if (std::filesystem::is_directory(workflows, error)) {
        for (std::filesystem::directory_iterator it(workflows, error), end; !error && it != end;
             it.increment(error)) {
            if (it->is_regular_file(error)) {
                build_files.push_back(it->path());
            }
        }
    }

    std::vector<std::string> python_references;
    for (const std::filesystem::path& path : build_files) {
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            continue;
        }
        std::string line;
        std::uint64_t line_number = 0;
        while (std::getline(input, line)) {
            ++line_number;
            std::string lowered;
            lowered.reserve(line.size());
            for (const char character : line) {
                lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
            }
            if (lowered.find("python") != std::string::npos) {
                python_references.push_back(
                    std::filesystem::relative(path, config.repository_root, error).string() + ":" +
                    std::to_string(line_number));
            }
        }
    }

    std::sort(python_files.begin(), python_files.end());
    std::sort(python_references.begin(), python_references.end());
    result.met = python_files.empty() && python_references.empty();

    std::ostringstream evidence;
    evidence << "scanned " << config.repository_root.string() << ": " << python_files.size()
             << " Python source artefact(s), " << python_references.size() << " Python reference(s) in "
             << build_files.size() << " build file(s)";
    if (!python_files.empty()) {
        evidence << "; files: ";
        for (std::size_t index = 0; index < python_files.size() && index < 5; ++index) {
            if (index != 0) {
                evidence << ", ";
            }
            evidence << python_files[index];
        }
        if (python_files.size() > 5) {
            evidence << ", ...";
        }
    }
    if (!python_references.empty()) {
        evidence << "; references: ";
        for (std::size_t index = 0; index < python_references.size() && index < 5; ++index) {
            if (index != 0) {
                evidence << ", ";
            }
            evidence << python_references[index];
        }
    }
    result.evidence = evidence.str();
    return result;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public surface
// ---------------------------------------------------------------------------

std::string_view to_string(GateId id) noexcept {
    switch (id) {
        case GateId::deterministic_replay:
            return "G-01";
        case GateId::gap_and_duplicate_detection:
            return "G-02";
        case GateId::explicit_loss_under_overflow:
            return "G-03";
        case GateId::state_reconstruction:
            return "G-04";
        case GateId::differential_implementations:
            return "G-05";
        case GateId::causality_violations:
            return "G-06";
        case GateId::experiment_manifest:
            return "G-07";
        case GateId::documented_overhead:
            return "G-08";
        case GateId::outcome_separation:
            return "G-09";
        case GateId::no_python_dependency:
            return "G-10";
    }
    return "G-??";
}

std::string_view gate_requirement(GateId id) noexcept {
    switch (id) {
        case GateId::deterministic_replay:
            return "deterministic replay of a fully specified trace";
        case GateId::gap_and_duplicate_detection:
            return "correct identification of injected sequence gaps and duplicates";
        case GateId::explicit_loss_under_overflow:
            return "no silent loss under queue or book overflow: the loss is marked";
        case GateId::state_reconstruction:
            return "strategy-visible state reconstruction for an instrumented sample strategy";
        case GateId::differential_implementations:
            return "differential comparison of two independent C++ implementations";
        case GateId::causality_violations:
            return "detection of the curated set of causality and order-state violations";
        case GateId::experiment_manifest:
            return "reproducible experiment manifest for every lab run";
        case GateId::documented_overhead:
            return "documented capture overhead across at least two hardware configurations";
        case GateId::outcome_separation:
            return "clear separation of observed, reconstructed and modelled outcomes";
        case GateId::no_python_dependency:
            return "no Python dependency anywhere in the runtime or build path";
    }
    return "unknown criterion";
}

Result<GateReport> run_acceptance_gate(const GateConfig& config) {
    GateReport report;
    report.results.reserve(kAcceptanceGateCount);

    const auto push = [&report](GateResult result) {
        result.code = std::string(to_string(result.id));
        result.requirement = std::string(gate_requirement(result.id));
        report.results.push_back(std::move(result));
    };

    // Order follows the design document so a reader can check the report against
    // the specification line by line.
    push(gate_deterministic_replay());
    push(gate_gap_and_duplicate());
    push(gate_explicit_loss_under_overflow());
    push(gate_state_reconstruction());
    push(gate_differential_implementations());
    push(gate_causality_violations());
    push(gate_experiment_manifest());
    push(gate_documented_overhead(config));
    push(gate_outcome_separation());
    push(gate_no_python_dependency(config));

    // A report whose size disagrees with the declared count is a bug in this
    // file, not a verdict: refuse to publish it rather than let a missing
    // criterion read as a pass.
    if (report.results.size() != kAcceptanceGateCount) {
        return Error{Status::internal, "acceptance gate ran the wrong number of criteria"};
    }

    report.met_count = 0;
    for (const GateResult& result : report.results) {
        if (result.met) {
            ++report.met_count;
        }
    }
    report.all_met = report.met_count == report.results.size();

    std::ostringstream summary;
    summary << report.met_count << " of " << report.results.size() << " acceptance criteria met";
    if (!report.all_met) {
        summary << "; unmet:";
        bool first = true;
        for (const GateResult& result : report.results) {
            if (!result.met) {
                summary << (first ? " " : ", ") << result.code;
                first = false;
            }
        }
    }
    report.summary = summary.str();
    return report;
}

std::string render_gate_report(const GateReport& report) {
    std::ostringstream out;
    out << "CHRONOS acceptance gate (design document section 16.4)\n";
    out << "criteria: " << report.results.size() << "  met: " << report.met_count << "\n\n";

    for (const GateResult& result : report.results) {
        out << '[' << (result.met ? "met  " : "UNMET") << "] " << result.code << ' '
            << result.requirement << '\n';
        out << "         evidence: " << result.evidence << '\n';
    }

    out << '\n' << report.summary << '\n';
    return out.str();
}

Manifest gate_manifest(const GateReport& report) {
    Manifest manifest;
    manifest.set("chronos.version", std::string(library_version()));
    manifest.set("ledger.format_version", std::to_string(kLedgerFormatVersion));

    manifest.set("gate.total", std::to_string(report.results.size()));
    manifest.set("gate.met_count", std::to_string(report.met_count));
    manifest.set("gate.all_met", report.all_met ? "true" : "false");

    for (std::size_t index = 0; index < report.results.size(); ++index) {
        const GateResult& result = report.results[index];
        const std::string prefix = "gate." + std::to_string(index) + ".";
        manifest.set(prefix + "id", result.code);
        manifest.set(prefix + "requirement", result.requirement);
        manifest.set(prefix + "met", result.met ? "true" : "false");
        manifest.set(prefix + "evidence", result.evidence);
    }
    return manifest;
}

}  // namespace chronos
