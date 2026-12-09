# Getting started

This page gets you from a clean checkout to a verified trace in about five
minutes. It assumes a C++20 compiler and CMake.

## Requirements

| Component | Minimum | Why |
| --- | --- | --- |
| C++ compiler | GCC 12, Clang 15, MSVC 19.33 | C++20 (`std::span`, `std::bit_width`, `std::byte`) |
| CMake | 3.20 | tested with 4.5 |
| Build tool | Ninja or Make | Ninja is faster; Make works |
| Runtime dependencies | none | the core library links against the standard library only |

There is no package to install and no Python in the build. That is deliberate:
the library is meant to be linkable into a latency-sensitive process without
dragging a runtime along.

## Build

```console
$ cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
$ cmake --build build -j
```

Targets produced:

| Target | What it is |
| --- | --- |
| `chronos` | static library, everything except the entry points |
| `chronos_cli` | the `chronos` tool (installed as `build/chronos`) |
| `chronos_tests` | the test suite (192 tests) |
| `chronos_example` | a complete embedding example |
| `chronos_bench` | micro-benchmarks, only with `-DCHRONOS_BUILD_BENCH=ON` |

With `make` the same build is wrapped:

```console
$ make build     # configure + compile
$ make test      # ctest
$ make bench     # micro-benchmarks
$ make check     # everything CI runs
```

## First success

Generate a trace, look at it, check it.

```console
$ ./build/chronos ingest --out demo.chronos --events 600 --seed 7
wrote demo.chronos
  events requested: 600
  seed:             7
  planted gap:      no
  planted lookahead: no
  manifest fp:      86cda05d6a5f1a80
```

```console
$ ./build/chronos inspect demo.chronos
segment:      demo.chronos
segment id:   1796778268318632444
created:      1796778268318632444 ns since epoch
label:        synthetic
events:       634
blocks:       2
time span:    1700000000.001 s .. 1700000000.004 s  (width 3.060 ms)
clock domains: 2
  [0] venue-publish    resolution 10 ns, floor 400 ns, calibrations 1
  [1] strategy-tsc     resolution 1 ns, floor 150 ns, calibrations 1
streams:      3, sequence holes: 0 (0 messages missing)
proof graph:  acyclic, 643 edges over 634 nodes
dependencies: 631 from sequence numbers, 12 from order references
defects:      0 missing order origins, 0 duplicate submissions, 0 duplicate sequence numbers
schemas:
  1      114
  ...
```

```console
$ ./build/chronos verify demo.chronos
verify:       evidence_only ordering, 634 events, 15 decisions
findings:     none
summary:      0 violation(s), 0 warning(s), 0 missing message(s)
state digest: 6ee959defcdc336c
```

Note the seed and the file path in the fingerprint: every run is reproducible
from the manifest, and `ingest` refuses to overwrite an existing segment, so a
second run needs a new filename.

## Configuration

CHRONOS has no configuration file and reads no environment variables. All
options are explicit:

- **build options** - CMake cache variables, documented in `CMakeLists.txt`.
  `CHRONOS_WARNINGS_AS_ERRORS` (default `ON`), `CHRONOS_BUILD_TESTS` (`ON`),
  `CHRONOS_BUILD_BENCH` (`OFF`), `CHRONOS_SANITIZE` (`OFF`).
- **run options** - command-line flags, documented in the
  [CLI reference](reference/cli.md).
- **embedding options** - passed as structures to the library, documented in
  the [API reference](reference/api.md).

Defaults that matter, and where they are set:

| Default | Value | Where |
| --- | --- | --- |
| events per ledger block | 512 | `SegmentOptions::events_per_block` |
| maximum payload | 4096 bytes | `kMaxPayloadBytes` |
| price levels per side | 128 | `kMaxBookLevels` |
| ordering policy | `evidence_only` | `ReplayPolicy::ordering` |
| staleness bound | 250 us | `ContractOptions::max_staleness_ns` |

## The repository layout

```text
include/chronos/    public headers, one directory per layer
src/                implementations (mirrors include/chronos)
apps/chronos/       the CLI entry point
adapters/           reference adapters (synthetic feed)
examples/           runnable embedding examples
tests/              the test suite and its harness
benchmarks/         micro-benchmarks
doc/                this documentation
```

The layers, bottom to top: `core` (types, results, checksums), `time` (clocks,
calibration, intervals), `event` (records, schemas), `ledger` (binary format),
`causal` (happens-before graph), `state` (book, orders, reducer), `replay`
(scheduler), `execution` (counterfactual twin), `verify` (contracts),
`experiment` (comparison), `profiling` (histograms).

## Next steps

- [Your first trace](tutorials/first-trace.md) -- the guided walkthrough.
- [Capture your own strategy](how-to/capture-your-strategy.md) -- embed the
  library.
- [Exit codes](reference/exit-codes.md) -- wiring it into CI.
