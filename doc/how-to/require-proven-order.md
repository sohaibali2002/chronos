# Require a proven order

A replay is an ordering. The interesting question is not whether the run is
reproducible -- it is, byte for byte -- but whether the order it chose is the one
the trace proves, or one the scheduler had to pick. This page shows how to make
that difference visible, and how to refuse the replay entirely when there is
nothing to prove.

## 1. See the account

```console
$ chronos replay demo.chronos | tail -3
ordering:     201 pairs proven by an edge, 9 assumed
choices:      210 steps with more than one legal event (widest 3)
```

Two numbers, and they answer the only question that matters about ordering:

- `proven` counts consecutive deliveries joined by an edge the trace asserts --
  a producer sequence number, or a submission matched to an acknowledgement.
  No interpretation happened.
- `assumed` counts consecutive deliveries that were two of the several events
  legal at that step, ordered by the tie-break (earliest stamp, latest stamp, or
  a smaller id) rather than by evidence.
- `choices` counts the steps where more than one event was legal. `widest` is
  the largest ready set: 3 here, because the generator writes three streams.

A trace with `choices: 0` has exactly one admissible order. Every other trace
has more, and a replay of it is one sample from that set -- which is fine for
"what would the strategy have done?" and not fine for "what does this trace
prove?".

## 2. Refuse the ambiguity

```console
$ chronos replay demo.chronos --require-proven-order
...
outcome:      indeterminate (ordering between event 39 and event 40 is not proven; both were ready at the same step)
$ echo $?
6
```

The run stops **before** the ambiguous event is dispatched, so everything the
report describes is downstream of proven order only. Stopping after dispatching
it would leave exactly the contamination the flag exists to exclude.

Exit code 6 is `indeterminate`: the trace is intact and readable, but this
question cannot be answered from it. That is not a failure of the tool, and it
must not be treated as a clean run. The reason names both event ids, so the next
step is a concrete question -- did the capture lose the message that would have
ordered them, or do the two streams genuinely have no relation?

## 3. When a chain is fully proven

A single producer stream with consecutive sequence numbers has one admissible
order, so the strict flag accepts it end to end: `0 assumed`, `choice_points 0`,
`outcome ok`. The library test `strict_replay_accepts_a_fully_proven_chain`
builds exactly that trace (three events, one stream) and asserts those values;
the synthetic generator cannot produce it, because it always writes three
streams.

## What the flag does not claim

`proven` means *a direct edge*, not *reachability*. If A and C are adjacent in
the delivered order with no edge between them but a path A -> B -> C through an
event delivered earlier, the pair counts as assumed. This can only overstate
ambiguity, never understate it, and it keeps the check at O(1) per delivery
instead of one graph search per event.

`--ordering captured` replays the file's own order and makes no ordering claim
at all; it reports `0 proven, 0 assumed`, which is why it cannot be combined
with `--require-proven-order`.

## See also

- [API reference: `causal/schedule.hpp`](../reference/api.md) -- the incremental
  scheduler, tie-breaks, and `ReplayReport` fields.
- [CLI reference: `chronos replay`](../reference/cli.md) -- every flag.
- [Exit codes](../reference/exit-codes.md) -- why 6 is not 0.
