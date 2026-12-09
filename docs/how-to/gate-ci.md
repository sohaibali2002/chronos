# Gate CI on temporal correctness

Three gates are worth having in CI, in increasing order of value:

1. the test suite passes;
2. the documentation builds and its links resolve;
3. every recorded run still audits clean, replays exactly, and every fill model
   still satisfies its invariants.

The third gate is the one this project exists for. It is also the cheapest, because
it works on fixtures rather than on a market data subscription.

## Exit codes are the interface

| Code | Meaning | Typical use |
| --- | --- | --- |
| 0 | nothing reached the failure threshold | merge |
| 1 | a violation, or a warning under `--strict` | block the merge |
| 2 | bad arguments, unreadable input, configuration error | fix the pipeline |
| 3 | unexpected internal error | report a bug |
| 4 | a file, store or run does not exist | fix the pipeline |

A gate should distinguish 2 and 4 from 1. A configuration error is not a finding, and
a pipeline that treats "file missing" as "strategy is wrong" wastes an afternoon.

## A workflow

```yaml
name: ci

on:
  push:
    branches: [main]
  pull_request:

permissions:
  contents: read

jobs:
  test:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - uses: actions/setup-python@v5
        with:
          python-version: "3.11"
          cache: pip
      - run: pip install -e ".[dev]"
      - run: python -m pytest
      - name: Fill model conformance
        run: chronofence check-execution --model immediate --assume-within-quote --strict
      - name: Fixture store audits clean
        run: |
          chronofence demo --out .chronofence/demo-store.json
          # The fixture deliberately has different membership at the as-of and
          # today, so the survivorship warning is expected. --allow acknowledges
          # that one code; a violation still fails the job.
          chronofence audit --store .chronofence/demo-store.json --strict \
            --allow CF_AUDIT_SURVIVORSHIP
      - name: Record and replay a run
        env:
          CHRONOFENCE_COMMIT: ${{ github.sha }}
        run: |
          python examples/guarded_backtest.py | tee run.txt
          python examples/guarded_backtest.py --replay "$(awk '/^run/ {print $2}' run.txt)"
      - name: Verify the recorded manifest
        run: |
          chronofence demo --out .chronofence/demo-store.json
          chronofence verify --ledger .chronofence/ledger \
            --run "$(awk '/^run/ {print $2}' run.txt)" \
            --store prices=.chronofence/demo-store.json

  docs:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - uses: actions/setup-python@v5
        with:
          python-version: "3.11"
          cache: pip
      - run: pip install -e ".[dev]" -r requirements-docs.txt
      - run: mkdocs build --strict
      - run: python tools/check_links.py
```

Two details matter:

* `CHRONOFENCE_COMMIT` is set explicitly. Without it the manifest records
  `commit: unknown`, `verify` warns, and `--strict` fails.
* The replay step reads the run id from the previous step's output rather than
  hard-coding it, so the gate keeps working when the fixture legitimately changes.

The demo store is written once, to `.chronofence/demo-store.json`, and every
later step reads that path: the example script and `verify` both default to it,
so there is one store on disk and no chance of auditing one file while replaying
against another.

The fixture's survivorship warning is deliberate — DELTA and GAMMA are not
members on the first session but are in today's list — so `--strict` alone would
fail the job. `--allow CF_AUDIT_SURVIVORSHIP` acknowledges that one code. It is
still printed in the log, and it cannot hide a violation: delete a column from the
fixture and the same step fails.

## Locally, via the Makefile

```console
$ make check          # tests + docs build + link check
$ make audit          # audit the demo store under --strict, acknowledging the fixture's survivorship warning
$ make replay         # record a run and replay it
$ make clean          # remove build and generated artifacts
```

`make check` is what CI runs, so a green local run is a green build.

## A pre-commit hook

If your research code lives in the same repository as the store builders, the
cheapest gate is a hook that fails a commit which changes a store without changing
the recorded snapshot id in the run that consumed it:

```bash
#!/usr/bin/env bash
set -euo pipefail
chronofence audit --store data/store.json --strict --quiet
```

`--strict` makes the survivorship warning block the commit, which is the right
default if you have decided the universe must be point-in-time. Once you have
triaged a warning you accept, name it rather than dropping `--strict`, so the gate
stays strict for every other warning:

```bash
chronofence audit --store data/store.json --strict --quiet \
  --allow CF_AUDIT_SURVIVORSHIP
```

## What this gate does not catch

* a strategy that is point-in-time correct and simply wrong;
* a store whose `knowledge_time` column was filled in by a human who guessed;
* nondeterminism from code the manifest does not see (a GPU kernel, a clock inside a
  linked library).

The gate raises the floor. It does not raise the ceiling, and it should not be sold to
a risk committee as if it did.

Next: [reference](../reference/cli.md) for every flag, or
[troubleshooting](../troubleshooting.md) when the gate fires on something you did not
expect.
