# The scenario file

A scenario file is a schedule of faults applied to one trace. It is plain text,
one directive per line, and it is read by `chronos scenario`.

```text
# burst delivery on the venue stream
name burst-delivery
seed 7
fault drop stream=1 at=300 count=4
fault delay stream=1 at=420 by=3
fault duplicate stream=1 at=500
expect CF-01
expect CF-02
```

`#` starts a comment anywhere on a line. Blank lines are ignored. Leading and
trailing whitespace on a line is ignored. There are no quoted strings, escapes or
continuations: the format has four directives and nothing else.

## Directives

### `name <free text>`

Recorded in the evidence, in the output segment's label (`scenario:<name>`) and
in the JSON report. Optional; defaults to `scenario`.

### `seed <unsigned integer>`

Seed for every `at=random` choice in the schedule. Optional; defaults to `0`.
The same seed and the same base trace apply the same damage: the fault positions,
the mutated events and the manifest fingerprint all match. The two files are not
byte-identical, because every segment header carries the wall-clock time it was
written; `chronos compare` is what shows the runs are the same. The seed does
nothing when every fault names a fixed position, which is the usual case: a
schedule with no randomness is reproducible without one.

### `fault <kind> [stream=N] [at=N|random] [count=N] [by=N] [ns=N]`

One entry in the schedule. At least one `fault` line is required. At most 64 are
accepted.

| Key | Applies to | Meaning |
| --- | --- | --- |
| `stream=N` | all kinds | Only touch stream `N`. Omit to touch every stream. |
| `at=N` | all kinds | 0-based position of the first event to touch, counted among the selected stream's events in delivery order. |
| `at=random` | all kinds | Choose positions with the seed instead of a fixed index. |
| `count=N` | all kinds | How many distinct events to touch. Default `1`. Must be `>= 1`. |
| `by=N` | `delay`, `promote` only | How many positions to move the event: later for `delay`, earlier for `promote`. Required, `>= 1`. |
| `ns=N` | `clock_step` only | Signed shift of the raw clock, in reference nanoseconds. Required, non-zero. |

A key that a kind does not use is a usage error rather than a silent no-op. A
schedule that says `by=4` on a `drop` would otherwise read as a configured delay.

### `expect CF-0N`

A contract the damaged trace is expected to produce. Repeat the line for each
one. `chronos scenario` fails with exit 5 when an expected contract does not
appear in the verification of the damaged trace.

## Kinds

| Kind | What it does | Quality flag | Contract it typically provokes |
| --- | --- | --- | --- |
| `drop` | Removes events from delivery. | — | CF-01 |
| `duplicate` | Delivers one event twice. | `duplicated` on the copy | CF-02 |
| `delay` | Moves an event `by` positions later in delivery order. | `reordered` | CF-01, often CF-08 |
| `promote` | Moves an event `by` positions earlier in delivery order. | `reordered` | CF-07 |
| `reorder` | Swaps an event with its successor. | `reordered` on both | CF-01 |
| `clock_step` | Shifts raw ticks of the selected events. | — | CF-08 |
| `truncate_payload` | Cuts the last byte off the payload. | `truncated` | CF-09 |

"Typically" is deliberate: which contract fires depends on the trace as well as
the fault, and a scenario that states `expect` lines is asserting a property of
*a particular* base trace, not a universal law.

Two results surprise people, so they are stated here rather than discovered:

- A **delayed** or **reordered** message looks like a *loss that was repaired*.
  The higher sequence number arrives first (opening a gap, CF-01) and the lower
  one arrives afterwards and closes it. The reducer reports a gap and a
  recovery, not a duplicate, so the code is CF-01, not CF-02. A delayed message
  usually also produces CF-08, because its timestamp is now out of order with
  respect to the messages around it.
- A **clock step** is only expressible as a whole number of ticks. `ns=` is
  divided by the domain's resolution and the achieved shift is reported in
  `applied_ns`; a request finer than the resolution does nothing, and the
  evidence says `affected: 0`.
- A **promote** far enough to pass the start of the trace stops at position 0
  rather than failing. That is the usual way to produce CF-07: an event moved
  ahead of the state it depends on.

## Positions are resolved against the trace as it stands

The schedule is a sequence of edits, applied in file order. Each fault resolves
its `at` position against the trace *as the previous faults left it*. A `drop`
earlier in the file therefore shifts the positions a later `duplicate` sees.

This is the one semantic that can surprise, and it is the reason the evidence
records the position each fault actually touched. To reason about a fixed
position, put the fault that must hit the original numbering first.

A position past the end of the trace touches nothing and is not an error: a
schedule written against a 900-event trace may legitimately be applied to a
shorter one, and `affected: 0` in the evidence says that it did nothing.

## What the injector will not do

- It never edits the base segment. Output goes to a new file, and the writer
  refuses to overwrite an existing one.
- It never invents an event. `duplicate` repeats an existing record; every other
  fault removes or rearranges records the base trace already contained.
- It never hides what it did. Every affected event carries a quality flag where
  the format has one, and every fault leaves an evidence entry with its ordinal,
  kind, affected count, up to 32 affected positions and a one-line description.

## Limits

Enforced by the parser, not by convention:

| Limit | Value |
| --- | --- |
| Faults per scenario | 64 |
| File size | 64 KiB |
| Line length | 512 bytes |
| Affected positions recorded per fault | 32 |

A file over 64 KiB is rejected before it is parsed. A line over 512 bytes is
rejected at that line. Both produce exit 2 with the line number, if any.

## Verification uses capture order

`chronos scenario` verifies the damaged trace with the `captured` ordering
policy, not the default reconstruction policy. This is deliberate: a delivery
fault is a property of the order the system actually saw, and a policy that
infers the true order would repair the damage before it was examined. Verify the
output yourself with the same policy if you want to reproduce the report:

```bash
chronos verify damaged.chronos --ordering captured
```
