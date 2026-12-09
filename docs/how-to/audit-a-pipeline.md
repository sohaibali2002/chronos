# Audit a pipeline

The audit is what you show a reviewer. It reads three things -- a store, an access
journal, a run manifest -- and produces findings with severities a CI gate can act
on. This guide covers all three entry points and how to read the output.

## Audit a store

```console
$ chronofence audit --store demo-store.json
store demo (snapshot b605456b8a2d): 0 violation(s), 1 warning(s), 4 note(s)
  [warning  ] CF_AUDIT_SURVIVORSHIP: membership differs between this as-of and today's list; a universe built from today's members would be biased
      on: 2023-01-03T00:00:00Z
      added_later: ['GAMMA']
      dropped_later: ['DELTA']
      members_then: 3
      members_now: 3
  [note     ] CF_AUDIT_CORRECTIONS: 1 fact(s) are revisions of earlier ones; the earlier values are still stored and still visible to runs that predate the revision
      examples: [{'table': 'prices', 'key': ['ALPHA'], 'event_time': '2024-01-16T20:00:00Z', 'revision': 2, 'knowledge_time': '2024-01-19T21:00:00Z'}]
  [note     ] CF_AUDIT_COVERAGE: 247 rows in 3 table(s)
      tables: {'adjustments': 1, 'listings': 5, 'prices': 241}
      latest_knowledge: 2024-03-25T21:00:00Z
  [note     ] CF_AUDIT_LAG: median days between an event and the moment it became knowable
      by_table: {'adjustments': -7.666666666666667, 'listings': 0.9166666666666666, 'prices': 0.041666666666666664}
  [note     ] CF_STORE_STRUCTURE_OK: 247 rows across 3 table(s) are structurally sound
      snapshot_id: b605456b8a2d60442f782fe42dc38bb726570f724c855c26f88534f97521ae04
```

The `CF_AUDIT_LAG` note is the one to read first. `prices` publishes about an hour
after the session (`0.04` days). `adjustments` shows `-7.7` days because a split is
announced about a week before it takes effect. `listings` lands at `+0.92` days
because its three founding additions were announced the same evening, while the two
mid-period changes were pre-announced -- the median picks the majority, which is a
fair description of the table. All three shapes are legitimate; the point is that you
can see and argue about them rather than assume them.

Options:

| Flag | Effect |
| --- | --- |
| `--as-of ISO` | audit at that knowledge instant instead of the newest |
| `--max-lag-days N` | reads trailing the budget become `CF_AUDIT_STALE_INPUT` warnings |
| `--universe-table NAME` | which table holds membership events; `none` to skip |
| `--strict` | warnings fail the command (exit 1) |
| `--json` | machine-readable report |

## Audit a saved access journal

Save a journal from a run:

```python
import json
from pathlib import Path

from chronofence import Clock, Fence, PITStore, use_fence

store = PITStore.load("demo-store.json")
clock = Clock.at("2024-01-22T21:30:00Z")
fence = Fence(clock, max_lag_seconds=5 * 86_400, label="momentum-demo")

with use_fence(fence):
    view = store.as_of(clock.now)
    view.frame("prices", keys=["ALPHA", "BETA"], event_end=clock.now)
    view.frame("listings")

Path("journal.json").write_text(json.dumps(fence.journal.to_dict(), indent=2) + "\n")
print(f"wrote {len(fence.journal)} entries")
```

```console
$ python save_journal.py
wrote 3 entries

$ chronofence audit-journal --journal journal.json
access journal (momentum-demo): 0 violation(s), 1 warning(s), 2 note(s)
  [warning  ] CF_AUDIT_UNBOUNDED_HORIZON: 1 read(s) had no event horizon, so a mis-stamped future row would have been admitted; the event fence caught none
      tables: ['listings']
  [note     ] CF_AUDIT_LONGEST_LAG: read whose as-of trailed the run clock by the most
      table: <store>
      as_of: 2024-01-22T21:30:00Z
      clock_now: 2024-01-22T21:30:00Z
      lag_days: 0.0
  [note     ] CF_AUDIT_READS: 3 reads, 33 rows, tables ['listings', 'prices']
      digest: 1efecf2957d04844
```

The warning is fair: the second read asked for `listings` without an `event_end`, so
only the knowledge fence was protecting it. Fix it by passing `event_end=clock.now`
and the warning disappears. This is the sort of improvement that never happens in a
code review and always happens when a tool says it out loud.

## Audit a manifest

`chronofence verify` runs the ledger check and the manifest audit together:

```console
$ chronofence verify --ledger .chronofence/ledger --run 9858cc31ab9d4f1f
ledger run 9858cc31ab9d4f1f: 0 violation(s), 0 warning(s), 1 note(s)
  [note     ] CF_LEDGER_OK: manifest is internally consistent
run 9858cc31ab9d4f1f: 0 violation(s), 0 warning(s), 2 note(s)
  [note     ] CF_AUDIT_RUN: five-session momentum, guarded
      created_at: 2024-03-25T21:30:00Z
      seed: 20240301
      params: ['fee_bps', 'lookback', 'notional_per_trade']
```

In Python:

```python
from chronofence import Ledger, audit_manifest, environment_identity

ledger = Ledger(".chronofence/ledger")
manifest = ledger.load("9858cc31ab9d4f1f")
report = audit_manifest(manifest, environment=environment_identity())
print(report.render())
```

## Finding severity, and what to gate on

| Severity | Meaning | Gating |
| --- | --- | --- |
| `violation` | a property the library guarantees was broken | always fail |
| `warning` | a risk the tool cannot settle for you | fail with `--strict` once you have triaged |
| `note` | counts, lags, coverage | never fail |

Reports are also available as data, and the envelope is stable:

```json
{
  "ok": true,
  "violations": 0,
  "warnings": 1,
  "reports": [
    {
      "subject": "store demo (snapshot b605456b8a2d)",
      "ok": true,
      "counts": {"violation": 0, "warning": 1, "note": 5},
      "findings": [
        {"code": "CF_AUDIT_SURVIVORSHIP", "severity": "warning", "message": "...", "details": {}}
      ]
    }
  ]
}
```

(Truncated for readability; every finding has the same four keys.)

## Composing an audit for your own pipeline

```python
from chronofence import Ledger, audit_journal, audit_store, use_fence

store_report = audit_store(store, as_of=clock.now, max_lag_seconds=30 * 86_400)
journal_report = audit_journal(fence.journal)
reports = [store_report, journal_report]
for manifest in (ledger.load(run_id) for run_id in ledger.runs()):
    reports.append(audit_manifest(manifest))

failed = [report for report in reports if not report.ok]
print(f"{len(reports)} reports, {len(failed)} with violations")
```

The codes are the contract, not the prose. Grep for `CF_AUDIT_SURVIVORSHIP`, not for
the sentence it carries -- see [error codes](../reference/errors.md) for the full
list.

Next: [gate CI on temporal correctness](gate-ci.md).
