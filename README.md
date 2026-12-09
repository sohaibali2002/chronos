# CHRONOS

**Causal execution verification for low-latency trading systems.**

CHRONOS is a C++20 library and command-line tool that answers one question
rigorously: *did this run of our strategy use only information that was
available at the moment it decided?*

Most backtesting failures are not strategy failures. They are evidence failures:
a decision consumed a print that arrived 400 µs later, a sequence gap left the
order book quietly wrong, a replay delivered messages in the order the capture
process happened to write them. CHRONOS records a trace with explicit clock
uncertainty, replays it under a stated visibility policy, and verifies nine
temporal contracts against the result.

It is not another trading bot or backtester. It is the correctness layer those
systems currently lack.

## Who it is for

Engineers and quants who already have a backtester and want to know whether its
inputs are defensible; teams that need a replay to be bit-reproducible across
machines; anyone who has been burned by a backtest that could not be reproduced.

## Requirements

- A C++20 compiler (GCC 11+, Clang 14+)
- CMake ≥ 3.20 and Ninja (or any CMake generator)
- No third-party libraries: the core is dependency-free
- No Python anywhere in the build, the tests or CI

## Build

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCHRONOS_BUILD_BENCH=ON
cmake --build build -j 4
```

Warnings are errors (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion
-Wsign-conversion`). Or use the wrapper targets:

```bash
make test     # configure, build, ctest
make bench    # micro-benchmarks
make check    # what CI runs (test)
```

## First success in five minutes

```text
$ ./build/chronos version
chronos 0.1.0
ledger format version: 1
compiler: gcc 12.2.0
c++ standard: 202002

$ ./build/chronos ingest --out demo.chronos --events 600 --seed 7
wrote demo.chronos
  events requested: 600
  seed:             7
  planted gap:      no
  planted lookahead: no
  manifest fp:      86cda05d6a5f1a80

$ ./build/chronos verify demo.chronos
verify:       evidence_only ordering, 634 events, 15 decisions
findings:     none
summary:      0 violation(s), 0 warning(s), 0 missing message(s)
state digest: 6ee959defcdc336c
```

Now plant a defect and watch it be found:

```text
$ ./build/chronos ingest --out bad.chronos --events 600 --seed 7 --lookahead --gap-every 23
$ ./build/chronos verify bad.chronos --ordering captured
verify:       captured ordering, 609 events, 15 decisions
findings:
  CF-01  warning    event 22     stream 1   producer sequence jumped: messages missing from the capture
  CF-01  warning    event 45     stream 1   producer sequence jumped: messages missing from the capture
  CF-01  warning    event 67     stream 1   producer sequence jumped: messages missing from the capture
  CF-05  violation  event 79     stream 2   decision preceded, in time, evidence it was handed: lookahead
  CF-05  violation  event 79     stream 2   decision used book state stamped after the decision
  ...                                        (24 more CF-01 warnings, one per planted gap)
summary:      2 violation(s), 26 warning(s), 26 missing message(s)
$ echo $?
5
```

Re-run the same command with `--ordering evidence_only` and it exits 0: the
trace is fine, the *capture order* contained lookahead. That distinction is the
heart of the tool.

## Counterfactual lab

Replay one trace under several declared architectures and classify the
differences by cause instead of counting them:

```text
$ chronos lab demo.chronos --spec queue-sensitivity.lab
lab: queue-sensitivity
trace: 0381e442419328db (634 events)
  baseline             identical
    ordering evidence_only, latency 0 ns, queue price_time, queue_ahead 0, traded 0
    decisions 15, modelled orders 7, filled 0/70 (modelled:price_time+fixed)
    identical to baseline
  pessimistic          identical
    ordering evidence_only, latency 0 ns, queue pessimistic, queue_ahead 200, traded 2000
    decisions 15, modelled orders 7, filled 70/70 (modelled:pessimistic+fixed)
    identical to baseline
  fast                 identical
    ordering evidence_only, latency 250000 ns, queue price_time, queue_ahead 0, traded 2000
    decisions 15, modelled orders 7, filled 70/70 (modelled:price_time+fixed)
    identical to baseline
verdict: 3 of 3 variant(s) preserve semantics
```

