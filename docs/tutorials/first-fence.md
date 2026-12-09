# Tutorial: your first fence

By the end of this page you will have run a guarded backtest, watched the fence
refuse a lookahead read, audited a store, and replayed a recorded run. Every command
on this page was run to produce the output shown.

Time: about ten minutes. Nothing here is a performance claim; the price series is
synthetic.

## 1. Make a working directory and a fixture

```console
$ mkdir -p ~/chronofence-tutorial && cd ~/chronofence-tutorial
$ chronofence demo --out demo-store.json
wrote 247 rows to demo-store.json
snapshot  b605456b8a2d60442f782fe42dc38bb726570f724c855c26f88534f97521ae04
  prices         241 rows
  listings         5 rows
  adjustments      1 rows
sessions  2023-01-03T00:00:00Z .. 2024-03-25T20:00:00Z
notice    synthetic fixture, not market data
```

Four symbols (`ALPHA`, `BETA`, `GAMMA`, `DELTA`), sixty weekday sessions. The fixture
contains three awkward cases on purpose:

* `ALPHA`'s session-10 close is **restated** three sessions later -- a vendor
  correction, stored as revision 2, with revision 1 kept;
* `GAMMA` is added to the index mid-period and `DELTA` is removed, so a universe
  taken from today's list is not the universe that existed in January;
* `ALPHA` splits 2-for-1 on session 30, announced six sessions earlier.

Inspect it:

```console
$ chronofence store-info --store demo-store.json
demo: 247 rows, snapshot b605456b8a2d6044
  synthetic fixture; not market data
  prices           241 rows  prices[symbol:str](close:float,volume:int)
  listings           5 rows  listings[symbol:str](action:str)
  adjustments        1 rows  adjustments[symbol:str](ratio:float,kind:str)
  events        2023-01-03T00:00:00Z .. 2024-03-25T20:00:00Z
  newest knowledge 2024-03-25T21:00:00Z
```

## 2. Write a script that reads data under a fence

Create `fence_demo.py`:

```python
from chronofence import Clock, Fence, LookaheadViolation, PITStore, use_fence

store = PITStore.load("demo-store.json")
clock = Clock.at("2024-01-16T21:30:00Z")     # after the close of session 10
fence = Fence(clock, label="tutorial")

with use_fence(fence):
    view = store.as_of(clock.now)
    frame = view.frame("prices", keys=["ALPHA"], event_end=clock.now)
    print(f"{len(frame)} ALPHA rows known by {clock.now.to_iso8601()}")
    print("latest close:", view.latest("prices", "ALPHA")["close"])

    try:
        store.as_of("2024-06-01T00:00:00Z")   # four months in the future
    except LookaheadViolation as violation:
        print("refused:", violation.code)

print(f"{len(fence.journal)} reads recorded, {len(fence.journal.refused)} refused")
```

Run it:

```console
$ python fence_demo.py
11 ALPHA rows known by 2024-01-16T21:30:00Z
latest close: 38.5666
refused: CF_LOOKAHEAD
3 reads recorded, 1 refused
```

Three reads are recorded: the view creation, the frame, and the refused claim. The
`latest` call is served from the same view, so it does not create a fourth.

Notice what the fence did **not** need: no change to the store, no special query
language, no per-query annotation. The clock was set once, and the illegal read was
refused because it claimed a date after the clock.

## 3. Watch the correction arrive

The fixture restates session 10 three sessions later. Run the same script with a
clock past the restatement:

```python
from chronofence import PITStore

store = PITStore.load("demo-store.json")
for at in ("2024-01-16T21:30:00Z", "2024-01-22T21:30:00Z"):
    view = store.as_of(at)
    record = view.record("prices", "ALPHA", "2024-01-16T20:00:00Z")
    print(at, "->", record["close"], "revision", record["revision"])
```

```console
$ python correction.py
2024-01-16T21:30:00Z -> 38.5666 revision 1
2024-01-22T21:30:00Z -> 40.4949 revision 2
```

The event instant is `2024-01-16T20:00:00Z` -- the fixture dates each session's close
at 20:00Z and publishes it at 21:00Z. Asking for `2024-01-16` (midnight) would find
nothing, which is why `record` returns `None` rather than guessing: a lookup is for
one specific fact, not for a day.

Both values are retained. A run that used the first print can still be reproduced,
and a run that silently picked up the second before it was published is now
impossible.

## 4. Audit the store

```console
$ chronofence audit --store demo-store.json --quiet
store demo (snapshot b605456b8a2d): 0 violation(s), 1 warning(s), 4 note(s)
  [warning  ] CF_AUDIT_SURVIVORSHIP: membership differs between this as-of and today's list; a universe built from today's members would be biased
      on: 2023-01-03T00:00:00Z
      added_later: ['GAMMA']
      dropped_later: ['DELTA']
      members_then: 3
      members_now: 3
```

Add `--json` to get the same findings as data, or `--strict` to make warnings fail
the command (exit code 1) in CI.

## 5. Run a complete guarded backtest

The repository ships the run this tutorial has been building towards:

```console
$ python examples/guarded_backtest.py
trades      128 over 60 sessions
pnl         638.7759
reads       301 (0 refused)
input       b605456b8a2d6044
run         9858cc31ab9d4f1f
manifest    .chronofence/ledger/9858cc31ab9d4f1f.json
replay with python examples/guarded_backtest.py --replay 9858cc31ab9d4f1f
```

Three numbers are worth reading carefully:

* **`reads 301 (0 refused)`** -- the run made 301 recorded reads and none looked
  ahead. That is the claim a reviewer wants, and it is checkable, not asserted.
* **`input b605456b8a2d6044`** -- the store's content hash. Change one cell in the
  store and this number changes, so "was the data the same?" is a string comparison.
* **`run 9858cc31ab9d4f1f`** -- derived from the claim, parameters, seed, input
  snapshots and code identity, *not* from the wall clock. Two runs of the same code
  on the same data get the same id.

## 6. Replay it

```console
$ python examples/guarded_backtest.py --replay 9858cc31ab9d4f1f
run 9858cc31ab9d4f1f: reproduced exactly (413f5ce304d8e428)
```

Replay re-executes the strategy against the pinned inputs and compares digests. If
the result had differed, you would get a path rather than a shrug:

```text
run 9858cc31ab9d4f1f: DIVERGED
  seed: expected 20240301, got 20240302
```

## 7. Watch the fence catch the usual mistake

The idiomatic -- and wrong -- way to write a backtest is to load the whole history
once and slice it in memory. The example includes that variant:

```console
$ python examples/guarded_backtest.py --lookahead
refused: the fence caught a lookahead read
  CF_LOOKAHEAD: read looks ahead of the run clock (table='<store>', action='as_of', as_of='2024-03-25T20:00:00Z', clock_now='2023-01-03T00:00:00Z', detail='as_of is later than the run clock')
```

The command exits 1, so the same check can be a CI step.

## What you have

| Artifact | Where | What it proves |
| --- | --- | --- |
| `demo-store.json` | working directory | the fixture, pinned by `snapshot_id` |
| `.chronofence/ledger/<run>.json` | working directory | inputs, params, seed, code, journal digest, output digest |
| exit codes | every command | whether a check passed |

## Where to go next

* Turn this into a gate: [gate CI on temporal correctness](../how-to/gate-ci.md).
* Apply it to your own engine: [guard an existing backtest](../how-to/guard-a-backtest.md).
* Understand the model under it: [the bitemporal model](../explanation/bitemporal-model.md).
