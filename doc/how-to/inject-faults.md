# Inject faults and prove a contract fires

A contract that passes every trace is indistinguishable from a contract that
does nothing. This guide manufactures the failure a contract names, so the check
can be shown to work — and so a change to the verifier that silences it will fail
a test instead of passing quietly.

Use it when you have added a contract, changed a reducer rule, or want evidence
that the verifier still catches the failure it claims to catch.

## 1. Start from a clean trace

```bash
chronos ingest --out base.chronos --events 900 --seed 3
```

```text
wrote base.chronos
  events requested: 900
  seed:             3
  planted gap:      no
  planted lookahead: no
  manifest fp:      f20b95ba1f1e35bd
```

The base trace is clean: no planted gaps, no planted lookahead. Anything the
damaged trace shows afterwards was put there by the scenario.

## 2. Write the schedule

```text
name burst-delivery
seed 7
fault drop stream=1 at=300 count=4
fault delay stream=1 at=420 by=3
fault duplicate stream=1 at=500
expect CF-01
expect CF-02
```

Save it as `burst.scn`. The `expect` lines are the point of the exercise: they
turn the run into a pass/fail experiment. The grammar, the position rule (each
fault resolves against the trace as the previous faults left it) and the seven
kinds are in the [scenario file reference](../reference/scenario-file.md).

## 3. Inject

```bash
chronos scenario base.chronos --spec burst.scn --out damaged.chronos
```

```text
scenario:     burst-delivery (seed 7)
events:       934 in, 931 out
faults:
  1 drop              removed 4 event(s), stream 1
  2 delay             delayed 1 event(s) by 3 position(s)
  3 duplicate         re-delivered 1 event(s)
findings:
  CF-01  sequence_gap           2
  CF-08  clock_regression       1
  CF-02  sequence_regression    1
expectations: met (2 of 2)
also observed (not predicted): CF-08
wrote:        damaged.chronos
```

Read the report in three parts:

- **Events in and out** — 934 to 931. Four records removed, one added back by the
  duplicate. Nothing was invented; the count moved by exactly what the schedule
  said it would.
- **Faults** — one line per applied fault, in file order, with the count actually
  affected. A position past the end of the trace reports `affected: 0` rather
  than failing, so a schedule can outlive the trace it was written for.
- **Findings and expectations** — both expected contracts fired, so the run exits
  0. `CF-08` also appeared; it is reported as not predicted but does not fail the
  run, because one fault legitimately disturbs more than one property.

## 4. Read the damage in the trace

```bash
chronos verify damaged.chronos --ordering captured
```

```text
verify:       captured ordering, 931 events, 22 decisions
findings:
  CF-01  warning    event 314    stream 1   producer sequence jumped: messages missing from the capture
  CF-01  warning    event 437    stream 1   producer sequence jumped: messages missing from the capture
  CF-08  warning    event 440    stream 1   stream timestamps moved backwards by more than their uncertainty
  CF-02  warning    event 520    stream 1   producer sequence did not increase: duplicate or reordering
summary:      0 violation(s), 4 warning(s), 4 missing message(s)
state digest: 8d79a9a1173ccaae
```

Three things to notice:

- The **delay** produces `CF-01`, not `CF-02`. The higher sequence number arrives
  first and opens a gap; the delayed record arrives later and closes it. That is a
  loss that was repaired, and the reducer reports it as one.
- The same delay also produces `CF-08`: the moved record's timestamp is now out of
  order with its neighbours.
- The **duplicate** produces exactly one `CF-02`, at the record that was delivered
  twice.

`--ordering captured` matters. Under the default reconstruction policy the replay
infers the true order and repairs the damage before it is examined. A delivery
fault is a property of the order the system actually saw, so `chronos scenario`
verifies with `captured` too.

## 5. Make it a gate

A scenario file plus an expected set is a regression test you can run in CI. The
exit code carries the verdict:

| Exit | Meaning |
| --- | --- |
| 0 | Every expected contract fired. |
| 2 | The scenario file was rejected; the message names the line. |
| 3 | The base trace or the output file could not be read or created. |
| 5 | The run worked, but an expected contract did not fire. |

```bash
chronos scenario base.chronos --spec burst.scn --out damaged.chronos \
  || { echo "verifier no longer catches the injected fault"; exit 1; }
```

Exit 5 is the interesting one: the trace was damaged as asked, and the verifier
did not say what the scenario predicted. Either the verifier regressed or the
prediction was wrong about this base trace — both are worth stopping for.

## Common mistakes

**Expecting CF-02 from a reorder.** A swap produces a transient gap (CF-01). CF-02
means the sequence did not increase *and no gap explains it* — a duplicate.

**Using the default ordering policy.** `chronos verify damaged.chronos` without
`--ordering captured` reconstructs the true order and may report nothing. This is
not a bug: it is the difference the policy exists to express.

**Expecting a clock step finer than the domain.** `ns=5` on a domain with 10 ns
resolution is zero ticks. The evidence reports `affected: 0`, and nothing fires.

**Reusing the same `--out` file.** A ledger never overwrites; the second run
exits 3. Remove the old damaged trace or write to a new name.