`ordering` variants can change what the strategy saw; `latency` and `queue`
variants can only change the modelled fill attached to identical decisions, and
the report keeps that distinction visible. Exit code `5` when a variant fails to
preserve semantics. See [Run a counterfactual lab](doc/how-to/run-a-counterfactual-lab.md).

## Configuration

Everything is a command-line flag; there is no config file and no environment
variable in the CLI.

| Flag | Default | Meaning |
| --- | --- | --- |
| `--ordering P` | `evidence_only` | `captured`, `evidence_only`, `conservative` |
| `--max-events N` | whole file | Bound replay work |
| `--allow CF-0N` | none | Acknowledge a warning code for this run |
| `--events N` | 600 | Synthetic events to request (ingest) |
| `--seed S` | 1 | Deterministic generator seed (ingest) |
| `--gap-every N` | off | Drop a private-stream message every N events |
| `--lookahead` | off | Plant a decision that precedes its evidence |
| `--json` | off | Machine-readable output |

Library defaults worth knowing: `ContractOptions::max_staleness_ns` is 250 µs;
`SegmentOptions::events_per_block` is 512; a segment refuses to overwrite an
existing file.

## Commands

`ingest`, `inspect`, `replay`, `verify`, `compare`, `scenario`, `lab`, `gate`,
`autopsy`, `manifest`, `version`. Exit codes: 0 ok, 1 internal, 2 usage, 3 io,
4 corrupt input, 5 contract violation or unmet acceptance criterion,
6 indeterminate. See the [CLI reference](doc/reference/cli.md).

## When something goes wrong

Every failure is a message on stderr and an exit code; `--json` puts the same
finding in a machine-readable report. The four that bite most often:

| What you see | Exit | What it means |
| --- | --- | --- |
| `segment file already exists; a ledger never overwrites` | 3 | Write to a new path, or delete the old segment deliberately. A trace is append-only by design. |
| `scenario file rejected: scenario line 2: line exceeds 512 bytes` | 2 | The scheduler quotes the line number. Split the directive or shorten the comment. |
| `expectations: NOT met  missing CF-09` | 5 | The damage you described did not produce the contract you predicted. The report lists what did fire, which is the real answer. |
| `cannot read trace: corrupt_data (truncated clock record)` | 4 | The segment is incomplete. `chronos inspect` still reports the header and blocks it could read, and exits 4 with the same message. |

The full list, with the contracts behind exit 5, is in
[Troubleshooting](doc/troubleshooting.md) and the
[exit-code table](doc/reference/exit-codes.md).

## Documentation

The documentation is plain Markdown under `doc/`, readable on GitHub or in any
editor — no site generator, no build step:

- [Getting started](doc/getting-started.md)
- [How-to: ingest a real capture](doc/how-to/ingest-real-data.md)
- [How-to: inject faults and prove a contract fires](doc/how-to/inject-faults.md)
- [How-to: run a counterfactual lab](doc/how-to/run-a-counterfactual-lab.md)
- [How-to: run the acceptance gate](doc/how-to/run-the-acceptance-gate.md)
- [Reference: ledger format](doc/reference/formats.md), [contracts](doc/reference/contracts.md), [scenario file](doc/reference/scenario-file.md), [lab file](doc/reference/lab-file.md), [API](doc/reference/api.md)
- [Explanation: clocks and ordering](doc/explanation/clocks-and-ordering.md), [design decisions](doc/explanation/design-decisions.md)
- [Troubleshooting](doc/troubleshooting.md), [limits](doc/explanation/limits.md)

## Status and limits

Version 0.1.0. The execution twin models latency and queueing but is not a
matching engine; no P&L or risk accounting. The CLI reads a whole segment into
memory. Checksums detect accidental damage, not tampering. The `long double`
clock fallback for compilers without `__int128` compiles but is untested on
MSVC. Read [Limits](doc/explanation/limits.md) before quoting a result.

This repository is C++ only. An earlier Python prototype of the same idea, and
the Python tooling around the docs, were removed in favour of this
implementation.

## Licence

MIT. See [LICENSE](LICENSE).
