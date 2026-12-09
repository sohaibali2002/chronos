# chronofence

**A temporal fence for quantitative research.** chronofence makes it a runtime
error to read data that did not exist yet, and leaves a manifest that says exactly
which data a run used.

```python
from chronofence import Clock, Fence, PITStore, use_fence

store = PITStore("prices")
store.define_table("prices", key=["symbol"], columns=[("close", "float")])
store.write("prices", "AAPL", "2024-03-01", "2024-03-01T21:00:00Z", close=170.0)

clock = Clock.at("2024-03-02T00:00:00Z")          # the run's "now"
with use_fence(Fence(clock)):
    store.as_of("2024-03-02T00:00:00Z")            # fine: the close was published
    store.as_of("2024-03-05T00:00:00Z")            # raises CF_LOOKAHEAD
```

## Who this is for

Research engineers and quant developers who already have a backtester -- theirs,
or one they open-sourced -- and who have been bitten by a result that turned out to
be contaminated. It is for the reviewer who has to answer "how do you know this
strategy is not reading tomorrow's price?" in a meeting, and for the team that
wants a CI gate rather than a code-review convention.

It is not for someone who wants a strategy library, an execution engine, or a
market-data vendor feed.

## What it is not

chronofence is not a backtester, a bot, an order router, a data platform or a
framework you write your strategy inside. It is a thin layer around the two places
where nearly every quantitative system quietly loses correctness:

| Where correctness is lost | What chronofence does |
| --- | --- |
| A read sees a fact before the moment it could have been known | refuses the read, at runtime, with a stable error code |
| A result cannot be reproduced, so a regression cannot be told from a data change | pins inputs by content hash and replays by digest |

You keep your engine. You put the fence around its data access.

## The four ideas

1. **Bitemporal rows.** Every stored fact carries an `event_time` (when it was true)
   and a `knowledge_time` (when you could first have known it). A revision is a new
   row, never an edit. See [the bitemporal model](explanation/bitemporal-model.md).
2. **A fence, not a convention.** A `Clock` supplies the run's `now`; a `Fence`
   checks every read against it, and raises `CF_LOOKAHEAD` when a read would see the
   future. See [why a fence](explanation/why-a-fence.md).
3. **An access journal.** Every read -- allowed or refused -- is recorded: which
   table, which `as_of`, which clock, how many rows. The journal is the evidence a
   reviewer asks for.
4. **Run manifests.** Inputs are pinned by snapshot hash, outputs by result digest.
   Replay either reproduces exactly or reports the first structural divergence. See
   [reproducibility](explanation/reproducibility.md).

## Install

```console
$ pip install -e ".[dev]"
```

Requires Python 3.11 or newer. chronofence has no runtime dependencies; `pandas` is
an optional extra used only by `Frame.to_pandas()`.

Check the install:

```console
$ chronofence version
chronofence 0.1.0
commit     <the commit of your checkout, or "unknown">
python     3.11.2 (CPython) on linux
pandas     3.1.1
```

## First success in five minutes

```console
$ mkdir -p ~/chronofence-demo && cd ~/chronofence-demo
$ chronofence demo --out demo-store.json
wrote 247 rows to demo-store.json
snapshot  b605456b8a2d60442f782fe42dc38bb726570f724c855c26f88534f97521ae04
  prices         241 rows
  listings         5 rows
  adjustments      1 rows
sessions  2023-01-03T00:00:00Z .. 2024-03-25T20:00:00Z
notice    synthetic fixture, not market data
```

The `demo` command writes a **synthetic** fixture (a seeded random walk, not market
data) containing the awkward cases: a vendor correction, a mid-period index addition
and deletion, and a split announced before it took effect. Then audit it:

```console
$ chronofence audit --store demo-store.json --quiet
store demo (snapshot b605456b8a2d): 0 violation(s), 1 warning(s), 4 note(s)
  [warning  ] CF_AUDIT_SURVIVORSHIP: membership differs between this as-of and today's list; a universe built from today's members would be biased
```

That warning is real: the fixture adds one name and drops another during the period,
so a universe taken from today's list would not be the universe that existed then.

Next: [getting started](getting-started.md) for the concepts and configuration, or
the [tutorial](tutorials/first-fence.md) to work through a complete guarded run.

## Guarantees, precisely

chronofence can show and enforce:

* no read through a `PITStore` claimed an `as_of` later than the active clock;
* no row returned through a fenced view was dated after the active clock;
* a run's inputs, parameters, seed, code revision and environment were recorded;
* a replay of that run produced the same result digest, or where it first differed.

chronofence cannot show:

* that a strategy is sound, or that a result is profitable;
* anything about reads that bypass the store -- a `pandas.read_csv` of a vendor file
  is invisible to the fence, because the fence only guards what it wraps;
* that a recorded manifest was produced honestly; a digest proves the bytes agree,
  not how they were computed. Signing is out of scope for this version.

Those limits are stated here because a correctness tool that overstates itself is
worse than none.

## Licence

MIT. See `LICENSE`.
