# API reference

Header-only interfaces for embedding CHRONOS in a trading system. Every entry
point returns `Status` or `Result<T>`; nothing throws and nothing allocates on a
hot path after first use unless stated.

## `core/result.hpp`

```cpp
enum class Status : std::uint16_t {
  ok, invalid_argument, out_of_range, not_found, duplicate, corrupt_data,
  io_error, unsupported, cycle_detected, contract_violation, indeterminate,
  buffer_full, conflict, internal
};
std::string_view to_string(Status) noexcept;

struct Error { Status status; std::string detail; };

template <class T> class [[nodiscard]] Result {
  explicit operator bool() const noexcept;
  T& value() &; const T& value() const&;
  const Error& error() const;
};

template <class T> Result<T> ok(T value);
template <class T> Result<T> fail(Status, std::string_view detail = {});
```

`Result<T>` is a value-or-error sum type. `CHRONOS_TRY(var_decl, expr)` binds
the value of `expr` and returns its error from the enclosing function on
failure; use it instead of writing the same three-line check at every call
site.

## `time/interval.hpp`

```cpp
struct TimeInterval {
  Nanoseconds earliest;   // inclusive lower bound
  Nanoseconds latest;     // inclusive upper bound
  bool empty() const noexcept;
  bool operator<(const TimeInterval&) const noexcept;   // strict, by latest
};
bool total_order_less(const TimeInterval&, const TimeInterval&) noexcept;
```

An interval is the claim "the true instant lies in [earliest, latest]". Two
intervals overlap when the evidence cannot order them; `total_order_less`
imposes a deterministic tie-break so sorting is stable across runs.

## `core/clock.hpp` (via `time/clock.hpp`)

```cpp
class ClockDomain { /* id, name, resolution, base uncertainty, calibrations */ };
class ClockDomainRegistry {
  Result<ClockDomainId> add(std::string name, Nanoseconds resolution_ns,
                            Nanoseconds base_uncertainty_ns);
  const ClockDomain* find(ClockDomainId) const noexcept;
  Result<TimeInterval> interval_of(const ClockObservation&) const;
};
```

`to_interval` widens by the domain's resolution and base uncertainty and
applies the calibration valid at that tick. Calibration history is retained;
an old event is interpreted with the calibration that existed then, not the
latest one.

## `event/event.hpp`, `event/payload.hpp`

```cpp
enum class SchemaId : std::uint32_t { none = 0, book_add, book_update, ... };
struct EventHeader { EventId id; StreamId stream; ... TimeInterval time; };
struct EventRecord { EventHeader header; ByteSpan payload; };
struct EventView  { const EventHeader* header; ByteSpan payload; };
```

`EventView` is what a replay target receives: a borrowed view valid only for
the duration of the call. Copy it if you need it longer.

## `causal/graph.hpp`

```cpp
enum class CausalRelation { happened_before, concurrent, unknown };
class CausalGraph {
  Result<EventId> add_event(EventId);
  Result<void> add_edge(EventId from, EventId to);   // checks for cycles
  void add_edge_unchecked(EventId from, EventId to); // bulk build, verify later
  Result<std::vector<EventId>> find_cycle() const;
  bool acyclic() const noexcept;
};
```

`add_edge_unchecked` exists because cycle checking per edge is O(V·E). The bulk
path builds the graph, then calls `find_cycle()` once; a cycle is reported as
the list of event ids on it, not as internal indices.

## `state/market.hpp`

```cpp
struct ReducerStats { /* applied, dropped, gaps */ };
class MarketState {
  Status apply(const EventView&);
  void observe_delivery(...);            // sequence accounting for every event
  std::uint64_t digest() const noexcept;
  const OrderBook& book() const noexcept;
};
```

`MarketState` is where contracts get their facts. A gap is tracked as a set of
hole ranges per stream, so `missing_messages()` does not depend on the order in
which deliveries arrive.

## `replay/session.hpp`

```cpp
enum class OrderingPolicy { captured, evidence_only, conservative };
bool parse_ordering_policy(std::string_view, OrderingPolicy&) noexcept;

class ReplayTarget { virtual Status on_event(const EventView&) = 0; };
struct ReplayReport { /* dispatched, decisions, ties, holes, digests */ };

class ReplaySession {
  ReplaySession(const std::vector<EventRecord>&, ReplayPolicy, ReplayTarget&);
  Result<ReplayReport> run();
};
Result<CausalGraph> build_trace_graph(const std::vector<EventRecord>&);
```

