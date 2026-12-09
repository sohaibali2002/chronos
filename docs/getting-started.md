# Getting started

This page takes you from an installed package to a guarded read in a few minutes,
and explains the five objects you will actually use. If you would rather follow a
complete worked example first, start with the [tutorial](tutorials/first-fence.md).

## Requirements

| Item | Requirement |
| --- | --- |
| Python | 3.11 or newer (developed and tested on 3.11) |
| Runtime dependencies | none |
| Optional | `pandas` for `Frame.to_pandas()` |
| Optional | `mkdocs-material`, `mkdocstrings[python]` to build this documentation |

## Install

From a checkout:

```console
$ pip install -e ".[dev]"
```

From a built wheel or sdist:

```console
$ pip install chronofence
```

Verify:

```console
$ chronofence version
chronofence 0.1.0
commit     07cc624abfba47528e064591e8d84875f0ec5723
python     3.11.2 (CPython) on linux
pandas     3.1.1
```

The `commit` line is the git revision of the checkout chronofence was imported
from, or `unknown` outside a git tree. Set `CHRONOFENCE_COMMIT` to override it; CI
should always set it, because a manifest with an unknown commit cannot be traced
back to code.

## Configuration

chronofence has no config file and no global state. Everything that matters is a
parameter, and the only environment variables are:

| Variable | Effect | When to set it |
| --- | --- | --- |
| `CHRONOFENCE_COMMIT` | Recorded as the code revision in every manifest | In CI, where the package is often installed from a wheel and the git tree is absent |
| `CI` | Not read by chronofence; used by your own pipeline to pick `--strict` | You decide |

Fence behaviour is set per fence, not globally:

```python
Fence(clock, strict=True, max_lag_seconds=None, journal=Journal(), label="my-strategy")
```

| Argument | Meaning | Default |
| --- | --- | --- |
| `clock` | The run's notion of "now" | required |
| `strict` | Raise on a bad read, or record and continue | `True` |
| `max_lag_seconds` | Reads whose `as_of` trails the clock by more than this are marked stale | `None` (no budget) |
| `journal` | Where reads are recorded | a fresh `Journal` |
| `label` | Free text copied into the journal | `""` |

## The five objects

```python
from chronofence import Clock, Fence, Journal, PITStore, Ledger, build_manifest, use_fence
```

**`PITStore`** is the data. You declare tables and append facts; each fact carries
an `event_time` and a `knowledge_time`, and nothing is ever updated or deleted.

**`Clock`** is the run's "now". It only moves forward: `advance_to` raises
`CF_CLOCK_REGRESSION` if asked to go back, because a strategy that steps backwards
can silently re-read data it already consumed.

**`Fence`** checks reads against the clock. Activate one with
`use_fence(fence)` (a context manager backed by a `contextvar`, so threads and
async tasks do not share it), or pass it explicitly to `store.as_of(..., fence=fence)`.

**`Journal`** records every read: table, `as_of`, clock, row count, allowed or
refused, stale or not.

**`Ledger`** stores run manifests. A manifest names the input snapshot, the
parameters, the seed, the code revision, the journal digest and the output digest.

## A guarded read

```python
from chronofence import Clock, Fence, LookaheadViolation, PITStore, use_fence

store = PITStore("prices")
store.define_table("prices", key=["symbol"], columns=[("close", "float")])
store.write("prices", "AAPL", "2024-03-01", "2024-03-01T21:00:00Z", close=170.0)
store.write("prices", "AAPL", "2024-03-04", "2024-03-04T21:00:00Z", close=168.0)

clock = Clock.at("2024-03-02T12:00:00Z")
fence = Fence(clock)

with use_fence(fence):
    view = store.as_of(clock.now)                     # allowed
    print(len(view.frame("prices")))                  # 1
    try:
        store.as_of("2024-03-04T22:00:00Z")           # two days later
    except LookaheadViolation as violation:
        print(violation.code)                         # CF_LOOKAHEAD

print(len(fence.journal), "reads recorded")
```

The second read is refused because the run's clock is still 2024-03-02. The date
in the request is irrelevant once the clock is fixed.

## Reading the result

A fenced read returns a `PITView`, which answers questions about one knowledge
instant:

| Call | Returns |
| --- | --- |
| `view.frame(table, event_start=..., event_end=..., keys=..., payload=...)` | a `Frame`, fenced and sorted |
| `view.record(table, key, event_time)` | one payload dict, or `None` when not knowable |
| `view.latest(table, key, at_or_before=...)` | the most recent payload for a key |
| `view.keys(table)` | keys visible at this `as_of` |
| `view.event_span(table)` | `(first_event, last_event)` visible at this `as_of` |

A `Frame` is immutable and hashable (`frame.content_hash()`), converts with
`to_pandas()` or `to_dicts()`, and can be filtered, projected and sorted
functionally.

## Next steps

* [Tutorial: your first fence](tutorials/first-fence.md) -- a complete guarded run
  with a manifest and a replay.
* [How-to: guard an existing backtest](how-to/guard-a-backtest.md) -- adopt the fence
  in code you already have, starting in non-strict mode.
* [Reference: Python API](reference/api.md) -- every public class and method.
* [Troubleshooting](troubleshooting.md) -- when the fence fires and you think it
  should not.
