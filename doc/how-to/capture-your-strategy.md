# Capture your own strategy

This guide embeds CHRONOS in a process that already has a strategy in it. The
goal is a trace that survives an audit: it records what happened, on which
clock, with enough provenance to be re-read next quarter.

## The shape of an embedding

Four steps, in this order:

1. declare the clock domains the process actually has;
2. calibrate each against the trace's reference;
3. open a segment and append events as they are observed;
4. write a manifest that names the run.

`examples/capture_example.cpp` is the complete program. It is compiled as part
of every build, so it cannot rot.

```console
$ cmake --build build --target chronos_example
$ ./build/chronos_example /tmp/example.chronos
wrote /tmp/example.chronos (4 events, 705 bytes)
chronos-manifest 1
capture.example=true
chronos.version=0.1.0
manifest.fingerprint=f3704ea1d35a4cec
trace.blocks=1
trace.bytes=705
trace.events=4
trace.path=/tmp/example.chronos
```

## Declare the clocks you have, not the ones you wish you had

```cpp
ClockDomainRegistry clocks;
const auto venue = clocks.add("venue-publish", 100, /*base uncertainty*/ 500);
const auto local = clocks.add("strategy-clock", 1, /*base uncertainty*/ 50);
```

The two numbers are the ones that matter and the ones most systems get wrong:

- **resolution** is the smallest step the counter can express. A counter
  incrementing every 100 ns cannot distinguish two events 40 ns apart, no matter
  what the software believes.
- **base uncertainty** is the read error floor -- interrupt latency, cache miss
  on the time page, the PTP slave's own jitter. It is not zero for any clock you
  will ever use.

If you do not know these numbers, measure them and record how. An invented
calibration is worse than no trace: it produces confident wrong answers.

## Calibrate, and keep the calibration

```cpp
ClockCalibration venue_calibration;
venue_calibration.id = 1;
venue_calibration.anchor_ticks = 0;
venue_calibration.anchor_ref_ns = kReferenceStart;
venue_calibration.uncertainty_ns = 250;
venue_calibration.drift_ppb = 15;
clocks.find(venue.value())->add_calibration(venue_calibration);
```

`anchor_ref_ns` is where the domain read `anchor_ticks` on the reference
timescale, and `drift_ppb` is its rate error in parts per billion. The values
above are illustrative; copy your discipline loop's output, not this page.

Calibrations accumulate: a NIC re-disciplined at 09:00 and again at 09:30 has
two, and events carry the id of the one in force when they were captured. That
is what makes later re-analysis possible without rewriting evidence.

## Append events

```cpp
EventHeader header;
header.stream = 1;              // one producer
header.source = 42;             // one adapter
header.source_sequence = event.sequence;   // optional but valuable
header.schema = event.schema;
header.clock_domain = venue.value();
header.raw_ticks = event.ticks; // raw, never pre-converted
auto appended = writer->append(header, payload);
```

The writer assigns ids and returns them. Four rules are enforced, and each is a
deliberate refusal:

| Rule | Error | Why |
| --- | --- | --- |
| payload at most 4096 bytes | `out_of_range` | bounds the writer's buffer |
| the clock domain must exist | `not_found` | a trace is useless if it cannot be read back |
| the domain must have a calibration | `not_found` | an unresolvable stamp is not evidence |
| an existing segment is never overwritten | `duplicate` | evidence is append-only |

If you need a decision record as well, use `SchemaId::decision` with an
`inputs_hash`: a fingerprint of the information the strategy believed it was
reacting to. It is what lets `chronos compare` tell "the code changed" from
"the inputs changed".

## Keep the hot path boring

- `append` allocates nothing after the first block: the writer reserves its
  block buffer at construction.
- no exceptions are thrown anywhere in the library; every failure is a
  `Status`.
- one block in `SegmentWriter` is 512 events by default. A larger block
  amortises checksums; a smaller one bounds what a crash loses. Both are
  explicit (`SegmentOptions::events_per_block`).
- capture and analysis are separate processes on purpose. The writer never
  blocks on a reader, and no reader can slow the capture down.

Measured on this machine (see [benchmarks](../benchmarks.md)): an append of a
32-byte record costs about 415 ns, including payload hash, record encoding,
block checksum amortisation and buffered writes -- roughly 2.4 million events
per second per writer.

## Manifest

A trace without provenance is an anonymous file. At minimum record:

```text
chronos.version
build.id              (git sha or binary hash)
strategy.version
config.hash
trace.fingerprint
ordering.policy
```

`Manifest` writes a sorted, escaped `key=value` file and computes a fingerprint
over every field except itself, so the file can carry its own digest.

## Checklist before you trust the trace

- [ ] every clock domain has a measured resolution and floor;
- [ ] every domain has a calibration, with the method recorded in the manifest;
- [ ] sequence numbers are present wherever the producer gives them;
- [ ] decision records carry an `inputs_hash`;
- [ ] the manifest names the build, the config and the ordering policy.

## Related

- [Formats](../reference/formats.md) -- what `append` writes.
- [Verify contracts](../how-to/verify-contracts.md) -- what to run afterwards.
