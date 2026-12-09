# Guard an existing backtest

You have a backtester that works. You are not going to rewrite it. This guide adds
the fence around the data it already reads, in a way that can be measured before it
is enforced.

## The pattern

Your strategy probably calls something like `prices.closes("AAPL", 20)` -- a method
with no notion of when the data became knowable. The fence does not need a new
signature. It needs the loader to resolve its own "now" through a clock:

```python
from chronofence import Clock, Fence, PITStore, use_fence

class Prices:
    """What your strategy already calls. No as_of parameter, by design."""
    def __init__(self, store, clock):
        self.store, self.clock = store, clock

    def closes(self, symbol, n):
        view = self.store.as_of(self.clock.now)                 # <- the only new line
        frame = view.frame("prices", keys=[symbol], event_end=self.clock.now)
        rows = [r for r in frame.to_dicts() if r["close"] is not None]
        return [r["close"] for r in rows][-n:]

store = PITStore.load("demo-store.json")
clock = Clock.at("2024-01-10T21:30:00Z")
fence = Fence(clock, strict=False, label="adoption")

with use_fence(fence):
    print(Prices(store, clock).closes("ALPHA", 3))

print(f"{len(fence.journal)} reads, {len(fence.journal.refused)} refused")
```

```console
$ python legacy_backtest.py
[39.5486, 39.167, 39.1172]
2 reads, 0 refused
```

Two things are doing the work:

* **`event_end=self.clock.now`** bounds the *events* the read may return, not just
  the knowledge. Without it, a mis-stamped row dated in the future would still be
  admitted by the knowledge fence, and the audit would report
  `CF_AUDIT_UNBOUNDED_HORIZON`.
* **`strict=False`** turns the fence into a recorder. The run completes, and the
  journal says what a strict fence would have refused.

## Adopt in three passes

### Pass 1: measure, do not enforce

Run the existing backtest with `Fence(clock, strict=False)`. Nothing raises, so the
run finishes. Then:

```python
from chronofence import audit_journal

report = audit_journal(fence.journal)
print(report.render())
print("would fail CI:", not report.ok)
```

A violation here is a real lookahead read in the code you already have -- usually
one of three shapes:

| Symptom in the journal | Usual cause |
| --- | --- |
| `as_of` later than `clock_now` | the code reads the store "as of now" instead of "as of the decision instant" |
| refused reads on the first bar of each symbol | warm-up window read from the start of history, not from before the clock |
| many stale reads | the clock is not advancing between decisions, so every read is behind |

### Pass 2: fix the clock, not the queries

Most failures disappear when the clock is placed at the decision instant and
advanced once per decision:

```python
clock = Clock(store.event_span()[0].plus(days=1), name="backtest")
for session in sessions:
    clock.advance_to(session.plus(seconds=21 * 3600 + 1800))   # 21:30 UTC
    signal = strategy(store.as_of(clock.now))
```

`Clock.advance_to` refuses to move backwards, which catches the loop that revisits a
session after consuming it -- a second look at the same bar with the same data is
harmless, but a second look *after* the clock moved on is not.

### Pass 3: enforce

Change to `Fence(clock)` (the default is `strict=True`) and let the test suite carry
the cost. From then on, a lookahead read is a `CF_LOOKAHEAD` exception at the line
that caused it, named with the table, the claimed `as_of` and the clock.

## What to do about reads that are legitimately unguarded

Some reads are not data: the session calendar, a symbol list used to decide what to
load, a config table. The honest options, in order of preference:

1. **Keep it out of the store.** Config is config; it does not belong in a
   bitemporal table.
2. **Read raw rows and say so.** `store.rows("prices")` bypasses the fence. That is
   sometimes right (as in `examples/guarded_backtest.py`, which derives the session
   calendar from row keys) and should be commented at the call site.
3. **Do not pretend.** A `pandas.read_csv` of a vendor file is invisible to the
   fence. The journal records what went through the store, and nothing else. If half
   your data enters through `read_csv`, the fence covers half your reads -- say so
   in the review rather than implying full coverage.

## Where the data comes from

If your prices still live in CSVs, load them into a store first. The contract is
small: a table definition and one `write` per fact, with the publication timestamp
you already have (or can reconstruct) in the vendor file.

```python
store.define_table("prices", key=["symbol"], columns=[("close", "float"), ("volume", "int")])
store.write("prices", "AAPL", event_time="2024-03-01T20:00:00Z",
            knowledge_time="2024-03-01T21:00:00Z", close=170.0, volume=1_000)
```

The `knowledge_time` is the part vendors rarely give you directly. Usual sources, in
descending order of quality: a file-level `as_of`/`generated_at` column, the snapshot
date in the filename, the ingestion timestamp in your warehouse, and -- last resort
-- a documented fixed lag (for example "closes are published at 21:00Z the same
day"), applied uniformly and recorded in the table description so reviewers can see
the assumption.

Do not invent per-row knowledge times to make the fence pass. The fence is only as
honest as the column you feed it; see [troubleshooting](../troubleshooting.md).

## Check your work

```console
$ chronofence audit --store demo-store.json --as-of 2024-01-10T21:30:00Z --max-lag-days 7
```

The audit reports the same `CF_AUDIT_LOOKAHEAD` code the fence raises, so a run that
was measured in pass 1 and a store audited afterwards speak the same language.

Next: [record and replay a run](replay-a-run.md) so this backtest leaves evidence
behind.
