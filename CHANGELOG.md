# Changelog

All notable changes to CHRONOS are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Removed

- **All Python from the repository.** The earlier `chronofence` prototype
  (`src/chronofence/`, `docs/`, `tools/`), its `pyproject.toml`, its pytest suite
  and its example script are gone, superseded by the C++ implementation.
- **Python documentation tooling.** `mkdocs.yml`, `requirements-docs.txt`,
  `scripts/check_links.py` and the generated `site/` tree were removed, along
  with the `docs` and `links` make targets and the CI `docs` job. The
  documentation under `doc/` is unchanged and now read as plain Markdown.

### Added

- **`invariance/invariance.hpp` — do the decisions depend on the order?**
  `check_invariance()` replays a session under several admissible orderings and
  compares the decisions each produced. `chronos invariance FILE [--variants N]`
  prints the verdict, the variants run, the baseline decision count and one line
  per divergent variant; exit 6 when any variant diverges, 0 when all agree.
  - Variants are legal linear extensions from the same incremental scheduler:
    variant 0 takes the tie-break's choice, variant `k` rotates rank by
    `(k + position) % width`. The sample is deterministic; it is *not*
    exhaustive unless the graph admits one order, which the report marks.
  - A decision signature covers payload, the strategy's own `inputs_hash`, the
    replay's `inputs_digest`/`inputs_count` of events delivered before it, and
    its dispatch position, so a decision reached with a larger visible book is a
    divergence. Final state digests are compared as well.
  - `--variants 1` cannot find a divergence, and the output says so instead of
    claiming invariance.
  - 4 new tests (suite total 196): the single-order chain (invariant and
    exhaustive), a decision concurrent with its inputs (varies, with the
    `inputs_count` reason), the honest labelling of a one-variant sample, and
    determinism of variant generation.
- **Tie accounting — why a choice went the way it did.**
  `CausalSchedule::last_basis()` classifies each delivery: `only_choice` (one
  legal event), `proven_edge` (an edge decided, others were legal),
  `primary_stamp` / `secondary_stamp` (which tie-break field decided), and
  `lower_id` (ids alone separated the events). `last_runner_up()` names the
  event that lost. `ReplayReport::ties` aggregates the five counters, keeps 64
  examples, and `chronos replay` prints a `tie reasons:` line (also exported as
  `ties_by_edge`, `ties_by_primary_stamp`, `ties_by_secondary_stamp`,
  `ties_by_id`).
  - The five counters always sum to `events_dispatched`, which the tests assert.
  - 3 new tests (suite total 192): the basis for two identically-stamped events,
    `conservative` refusing to deliver a fill before its submission, and
    determinism across two independent sessions.
- **`causal/schedule.hpp` — an incremental scheduler that cannot break an edge.**
  `CausalSchedule` releases a node exactly when its last parent has been
  delivered, exposes the ready set at every step, and lets a caller take any
  element of it. `evidence`, `earliest` and `capture` tie-breaks choose among
  *legal* events only; `evidence` reproduces `topological_order()` exactly, so
  existing replays keep their order.
  - `ReplayReport` now publishes `proven_pairs`, `assumed_pairs`,
    `choice_points` and `max_choice_width`. "Proven" means a direct edge, which
    understates proof (a longer path also proves order) but never overstates it.
  - `ReplayPolicy::require_proven_order` and `chronos replay
    --require-proven-order` stop at the first assumed pair with
    `Status::indeterminate` (exit 6) *before* dispatching the ambiguous event, so
    the reported state depends on proven order only. The reason names both event
    ids.
  - Fixed the "no previous event" sentinel: it used id 0, which is a real id in
    zero-based captures, so the second delivery of such a trace reported no
    proven edge at all.
  - `conservative` now resolves ties among legal choices instead of sorting by
    timestamp. The old policy could deliver a fill before its submission when
    the two clocks disagreed -- a sort is not a schedule.
  - 6 new tests (suite total 189): chain width and proofs, ready-set ranks, an
    edge that outranks an earlier timestamp, strict stop, the proven/assumed
    account, and the fully proven chain.
