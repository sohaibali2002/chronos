# CHRONOS

**Causal execution verification for low-latency trading systems.**

CHRONOS is a C++20 library and command-line tool for answering a question that
a timestamped log cannot answer: *what did the strategy actually know, and when
could it have known it?* It captures a trace with enough provenance to be
evidence, reconstructs the strategy's visible state from it, and then checks
that state against a set of named temporal contracts.

It is not a backtester, a matching engine, or a market-data platform. It is the
layer underneath those that makes their output citable.

## The problem, stated precisely

A conventional log records something like:

```text
12:00:00.123456789  book_update  bid 99.99 x 10
12:00:00.123456789  decision     submit buy 100.00
```

Read left to right, it says the strategy saw the update and then decided. In
fact the two stamps come from different clocks, the capture point saw them in an
order that belongs to the reader rather than the market, and the second may have
been taken before the first was even published. Every conclusion built on that
line -- fill probability, latency edge, P&L attribution -- inherits the error.

CHRONOS starts from the opposite position: **a timestamp is a bounded
estimate**, ordering is only provable when the evidence supports it, and every
number derived from a trace carries the class of evidence it came from
(observed, reconstructed, inferred, or modelled).

## What it does, concretely

| Capability | Command | What you get |
| --- | --- | --- |
| Capture a trace as binary evidence | library / adapter | self-describing, checksummed segments |
| Summarise a trace | `chronos inspect` | clocks, counts, gaps, proof-graph shape |
| Replay deterministically | `chronos replay` | final state and knowledge fingerprints |
| Check temporal contracts | `chronos verify` | named findings with severities |
| Compare two runs | `chronos compare` | why they differ, attributed |
| Test a different architecture | `chronos lab` | one trace, several variants, semantic verdicts |
| Measure latency from evidence | `chronos autopsy` | distributions with upper bounds |
| Record provenance | `chronos manifest` | a diffable, fingerprinted manifest |
| Prove the v1 criteria hold | `chronos gate` | section 16.4 as ten verdicts with evidence |

## A worked example in four commands

```console
$ chronos ingest --out demo.chronos --events 600 --seed 7 --lookahead --gap-every 23
wrote demo.chronos
  events requested: 600
  seed:             7
  planted gap:      yes
  planted lookahead: yes
  manifest fp:      6372620249d9c378
```

The generator deliberately plants the failure CHRONOS exists to catch: one
decision is stamped *before* the book update that informed it, but written
*after* it in capture order. Replaying in arrival order hands the decision
evidence from its own future:

```console
$ chronos verify demo.chronos --ordering captured
findings:
  CF-05  violation  event 79     stream 2   decision preceded, in time, evidence it was handed: lookahead
  CF-05  violation  event 79     stream 2   decision used book state stamped after the decision
  ...
summary:      2 violation(s), 26 warning(s), 26 missing message(s)
```

Ordering by evidence instead of arrival removes it:

```console
$ chronos verify demo.chronos --ordering evidence_only
summary:      0 violation(s), 26 warning(s), 26 missing message(s)
```

That is the whole thesis in two runs: the same evidence, two orderings, and a
defect that only one of them can see.

## Who this is for

- **Quant developers** who have argued about whether a backtest number was
  achievable and want the argument settled with evidence.
- **Execution and infrastructure engineers** who need to prove what a system
  could have seen at a given microsecond.
- **Risk and model-review teams** who must distinguish "the code changed" from
  "the inputs changed" before accepting a performance claim.

## Where to start

- [Getting started](getting-started.md) -- build it, run it, in five minutes.
- [Your first trace](tutorials/first-trace.md) -- the tutorial, end to end.
- [Ingest a real capture](how-to/ingest-real-data.md) -- ITCH 5.0 market data and
  FIX 4.4 order flow, and the honest limits of each mapping.
- [Require a proven order](how-to/require-proven-order.md) -- see how much of a
  replay's order was proved, and refuse the run when it was assumed.
- [Check decision invariance](how-to/check-decision-invariance.md) -- replay the
  trace under several legal orders and find out whether the decisions were a
  property of the evidence or of the order.
- [Why CHRONOS](explanation/evidence-model.md) -- the evidence model, in depth.
- [Run the acceptance gate](how-to/run-the-acceptance-gate.md) -- section 16.4 as
  a command, and what an unmet criterion means.
- [Limits](explanation/limits.md) -- read this before quoting any number this
  tool prints.
