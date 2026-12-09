# Contract reference

Nine contracts, `CF-01` through `CF-09`. Each has a stable code that appears in
every report, so an accepted exception can be recorded as "CF-07 acknowledged
for this run" instead of disabling checks wholesale.

Severity decides the exit code: any **violation** makes `verify` exit 5;
warnings alone exit 0 with a warning count; `--allow` can acknowledge warnings
only.

| Code | Name | Severity | What it means | What to do |
| --- | --- | --- | --- | --- |
| CF-01 | `sequence_gap` | warning | A stream lost messages; state after the hole is unverified. | Accept if the gap is known; otherwise fix capture. |
| CF-02 | `sequence_regression` | warning | A stream went backwards: duplicate or reorder at source. | Investigate the feed adapter. |
| CF-03 | `order_lifecycle` | violation | An impossible order transition, e.g. a fill on a filled order. | State is wrong past this point; fix the source. |
| CF-04 | `book_overflow` | violation | The book exceeded capacity; the view is a truncation. | Raise capacity or fix the feed. |
| CF-05 | `future_inputs` | violation | A decision was handed evidence stamped later than the decision itself: lookahead. | The backtest is invalid under this ordering. |
| CF-06 | `stale_inputs` | warning | A decision used book state older than `max_staleness_ns`. | Check the strategy's cache or the bound. |
| CF-07 | `decision_without_inputs` | warning¹ | A decision fired before any book state was known. | Legal only if the strategy may trade blind. |
| CF-08 | `clock_regression` | warning | A stream's timestamps moved backwards beyond the uncertainty. | Check clock domain and calibration. |
| CF-09 | `undecodable_payload` | violation | A payload did not match its schema. | State built past it is wrong. |

¹ becomes a violation when `ContractOptions::require_book_for_decisions` is true.

## How each contract is provoked

A code in this table has been shown to fire on a trace that carries the failure
it names. `chronos scenario` injects one failure at a time and the test suite
asserts the code appears; a contract that stops firing fails a build instead of
passing silently.

| Code | Injected with | Note |
| --- | --- | --- |
| CF-01 | `fault drop ... count=N` | A hole in a sequenced stream. |
| CF-02 | `fault duplicate ...` | The same sequence delivered twice. |
| CF-04 | a book filled past `kMaxBookLevels` | Built by hand: the level that did not fit. Not a delivery fault. |
| CF-07 | `fault promote ...` | A decision moved ahead of any book state. |
| CF-08 | `fault clock_step ... ns=-5000000` | Timestamps move backwards beyond the domain's uncertainty. |
| CF-09 | `fault truncate_payload ...` | A payload one byte short of its schema. |

CF-01 also comes from `delay` and `reorder`: a lower sequence number arriving
after a higher one opens a gap that the late record then closes. That is a loss
that was repaired, and the reducer reports it as one rather than as a duplicate.

CF-03, CF-05 and CF-06 are asserted by replay tests over traces that carry the
corresponding defect: an impossible order transition, the planted lookahead from
`ingest --lookahead`, and a decision that reads a book older than its staleness
bound.

All nine contracts now have a test that shows them firing on a trace carrying
the defect they name. CF-04 is the exception in method only: overflow is a
property of the reconstructed book, not of arrival order, so it is provoked by a
hand-built trace of 129 price levels rather than by a scenario file.

The schedules and the base traces that provoke the injected results are in
[Inject faults and prove a contract fires](../how-to/inject-faults.md).

## Ordering policies change the answer

CF-05 is evaluated against the events visible under the active ordering policy.
A trace that replays clean under `evidence_only` can still fail under
`captured`, because `captured` hands events over in arrival order regardless of
their stamps. This is the point of the flag: `captured` answers "what did the
system see", `evidence_only` answers "what could it have known".

| Policy | Rule |
| --- | --- |
| `captured` | Delivery order is file order. Lookahead is possible and is flagged. |
| `evidence_only` | An event is delivered only once its interval is fully past. |
| `conservative` | Like `evidence_only`, but ties resolve against the decision. |

## Options (`ContractOptions`)

| Field | Default | Effect |
| --- | --- | --- |
| `max_staleness_ns` | `250000` (250 µs) | CF-06 bound. Generous for colocated trading; catches cache-read bugs without flagging ordinary tick-to-trade latency. |
| `require_book_for_decisions` | `false` | Promotes CF-07 from warning to violation. |
| `enable_future_inputs` | `true` | API-level switch for CF-05. |
| `enable_staleness` | `true` | API-level switch for CF-06. |
| `enable_sequence` | `true` | API-level switch for CF-01/CF-02. |

The CLI's `--allow` is deliberately weaker than these switches: it acknowledges
a warning and still reports it, and it cannot acknowledge a violation.

## Report fields

Each `Violation` carries `contract`, `severity`, `event`, `stream`, `at_ns` and
a human-readable `detail`. A `VerificationSummary` adds `events`, `decisions`,
`violations`, `warnings`, `infos`, `reducer` statistics, `state_digest` and
`knowledge_hash`.

`knowledge_hash` is the fingerprint of everything the run had been shown when
each decision was made. Two runs with the same knowledge hash saw the same
evidence; that is what `chronos compare` keys on.
