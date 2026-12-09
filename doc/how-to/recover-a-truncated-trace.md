# Recover a truncated trace

A capture process can be killed mid-write, or a file can be copied while it is
still being appended. CHRONOS treats a truncated segment as **damaged
evidence**, not as a shorter trace, and says so precisely.

## What happens

Create the condition:

```bash
SZ=$(stat -c%s base.chronos)
head -c $((SZ-1200)) base.chronos > trunc.chronos
```

`inspect` reads every block it can and reports the damage:

```text
$ chronos inspect trunc.chronos
chronos: cannot read trunc.chronos: corrupt_data (truncated block payload)
segment:      trunc.chronos
segment id:   1796778484315408261
created:      1796778484315408261 ns since epoch
label:        synthetic
status:       corrupt_data (truncated block payload)
events:       512
blocks:       1
time span:    1700000000.001 s .. 1700000000.004 s  (width 2.632 ms)
clock domains: 2
  [0] venue-publish    resolution 10 ns, floor 400 ns, calibrations 1
  [1] strategy-tsc     resolution 1 ns, floor 150 ns, calibrations 1
streams:      3, sequence holes: 0 (0 messages missing)
proof graph:  acyclic, 520 edges over 512 nodes
dependencies: 509 from sequence numbers, 11 from order references
defects:      0 missing order origins, 0 duplicate submissions, 0 duplicate sequence numbers
schemas:
  1      90
  2      292
  3      38
  4      63
  5      6
  6      6
  7      5
  10     12
```

The exit code is **4** (`corrupt_data`). The report is partial: it describes the
512 events in the one block that did survive, and the `status` line carries the
reason the rest is missing.

## Why blocks, not bytes

The ledger is written in blocks, each with its own CRC and its own length. A
block is the unit of integrity: it is either read whole or reported unread. The
first incomplete block stops the scan, so no half-decoded event ever reaches
analysis code. This is why the truncation above loses the tail rather than
corrupting a prefix.

## Verification refuses

```text
$ chronos verify trunc.chronos
chronos: cannot read trace: corrupt_data (truncated block payload)
```

`verify` exits **4** and produces no findings at all. This is deliberate. A
partial trace silently accepted by the verifier would report "0 violations"
about a run it did not see in full, and that answer is worse than no answer.

There is no flag to verify a partial trace. If you need findings, recover or
re-capture a complete trace; if you need to know *what survived*, use
`inspect`.

## Distinguishing the failure modes

| `status` | Exit | Cause |
| --- | --- | --- |
| `ok` | 0 | File is intact. |
| `corrupt_data` | 4 | Truncated block, bad CRC, bad magic, or a broken footer. |
| `unsupported` | 4 | Format version newer than this build understands. |
| `io_error` | 3 | The file could not be opened or read at all. |

The `reason` in the status line names the specific check that failed —
`truncated block payload`, `block checksum mismatch`, `bad segment magic`,
`unsupported ledger format version` — and is the string to search for in logs.
