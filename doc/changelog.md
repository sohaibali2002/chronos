# Changelog

The full, human-readable changelog lives at the repository root in
`CHANGELOG.md`.

## Unreleased

- `invariance/invariance.hpp` and `chronos invariance FILE [--variants N]`:
  replay a trace under several admissible orderings and compare decisions.
  Variants are legal linear extensions (deterministic rotation of the ready-set
  rank); decisions are compared on payload, the strategy's `inputs_hash`, the
  replay's `inputs_digest`/`inputs_count` and dispatch position, plus the final
  state digest. Exit 6 on divergence, 0 on agreement; a non-exhaustive sample
  says it is a sample (4 new tests, suite total 196); see
  [Check decision invariance](how-to/check-decision-invariance.md).
- Tie accounting: `CausalSchedule::last_basis()` names the reason for each
  delivery (`only_choice`, `proven_edge`, `primary_stamp`, `secondary_stamp`,
  `lower_id`), `last_runner_up()` names the event that lost, and
  `ReplayReport::ties` aggregates the five counters with up to 64 examples.
  `chronos replay` prints `tie reasons:` in the same units (3 new tests, suite
  total 192).
- `causal/schedule.hpp`: incremental scheduler over the proof graph.
  `CausalSchedule` releases an event only when every parent has been delivered,
  reports the ready set (`width()`, `ready()`), and lets callers take any member
  of it (`take(rank)`) — the basis for legal linear extensions rather than
  invented orders. Tie-breaks `evidence` (identical to `topological_order()`),
  `earliest` and `capture` only choose among legal events. `ReplayReport` gains
  `proven_pairs`, `assumed_pairs`, `choice_points` and `max_choice_width`;
  `ReplayPolicy::require_proven_order` (CLI `replay --require-proven-order`)
  stops at the first assumed pair with `Status::indeterminate`, exit 6, before
  that event is dispatched. `conservative` now resolves ties among legal choices
  instead of sorting by timestamp, which could deliver a fill before its
  submission. 6 new tests (suite total 189); see
  [Require a proven order](how-to/require-proven-order.md).
- `causal/dependencies.hpp`: dependency construction is now two-pass. Pass 1
  indexes event ids, `(stream, sequence)` pairs and order submissions; pass 2
  emits edges from those indexes, so a fill or acknowledgement that appears
  *before* its submission in capture order still gets its edge — the case the
  previous single pass lost, leaving the scheduler able to deliver an ack before
  the order it acknowledges. `DependencyReport` splits edges by evidence
  (`sequence_edges`, `semantic_edges`) and counts `missing_origins`,
  `duplicate_submissions`, `duplicate_sequences` and `sequence_holes`, retaining
  up to 256 examples with exact counters beyond that. Sequence gaps break the
  chain and are now reported. A repeated event id and a cycle between sequence
  and semantic evidence are hard errors. `chronos inspect` prints the split and
  the defect counts (also in `--json`), and `ReplaySession::dependency_report()`
  exposes them to library callers. 8 new tests (suite total 183); see
  [Inspect a trace](how-to/inspect-a-trace.md) and
  [API reference](reference/api.md).
- `chronos ingest --adapter itch|fix --input FILE`: real-data adapters beside the
  synthetic generator. ITCH 5.0 (`A`,`F`,`E`,`C`,`X`,`D`,`P`,`U`) is aggregated
  into price levels — a declared projection, since the tape is order-level — and
  emits one event per level change plus trade prints; MoldUDP64 framing supplies
  real sequence numbers, and the plain format is reported as having none. FIX 4.4
  validates BodyLength, CheckSum and duplicate tags per message, converts decimal
  prices exactly or rejects the message, and skips Rejected/CancelPending/
  Replaced/Expired reports instead of inventing a lifecycle event. Every record
  is accounted for as emitted, skipped or rejected, and the two adapters keep
  `records_seen + extra_events == events + skipped + rejected`. 45 new tests
  (suite total 175); see
  [Ingest a real capture](how-to/ingest-real-data.md).
- `chronos gate --root DIR [--json] [--manifest FILE]`: section 16.4 of the
  design document as ten executable criteria with the evidence behind each
  verdict. Exit 5 when any criterion is unmet, 1 when the gate itself cannot run.
  A criterion with no evidence to read is unmet, never a silent pass; `G-06`
  additionally requires that a planted fault actually changed an event. `G-08`
  reads one `machine:` line per reference run from `doc/benchmarks.md` and is
  open until a second hardware configuration is measured. See
  [Run the acceptance gate](how-to/run-the-acceptance-gate.md).
- `chronos lab FILE --spec FILE`: one trace replayed under several declared
  variants (ordering, modelled latency, queue model with declared queue-ahead and
  traded volume, price/quantity tolerances), each classified against the baseline
  as `identical`, `timing_only`, `within_tolerance`, `input_divergence`,
  `decision_divergence`, `confounded` or `cardinality_divergence`. Exit 5 when a
  variant does not preserve semantics. `--manifest` writes an experiment manifest
  recording every assumption. See
  [Run a counterfactual lab](how-to/run-a-counterfactual-lab.md) and the
  [lab file reference](reference/lab-file.md).
- `chronos scenario BASE --spec FILE --out FILE`: deterministic fault injection
  (`drop`, `duplicate`, `delay`, `promote`, `reorder`, `clock_step`,
  `truncate_payload`) with recorded evidence, verified in capture order against
  the scenario's `expect` lines. See [Inject faults](how-to/inject-faults.md).
- Fifty-one new tests in this cycle (22 lab, 16 scenario, 13 gate), bringing the
  suite to 130.

## 0.1.0

Initial C++20 release.

- Binary ledger format 1: append-only segments, CRC-32 per block, clock table,
  index and footer.
- Interval-typed timestamps with per-domain calibration, including a
  `long double` fallback where `__int128` is unavailable.
- Causal graph with cycle detection and a bulk construction path.
- Replay with `captured`, `evidence_only` and `conservative` ordering policies.
- Nine temporal contracts (CF-01 … CF-09) driving exit codes 5 and 6.
- Run manifests with a stable fingerprint, replay and comparison.
- Latency autopsy over causally linked pairs, reported as interval bounds.
- CLI `chronos` with `ingest`, `inspect`, `replay`, `verify`, `compare`,
  `autopsy`, `manifest` and `version`.
- 79 unit tests, an example program and micro-benchmarks.
