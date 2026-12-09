# Command line reference

```
$ chronofence --help
usage: chronofence [-h] [--version] COMMAND ...

Point-in-time data contracts, lookahead detection and reproducible runs.

positional arguments:
  COMMAND
    version        print versions and the recorded code identity
    demo           write the synthetic fixture store (not market data)
    store-info     describe a store file
    audit          audit a store for temporal and structural problems
    verify         verify a run manifest in a ledger
    check-execution
                   run the fill-model conformance suite
    audit-journal  audit a saved access journal

options:
  -h, --help       show this help message and exit
  --version        show program's version number and exit

Exit codes: 0 ok, 1 findings, 2 usage, 3 crash, 4 missing input.
```

## Common flags

Every subcommand accepts these:

| Flag | Effect |
| --- | --- |
| `--json` | emit one JSON object instead of text |
| `--strict` | treat warnings as findings, so the exit code is 1 |
| `--quiet` | hide `note` findings in text output (JSON is unaffected) |

`audit`, `verify`, `check-execution` and `audit-journal` also accept:

| Flag | Effect |
| --- | --- |
| `--allow CODE` | repeatable: acknowledge a warning by code; it is still reported but no longer fails the command, even under `--strict` |

`--allow` covers `warning` findings only. A `violation` is a broken guarantee, so
no flag removes it: a command with any violation still exits 1. A code that does
not look like `CF_*` is rejected as a usage error (exit 2) rather than silently
ignored, so a typo cannot turn a gate off.

```console
$ chronofence audit --store demo-store.json --strict
$ echo $?
1
$ chronofence audit --store demo-store.json --strict --allow CF_AUDIT_SURVIVORSHIP
store demo (snapshot b605456b8a2d): 0 violation(s), 1 warning(s), 4 note(s)
$ echo $?
0
```

`--json` output always has the shape `{"command": "...", "ok": bool, ...}`; on error
it is `{"ok": false, "command": "...", "error": {"code", "message", "details"}}`,
which is the same envelope as `ChronofenceError.to_dict()`.

## Exit codes

| Code | Name | When |
| --- | --- | --- |
| 0 | ok | nothing reached the failure threshold |
| 1 | findings | a violation, or a warning with `--strict` |
| 2 | usage | bad arguments, unreadable store, configuration error |
| 3 | crash | unexpected internal error -- a bug |
| 4 | missing | a file, directory or run does not exist |

## `chronofence version`

Prints the package version, the git commit chronofence was imported from (or
`unknown`), and the environment fingerprint that goes into every manifest.

| Flag | Effect |
| --- | --- |
| `--json` | full `{version, code, environment}` |

## `chronofence demo`

Writes the synthetic fixture. It is a seeded random walk -- **not market data** --
containing a vendor correction, a mid-period membership change and a split.

| Flag | Default | Effect |
| --- | --- | --- |
| `--out PATH` | `demo-store.json` | file to write, or a directory (writes `demo-store.json` inside) |
| `--seed N` | `7` | random seed; the same seed always writes the same bytes |
| `--start DATE` | `2024-01-02` | first session (weekdays only, no holiday calendar) |
| `--sessions N` | `60` | number of sessions; must be at least 31 for the scripted events to fit |

```console
$ chronofence demo --out /tmp/demo.json --sessions 40 --seed 11
wrote 167 rows to /tmp/demo.json
snapshot  702c2cec561b092361b284cebda96625b9514a5a5d71bf0a80762b8148720a0b
  prices         161 rows
  listings         5 rows
  adjustments      1 rows
sessions  2023-01-03T00:00:00Z .. 2024-02-26T20:00:00Z
notice    synthetic fixture, not market data
```

The snapshot changes with the seed; that is the point of `--seed`. Asking for too
few sessions is a clean configuration error rather than a crash:

```console
$ chronofence demo --out /tmp/short.json --sessions 10
error: CF_CONFIG: the demo fixture needs at least 31 sessions to script its correction and split (got 10) (sessions=10, minimum=31)
$ echo $?
2
```

## `chronofence store-info`

| Flag | Effect |
| --- | --- |
| `--store PATH` | required: a store JSON file |

Prints tables, row counts, table signatures, event span and newest knowledge.

## `chronofence audit`

| Flag | Default | Effect |
| --- | --- | --- |
| `--store PATH` | required | store to audit |
| `--as-of ISO` | newest knowledge | instant to audit at |
| `--max-lag-days N` | none | staleness budget; beyond it, `CF_AUDIT_STALE_INPUT` |
| `--universe-table NAME` | `listings` | table holding membership events; `none` to skip |

Exit 1 on any `violation`; exit 1 on a `warning` too when `--strict` is given.

## `chronofence verify`

| Flag | Default | Effect |
| --- | --- | --- |
| `--ledger DIR` | `.chronofence/ledger` | ledger directory |
| `--run ID` | required | run id |
| `--store NAME=PATH` | none | repeatable: compare a supplied store with the pinned snapshot |

Runs the ledger check and the manifest audit, and reports both.

## `chronofence check-execution`

| Flag | Default | Effect |
| --- | --- | --- |
| `--model {immediate,queue,no-fill}` | `immediate` | which reference model to check |
| `--assume-within-quote` | off | declare that fills stay inside the quoted band |
| `--participation-cap FLOAT` | none | declare a maximum fill share of the parent order |

## `chronofence audit-journal`

| Flag | Effect |
| --- | --- |
| `--journal PATH` | required: a journal JSON file, as written by `Journal.to_dict()` |

Finds lookahead reads, unbounded event horizons, stale reads and the longest lag.

## What is not here

`replay` is deliberately not a CLI command. Replay needs your runner function, which
is user code: the CLI cannot know how to re-execute your strategy. Use
`Ledger.replay(...)` from Python, as in
[record and replay a run](../how-to/replay-a-run.md), and use
`chronofence verify` in CI to check that the manifest and its inputs are intact.
