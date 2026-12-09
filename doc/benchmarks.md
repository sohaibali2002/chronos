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

```text
$ ./build/chronos_bench
chronos micro-benchmarks
note: one machine, one moment; not a service-level guarantee

fnv1a64 (32 B payload)             10.6 ns/op      94.07 Mops/s  jitter p50=40 p99=50 p99.9=60 ns
crc32 (16 KiB block)            35035.0 ns/op       0.03 Mops/s  jitter p50=34560 p99=41728 p99.9=49408 ns
histogram record                    6.1 ns/op     162.89 Mops/s  jitter p50=30 p99=41 p99.9=41 ns
ledger append (32 B)              414.7 ns/op       2.41 Mevents/s  (200000 events, 16215829 bytes)
causal graph build                50.49 ms total  (100k events, 99999 edges)

done
```

What the numbers mean:

- **FNV-1a, 10.6 ns per 32-byte payload** — about 3 GB/s. It hashes every
  event payload on the capture path, so it must stay in single-digit
  nanoseconds; it is close.
- **CRC-32, 35 µs per 16 KiB block** — roughly 467 MB/s. It runs once per block,
  not per event, and is a portable software implementation rather than a
  hardware-intrinsic one. That trade is deliberate: the format must verify on
  any machine that reads it.
- **Histogram record, 6.1 ns** — allocation-free; the counter array is sized at
  construction.
- **Ledger append, 415 ns per event** (2.41 M events/s) — includes interval
  construction and the buffered copy. 200,000 synthetic events took 16.2 MB,
  about 81 bytes per event on disk. This is the number to size capture
  hardware by for synthetic records.
- **Causal graph build, 50.5 ms per 100k events** — about 505 ns per event for
  the whole graph with one cycle check at the end. Building with a per-edge
  cycle check instead was measured at roughly 250 ms per 100k events earlier in
  development, which is why the bulk path exists.

## What is not measured

- Real venue feeds, network stacks or kernel bypass.
- The execution twin under a calibrated latency model.
- Any multi-threaded capture; the writer is single-threaded by design.

If a figure here matters to a decision, re-run the benchmark on the machine that
will do the work and compare against this page, not against memory.
