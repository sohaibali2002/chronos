# Troubleshooting

Each entry is a symptom, its cause, and the one command that tells you which
case you are in.

## "ingest failed: duplicate", exit 4

`ingest` refuses to overwrite an existing file. That is deliberate: a ledger
never destroys evidence. Use a new name, or remove the old file yourself.

```bash
chronos ingest --out run-2.chronos --events 600 --seed 7
```

## verify exits 4 and prints no findings

The trace could not be read faithfully — truncated, bad CRC, bad magic, or a
newer format version. `verify` refuses rather than certify a partial run. Use
`inspect` to see how much survived and why:

```bash
chronos inspect run.chronos
```

The `status:` line names the failing check. If the file was copied during
capture, re-capture or copy again; there is no flag to verify a damaged trace.

## verify exits 5 but inspect says the file is fine

Exit 5 is a contract violation, not damage. Read the finding: it names the
contract and the event. Two common cases:

- **CF-05 under `captured` ordering** — the run consumed evidence that was
  stamped after the decision. That is real lookahead in the recorded delivery
  order. Re-run with `--ordering evidence_only` to ask the other question.
- **CF-03 order lifecycle** — an impossible transition, usually a source that
  sent a fill for an order it never acknowledged. Check the adapter.

## verify exits 6

Ordering is undefined for this trace: the causal graph has a cycle, or a clock
domain has no calibration. Neither is fixable by changing flags. Inspect the
clock table and the proof-graph line:

```bash
chronos inspect run.chronos --json
```

A missing calibration means the trace cannot be placed on the reference
timeline at all — the correct answer is "I do not know", not "0 violations".

## --allow did not change the outcome

`--allow CF-0N` suppresses a **warning** and prints how many were suppressed.
A violation code is recognised but cannot be suppressed. An unrecognised code
is a usage error:

```text
$ chronos verify run.chronos --allow CF-99
chronos: unrecognised contract code: CF-99
```

Exit code 2. Check the code against the [contract table](reference/contracts.md).

## autopsy prints a series with n=0

No causally linked pairs of that kind exist in the trace — for example no fills
at all. It is a property of the trace, not an error. `--json` also reports
`unpaired_acks` and `unpaired_fills`, which is where the events went.

## compare says "confounded"

The two runs saw different evidence **and** took different decisions, so no
difference can be attributed to the strategy. Replay both against one trace:

```bash
chronos replay trace.chronos --ordering evidence_only --out a
chronos replay trace.chronos --ordering evidence_only --out b
chronos compare a b
```

## The same trace verifies differently on two machines

Compare the `knowledge hash` and the ordering policy first, then `chronos
version`. Different policies legitimately produce different findings; the same
policy on the same bytes must produce the same report, and a difference there
is a bug worth reporting with the trace and both outputs.

## Everything is slow

`inspect`, `verify` and `replay` read the whole segment into memory. For very
large traces use the library's streaming reader; the CLI is a diagnostic tool,
not a capture component. See [benchmarks](benchmarks.md) for what the
writer costs per event.
