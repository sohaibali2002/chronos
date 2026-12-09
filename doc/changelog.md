# Changelog

The full, human-readable changelog lives at the repository root in
`CHANGELOG.md`.

## Unreleased

- `chronos scenario BASE --spec FILE --out FILE`: deterministic fault injection
  (`drop`, `duplicate`, `delay`, `promote`, `reorder`, `clock_step`,
  `truncate_payload`) with recorded evidence, verified in capture order against
  the scenario's `expect` lines. See [Inject faults](how-to/inject-faults.md).
- Sixteen new tests, bringing the suite to 95.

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
