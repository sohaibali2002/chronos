# Run a counterfactual lab

This page answers one question: *would this decision have survived a different
implementation?* You record a trace once, then replay it under several declared
architectures and ask the tool to classify the differences.

## Before you start

You need a segment. If you do not have one, make a synthetic trace:

```console
$ chronos ingest --out base.seg --events 400 --seed 5 --gap-every 97
```

## 1. Write the lab file

```text
name queue-sensitivity
seed 7
variant baseline
variant pessimistic
queue pessimistic
queue_ahead 200
traded 2000
variant fast
traded 2000
latency 250000
```

The first variant is the baseline; every other variant is classified against it.
The file reference lists every directive and its default.

## 2. Run it

```console
$ chronos lab base.seg --spec queue-sensitivity.lab --manifest lab.manifest
lab: queue-sensitivity
trace: df960542364aa3a0 (410 events)
  baseline             identical
    ordering evidence_only, latency 0 ns, queue price_time, queue_ahead 0, traded 0
    decisions 10, modelled orders 2, filled 0/20 (modelled:price_time+fixed)
    identical to baseline
  pessimistic          identical
    ordering evidence_only, latency 0 ns, queue pessimistic, queue_ahead 200, traded 2000
    decisions 10, modelled orders 2, filled 20/20 (modelled:pessimistic+fixed)
    identical to baseline
  fast                 identical
    ordering evidence_only, latency 250000 ns, queue price_time, queue_ahead 0, traded 2000
    decisions 10, modelled orders 2, filled 20/20 (modelled:price_time+fixed)
    identical to baseline
verdict: 3 of 3 variant(s) preserve semantics
```

Exit code `0`. Read three lines here:

- `identical` is the verdict for all three. Every variant took the same ten
  decisions, in the same order, with the same prices and quantities. The
  assumptions changed; the strategy did not.
- `filled 0/20` on the baseline is not a bug. The baseline declares no traded
  volume, so its assumed tape is empty.
- `(modelled:price_time+fixed)` names the model that produced the fill. No fill
  in this report is an observation.

## 3. Read the verdicts

| Verdict | Pass? | Meaning |
| --- | --- | --- |
| `identical` | yes | Same decisions, order, values and timestamps. |
| `timing_only` | yes | Same decisions and values; timestamps differ. |
| `within_tolerance` | yes | Values differ, all inside the declared tolerance. |
| `input_divergence` | no | The strategy's own inputs changed. |
| `decision_divergence` | no | A price or quantity moved beyond tolerance. |
| `confounded` | no | Inputs and decisions both moved; causes not separable. |
| `cardinality_divergence` | no | The number or order of decisions changed. |

The run exits `5` when any variant is not a pass, so the lab works as a gate:

```console
$ chronos lab base.seg --spec queue-sensitivity.lab || echo "architecture changed behaviour"
```

## 4. Keep the manifest

`--manifest` writes the provenance record: the trace fingerprint, the code
version, and every assumption each variant was given.

```console
$ chronos lab base.seg --spec queue-sensitivity.lab --manifest lab.manifest
$ grep variant.2 lab.manifest
```

A counterfactual result whose assumptions are not in the manifest is an anecdote.
The manifest is written even when the run diverges, so a failed experiment still
leaves a record of what was assumed.

## What the lab will not tell you

- **It does not predict fills.** `queue_ahead` and `traded` are your assumptions,
  not measurements. Change them and the modelled fills change.
- **It cannot separate two causes at once.** If a variant changes ordering *and*
  the strategy's inputs move, the verdict is `confounded` rather than a guess.
- **It does not measure latency.** The `latency` directive is a modelled delay
  handed to the twin. Use `chronos autopsy` for latency observed in a trace.
- **It compares one trace with itself.** Variants are architectures, not traces.
  Use `chronos compare` for two traces.

## Related

- [Lab file reference](../reference/lab-file.md)
- [Compare two runs](compare-runs.md)
- [Verify the contracts](verify-contracts.md)
