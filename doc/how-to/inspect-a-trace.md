# Inspect a trace

Use this when you have a segment file and need to know what is in it, whether it
is intact, and whether its evidence is self-consistent -- before you trust any
conclusion drawn from it.

## The command

```console
$ chronos inspect demo.chronos
```

Read the output in this order.

**1. Did it read cleanly?**

```text
status:       ok
events:       609
blocks:       2
```

`status` is `ok`, `corrupt_data`, `unsupported` or `io_error`. `ok` means every
block's CRC matched and the footer counts agreed with what was read.

**2. What clocks produced it?**

```text
clock domains: 2
  [0] venue-publish    resolution 10 ns, floor 400 ns, calibrations 1
  [1] strategy-tsc     resolution 1 ns, floor 150 ns, calibrations 1
```

If a domain shows `calibrations 0`, the trace contains events that cannot be
resolved; the reader will have refused them at write time, so this normally
means a hand-built segment.

**3. How complete is the sequence?**

```text
streams:      3, sequence holes: 26 (26 messages missing)
```

A hole is a producer sequence number that never arrived. Counted per stream and
reported as missing *messages*, not missing runs, because "one hole of 200" and
"200 holes of 1" are very different failures.

**4. Is the evidence consistent?**

```text
proof graph:  acyclic, 592 edges over 609 nodes
dependencies: 580 from sequence numbers, 12 from order references
defects:      0 missing order origins, 0 duplicate submissions, 0 duplicate sequence numbers
```

The graph contains sequence adjacencies and semantic references (a fill refers
to its submission). `acyclic` means no set of claims contradicts another. A
`CYCLE` verdict means the trace is self-contradictory -- bad calibration, a
parser bug, or a producer that reuses sequence numbers -- and replay will refuse
to run.

The two lines below the graph say *how much* is proven and *what could not be*:

- `dependencies` splits the 592 edges by the evidence that justifies them. A
  sequence edge needs no interpretation (the producer numbered it), so it is
  cheap and plentiful; an order reference needs a decoded payload and a matching
  submission, so it is rare and valuable.
- `defects` counts the edges that could not be proven. A missing origin means an
  ack or fill names an order submitted before the capture began -- legitimate,
  but the reference then has no proven cause. A duplicate sequence number or a
  reused order id is a producer or strategy fault. None of them stop the replay;
  all of them weaken what the replay can claim, which is why they are printed
  rather than hidden.

**5. What is in it?**

```text
schemas:
  1      108     book_add
  2      343     book_update
```

Schema ids are listed with counts; the mapping is in
[Formats](../reference/formats.md#schema-identifiers).

## Machine-readable output

```console
$ chronos inspect demo.chronos --json
{
  "command": "inspect",
  "path": "demo.chronos",
  "status": "ok",
  "reason": "",
  "segment_id": 1796778251466940676,
  "created_ns": 1796778251466940676,
  "label": "synthetic",
  "events": 609,
  "blocks_read": 2,
  "bytes_read": 50082,
  "truncated": false,
  "checksum_failed": false,
  "clock_domains": 2,
  ...
}
```

Fields are only ever added; the names are stable. `span_start_ns` and
`span_end_ns` are the interval hull of every event, so they bound the trace even
when its first and last events are uncertain.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | read cleanly |
| 3 | file could not be opened |
| 4 | corrupt, truncated or unsupported |

`inspect` is the one command that still prints a report when the file is
damaged, because inspecting a damaged trace is the reason you run it. Everything
above the damage is summarised; the `status` line and exit code say where it
stopped.

## What it does not tell you

- whether the strategy's decisions were *correct* -- that is not a property of
  a trace;
- whether the capture point saw every message -- only whether the *sequence*
  shows holes;
- whether the clocks are *accurate* -- only what the calibration claims.

## Related

- [Recover a truncated trace](recover-a-truncated-trace.md)
- [Formats](../reference/formats.md)