One session, one target. The session owns scheduling and the visibility
frontier; the target owns semantics. This split is why `verify`, `compare` and
the execution twin all see exactly the same delivery order.

## `verify/contract.hpp`

```cpp
enum class ContractId : std::uint8_t { sequence_gap, ... };
enum class Severity : std::uint8_t { info, warning, violation };
struct Violation { ContractId; Severity; EventId event; StreamId stream;
                   Nanoseconds at_ns; std::string detail; };
struct ContractOptions { Nanoseconds max_staleness_ns{250'000}; ... };
class Verifier final : public ReplayTarget { ... };
```

See [Contract reference](contracts.md) for the nine codes and defaults.

## `experiment/compare.hpp`

```cpp
struct DecisionPoint { EventId event; TimeInterval time; Action action; ... };
struct RunOutcome   { std::vector<DecisionPoint> decisions; std::uint64_t knowledge_hash; };
Result<RunOutcome> replay_outcome(const std::vector<EventRecord>&, OrderingPolicy);
CompareReport compare_runs(const RunOutcome&, const RunOutcome&);
std::string render_comparison(const CompareReport&);
```

`compare_runs` is pure: no I/O, no clock, same two inputs give the same report.

## `execution/twin.hpp`

```cpp
enum class OutcomeClass { observed, reconstructed, modelled };
class LatencyModel  { virtual Nanoseconds sample(...) = 0; };
class QueueModel    { virtual ... };
class ExecutionTwin { /* combine models, tag every fill with an OutcomeClass */ };
```

Every simulated fill is labelled `modelled` and never re-enters verification as
evidence.

## `lab/lab.hpp`

```cpp
struct VariantSpec { std::string name; OrderingPolicy ordering; Nanoseconds latency;
                     LabQueueModel queue; std::uint64_t twin_seed;
                     std::uint64_t queue_ahead, traded;
                     std::int64_t price_tolerance; std::uint64_t quantity_tolerance; };
struct LabSpec     { std::string name; std::uint64_t seed; std::vector<VariantSpec> variants; };
enum class LabVerdict { identical, timing_only, within_tolerance, input_divergence,
                        decision_divergence, confounded, cardinality_divergence };

Result<LabSpec>   parse_lab(std::string_view text);
Result<LabSpec>   load_lab(const std::filesystem::path& path);
Result<LabReport> run_lab(const std::vector<EventRecord>&, const ClockDomainRegistry&,
                          const LabSpec& spec);
std::string render_lab_report(const LabReport&);
Manifest    lab_manifest(const LabReport&);
bool        preserves_semantics(LabVerdict) noexcept;   // identical, timing_only, within_tolerance
```

`variants.front()` is the baseline. `ordering` is the only directive that can
change which decisions a replay reaches; `latency`, `queue`, `queue_ahead` and
`traded` feed the twin and change only the modelled fill. `run_lab` builds a
fresh `ExecutionTwin` per variant, so a variant's fills do not depend on which
variants were declared before it. The trace is taken by const reference and never
modified.

`parse_lab` is bounded (`kMaxLabVariants` 16, `kMaxLabBytes` 64 KiB,
`kMaxLabLineBytes` 512) and reports every failure as
`Status::invalid_argument` with the 1-based line number in the detail.

## `profiling/histogram.hpp`

```cpp
class Histogram {
  explicit Histogram(std::uint32_t significant_bits = 7);
  void record(std::uint64_t value) noexcept;
  std::uint64_t percentile(double p) const noexcept;  // 0..100, nearest rank
  double percentile_rank(std::uint64_t value) const noexcept;
  void merge(const Histogram&);
  std::string summary() const;
};
```

Fixed-size bucket allocation at construction; `record` is allocation-free.

## `adapters/synthetic_feed.hpp`

```cpp
struct SyntheticConfig { /* events, seed, gap_every, plant_lookahead */ };
struct SyntheticTrace  { std::vector<EventRecord> events; std::uint64_t fingerprint; };
Result<SyntheticTrace> generate_synthetic_trace(const SyntheticConfig&);
Status write_synthetic_segment(const SyntheticConfig&, /* out path */);
```

The adapter is the reference implementation of writing an event stream; copy
its shape for a real feed handler.

## Determinism contract

For a fixed input trace and ordering policy, every one of these APIs returns
bit-identical results across runs and platforms: state digest, knowledge hash,
manifest fingerprint, comparison report. Nothing reads the wall clock unless
you pass it in. `std::sort` appears nowhere on data whose key can tie without a
tie-break.
