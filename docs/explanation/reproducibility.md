# What reproducibility buys you

A result nobody can reproduce is an anecdote. A result everybody can reproduce is
evidence. The difference is not effort, it is bookkeeping -- and bookkeeping is the
part a machine should do.

## The question that actually gets asked

"Has this degraded, or has the data changed?" is the most common and most expensive
question in quantitative research. It has three possible answers, and without
reproducibility you cannot distinguish them:

| Answer | What it looks like |
| --- | --- |
| the code changed | the result moved and the inputs did not |
| the data changed | the result moved and the code did not |
| the world changed (nondeterminism) | the result moves on every run |

A manifest turns this into a diff. `ledger.compare(a, b)` prints `params.lookback:
expected 5, got 10` or `inputs.prices.snapshot_id: expected 71e5..., got 3b2c...`, and
you stop guessing.

## Content addressing, not paths

Inputs are pinned by `snapshot_id`, a hash of the tables and rows. That has three
consequences that paths do not give you:

* moving or renaming a store does not invalidate a run;
* two stores with the same id hold the same facts, whatever their files are called;
* a single changed cell changes the id, so "same data?" is a string comparison.

The hash is over the *canonical* form: sorted tables, sorted rows, payload columns in
declared order, floats encoded as `float.hex()`. `-0.0` and `0.0` hash differently,
which is correct: they are different values that compare equal, and a silent
collapse between them is exactly the sort of drift that makes a replay "work" by
accident.

## Determinism is a discipline, not a switch

Nothing in this library can stop a strategy from calling `random.random()`. What it
can do is make the consequence visible: the same inputs produce a different digest,
and replay says so.

The traps that show up in practice:

| Trap | Symptom | Fix |
| --- | --- | --- |
| `random` without a seed | different digest every run | take `seed` from the manifest, or derive from a stable hash of a label |
| iterating a `set` | order varies with hash randomisation | sort before iterating, or use a list |
| float accumulation in a different order | last digits differ | fix the order; the digest is exact, not tolerant |
| wall clock read inside the compute | result depends on the day | use the run `Clock` |
| a linked native library | drift after an upgrade | record the version in `environment`, and pin it |

The last one is real and the library only *detects* it after the fact. Pinning build
environments is your job; a manifest tells you when it bit.

## What a digest proves, and what it does not

A digest proves the bytes are the same. It does not prove:

* **correctness.** A wrong strategy replays perfectly.
* **honesty.** Someone who edits code and re-records the manifest gets a consistent
  lie. Signing manifests with a key you control is the next step, and is not in this
  version.
* **independence of the environment.** A matching digest on a different python minor
  version is luck or determinism, not a guarantee.

This is worth stating in a review document as bluntly as here. A reproducibility
system that is sold as "we can prove our backtests are right" will be asked to prove
it in front of people who will find the gap.

## The ledger is append-only

A run id is derived from claim, parameters, seed, inputs and code identity. Recording
the same manifest twice is a no-op; recording *different* content under a used id
raises `CF_IMMUTABLE`.

That is the same principle as the store: history is not editable. A ledger you can
rewrite is a ledger whose entries mean nothing. Superseding a run means recording a
new one, and the old one stays visible -- including its mistakes, which is the point.

## Where this fits in a research process

```text
idea -> code change -> guarded run -> manifest -> review
                            |            |
                    access journal   inputs pinned
                            |            |
                      audit findings   replay on demand
```

The manifest is the artifact a reviewer asks for, the record a quarter-end audit
samples, and the fixture a CI gate replays. All three are the same file.

Next: [design decisions](design-decisions.md), including the ones that went the other
way.
