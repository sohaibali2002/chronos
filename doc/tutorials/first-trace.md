# Your first trace

This tutorial walks one trace from generation to verification. It takes about
ten minutes and needs nothing but the built `chronos` binary. Every command and
every line of output below was produced by running it.

## What you will end with

A segment file you can re-read, a findings report that names a real defect, and
an understanding of the one decision CHRONOS makes that other tools do not: how
to order events whose timestamps overlap.

## 1. Generate a trace

The repository ships a deterministic generator. It is not a market simulator;
it produces *structurally valid evidence*: two clock domains with different
resolutions, producer sequence numbers, an order lifecycle, and -- on request --
one planted defect.

```console
$ chronos ingest --out demo.chronos --events 600 --seed 7 --lookahead --gap-every 23
wrote demo.chronos
  events requested: 600
  seed:             7
  planted gap:      yes
  planted lookahead: yes
  manifest fp:      6372620249d9c378
```

Two things were planted:

- `--gap-every 23` drops one market message every 23rd event but keeps its
  sequence number, so the trace contains genuine holes.
- `--lookahead` writes one book update stamped 3 us *after* a decision, but
  *before* it in capture order. A strategy consuming the capture in arrival
  order would have acted on data from its own future.

## 2. Look at what you have

```console
$ chronos inspect demo.chronos
segment:      demo.chronos
segment id:   1796778073244428180
created:      1796778073244428180 ns since epoch
label:        synthetic
status:       ok
events:       609
blocks:       2
time span:    1700000000.001 s .. 1700000000.004 s  (width 3.060 ms)
clock domains: 2
  [0] venue-publish    resolution 10 ns, floor 400 ns, calibrations 1
  [1] strategy-tsc     resolution 1 ns, floor 150 ns, calibrations 1
streams:      3, sequence holes: 26 (26 messages missing)
proof graph:  acyclic, 592 edges over 609 nodes
dependencies: 580 from sequence numbers, 12 from order references
defects:      0 missing order origins, 0 duplicate submissions, 0 duplicate sequence numbers
schemas:
  1      108
  2      343
  3      54
  4      70
  5      7
  6      7
  7      5
  10     15
```

Read this as a summary of the evidence, not of a market:

- **two clock domains** with different resolutions and floors. Every interval
  downstream is at least as wide as the coarser of the two.
- **three streams**: public market data, the strategy's decisions, and the
  venue's private order events.
- **26 sequence holes**: the planted gaps, counted as missing messages rather
  than as events that looked wrong. The number is a property of the trace, not
  of the order you read it in (see [step 5](#5-the-same-trace-two-orderings)).
- **a proof graph** with 592 edges over 609 nodes: 580 sequence adjacencies
  inside the three streams and 12 semantic links such as "this fill refers to
  that submission". Acyclic, which means the evidence does not contradict
  itself. Every edge was asserted by the trace; nothing was inferred from
  timestamps.
- **no dependency defects**: no fill or ack names an order this trace never
  submitted, no order id was submitted twice, and no two events claim the same
  sequence number. A trace that broke any of those would say so here, because
  the graph would then be weaker than the data and the replay could no longer
  claim it delivered every cause before its effect.

## 3. Replay it

```console
$ chronos replay demo.chronos --ordering evidence_only
replay:       evidence_only ordering
events:       609 dispatched
decisions:    15
ties broken:  137 (adjacent events whose intervals overlap)
filled volume:50
live orders:  2
state digest: 500d5a63b80e964e
knowledge:    af27d7e81cec8398
reducer:      holes=26 recovered=0 regressions=0 unknown_orders=0 illegal=0
missing msgs: 26 (order-independent)
```

Two fingerprints matter:

- **state digest** covers the reconstructed order books and order registry.
  The same trace replayed again gives the same value; a different policy may
  give a different one, which is information.
- **knowledge hash** covers every event applied, in application order. It
  answers "did these two runs see the same evidence?" independently of what
  they decided.

`ties broken: 137` is the honest part. In 137 adjacent pairs the scheduler had
to choose an order the clocks could not prove. That is a property of the
capture, and a number you should expect to grow as clock uncertainty grows.

## 4. Verify it

```console
$ chronos verify demo.chronos --ordering evidence_only
verify:       evidence_only ordering, 609 events, 15 decisions
findings:
  CF-01  warning    event 22     stream 1   producer sequence jumped: messages missing from the capture
  ...
summary:      0 violation(s), 26 warning(s), 26 missing message(s)
state digest: 500d5a63b80e964e
```

Under evidence ordering: no violations, 26 warnings, and they are all the same
warning -- the planted gaps. Exit code is `0` because warnings are not failures.

## 5. The same trace, two orderings

Now replay in the order the capture wrote, which is what a conventional tool
does:

```console
$ chronos verify demo.chronos --ordering captured
...
  CF-05  violation  event 79     stream 2   decision preceded, in time, evidence it was handed: lookahead
  CF-05  violation  event 79     stream 2   decision used book state stamped after the decision
...
summary:      2 violation(s), 26 warning(s), 26 missing message(s)
```

Same bytes on disk. The capture-order replay shows the decision acting on a
book update stamped after it; the evidence-order replay does not, because the
update is placed where its timestamps say it belongs. Exit code is `5`.

This is the single most useful output the tool produces, and it is why the
ordering policy is printed in every report and must be recorded in the
manifest: two results produced under different policies are not comparable.

## 6. Measure the latency the trace contains

```console
$ chronos autopsy demo.chronos
autopsy:      demo.chronos
submit_to_ack      n=7      lower p50=232.448 us p99=253.967 us p99.9=253.967 us | upper p50=234.496 us max=255.449 us
decision_to_submit n=7      lower p50=78 ns      p99=578 ns     p99.9=578 ns     | upper p50=924 ns     max=1.422 us
ack_to_fill        n=5      lower p50=40.704 us  p99=68.740 us  p99.9=68.740 us  | upper p50=42.752 us  max=70.860 us
```

Each line reports an interval, not a point: the *lower* bound assumes both
stamps are at their best case, the *upper* bound at their worst. Quoting only
the lower number is the usual overclaim.

## 7. What you should take away

1. Ordering is a decision, and CHRONOS makes you state it.
2. Every number carries its evidence class and its uncertainty.
3. A trace is only evidence if it can be re-read, replayed and diffed. The rest
   of this documentation is about doing that at scale.

## Where next

- [Replay deterministically](../how-to/replay-deterministically.md) -- what the
  three policies guarantee, and when to use each.
- [Verify contracts](../how-to/verify-contracts.md) -- every finding code and
  what to do about it.
- [Formats](../reference/formats.md) -- the bytes you just created.
