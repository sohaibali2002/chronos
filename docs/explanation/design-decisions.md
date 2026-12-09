# Design decisions

Short records of decisions that shaped the library, with the alternative that was
rejected and the cost that was accepted. Written so a reader who disagrees can see
exactly what they are disagreeing with.

## D1 -- No runtime dependencies

**Decision.** chronofence imports only the standard library. pandas is an optional
extra used by `Frame.to_pandas()`.

**Why.** The library has to sit inside other people's pipelines, next to their pinned
numpy and pandas. A guard that fights a dependency resolver and a version conflict
becomes a month-long procurement problem.

**Cost.** `Frame` is a small columnar type of its own rather than a pandas wrapper, so
converting costs a copy at the boundary. Users who want pandas get it explicitly.

**Rejected.** A pandas-native API (`DataFrame` in, `DataFrame` out) would be more
familiar and far harder to make hashable and deterministic.

## D2 -- Time is integer nanoseconds since the epoch

**Decision.** `Instant` holds an `int`; there is no float time anywhere.

**Why.** Ordering must be exact (two revisions of the same tick), comparison must be
identical across platforms, and hashing must be stable. `datetime` stops at
microseconds; floats lose precision by construction.

**Cost.** Conversion to and from `datetime` is lossy in the last nanoseconds and is
documented as such.

## D3 -- The store is append-only; there is no delete

**Decision.** Corrections are new rows with a higher revision. Nothing is removed.

**Why.** A history you can edit is a history that can be edited out from under a
result. An audit that cannot see a deletion cannot audit.

**Cost.** Correction-heavy feeds grow. The alternative -- soft deletes with a flag --
was rejected because every reader then has to remember to filter, which is the same
class of forgetting this library exists to remove.

## D4 -- Enforcement at runtime, not in types or linters

**Decision.** A `Fence` checks reads against a `Clock`.

**Why.** Static analysis has to model the dataflow through pandas, numpy and user
helpers; the runtime check only has to see the access. See
[why a fence](why-a-fence.md).

**Cost.** The strategy must not bypass the store, and the fence cannot see reads that
do.

## D5 -- The fence is a `contextvar`, not a global

**Decision.** `use_fence(fence)` sets a `ContextVar`; `store.as_of(..., fence=fence)`
is the explicit alternative.

**Why.** Threads and asyncio tasks must not share a clock. A global would make two
concurrent backtests interfere, and the resulting bugs would be intermittent -- the
worst kind.

**Cost.** A view created outside a fence stays unguarded inside one. The binding is at
creation, which is documented and is the behaviour you want: the claim is checked when
it is made.

## D6 -- Findings are data; exceptions are for broken contracts

**Decision.** `check_fill_model`, `audit_*` and `Ledger.replay` return reports.
`CF_CONFORMANCE` and `CF_REPLAY_DIVERGENCE` exist for callers who prefer exceptions,
but nothing in the default path raises them.

**Why.** A report can list ten violations; an exception reports the first. Review work
is about the list.

**Cost.** Two ways to consume the same result, and callers must check `.ok`.

## D7 -- Error and finding codes are the contract

**Decision.** `CF_*` codes are stable; prose is not.

**Why.** A CI gate or a dashboard should branch on `CF_AUDIT_SURVIVORSHIP`, not on a
sentence that will be reworded in the next minor release.

**Cost.** The code set can only grow. Every new code is a public commitment.

## D8 -- The store format is JSON, not a database

**Decision.** One JSON document, `chronofence.store/1`.

**Why.** A fixture, a replay input and a review artifact can be the same file, and the
file can be diffed and hashed. Nothing in the fence depends on the storage engine.

**Cost.** Linear scans and poor density at scale. The documented answer is an adapter
to your own store that honours the same row contract; that adapter does not exist yet.

## D9 -- Replay is a library call, not a CLI command

**Decision.** `Ledger.replay(run_id, runner, stores=...)`; the CLI only verifies
manifests.

**Why.** Replaying needs your runner function. A CLI that imported and executed
arbitrary user code by path would be a security problem dressed as a convenience.

**Cost.** One more line in your pipeline. `examples/guarded_backtest.py` shows the
whole shape.

## D10 -- Reference fill models are illustrations, not calibrations

**Decision.** `ImmediateModel` and `QueueModel` are documented as simple reference
models.

**Why.** Claiming a synthetic fill model is realistic invites exactly the overstatement
this project is trying to avoid. What the suite verifies is internal consistency and
declared invariants.

**Cost.** Users who want a realistic model must write and validate their own -- which
they must do regardless of what any library ships.

## D11 -- Soft mode exists, and is meant to be temporary

**Decision.** `Fence(strict=False)` records instead of raising.

**Why.** A codebase with years of lookahead bugs cannot switch to hard failures in one
commit; the first failure stops every test. Measuring first is how the fixes get
prioritised.

**Cost.** A team can leave it on for ever. Mitigation: the manifest records refused
reads, and `audit_manifest` reports them as a violation, so staying in soft mode is
visible rather than private.

## D12 -- The knowledge time is trusted, and that is stated

**Decision.** No validation that a `knowledge_time` is plausible.

**Why.** Any heuristic ("a close cannot be known before its session") would reject
legitimate records -- pre-announced index changes, scheduled dividends, settlement
dates -- and would encourage fudging the column to pass.

**Cost.** A fabricated `knowledge_time` produces a self-consistent, wrong system. The
library says plainly that filling that column honestly is a data-engineering
responsibility; see [the bitemporal model](bitemporal-model.md).
