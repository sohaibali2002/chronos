# Run the acceptance gate

The design document states ten "minimum v1 gates" in section 16.4 — properties
the framework must hold before its output can be cited. `chronos gate` turns
that list into an executable checklist, so the claim "v1 criteria are met" is a
command with an exit code instead of a paragraph.

```console
$ chronos gate --root .
CHRONOS acceptance gate (design document section 16.4)
criteria: 10  met: 9

[met  ] G-01 deterministic replay of a fully specified trace
         evidence: 947 events regenerate byte-identically; ...
...
[UNMET] G-08 documented capture overhead across at least two hardware configurations
         evidence: 1 documented hardware configuration(s) in ./doc/benchmarks.md ...
...
9 of 10 acceptance criteria met; unmet: G-08
```

Exit `0` means every criterion is met; `5` means at least one is not; `1` means
the gate itself could not run, which is a bug rather than a failed criterion.

## What each criterion actually checks

| Code | Criterion | Evidence the gate reports |
| --- | --- | --- |
| G-01 | Deterministic replay | Three replays of one trace produce identical knowledge and state fingerprints. |
| G-02 | Gap, duplicate and drop handling | One planted fault per class, each detected as a finding. |
| G-03 | No silent loss under queue or book overflow | 144 levels fed into a 128-level book: `book_overflow` fires and the kept depth is reported. |
| G-04 | Strategy-visible state reconstruction | Every probed decision saw a two-sided book, and the probe's state digest matches the verifier's. |
| G-05 | Differential comparison of two independent implementations | A second, deliberately simple C++ book applies the same events; levels are compared one by one. |
| G-06 | Curated causality and order-state violations are detected | Four planted faults — lookahead, clock step, truncated payload, fill past full — each produce a finding *and* the plant is confirmed to have changed an event. |
| G-07 | Every lab run has a reproducible manifest | The same lab run twice yields the same fingerprint; declared assumptions are present. |
| G-08 | Documented overhead on two hardware configurations | `doc/benchmarks.md` holds at least two `machine:` lines. Documentation only — the gate does not re-measure. |
| G-09 | Observed, reconstructed and modelled outcomes stay distinct | Labels on twin fills, lab execution and record headers are mutually distinct. |
| G-10 | No Python in the runtime or build path | A scan of the tree finds zero `.py` sources and zero build-file references. |

Two properties are worth naming because they are what make the gate credible:

- **A criterion without evidence is unmet.** The gate never reports a pass it
  could not back with an observation. If a fixture cannot be produced, the
  criterion fails with the reason instead of being skipped.
- **A detection check confirms the damage was planted.** For G-06 the gate reads
  back the scenario's own evidence and requires that at least one event was
  actually changed. "No finding" on an unmodified trace is a correct result for
  a clean trace, and would be a false pass for a detection criterion.

## Why G-08 can be unmet on a correct build

G-08 is a documentation claim: an overhead figure observed on at least two
distinct hardware configurations. One machine cannot produce the second
configuration honestly, so the gate reports it unmet until someone runs
`build/chronos_bench` on a second machine and adds a section to
`doc/benchmarks.md` whose first line reads:

```text
machine: <one line: CPU, OS, compiler, build type>
```

then the verbatim output. The gate counts `machine:` lines; it does not read the
numbers, and it says so in its own evidence line. Treat an unmet G-08 as "the
documentation is incomplete", not "the code is broken" — and do not close it by
inventing a row.

## Using it in CI

The gate is fast (tens of milliseconds) and needs only a configured root, so it
can run on every build:

```console
$ cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
$ cmake --build build
$ ./build/chronos gate --root .
```

`make check` deliberately does **not** run the gate: the build would fail on a
documentation gap that is not the change's fault. Run it as its own step and
decide explicitly whether G-08 is expected to be met. The repository's CI runs
the test suite only; add the gate as a separate job if you want the checklist
enforced.

## Archiving a run

`--manifest FILE` writes every verdict with its evidence to a fingerprintable
manifest in the project's usual `key=value` text format, on the same machinery
as the other commands. An archived gate run answers later questions — which
criteria passed, on which evidence — without trusting a CI badge:

```console
$ chronos gate --root . --manifest gate.txt
$ head -4 gate.txt
chronos-manifest 1
chronos.version=0.1.0
gate.0.evidence=947 events regenerate byte-identically; knowledge_hash\=... state_digest\=...
gate.0.id=G-01
```

The manifest never stores its own digest: `fingerprint` is computed from the
fields, so a hand-edited copy fails the digest check instead of carrying a stale
stamp.

## JSON

`--json` prints the same verdicts as objects, for a dashboard:

```json
{
  "command": "gate",
  "root": ".",
  "total": 10,
  "met_count": 9,
  "all_met": false,
  "criteria": [
    { "id": "G-01", "requirement": "...", "met": true, "evidence": "..." }
  ]
}
```

The shapes are stable within a ledger format version. Parse `all_met` or
`met_count`; do not parse the evidence strings.
