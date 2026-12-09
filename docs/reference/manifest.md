# Run manifest format

One JSON object per run, written to `<ledger>/<run_id>.json`. The format name is
`chronofence.manifest/1`; a manifest with any other `schema` value is refused rather
than guessed at.

## A real example

Produced by `examples/guarded_backtest.py` (abridged only where marked):

```json
{
  "claim": "five-session momentum, guarded",
  "code": {
    "commit": "07cc624abfba47528e064591e8d84875f0ec5723",
    "package": "chronofence",
    "version": "0.1.0"
  },
  "created_at": "2024-03-25T21:30:00Z",
  "digest": "6e81a9c62bf7c90d160021f00c50ff58b2854d957902e33f1536ed2585560521",
  "environment": {
    "chronofence": "0.1.0",
    "implementation": "CPython",
    "machine": "x86_64",
    "numpy": "2.4.6",
    "pandas": "3.1.1",
    "platform": "linux",
    "python": "3.11.2"
  },
  "inputs": [
    {
      "name": "prices",
      "path": null,
      "rows": 247,
      "snapshot_id": "b605456b8a2d60442f782fe42dc38bb726570f724c855c26f88534f97521ae04"
    }
  ],
  "notes": "synthetic fixture; illustration, not a performance claim",
  "params": {"fee_bps": 1.0, "lookback": 5, "notional_per_trade": 5000.0},
  "run_id": "9858cc31ab9d4f1f",
  "schema": "chronofence.manifest/1",
  "seed": 20240301,
  "outputs": {
    "detail": {
      "pnl": 638.7759,
      "reads": 301,
      "refused": 0,
      "sessions": 60,
      "tables": ["prices"],
      "trades": 128
    },
    "result": "413f5ce304d8e428d060683edde478b3081431958589ade85ddb85adfd9b8123"
  },
  "access": {
    "digest": "78c2db9587279def66948c9df19619b0276f4f565f55d2c8caf9178facae3c6d",
    "reads": 301,
    "refused": 0,
    "rows": 7320,
    "stale": 0,
    "tables": ["prices"]
  }
}
```

## Fields

| Field | Type | Meaning |
| --- | --- | --- |
| `schema` | string | format version, always `chronofence.manifest/1` for this release |
| `run_id` | string | 16 hex chars, derived from claim + seed + params + inputs + code |
| `claim` | string | human statement of what the run asserts |
| `created_at` | ISO instant | the **run clock** at creation, not the wall clock |
| `seed` | int | the randomness the run was given (recorded even if unused) |
| `params` | object | JSON-able parameters; non-finite floats are refused |
| `inputs` | array | one `InputRef` per consumed store |
| `code` | object | `{package, version, commit}`; `commit` may be `"unknown"` |
| `environment` | object | python, implementation, platform, machine, library versions |
| `outputs` | object | `result` (a digest) and optional `detail` (JSON-able value) |
| `access` | object | journal summary: reads, refused, stale, rows, tables, digest |
| `notes` | string | free text, copied verbatim |
| `digest` | string | sha256 of every other field, written by `Ledger.record` |

`InputRef` is `{name, snapshot_id, path, rows}`. `path` is informational only: the
snapshot id is what identifies the data, so a store moved to another directory
verifies identically.

## Two hashes, two jobs

| Hash | Covers | Changes when |
| --- | --- | --- |
| `run_id` | claim, seed, params, inputs, code | the run's identity changes |
| `digest` | every field, including `created_at` and `outputs` | anything changes, including the result |

The split is deliberate. `run_id` answers "is this the same experiment?" and
`digest` answers "is this the same file?". That is why re-recording an identical
manifest is idempotent (same digest) while writing different content under a used
id raises `CF_IMMUTABLE`.

`outputs.result` is a digest of the result, produced by `digest_result`: the frame's
`content_hash()` when the result has one, otherwise `stable_hash` of its canonical
JSON form.

## Reading a manifest

```python
from chronofence import Ledger, RunManifest, audit_manifest

manifest = RunManifest.load(".chronofence/ledger/9858cc31ab9d4f1f.json")
print(manifest.run_id, manifest.seed, manifest.inputs[0].snapshot_id)
print(manifest.access["reads"], "reads")
print(audit_manifest(manifest).render())
```

## Compatibility

* Unknown fields are ignored on load, so a newer writer's extra keys do not break an
  older reader -- but they are dropped, and the digest then differs. Do not round-trip
  manifests through a different version and expect verification to pass.
* A manifest is frozen once recorded. To supersede a run, record a new one; the old
  one stays, which is the point of a ledger.
* A schema bump will produce `chronofence.manifest/2` and a reader that accepts both.
  None has happened yet.
