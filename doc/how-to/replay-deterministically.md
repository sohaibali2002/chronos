# Replay deterministically

Use this when you need the same trace to produce the same result twice -- in
your terminal, in CI, and in a colleague's review six months later.

## The guarantee

Given the same binary, the same segment bytes and the same `--ordering` value,
a replay produces byte-identical output: the same dispatch order, the same state
digest, the same knowledge hash.

That is a narrower promise than "deterministic backtesting", and it is the one
that can actually be kept. Three things make it hold:

1. **no iteration-order dependence.** Every container that affects output is
   either a vector or is sorted by an explicit key before use.
2. **total tie-break order.** Concurrent events are ordered by
   `(interval.latest, interval.earliest, event id)` -- arbitrary with respect to
   the market, identical across runs.
3. **explicit policy.** The ordering policy is an argument, printed in the
   report and recorded in the manifest, never an ambient default that changes
   between versions.

## The three policies

### `captured` -- arrival order

The order the capture wrote. This is what a log file gives you. It is cheap and
it is what a conventional tool does, and it is wrong whenever the capture point
is not the decision point -- which is always.

Use it to reproduce a defect you already know about, never to establish what a
strategy could have seen.

### `evidence_only` -- the default

A topological order over edges the trace *proves*:

- producer sequence adjacency (`n` then `n + 1` in one stream, with no hole);
- semantic references (a fill, ack or cancel refers to its submission).

Where nothing is proven, the interval tie-break decides, and the count of those
decisions is reported:

```console
$ chronos replay demo.chronos --ordering evidence_only
replay:       evidence_only ordering
events:       609 dispatched
decisions:    15
ties broken:  137 (adjacent events whose intervals overlap)
```

137 is not a defect. It is the number of places where the clocks could not
distinguish two orderings. If you need fewer, tighten the clocks.

The `tie reasons:` line below it says how those ties were resolved: `by edge`
(the order was proved), `by primary stamp`, `by secondary stamp`, or `by id`
(only the event ids separated the two). A run with many `by id` ties is ordered
by capture identity, which is stable and reproducible but is not evidence. The
same information is available per step as `CausalSchedule::last_basis()` and
`last_runner_up()`.

### `conservative` -- earliest first

Resolves every choice by ascending `earliest` time, but only among events whose
parents have all been delivered. An event is never released early because it
carries an earlier stamp: the graph decides legality, the timestamp decides
preference. Nothing is delivered while another *legal* event could plausibly
precede it.

It is more conservative than `evidence_only` wherever the graph leaves a choice,
and identical to it wherever proof determines the order.

The distinction matters: before this scheduler existed, `conservative` sorted
the trace by timestamp, which could deliver a fill before the submission it
filled whenever the venue clock and the strategy clock disagreed. A sort is not
a schedule; this one cannot break an edge.

## Reading the report

```text
state digest: 500d5a63b80e964e
knowledge:    af27d7e81cec8398
```

- **knowledge hash** covers every event applied, in application order. Two runs
  with the same knowledge hash saw the same evidence in the same order. This is
  the field to compare when you are debugging inputs.
- **state digest** covers the reconstructed books and order registry only. Two
  runs can reach the same state by different paths; the digests then agree and
  the knowledge hashes do not.

## Reproducing a run

1. keep the segment file (it is immutable by construction);
2. keep the manifest (it names the build and the policy);
3. re-run with the same flags.

```console
$ chronos replay demo.chronos --ordering evidence_only | sha256sum
$ chronos replay demo.chronos --ordering evidence_only | sha256sum
```

Both lines print the same hash. That is the property CI asserts.

## When replay refuses to run

| Outcome | Exit | Cause |
| --- | --- | --- |
| `cycle_detected` | 6 | the evidence contradicts itself |
| `corrupt_data` | 4 | a block's CRC or an event's payload hash failed |
| `unsupported` | 4 | a newer format version than this binary knows |

A cycle is not "a bug in CHRONOS": it means two claims cannot both be true --
a sequence edge says A precedes B, a semantic edge says B precedes A. The trace
is the thing to fix. `chronos inspect` reports the graph shape before you try.

## Related

- [Why ordering is a decision](../explanation/clocks-and-ordering.md)
- [Compare runs](compare-runs.md)
