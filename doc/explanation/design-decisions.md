# Design decisions

Each entry records a choice that is expensive to reverse, the alternative that
was rejected, and the consequence you live with.

## 1. No exceptions

**Decision.** Every fallible path returns `Status` or `Result<T>`.

**Why.** A ledger writer runs inside a capture process whose failure mode must
be "stop writing, keep the blocks already on disk" — not "unwind through code
holding a partially written block". Exceptions also make the cost of a hot path
depend on code you did not write.

**Consequence.** Call sites are noisier; `CHRONOS_TRY` absorbs most of it. A
constructor cannot fail, so types that open files are built through a static
`open()` returning `Result<...>`.

## 2. A custom binary format

**Decision.** Fixed-size records, CRC-protected blocks, a footer, an index.

**Why.** A trace must be readable years later by a program that has none of the
writer's dependencies, and it must fail *loudly* on a byte flip. Text formats
(JSON lines, CSV) cannot give block-level integrity for free, and generic
serialisation frameworks couple the file to a library version.

**Consequence.** Every field change needs a format version bump, and a reader
must reject versions it does not know (`unsupported`, exit 4).

## 3. Intervals in the model, points on disk

**Decision.** Store `raw_ticks` plus a clock reference; derive the interval at
read time.

**Why.** Calibration can improve after capture. Storing the derived interval
freezes a guess into the evidence.

**Consequence.** Reading is slightly more expensive and depends on the clock
table being complete; a truncated clock table is a hard read failure.

## 4. Refuse rather than guess

**Decision.** `verify` exits 4 on a damaged trace and 6 on a cycle; neither is
"0 findings".

**Why.** A verification report is used to certify a backtest. A report that
silently skipped a damaged tail is worse than no report, because it is
believed.

**Consequence.** There is no `--force` for verification. Recovery is `inspect`
for diagnosis and re-capture for the answer.

## 5. Gaps are a set of hole ranges

**Decision.** Track missing sequence numbers per stream as ranges, not as a
counter incremented at detection time.

**Why.** A counter is order-dependent: the same message set delivered in a
different order reports a different gap count. That made the number a property
of the replay, not of the data.

**Consequence.** `missing_messages()` is now a property of the trace and can be
quoted. The cost is a small range set per stream.

## 6. The bulk graph path skips per-edge checking

**Decision.** `add_edge_unchecked` plus one `find_cycle()` at the end.

**Why.** Per-edge cycle checking is O(V·E); on 100k events it dominated
everything else (≈250 ms). One check at the end is O(V+E).

**Consequence.** Callers must remember to check. The unchecked call is named to
make that obvious, and the only production caller (graph construction in
replay) always follows it with `find_cycle()`.

## 7. `confounded` is a verdict, not a footnote

**Decision.** When evidence and decisions both differ, `compare` says
`confounded` and refuses to attribute the difference.

**Why.** The alternative — reporting "decisions differ" — invites exactly the
wrong conclusion, that the strategy changed, when the input changed.

**Consequence.** Comparison requires replays against a common trace to be
meaningful, which the CLI documents rather than automates.

## 8. Modelled fills are labelled and never promoted

**Decision.** `OutcomeClass::modelled` is carried with every simulated fill.

**Why.** Once a simulator's output enters state as if observed, every later
number inherits the simulator's assumptions invisibly.

**Consequence.** Strategies must be compared on observed-or-reconstructed
outcomes for claims about the market, and on modelled outcomes only for claims
about the model.
