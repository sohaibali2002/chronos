# Benchmarks

Every number on this page comes from `build/chronos_bench` on one machine at
one moment. It is a reference for review, **not a service-level guarantee**;
your compiler, thermal state and allocation pattern will move it.

## Method

- `RelWithDebInfo` (`-O2 -g`), GCC 12.2.0, x86-64, Ninja.
- **Throughput** rows batch the operation inside a timed loop and divide by the
  iteration count: steady-state cost.
- **Jitter** columns sample each operation with a `steady_clock` read either
  side. That read costs tens of nanoseconds here, so on nanosecond-scale rows
  the p50 is mostly timer, not work.
- `crc32` and `causal graph build` are reported as total time for their fixed
  input, not per operation, because that is where their cost is meaningful.

## Reference run

machine: 16 vCPU x86-64 container, Debian 12, GCC 12.2.0, Ninja, RelWithDebInfo (-O2 -g), virtualised cloud host (see "What is not measured")

```text
$ ./build/chronos_bench
chronos micro-benchmarks
note: one machine, one moment; not a service-level guarantee

fnv1a64 (32 B payload)              9.7 ns/op     102.83 Mops/s  jitter p50=40 p99=51 p99.9=70 ns
crc32 (16 KiB block)            35359.3 ns/op       0.03 Mops/s  jitter p50=34560 p99=42240 p99.9=44800 ns
histogram record                    6.3 ns/op     159.80 Mops/s  jitter p50=30 p99=41 p99.9=50 ns
ledger append (32 B)              395.5 ns/op       2.53 Mevents/s  (200000 events, 16215829 bytes)
causal graph build                51.26 ms total  (100k events, 99999 edges)

done
```

What the numbers mean:

- **FNV-1a, 9.7 ns per 32-byte payload** — about 3.3 GB/s. It hashes every
  event payload on the capture path, so it must stay in single-digit
  nanoseconds; it is close.
- **CRC-32, 35.4 µs per 16 KiB block** — roughly 464 MB/s. It runs once per
  block, not per event, and is a portable software implementation rather than a
  hardware-intrinsic one. That trade is deliberate: the format must verify on
  any machine that reads it.
- **Histogram record, 6.3 ns** — allocation-free; the counter array is sized at
  construction.
- **Ledger append, 396 ns per event** (2.53 M events/s) — includes interval
  construction and the buffered copy. 200,000 synthetic events took 16.2 MB,
  about 81 bytes per event on disk. This is the number to size capture
  hardware by for synthetic records.
- **Causal graph build, 51.3 ms per 100k events** — about 513 ns per event for
  the whole graph with one cycle check at the end. Building with a per-edge
  cycle check instead was measured at roughly 250 ms per 100k events earlier in
  development, which is why the bulk path exists.

## Configurations measured

One. The run above is the only hardware configuration `chronos gate` can point
at, which is why acceptance criterion G-08 (a documented overhead figure on at
least two distinct hardware configurations, design document section 16.4) is
reported as **unmet**. A second row has to come from a real run on a second
machine; inventing a number would defeat the purpose of the criterion.

To add one, run the benchmark there, copy the output, and add a section here
whose first line reads `machine: <one line describing that box>` followed by the
verbatim output. The gate counts `machine:` lines; it does not read the numbers.

## What is not measured

- Real venue feeds, network stacks or kernel bypass.
- The execution twin under a calibrated latency model.
- Any multi-threaded capture; the writer is single-threaded by design.

If a figure here matters to a decision, re-run the benchmark on the machine that
will do the work and compare against this page, not against memory.
