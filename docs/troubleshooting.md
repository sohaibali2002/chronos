# Troubleshooting

Symptom first, then cause, then fix. Codes are stable; the prose below is a guide, not
a contract -- see [error codes](reference/errors.md) for the definitive list.

## The fence fires when you think the read is legal

`CF_LOOKAHEAD: read looks ahead of the run clock (table='prices', action='as_of', as_of=..., clock_now=...)`

Read the `clock_now` first. In nine cases out of ten the clock is at the start of the
run and the code is asking for a date from the middle of it, because the loop advances
a *variable* rather than the clock:

```python
for session in sessions:
    view = store.as_of(session)          # wrong: the clock never moved
    ...
```

```python
for session in sessions:
    clock.advance_to(session.plus(seconds=3600))   # right
    view = store.as_of(clock.now)
```

The fence compares against the clock, not against the loop variable. That is the whole
design: the clock is the run's single statement about when it stands.

## The fence fires on the first bar of every symbol

A warm-up window read from the beginning of history:

```python
history = view.frame("prices", keys=[symbol])          # every row ever stored
closes = history.column("close")[-20:]                 # ... then take the last 20
```

The frame was fenced, so it cannot contain future *knowledge*, but if the view's
`as_of` is ahead of the clock you get the violation at the read. Fix by bounding the
window explicitly:

```python
start = clock.now.minus(days=40)
history = view.frame("prices", keys=[symbol], event_start=start, event_end=clock.now)
```

## Nothing fired, and something should have

In order of likelihood:

1. **The read bypasses the store.** `pd.read_csv`, a SQL client, a cached pickle. The
   fence cannot see it. Check `journal.tables_read()` -- if a table you expect is
   missing, that data is entering another way.
2. **No fence is active.** `use_fence` was not entered, or the view was created before
   it. A view binds its fence at creation; creating it outside the `with` leaves it
   unguarded. Confirm with `chronofence.fence.current_fence()`.
3. **The clock is too far ahead.** A clock set to the end of the backtest makes every
   historical read legal. That is a measurement bug, not a fence bug: the clock must
   advance with decisions.
4. **Only the knowledge fence ran.** With no `event_end`, a mis-stamped future row is
   caught by the event fence on the way out -- but if the row's `event_time` is in the
   past and its value was published early, nothing detects that. `knowledge_time`
   fidelity is a data problem; see [the bitemporal model](explanation/bitemporal-model.md).

## `CF_IMMUTABLE` when writing

```text
CF_IMMUTABLE: revision is older than the one already stored (table='prices', key=['ALPHA'], ...)
```

You are writing a knowledge time earlier than the one already stored for that key and
event. Either the loader is running over old and new files in the wrong order, or you
are trying to correct history retroactively -- which the store refuses on purpose. Load
late files last, and give the correction the later knowledge time it actually had.

`two different payloads claim the same event and knowledge time` means a duplicate
write with different content: usually two vendor files with the same stamp. Pick one,
or bump the knowledge time on the second.

## `CF_IMMUTABLE` when loading a store file

`store file does not match its recorded snapshot id (edited by hand?)`

The file was modified after `dump()` wrote it. If the change was deliberate (a
hand-repair), rewrite it through `PITStore`:

```python
store = PITStore.load(path, verify=False)
store.dump(path)          # recomputes snapshot_id
```

If it was not deliberate, treat the file as corrupt and reload from source: a store
whose hash does not match is a store whose contents nobody can vouch for.

## `CF_SCHEMA: missing payload column`

Writes are strict: every declared payload column must be present. Pass `None` to record
an explicit gap (a halted session, an unfilled vendor field):

```python
store.write("prices", "AAPL", event, knowledge, close=None, volume=0)
```

`None` is a fact -- "known to have no value" -- and is different from a missing row,
which means "known nothing".

## `CF_BAD_TIME`

* `no UTC offset`: append `Z` or `+HH:MM`. Naive timestamps are refused because
  assuming a timezone is how a pipeline ends up a day out of step.
* `not an ISO-8601 instant`: the parser accepts `YYYY-MM-DD`, `YYYY-MM-DDTHH:MM[:SS]`,
  fractional seconds up to nanoseconds, and `Z`/`+HH:MM` offsets. It does not accept
  `01/03/2024` or `yesterday`.

## A series comes back empty when it should not

`event_start` and `event_end` are **instants**, not dates. A session dated
`2024-01-10T20:00:00Z` is excluded by `event_end="2024-01-10"`, because that is
midnight and midnight precedes the close.

```python
# empty
actions.adjusted_series(view, "ALPHA", event_start="2024-01-10", event_end="2024-01-10")
# one session
actions.adjusted_series(view, "ALPHA", event_start="2024-01-10T00:00:00Z",
                        event_end="2024-01-11T00:00:00Z")
```

`Instant.from_date("2024-01-10").day_end()` gives the end of that UTC day if you prefer
to be explicit.

## `record()` returns `None` for a fact you know exists

The lookup is for one exact fact at one exact event instant. `record("prices", "ALPHA",
"2024-01-16")` looks for an event at midnight; a daily bar stored at
`2024-01-16T20:00:00Z` is a different fact. Use the stored instant, or
`view.latest("prices", "ALPHA", at_or_before="2024-01-16T23:59:59Z")` for "the most
recent bar up to the end of that day".

## Replay says DIVERGED with a single `outputs.result` line

The digest differs but the structural detail matched, which means the result contains
something the `detail` field did not capture -- typically ordering or float
accumulation:

```text
run 9858cc31ab9d4f1f: DIVERGED
  outputs.result: expected 413f5ce3..., got 9b21ac04...
```

Check for a `set` iteration, an unseeded `random`, or a dict built from unsorted keys.
Reproduce twice in the same process to confirm; if the two differ, it is
nondeterminism inside the run rather than a changed input.

## `verify` exits 1 with `CF_LEDGER_INPUT_CHANGED`

The store you passed is not the one the run consumed. `--store name=PATH` must match
the `InputRef.name` in the manifest (`prices` in the examples). If the data legitimately
changed, the old run still refers to the old snapshot: reload the pinned copy, or record
a new run.

## `verify` warns `CF_AUDIT_NO_COMMIT`

The manifest recorded `commit: unknown`, so the code revision cannot be traced. Set:

```console
$ export CHRONOFENCE_COMMIT="$(git rev-parse HEAD)"
```

CI should always set it, because a wheel install has no git tree to read.

## `chronofence demo` refuses a short run

```text
CF_CONFIG: the demo fixture needs at least 31 sessions to script its correction and split (got 10)
```

The fixture scripts a correction and a split at fixed points relative to the period.
Use `--sessions 31` or more; `--seed` changes the prices, not the schedule.

## `CF_CONFIG: no table named 'listings'` from `Universe`

`Universe(store)` expects the membership table to exist and to have an action column.
Call `Universe.define(store)` before writing events, or pass `table=...` and
`action_column=...` if your table is named differently.

## CLI exit codes look wrong

| You saw | It means |
| --- | --- |
| 2 | a usage or configuration error -- the arguments or a file, not a finding |
| 4 | a missing file, ledger or run |
| 3 | an internal error: a bug in chronofence, worth reporting with the traceback |

A pipeline that treats 2 and 4 as "the strategy failed" will page someone at 3am for a
typo. Branch on 1 for findings.

## Still stuck

The example is the smallest complete system and is covered by a test:

```console
$ python examples/guarded_backtest.py --json
```

If that works and your pipeline does not, the difference between them is the answer.
