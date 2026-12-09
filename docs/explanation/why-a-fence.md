# Why a fence, not a convention

Lookahead is not usually a bug someone writes on purpose. It arrives as a convenience:
the whole history is loaded once because slicing in memory is fast; a rolling window is
computed over the full series because that is what `rolling()` does; a feature is
joined on a date because the join key was there.

Each of those is a *convention violation* -- "remember to shift by one bar" -- and
conventions fail at the speed of staff turnover.

## The three ways people try to prevent it

**Documentation.** A page that says "all features must be lagged". Cheap, and it
works exactly as well as the reviewer's memory on a Friday. It cannot be tested, so
it cannot be enforced, so it decays.

**Static analysis.** A linter or a type that marks unshifted data. Better, but it has
to understand the dataflow through pandas, numpy and your own helpers; in practice it
catches the shapes it was written for and misses the rest. It also cannot see which
*values* arrived when -- the question is not "did you shift?", it is "was this column
published before you stood?".

**A runtime guard.** The read itself consults the clock and refuses if the claim is in
the future. That is what a fence is. It works for any dataflow, because it does not
have to understand the code at all -- only the *access*.

## What "guarantee" can mean here

The fence gives a guarantee in the same sense an address sanitiser does: a property
checked at the moment of use, with a named failure, rather than a property asserted in
a document.

| Claim | Backed by |
| --- | --- |
| no read claimed an `as_of` after the clock | `Fence.begin` raises `CF_LOOKAHEAD` |
| no returned row was dated after the clock | `Fence.finish` checks the frame's maximum event time |
| a run's reads are enumerable | the journal, digest and count in the manifest |
| a result can be replayed | manifest inputs + seed + output digest |

Each of those is checked by a test in this repository, and by a line of code a reviewer
can read in a minute. None of them is a claim about profitability, or about the
strategy being sensible.

## Why a clock object instead of `datetime.now()`

If the fence compared reads against the real wall clock, it would be useless in a
backtest: every read would look legal, because every historical row is in the past.

The clock is injected so the run can stand at *any* instant -- 2024-01-16T21:30 for a
replay of that decision, or now for live trading. The single rule "a read may not
exceed `clock.now`" then covers both modes, and a replayed run stands at exactly the
instant it claims.

The cost is that the strategy must not call `datetime.now()` itself. Nothing enforces
that, and no library can: the fence covers reads through the store, not the
interpreter's clock. What the manifest does is make the omission visible, because the
run's `created_at` is the run clock, so a strategy that quietly read the wall clock
will produce results that do not replay.

## Strict, soft, and why both exist

`Fence(clock)` raises. `Fence(clock, strict=False)` records and continues.

Soft mode is not a compromise; it is the adoption path. A codebase with years of
lookahead bugs cannot be switched to hard failures in one commit, because the first
failure stops every test. Soft mode runs the existing suite, collects the violations,
and produces the same `CF_AUDIT_LOOKAHEAD` code the strict mode raises, so the triage
list is the fix list.

What soft mode must not become is a permanent setting. A run with refused reads in its
journal is a run whose results are contaminated, and `audit_manifest` says so with a
violation. The mode is for migration, and the journal makes staying in it visible.

## Scope discipline

The fence guards `PITStore` reads. It does not guard:

* `pandas.read_csv` or any other file read;
* a database query through a different client;
* `datetime.now()`, `time.time()`, `random.random()`;
* a network call.

This is a real limit, not a footnote. A pipeline where half the data enters through
`read_csv` gets half the protection, and the journal will show a suspiciously small
number of reads rather than an error. Two honest responses: move those reads into a
store, or say in the review that coverage is partial.

The narrower scope is what makes the guarantee credible. A tool that claimed to guard
"all data access" would either be a full data platform -- which this deliberately is
not -- or be overstating.

## The cost of the fence

| Cost | Reality |
| --- | --- |
| A clock in the call path | the loader needs it; one parameter, passed once |
| `as_of` on every read | it is the value you already decided when you chose the bar |
| slower reads | an extra check per read, negligible against parsing |
| a journal that grows | one entry per read; the fixture's 301-read run records 301 entries |

For a research run of a few thousand reads the journal is a small file. For a
production service it would be a stream; the format is a list of records for exactly
that reason.

Next: [what reproducibility buys you](reproducibility.md).
