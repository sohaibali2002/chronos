# CLI reference

```text
chronos <command> [options]
```

Global option: `--json` switches the output to a single JSON object on stdout.
Diagnostics always go to stderr.

## `chronos version`

```text
$ chronos version
chronos 0.1.0
ledger format version: 1
compiler: gcc 12.2.0
c++ standard: 202002
```

Exits 0. Useful in a bug report: it pins the format version the binary writes.

## `chronos ingest`

```text
chronos ingest --out FILE [--events N] [--seed S] [--gap-every N] [--lookahead]
               [--manifest FILE]
chronos ingest --adapter itch --input FILE --out FILE [--mold-udp64]
               [--day-start NS] [--tape-uncertainty NS] [--price-decimals N]
               [--manifest FILE]
chronos ingest --adapter fix --input FILE --out FILE [--symbols SYM=ID,...]
               [--price-decimals N] [--manifest FILE]
```

Writes a segment from either the synthetic generator or a real capture. The
default adapter is `synthetic`, so existing invocations are unchanged.

### Synthetic (`--adapter synthetic`, the default)

Deterministic: same flags, same bytes.

| Flag | Default | Effect |
| --- | --- | --- |
| `--out FILE` | required | Destination. Refuses to overwrite an existing file (exit 4). |
| `--events N` | 600 | Events requested; the realised count is higher because each order round trip emits several. |
| `--seed S` | 1 | PRNG seed. |
| `--gap-every N` | off | Drop one message every N events on a private stream. |
| `--lookahead` | off | Plant a decision that precedes, in time, evidence it was handed. |
| `--manifest FILE` | none | Also write the run manifest as JSON. |

Prints the realised event count, the seed, which defects were planted, and the
manifest fingerprint. Exits 0, or 3 if the file cannot be created.

### ITCH 5.0 (`--adapter itch`)

Reads a NASDAQ TotalView-ITCH 5.0 message stream and writes level book events and
trade prints: order-level messages are aggregated into price-level totals, which
is a declared projection (`projection=level_aggregate`) rather than a field the
venue published. See [ingest a real capture](../how-to/ingest-real-data.md).

| Flag | Default | Effect |
| --- | --- | --- |
| `--input FILE` | required | The capture. |
| `--mold-udp64` | off | The file is MoldUDP64 packet-framed, so each message gets a real sequence number. Without it the wire has none and gap detection has no input. |
| `--day-start NS` | 0 | UTC instant the tape's `00:00:00` maps to. 0 makes the trace an ordering only. |
| `--tape-uncertainty NS` | 0 | Extra half-width added to every tape timestamp. |
| `--price-decimals N` | 4 | Venue price scale, recorded in the manifest. Not applied: prices stay integer. |
| `--manifest FILE` | none | Run manifest with the accounting and the clock domains. |

### FIX 4.4 (`--adapter fix`)

Reads a FIX 4.4 session log and maps `35=D`, `35=F` and `35=8` (by `150=`) onto
the order-lifecycle payloads. Every message must pass BodyLength, CheckSum and
duplicate-tag checks; a failure stops the import with `corrupt_data` and the byte
offset.

