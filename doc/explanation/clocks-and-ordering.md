# Clocks and ordering

Two events from different machines cannot be ordered by comparing timestamps.
CHRONOS encodes that fact in the type system rather than in a comment: a stamp
is an interval, and "A happened before B" is only asserted when the intervals
say so.

## Intervals, not points

A `TimeInterval` is `[earliest, latest]`, derived from a raw tick, the clock
domain's resolution, its base uncertainty and the calibration valid at that
tick:

```text
width      = max(resolution, base_uncertainty) + drift * elapsed + extrapolation
interval   = [raw + offset - width, raw + offset + width]
```

Two intervals are **comparable** when they do not overlap. `A before B` holds
when `A.latest < B.earliest`. If they overlap, the trace does not establish an
order, and CHRONOS records a tie rather than inventing one from file position.

`tie_break_decisions` in a replay report is that count. It is not noise: a high
tie count means the timestamps are too coarse for the decisions you are
reviewing, and the ordering policy — not the data — is deciding what the
strategy knew.

## Total order for sorting

Sorting needs a strict weak ordering even when intervals overlap, so
`total_order_less` orders by `latest`, then `earliest`, then event id. This is
deterministic and platform-independent. It is used for canonicalisation only;
contracts are evaluated against intervals, never against this sort.

## The three policies

The same trace answers different questions depending on what "visible" means.

| Policy | A delivery is visible when | Answers |
| --- | --- | --- |
| `captured` | Its turn in file order arrives | "What did the system actually see?" |
| `evidence_only` | Its interval is entirely before the decision's interval | "What could it have known?" |
| `conservative` | As above, with overlapping intervals hidden from the decision | "What can we defend as knowable?" |

`captured` can therefore hand a decision evidence stamped *later* than the
decision — that is what CF-05 detects, and it is the normal failure of a
backtest that replays stored messages in arrival order.

`evidence_only` cannot produce CF-05 by construction for events whose intervals
are ordered; it still can for events with overlapping intervals under
`conservative` it will not.

## Why uncalibrated clocks stop the run

An uncalibrated domain has no known relation to the reference clock. Any
ordering between it and other domains would be a guess. The replay policy
refuses (`indeterminate`, exit 6) unless `allow_uncalibrated` is set, in which
case the interval is widened by a stated penalty and the report says so. Both
behaviours are explicit; neither is silent.

## Reading a replay report

```text
events dispatched   609
decisions           15
ties broken         137
state digest        500d5a63b80e964e
knowledge hash      af27d7e81cec8398
holes               26   recovered 0
```

`ties broken` counts interval overlaps resolved by the policy. `holes` counts
sequence gaps; `recovered 0` means no gap was closed by a later event. The
`knowledge hash` is the fingerprint of everything visible up to the final
decision — two runs with the same hash saw the same evidence, which is the
premise of `compare`.
