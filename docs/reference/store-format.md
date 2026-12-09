# Store format

A store is one JSON document, written by `PITStore.dump` and read by
`PITStore.load`. The format name is `chronofence.store/1`.

It is not a database format and does not try to be fast. It exists so that a
research fixture, a replay input and a review artifact can be the same file, hashed
and compared. For real sizes, keep the store in whatever system you already run and
use this shape as the contract.

## A real example

Abridged: two rows shown out of 247, one table shown out of three.

```json
{
  "format": "chronofence.store/1",
  "name": "demo",
  "description": "synthetic fixture; not market data",
  "snapshot_id": "b605456b8a2d60442f782fe42dc38bb726570f724c855c26f88534f97521ae04",
  "tables": [
    {
      "name": "prices",
      "key": [{"name": "symbol", "dtype": "str"}],
      "payload": [
        {"name": "close", "dtype": "float"},
        {"name": "volume", "dtype": "int"}
      ],
      "description": "synthetic daily bars; event=20:00Z, knowledge=21:00Z same day"
    }
  ],
  "rows": [
    {
      "table": "prices",
      "key": ["ALPHA"],
      "event": "2024-01-02T20:00:00Z",
      "knowledge": "2024-01-02T21:00:00Z",
      "revision": 1,
      "payload": [39.8774, 147640]
    }
  ]
}
```

Rows are stored in a stable order (table, key, event, revision) and payloads follow
the declared column order. That is what makes the snapshot id reproducible across
processes and platforms. (The row shown is ALPHA's first session; the `prices`
definition appears as the third table in the file, since tables are written in name
order: `adjustments`, `listings`, `prices`.)

## Fields

| Field | Meaning |
| --- | --- |
| `format` | `chronofence.store/1`; anything else is refused |
| `name` | store name, used in reports and manifests |
| `description` | free text; put your publication convention here |
| `snapshot_id` | sha256 over the tables and every row |
| `tables` | definitions: name, key columns, payload columns, description |
| `rows` | facts, each with key, event, knowledge, revision, payload |

`dtype` is one of `str`, `int`, `float`, `bool`, `time`. A `time` column stores
nanoseconds since the epoch as an integer in memory, and an ISO-8601 string on disk.

## The revision rule

For one `(table, key, event)` there may be many rows, numbered `1..n` by `revision`,
each with its own `knowledge`. `PITView` shows the highest revision whose knowledge is
at or before the view's `as_of`. Writing at an older knowledge time is refused; writing
the same payload at the same knowledge time is a no-op.

## Snapshot id

`snapshot_id` is computed from the canonical form of the tables and rows -- sorted,
key-ordered, floats encoded with `float.hex()`. It is written into the file and
recomputed on load: a mismatch means the file was edited, and `load` raises
`CF_IMMUTABLE` unless you pass `verify=False`.

That is integrity, not authenticity. Someone who edits a file and recomputes the id
gets a valid-looking store; the check catches accidents and casual tampering, not a
determined forger. See [reproducibility](../explanation/reproducibility.md).

## Writing one by hand

You should not need to. If you do -- for a fixture, or to bridge a system that can
already emit JSON -- the rules are:

1. every row's key length must match its table's key columns;
2. every row's payload length must match the payload columns, in order;
3. `knowledge` may be before or after `event`; both are legitimate;
4. if you write a `snapshot_id`, it must match, so omit it and let `dump` write it.

The safest path is always to construct a `PITStore` programmatically and let it
serialise itself:

```python
from chronofence import PITStore

store = PITStore("prices", description="closes published 21:00Z same day")
store.define_table("prices", key=["symbol"], columns=[("close", "float")])
store.write("prices", "AAPL", "2024-03-01T20:00:00Z", "2024-03-01T21:00:00Z", close=170.0)
store.dump("prices.json")
print(store.snapshot_id)
```

## Size and performance

| Rows | File size |
| --- | --- |
| 247 (the fixture) | 60,448 bytes |

Both figures were measured on the fixture. Nothing here has been benchmarked at
production scale, and the JSON format will not carry millions of rows comfortably.
`PITView.rows()` scans a table's rows linearly per call: fine for a research fixture,
not a design for a tick store.

If you need scale, the honest answer is: keep your own columnar store, and write an
adapter that produces the same `(key, event, knowledge, revision, payload)` contract.
Nothing in the fence depends on the JSON file.