| Flag | Default | Effect |
| --- | --- | --- |
| `--input FILE` | required | The capture. One session per file. |
| `--symbols SYM=ID,...` | empty | Symbol → instrument table. Without it symbols are hashed (deterministic, but will not match another source's ids). |
| `--price-decimals N` | 4 | Grid the decimal prices must fit exactly. A price that does not fit is rejected, not rounded. |
| `--manifest FILE` | none | Run manifest with the accounting and the clock domains. |

Both real adapters reject generator flags (`--events`, `--seed`, `--gap-every`,
`--lookahead`) with a usage error instead of ignoring them, print
`records / events / skipped / rejected`, every note, and a warning when anything
was rejected. `--json` prints the same figures as one object. Exits 0, 2 on a
usage error, 4 when the input cannot be read or is structurally corrupt, 3 when
the segment cannot be written.

## `chronos inspect`

```text
chronos inspect FILE
```

Summarises a segment: header, clocks, event and block counts, span, streams,
sequence holes, proof-graph shape, and per-schema counts. Reads the whole file;
for a truncated file it prints what survived, names the reason, and exits 4.

The `dependencies:` and `defects:` lines that follow `proof graph` account for
the edges the graph actually contains: how many come from producer sequence
numbers, how many from order references, and how many references could not be
proven (missing order origins, duplicate submissions, duplicate sequence
numbers). `--json` exports the same numbers as `sequence_edges`,
`semantic_edges`, `missing_origins`, `duplicate_submissions`,
`duplicate_sequences` and `dependency_defects_truncated`.

## `chronos replay`

```text
chronos replay FILE [--ordering P] [--max-events N] [--require-proven-order]
```

Runs the replay session against a null target and prints what happened:
dispatched events, decisions taken, ties broken, filled volume, live orders,
the final state digest, the knowledge hash, and hole/missing-message counts.

`--max-events` bounds the work; the default is the whole file.

Two further lines account for the order itself:

```text
ordering:     201 pairs proven by an edge, 9 assumed
choices:      210 steps with more than one legal event (widest 3)
```

`proven` counts consecutive deliveries joined by a direct edge the trace
asserts; `assumed` counts choices the tie-break made among events that were
simultaneously legal. `--ordering captured` reports `0/0` for both, because it
claims nothing about order.

A third line says *why* each tie was resolved:

```text
tie reasons:  201 by edge, 9 by primary stamp, 0 by secondary stamp, 0 by id
```

`by edge` is the strongest: the chosen event was joined to the previous one by
an edge even though others were legal. `by primary stamp` and `by secondary
stamp` name which field of the tie-break decided, and `by id` means only the
event ids separated the alternatives. All five counters (including
`only_choice`, the steps with nothing to choose) sum to the events dispatched.

`--require-proven-order` stops at the first assumed pair, before dispatching
that event, with `outcome: indeterminate` and exit 6; the reason names both
event ids. It cannot be combined with `--ordering captured` (exit 2).

## `chronos verify`

```text
chronos verify FILE [--ordering P] [--allow CF-01,...] [--max-events N]
```

Runs the nine contracts and prints findings and a summary. Exits 5 on any
violation, 0 otherwise.

`--allow` takes a comma-separated list of contract codes to acknowledge.
Recognised **warning** codes are dropped from the findings and counted in an
`acknowledged: N warning(s) suppressed by --allow` line, so the suppression is
visible in the report. A violation code is recognised but cannot be
suppressed. An unrecognised code is a usage error (exit 2).

## `chronos compare`

```text
chronos compare BASELINE CANDIDATE [--ordering P]
```

Classifies the difference between two runs. Verdicts: `identical`,
`action_divergence`, `timing_divergence`, `evidence_divergence`, `confounded`.
Exit 0 for every verdict — the exit code describes whether the comparison could
be made, not what it found. See [Compare two runs](../how-to/compare-runs.md).

## `chronos scenario`

```text
chronos scenario BASE --spec FILE --out FILE [--json]
```

Applies a fault schedule to `BASE` and writes the damaged copy to `--out`. The
base segment is never modified and an existing output file is never overwritten
(exit 3). Verifies the damaged trace in capture order and compares the findings
with the file's `expect` lines.

Exit 0 when every expected contract fired, 5 when one did not, 2 for a rejected
scenario file (the message names the line), 3 when the base trace or the output
could not be read or created.

Scenario names are reported back as `scenario:<name>` in the output segment's
label, so a damaged trace is identifiable as manufactured from `inspect` alone.
See [Inject faults](../how-to/inject-faults.md) and the
[scenario file reference](scenario-file.md).

## `chronos lab`

```text
chronos lab FILE --spec FILE [--json] [--manifest FILE]
```

Replays one trace under every variant declared in the lab file and classifies
each result against the first variant, which is the baseline. Also models
execution for each variant's ordered decisions, using that variant's declared
latency and queue assumptions.

Exit 0 when every variant preserves semantics, 5 when one does not, 2 for a
rejected lab file (the message names the line), 3 when the trace or the manifest
could not be read or written.

Written output:

```text
lab: queue-sensitivity
trace: df960542364aa3a0 (410 events)
  baseline             identical
    ordering evidence_only, latency 0 ns, queue price_time, queue_ahead 0, traded 0
    decisions 10, modelled orders 2, filled 0/20 (modelled:price_time+fixed)
    identical to baseline
  pessimistic          identical
    ordering evidence_only, latency 0 ns, queue pessimistic, queue_ahead 200, traded 2000
    decisions 10, modelled orders 2, filled 20/20 (modelled:pessimistic+fixed)
    identical to baseline
verdict: 3 of 3 variant(s) preserve semantics
```

Two things in that excerpt are worth reading carefully. `filled 0/20` on the
baseline is correct rather than broken: the baseline declares no traded volume,
so its assumed tape is empty and nothing can fill. And `identical` is the
verdict because every variant took the same decisions in the same order with the
same values — the model changed, the strategy did not.

With `--json`, the object carries `command`, `lab`, `trace_fingerprint`,
`trace_events`, `semantics_preserved`, and a `variants` array whose entries hold
every declared assumption alongside the verdict and the execution totals.

See [Run a counterfactual lab](../how-to/run-a-counterfactual-lab.md) and the
[lab file reference](lab-file.md).

## `chronos autopsy`

```text
chronos autopsy FILE [--ordering P]
```

Latency between causally linked event pairs, reported as `lower`/`upper`
interval bounds. See [Autopsy a trace's latency](../how-to/autopsy-latency.md).

## `chronos invariance`

```text
chronos invariance FILE [--variants N] [--ordering P] [--json]
```

Replays the trace under several admissible orderings and compares the decisions
each produces. `--variants` (default 8, maximum 4096) includes the baseline;
variant `k` takes the `(k + position) % width`-th legal choice at each step, so
the sample is deterministic. `--ordering evidence|conservative` picks the tie
break; `captured` is refused because the file's own order is not a preference
among legal choices.

Output:

```text
verdict:      varies
variants:     3 run
decisions:    5 under the baseline order
  variant 1, decision 0: inputs_count differs (40 vs 0 events seen)
```

Exit 0 when every variant agrees, 6 when any variant diverges (`--json` exports
`verdict`, `variants_run`, `exhaustive`, `baseline_decisions`,
`divergence_count`). An agreeing sample prints a `note:` that it is a sample
unless the graph admitted exactly one order, which the report marks
`(the only admissible order)`.

## `chronos gate`

```text
chronos gate [--root DIR] [--json] [--manifest FILE]
```

Runs design document section 16.4 as ten executable criteria against `--root`
(default: the current directory) and prints one verdict per criterion with the
evidence it was based on. Exit 0 when all ten are met, 5 when any is unmet, 1
when the gate itself could not run.

`--root` is what makes the documentation criteria testable on a scratch tree: it
is the directory the Python scan and the benchmark-document check read, not a
directory anything is written to.

The gate checks *this build*: the deterministic replay, contract detection and
lab reproducibility criteria run the same synthetic fixtures the suite uses, in
memory. It re-measures nothing on a second machine. G-08 reads
`doc/benchmarks.md` for one `machine:` line per reference run; a number written
without saying which machine produced it is not evidence, and the criterion says
so.

Missing evidence is an unmet criterion, never a silent pass. See
[Run the acceptance gate](../how-to/run-the-acceptance-gate.md).

## `chronos manifest`

```text
chronos manifest FILE [--out FILE]
```

Prints the run manifest as JSON, or writes it to `--out`. The manifest carries
the fingerprint a run is identified by.

## Ordering policies

| Name | Visible when |
| --- | --- |
| `captured` | In file order, regardless of stamps. Reproduces what the system saw. |
| `evidence_only` | Its interval is fully in the past. Default. |
| `conservative` | As `evidence_only`, with ties resolved against the decision. |

An unknown policy name is a usage error (exit 2). The same policy must be used
on both sides of a `compare`.

## JSON output

Every command accepts `--json`. The top-level object always has `command`;
error objects add `status` and `reason`. Shapes are documented per command in
the how-to pages and are stable within a ledger format version.

## Exit codes

`0` ok, `1` internal, `2` usage, `3` io, `4` corrupt input, `5` contract
violation, `6` indeterminate. Full table:
[Exit codes](exit-codes.md).