- **`causal/dependencies.hpp` — proven dependencies, built in two passes.**
  `build_dependency_graph()` indexes the trace (event ids, `(stream, sequence)`,
  order submissions) before emitting any edge, so a reference to an order that
  the recorder wrote down *later* in capture order still gets its edge. The
  single-pass builder it replaces lost every such edge, which left the scheduler
  free to deliver an acknowledgement before the order it acknowledged.
  - `DependencyReport` splits edges by evidence (`sequence_edges`,
    `semantic_edges`) and counts what could not be proven: `missing_origins`,
    `duplicate_submissions`, `duplicate_sequences`, `sequence_holes`. Examples
    are retained up to 256, with the counters exact beyond that.
  - A gap in a stream's numbering now provably breaks the chain; the previous
    builder also did this, but silently. It is now counted and reported.
  - A repeated event id is a hard error (`Status::duplicate`): the graph keys
    nodes by id, so accepting both would merge two events and let one inherit
    the other's edges. A cycle between sequence and semantic evidence is
    likewise refused rather than resolved.
  - `chronos inspect` prints the split and the defect counts, and exports them
    in `--json`. `ReplaySession::dependency_report()` exposes the same account
    to library callers.
  - 8 new tests (suite total 183), including the forward-reference case, a
    same-stream contradiction, and the retention bound.
- **Real-data adapters** — `chronos ingest --adapter itch|fix --input FILE` reads
  captures instead of generating them.
  - `adapters/itch.hpp` reads NASDAQ TotalView-ITCH 5.0 (`A`, `F`, `E`, `C`, `X`,
    `D`, `P`, `U`), plain length-prefixed or MoldUDP64-framed. Because ITCH is
    order-level and CHRONOS models price levels, the adapter keeps the order
    references and emits one event per *level* change with a total derived from
    them — a projection recorded in the manifest as `projection=level_aggregate`,
    not a quantity the venue published. An execution emits a trade print and its
    level change; a replace is applied atomically so no intermediate book state
    that never existed is published. Sequence numbers exist only with
    `--mold-udp64`; without them the page says so rather than implying no gaps.
  - `adapters/fix.hpp` reads FIX 4.4 session logs, validating BodyLength, CheckSum
    and duplicate tags on every message and mapping `35=D`, `35=F` and `35=8` by
    `150=`. Decimal prices convert exactly at `--price-decimals` or the message is
    rejected. `Rejected`, `CancelPending`, `Replaced` and `Expired` execution
    reports are skipped and counted, never mapped onto a cancel ack.
  - Both report `records_seen / events / skipped / rejected` and satisfy
    `records_seen + extra_events == events + skipped + rejected`; tests assert the
    identity. `include/chronos/adapters/import.hpp` holds the shared report and
    segment writer.
  - `doc/how-to/ingest-real-data.md`, plus `--adapter`, `--mold-udp64`,
    `--day-start`, `--tape-uncertainty`, `--symbols` and `--price-decimals` in the
    CLI reference and the adapter headers in the API reference.
  - 45 tests across `tests/test_adapters_itch.cpp` and `tests/test_adapters_fix.cpp`
    (suite total 175). Fixtures are built field by field from the published
    layouts; they have not been run against a licensed production capture, and
    the documentation says so.
- **Acceptance gate** — `chronos gate --root DIR [--json] [--manifest FILE]`
  runs design document section 16.4 as ten criteria (`G-01`..`G-10`) and prints
  each verdict with the evidence behind it. Exit 5 when any criterion is unmet,
  1 when the gate itself cannot run. Criteria without evidence are unmet; a
  criterion never passes on an unobserved property.
- **Plant confirmation for detection checks** — `G-06` reads the scenario's own
  evidence and requires that a planted fault changed at least one event before a
  finding counts, so "nothing detected" on an untouched trace cannot pass.
- **Gate tests** — 13 tests over the report shape, order and stable codes, the
  evidence contract, the `machine:`-line counting rule, the Python scan against
  scratch trees and the provenance manifest's round trip and fingerprint.
- `doc/how-to/run-the-acceptance-gate.md`; `chronos gate` in the CLI reference
  and exit-code table.
- **Counterfactual architecture lab** — `chronos lab FILE --spec FILE` replays one
  trace under several declared variants and classifies each against the baseline:
  `identical`, `timing_only`, `within_tolerance` (passes) or `input_divergence`,
  `decision_divergence`, `confounded`, `cardinality_divergence` (failures). Exit 5
  when a variant does not preserve semantics, so it works as an architecture gate.
- **Lab variants** — each variant declares a replay ordering, a modelled latency,
  a queue model with declared queue-ahead and traded volume, and price/quantity
  tolerances. `ordering` is the only axis that can change which decisions a replay
  reaches; the rest feed the execution twin and can only move the modelled fill.
- **Experiment manifest** — `--manifest FILE` writes the trace fingerprint, the
  code version and every assumption each variant was given, on the same manifest
  machinery as the other commands.
- **22 new tests** covering the lab parser's rejections, the pass/fail rule, the
  queue and latency axes reaching the twin, per-variant independence, determinism
  and the manifest keys.
