# Compare two runs

Two runs of the same strategy can differ for three very different reasons: the
strategy made a different decision, it made the same decision at a different
time, or it was handed different evidence. Only the first two say anything about
the strategy. `chronos compare` separates them.

```bash
chronos compare BASELINE CANDIDATE [--ordering POLICY]
```

## The verdicts

| Verdict | Meaning | What you may conclude |
| --- | --- | --- |
| `identical` | Same knowledge hash, same actions, same timings | The runs agree at decision granularity. |
| `decision_divergence` | Same evidence, different decisions | The strategy changed. This is the interesting case. |
| `timing_only` | Same evidence, same actions, different decision timestamps | Scheduling, not logic, moved. |
| `input_divergence` | Evidence differs, decisions did not | The run is insensitive to the difference — worth knowing, not alarming. |
| `confounded` | Evidence differs **and** decisions differ | Nothing can be attributed. Replay both against one trace. |
| `cardinality_divergence` | The runs took different numbers of decisions | One run stopped early or fired extra; compare the truncation point first. |

`confounded` exists because the naive reading of a two-way difference is "the
strategy changed", and that reading is wrong. If run B was fed different data,
its different decisions are explained by the data before the strategy is
implicated at all.

## Worked example

```bash
chronos ingest --out look.chronos  --events 600 --seed 7 --lookahead --gap-every 23
chronos ingest --out base.chronos  --events 600 --seed 7
chronos ingest --out other.chronos --events 600 --seed 8
```

Comparing a trace with itself:

```text
$ chronos compare look.chronos look.chronos
verdict: identical; decisions=15 action_differences=0 timing_differences=0 knowledge_hash=12621293872646751128/12621293872646751128
The two runs produced the same decisions from the same evidence.
baseline:  34bb8056d3299e90 (15 decisions)
candidate: 34bb8056d3299e90 (15 decisions)
```

Comparing two different seeds:

```text
$ chronos compare base.chronos other.chronos
verdict: confounded (first difference at decision 0); decisions=15 action_differences=15 timing_differences=0 knowledge_hash=9148334996420919759/13746180676691274589
Both the evidence and the decisions differ. Nothing can be attributed from this pair: replay both runs against the same trace, with the same ordering policy, and compare again.
baseline:  0381e442419328db (15 decisions)
candidate: 3ce129d465ed6a37 (15 decisions)
```

The two long hashes are the baseline and candidate knowledge hashes. They are
equal exactly when both runs saw the same evidence, in the same order, under
the same ordering policy.

## Compare runs, not traces

`compare` takes two *run records*, not two trace files. A run record is the
outcome side: the decisions taken and the knowledge hash of each. To compare
strategy versions fairly, replay both versions against **one** trace:

```bash
chronos replay trace.chronos --ordering evidence_only --out run-a
chronos replay trace.chronos --ordering evidence_only --out run-b
chronos compare run-a run-b
```

If the evidence was identical and the actions differ, the verdict is
`action_divergence` — that is a real, attributable difference.

## `--ordering`

The policy changes which events are visible when, so two runs compared under
different policies are confounded by construction. Pass the same `--ordering`
to both replays. The accepted values are `captured`, `evidence_only` and
`conservative`.
