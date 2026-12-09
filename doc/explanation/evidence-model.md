# The evidence model

CHRONOS refuses to blur where a number came from. Every fact in a report is one
of four classes, and the class is part of the answer.

## The four classes

| Class | Definition | Example |
| --- | --- | --- |
| **observed** | Present verbatim in the trace. | A `trade` payload the venue sent. |
| **reconstructed** | Derived from observed events by a rule stated in the code. | A fill implied by a print matching a resting order's price and size. |
| **inferred** | Concluded from the absence or pattern of events, with an assumption. | "The cancel was rejected" because no ack arrived within the window. |
| **modelled** | Produced by a simulator. Never evidence. | Any fill the execution twin generated. |

`OutcomeClass` in `execution/twin.hpp` names the last three explicitly:
`observed`, `reconstructed`, `modelled`. `inferred` is used in prose reports
where a rule depends on an assumption the trace cannot confirm.

## Why this matters for a backtest

A backtest that cannot distinguish observed fills from modelled ones will
report a strategy's edge as if the simulator's assumptions were market facts.
CHRONOS's position is that this is a category error, not a tuning problem. The
twin labels every fill it produces, and verification treats a modelled fill as
state to be explained, never as evidence that a fill happened.

## The verification ladder

When you ask "was this run faithful?", the answer is a ladder, and you should
quote the rung you reached:

1. **Readable** — the file passed every checksum and length check. (`inspect`
   exits 0.)
2. **Orderable** — the causal graph is acyclic and every clock used is
   calibrated. Otherwise the question is indeterminate (exit 6).
3. **Sequenced** — no stream lost or reordered messages, or the holes are
   known and counted. (CF-01, CF-02.)
4. **Causally sound** — no decision consumed evidence from its own future
   under the active policy. (CF-05.)
5. **State-consistent** — every order transition was legal and every payload
   decoded. (CF-03, CF-09.)
6. **Complete** — all of the above, with the clock uncertainty accounted for
   in every latency claim.

Most "our backtest looks fine" statements are at rung 1. A verification report
that says 0 violations is at rung 5 or 6 only if you also know the ordering
policy and the gap count; the summary prints both for that reason.

## How the classes surface

- `verify` findings carry the contract that produced them; a CF-05 is a claim
  about causality, not about a number.
- `compare` verdicts separate evidence differences from decision differences,
  which is the same distinction one level up: different evidence means the two
  runs are not the same experiment.
- `autopsy` reports latency as an interval because a point estimate would be an
  unwarranted claim of precision.
