# Verify contracts

Use this to turn a trace into findings: named statements about evidence the
trace must satisfy, each with a stable code and a severity.

## The command

```console
$ chronos verify demo.chronos --ordering evidence_only
verify:       evidence_only ordering, 609 events, 15 decisions
findings:
  CF-01  warning    event 22     stream 1   producer sequence jumped: messages missing from the capture
  CF-01  warning    event 44     stream 1   producer sequence jumped: messages missing from the capture
  ...
summary:      0 violation(s), 26 warning(s), 26 missing message(s)
state digest: 500d5a63b80e964e
```

Exit code `5` if any finding is a violation, `0` if only warnings. See
[exit codes](../reference/exit-codes.md).

## Severity is the point

| Severity | Means | Exit |
| --- | --- | --- |
| `info` | context, no action | 0 |
| `warning` | the trace is incomplete or ambiguous; conclusions may be weakened | 0 |
| `violation` | the trace asserts something impossible or unsound | 5 |

Only warnings can be acknowledged. A violation names a fact about the trace that
no flag can make true, so `--allow` refuses to silence one -- that is what
`acknowledge()` does in the library and it is why the CLI reports how many
warnings it suppressed.

## The contracts

Full detail in the [contracts reference](../reference/contracts.md). Summary:

| Code | Contract | Fires when |
| --- | --- | --- |
| CF-01 | sequence_gap | a producer sequence number never arrived |
| CF-02 | sequence_regression | a stream went backwards: duplicate or reorder |
| CF-03 | order_lifecycle | impossible order transition, overfill, unknown order |
| CF-04 | book_overflow | a book exceeded its capacity and is truncated |
| CF-05 | future_inputs | a decision used evidence stamped after it |
| CF-06 | stale_inputs | a decision used book state older than the bound |
| CF-07 | decision_without_inputs | a decision before any known book state |
| CF-08 | clock_regression | a stream's timestamps moved back beyond uncertainty |
| CF-09 | undecodable_payload | a payload did not match its schema |

## Acknowledging noise, not facts

```console
$ chronos verify demo.chronos --allow CF-01
...
acknowledged: 26 warning(s) suppressed by --allow
summary:      0 violation(s), 0 warning(s), 26 missing message(s)
```

The findings are suppressed from the report; the *count of missing messages* is
not. The trace still has holes, and the report still says so. That asymmetry is
intentional: acknowledgement is for accepted risk, not for changing the facts.

## In CI

```yaml
- name: verify the recorded session
  run: |
    ./build/chronos verify "$TRACE" --ordering evidence_only --json > findings.json
```

The command fails the step on a violation with no extra logic. If your pipeline
cannot tolerate a warning today, either fix the capture or record the
acknowledgement in a reviewed file:

```console
$ ./build/chronos verify "$TRACE" --allow CF-01,CF-06
```

## Choosing the ordering

Run both when you are triaging:

```console
$ chronos verify demo.chronos --ordering captured        # what a naive tool sees
$ chronos verify demo.chronos --ordering evidence_only   # what the evidence supports
```

A violation present in `captured` and absent in `evidence_only` is the
signature of a capture point that is not the decision point -- the defect
CHRONOS exists to find. A violation present in both is a defect in the strategy
or the data.

## Related

- [Contracts reference](../reference/contracts.md)
- [Compare runs](compare-runs.md)
