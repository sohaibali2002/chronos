# Record and replay a run

A result you cannot reproduce is an anecdote. This guide records a run as a manifest,
verifies it, replays it, and compares two runs field by field.

## 1. Record

`build_manifest` assembles the manifest; `Ledger.record` writes it.

```python
from chronofence import Clock, Ledger, PITStore, build_manifest, digest_result

store = PITStore.load("demo-store.json")
ledger = Ledger(".chronofence/ledger")
manifest = build_manifest(
    claim="five-session momentum, guarded",
    clock=Clock.at("2024-03-26T00:00:00Z"),
    params={"lookback": 5, "notional_per_trade": 5000.0},
    seed=20240301,
    stores={"prices": store},
    outputs={"result": digest_result(result), "detail": result},
    journal=fence.journal,
)
path = ledger.record(manifest)
print(manifest.run_id, path)
```

What goes in:

| Field | Source | Why it matters |
| --- | --- | --- |
| `run_id` | derived from claim, params, seed, inputs and code identity | same code + same data = same id |
| `created_at` | the run clock, not the wall clock | the manifest is replayable, not timestamped by accident |
| `inputs` | `snapshot_id` per store | data is pinned by content, not by path |
| `params`, `seed` | yours | the knobs, as data |
| `code` | package version + git commit | "which code" is a lookup, not a guess |
| `environment` | python, platform, numpy/pandas versions | drift is visible before it is a mystery |
| `access` | journal digest, read and refusal counts | the run's reads, in summary |
| `outputs` | result digest (+ optional detail) | what replay compares against |

`run_id` deliberately excludes `created_at`: two runs of the same code on the same
data get the same id even a month apart. The full manifest digest *includes*
`created_at`, so re-recording an identical manifest is a no-op while an edited one is
refused with `CF_IMMUTABLE`.

## 2. Verify

`verify` checks the stored manifest against itself and, optionally, against the
stores you still have:

```console
$ chronofence verify --ledger .chronofence/ledger --run 9858cc31ab9d4f1f \
    --store prices=.chronofence/demo-store.json
ledger run 9858cc31ab9d4f1f: 0 violation(s), 0 warning(s), 1 note(s)
  [note     ] CF_LEDGER_OK: manifest is internally consistent
      digest: 6e81a9c62bf7c90d160021f00c50ff58b2854d957902e33f1536ed2585560521
run 9858cc31ab9d4f1f: 0 violation(s), 0 warning(s), 2 note(s)
  [note     ] CF_AUDIT_RUN: five-session momentum, guarded
      created_at: 2024-03-25T21:30:00Z
      seed: 20240301
      params: ['fee_bps', 'lookback', 'notional_per_trade']
  [note     ] CF_AUDIT_RUN_OK: manifest carries inputs, journal and output digest
```

Exit code 0 means no violations (and, with `--strict`, no warnings either).

`verify` catches:

| Code | Meaning |
| --- | --- |
| `CF_LEDGER_TAMPERED` | the file's body no longer hashes to its recorded digest |
| `CF_LEDGER_ID_MISMATCH` | the file name and the body disagree about the run id |
| `CF_LEDGER_INPUT_CHANGED` | a supplied store is not the one the run consumed |

It also warns when a manifest has no access journal, no output digest, or a run id
that was supplied by hand rather than derived.

## 3. Replay

Replay re-executes the runner against the pinned inputs and compares digests:

```console
$ python examples/guarded_backtest.py --replay 9858cc31ab9d4f1f
run 9858cc31ab9d4f1f: reproduced exactly (413f5ce304d8e428)
```

A divergence names a path rather than shrugging:

```python
from chronofence import Ledger

ledger = Ledger(".chronofence/ledger")
result = ledger.replay("9858cc31ab9d4f1f", run, stores={"prices": store})
print(result.ok, [str(d) for d in result.divergences])
```

Divergence order of precedence:

1. **input mismatch** -- `inputs.prices.snapshot_id` (the data changed);
2. **structural output difference** -- walked recursively, so you get
   `outputs.detail.trades: expected 128, got 126` rather than one hash;
3. **digest mismatch with no structural difference** -- `outputs.result` only
   (which usually means a non-deterministic ordering somewhere).

Replay is exact: floats compare bit for bit, because results are canonically
serialised (`float.hex()` per cell, sorted keys, no NaN).

## 4. Compare two runs

```python
ids = ["beda12adae962553", "8fc46f2af3536b09"]
for change in ledger.compare(*ids):
    print(change)
```

```console
$ python compare_runs.py
runs: ['beda12adae962553', '8fc46f2af3536b09']
outputs.result: expected '71e5eb9f8975a1b1405140bec384774ee98dd66b60e43a94e7b7148948d34ee1', got '7c5202fd1b50baf6f76ba37efa10be9acecca56244baf4258b15fe4e8ed4b361'
params.lookback: expected 5, got 10
```

`compare` ignores `created_at` and `run_id` (they always differ) and reports every
other difference by path. It is the cheapest way to answer "what changed between the
run that worked and the run that did not?"

## 5. Making a run reproducible

Replay only works if the run is deterministic. The discipline is small:

* read no wall clock inside the computation; take the `Clock` you were given;
* take randomness from `seed`, or from `chronofence.canonical.stable_hash` of a label
  (`stable_hash({"run": run_id, "shock": i})`) rather than `random.random()`;
* never iterate a `set` or a `dict` whose insertion order depends on I/O when the
  order affects output -- sort, or use a list;
* when you must read a file, record its hash in `params` or as an input snapshot.

`digest_result` accepts any JSON-able value, plus anything with `content_hash()`
(`Frame` has one, and it is the cheap path for large results).

## What the ledger does not prove

* **Not correctness.** A wrong strategy replays perfectly.
* **Not honesty.** A digest proves the bytes agree, not that they were computed as
  claimed. Someone who edits code and re-records the manifest gets a consistent lie.
  Signing manifests with a key you control is the next step, and is not in this
  version.
* **Not environment independence.** A recorded python version is a warning, not a
  sandbox; native-library drift can change results in ways a digest only detects
  after the fact.

Stated plainly because the alternative -- implying reproducibility is correctness --
is the failure mode this project exists to avoid.

Next: [verify a fill model](verify-a-fill-model.md), the other place assumptions hide.