- `doc/how-to/run-a-counterfactual-lab.md` and `doc/reference/lab-file.md`.
- **Fault injection** — `chronos scenario BASE --spec FILE --out FILE` applies a
  schedule of deterministic faults to a trace and writes the damaged copy as a
  new segment. Seven kinds: `drop`, `duplicate`, `delay`, `promote`, `reorder`,
  `clock_step` and `truncate_payload`. Every mutation sets the quality flag the
  format has for it, and every fault leaves evidence with the count and positions
  it touched.
- **Scenario files** — a bounded, four-directive line format (`name`, `seed`,
  `fault`, `expect`) with no quoted strings and explicit limits: 64 faults,
  64 KiB, 512 bytes per line. Positions are resolved against the trace as
  previous faults left it, which the reference states plainly.
- **Scenario verification** — the damaged trace is verified in capture order and
  the observed contract codes are compared with the file's `expect` lines; a
  missing expectation exits 5. Unexpected findings are reported, not failed.
- **Sixteen new tests** covering the parser's rejections, every fault kind, seeded
  reproducibility, schedule ordering and a write/read round trip through the
  ledger.
- `doc/how-to/inject-faults.md` and `doc/reference/scenario-file.md`.

### Fixed

- **The G-06 clock-step plant was a no-op.** The fault targeted position 120 of
  the strategy stream, which holds one event per `decision_every` and so only
  about a tenth that many events; the scheduler skipped the fault, changed
  nothing, and the detection check had nothing to detect. The gate now counts the
  stream and aims at its middle, and every detection criterion requires its plant
  to have landed before a finding counts.
- `doc/benchmarks.md` recorded numbers without naming the machine that produced
  them. The reference run now carries a `machine:` line, and the page states that
  only one hardware configuration has been measured, which is why `G-08` is open.

### Changed

- `doc/reference/contracts.md` now states which contract is provoked by which
  injected fault; CF-03, CF-05, CF-06 and CF-04 have no injected counterpart
  for the reasons it gives (replay tests, or a property of the reconstructed
  book rather than of arrival order).
- `doc/explanation/limits.md` records that every contract now has a test that
  shows it firing, and how each one is provoked.

## [0.1.0] - 2026-12-09

First release of the C++20 implementation.

### Added

- **Ledger format 1** — append-only binary segments with a 64-byte file header,
  clock table, CRC-32-protected blocks, index and footer. A block is the unit of
  integrity and recovery: it is read whole or reported unread.
- **Interval clocks** — every timestamp is an interval derived from raw ticks,
  domain resolution, base uncertainty and the calibration valid at that tick;
  calibrations travel inside the trace. A `long double` fallback replaces
  `__int128` where the compiler lacks it.
- **Causal graph** — happened-before relations over events, cycle detection
  reported by event id, and a bulk construction path that checks once instead of
  per edge.
- **Replay** — visibility frontier with `captured`, `evidence_only` and
  `conservative` ordering policies, tie counting, and hole-set gap tracking that
  does not depend on delivery order.
- **Nine contracts** — CF-01 `sequence_gap`, CF-02 `sequence_regression`,
  CF-03 `order_lifecycle`, CF-04 `book_overflow`, CF-05 `future_inputs`,
  CF-06 `stale_inputs`, CF-07 `decision_without_inputs`, CF-08
  `clock_regression`, CF-09 `undecodable_payload`.
- **Run manifests** — stable fingerprint, replay and diff of two runs.
- **Comparison** — `identical`, `decision_divergence`, `timing_only`,
  `input_divergence`, `confounded`, `cardinality_divergence`; a confounded pair
  is never attributed to the strategy.
- **Latency autopsy** — interval-bounded percentiles for decision→submit,
  submit→ack and ack→fill pairs; implausible negative lower bounds are dropped
  rather than recorded.
- **Execution twin** — latency and queue models that label every simulated fill
  `modelled`; modelled fills never re-enter verification as evidence.
- **CLI `chronos`** — `ingest`, `inspect`, `replay`, `verify`, `compare`,
  `autopsy`, `manifest`, `version`; `--json` everywhere; exit codes 0–6.
- **Documentation** — 22-page MkDocs site under `doc/`, strict build, link and
  anchor checker, and this changelog.
- **Tests and benchmarks** — 79 tests with a self-contained harness, an example
  program, and micro-benchmarks for hashing, checksums, the histogram, the
  ledger writer and the graph builder.

### Known limitations

- The execution twin is not a matching engine; no P&L or risk accounting.
- The CLI loads a whole segment into memory.
- CRC-32 and FNV-1a detect accidental corruption, not tampering.
- The MSVC `long double` clock path compiles but is not covered by CI.

[0.1.0]: https://github.com/chronos-project/chronos/releases/tag/v0.1.0
