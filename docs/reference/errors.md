# Error codes and finding codes

Two namespaces, one convention: a stable `CF_*` code you can branch on, plus prose
that may change between releases. Branch on the code; read the prose.

## Exceptions (raised)

Each is a `ChronofenceError` with `.code`, `.message` and `.details`, and
`.to_dict()` for JSON.

| Code | Exception | Raised when | Exit (CLI) |
| --- | --- | --- | --- |
| `CF_LOOKAHEAD` | `LookaheadViolation` | a read claims an `as_of` or event horizon later than the run clock, or a returned row is dated later | 2 (unless caught) |
| `CF_CLOCK_REGRESSION` | `ClockRegression` | `Clock.advance_to` is asked to move backwards | 2 |
| `CF_IMMUTABLE` | `ImmutabilityError` | a revision is older than the one stored, two payloads claim one instant, a ledger run id is reused with different content, or a store file fails its snapshot check | 2 |
| `CF_SCHEMA` | `SchemaError` | a table is redefined with a different shape, a row is missing or carries an unknown column, a value does not match its dtype | 2 |
| `CF_UNKNOWN_TABLE` | `UnknownTableError` | a read names a table that was never defined | 2 |
| `CF_UNKNOWN_SYMBOL` | `UnknownSymbolError` | a key column or symbol is unknown in a context that cannot return `None` | 2 |
| `CF_BAD_TIME` | `InvalidInstant` | a timestamp does not parse, has no UTC offset, or is a float nanosecond count | 2 |
| `CF_CONFIG` | `ConfigError` | an argument or store file is unusable (missing file, bad fraction, unsupported format) | 2 |
| `CF_UNIVERSE` | `UniverseError` | a membership action is not `add`/`remove` | 2 |
| `CF_LEDGER` | `LedgerError` | a run id is not in the ledger | 4 |
| `CF_REPLAY_DIVERGENCE` | `ReplayDivergence` | reserved for callers that want a replay mismatch as an exception; `Ledger.replay` returns a `ReplayResult` instead | -- |
| `CF_CONFORMANCE` | `ConformanceFailure` | reserved for callers that want a conformance breach as an exception; `check_fill_model` returns a `Report` instead | -- |
| `CF_USAGE` | `ChronofenceError` | a malformed CLI argument such as `--store` without `NAME=PATH` | 2 |
| `CF_ERROR` | `ChronofenceError` | base class; raised directly only by library code that needs a code of its own | 2 |
| `CF_UNEXPECTED` | -- | envelope used by the CLI for an exception that is not a `ChronofenceError` (a bug) | 3 |
| `CF_MISSING` | -- | envelope used by the CLI when a file, directory or run does not exist | 4 |

`CF_REPLAY_DIVERGENCE` and `CF_CONFORMANCE` exist so that code which *prefers*
exceptions can raise them; the default paths return data, because a divergence you
can enumerate is more useful than one you catch.

## Findings (reported)

Findings carry a severity: `violation` (fails), `warning` (fails only with
`--strict`), `note` (never fails).

### Store

| Code | Severity | Meaning |
| --- | --- | --- |
| `CF_STORE_STRUCTURE_OK` | note | revisions are contiguous, payload widths match the schema |
| `CF_STORE_REVISION_GAP` | violation | a fact's revisions are not `1..n` (hand-edited file) |
| `CF_STORE_EMPTY_TABLE` | note | a table was defined with no payload columns |

### Audit -- store

| Code | Severity | Meaning |
| --- | --- | --- |
| `CF_AUDIT_EMPTY_STORE` | warning | the store holds no rows |
| `CF_AUDIT_COVERAGE` | note | row and table counts, newest knowledge |
| `CF_AUDIT_CORRECTIONS` | note | facts that are revisions of earlier ones, with examples |
| `CF_AUDIT_NO_CORRECTIONS` | note | nothing has been restated |
| `CF_AUDIT_LAG` | note | median days from event to knowledge, per table |
| `CF_AUDIT_SURVIVORSHIP` | warning | membership at the start of the period differs from today's list |
| `CF_AUDIT_UNIVERSE_STABLE` | note | membership at the start of the period equals today's list |
| `CF_AUDIT_NO_UNIVERSE` | note | no listings table; survivorship not checked |
| `CF_AUDIT_UNIVERSE_UNREADABLE` | warning | the listings table exists but is not a usable event stream |
| `CF_AUDIT_STALE_INPUT` | warning | `--as-of` trails newest knowledge by more than the lag budget |
| `CF_AUDIT_AS_OF_BEHIND` | note | `--as-of` predates newest knowledge (no budget set) |

### Audit -- journal

| Code | Severity | Meaning |
| --- | --- | --- |
| `CF_AUDIT_NO_READS` | warning | the journal is empty: nothing read, or no fence in use |
| `CF_AUDIT_READS` | note | read and row counts, tables touched, journal digest |
| `CF_AUDIT_LOOKAHEAD` | violation | the run performed reads a strict fence would have refused |
| `CF_AUDIT_UNBOUNDED_HORIZON` | warning | a data read passed no `event_end`, so only the knowledge fence protected it |
| `CF_AUDIT_STALE_READS` | warning | reads exceeded the fence's lag budget |
| `CF_AUDIT_LONGEST_LAG` | note | the read whose `as_of` trailed the clock by the most |

### Audit -- manifest and inputs

| Code | Severity | Meaning |
| --- | --- | --- |
| `CF_AUDIT_RUN` | note | claim, creation instant, seed, parameter names |
| `CF_AUDIT_RUN_OK` | note | inputs, journal and output digest all present |
| `CF_AUDIT_NO_INPUTS` | warning | no input snapshots recorded |
| `CF_AUDIT_EMPTY_INPUT` | warning | an input snapshot had zero rows |
| `CF_AUDIT_RUN_LOOKAHEAD` | violation | the recorded journal contains refused reads |
| `CF_AUDIT_RUN_NO_JOURNAL` | warning | no access journal recorded |
| `CF_AUDIT_RUN_NO_OUTPUT` | warning | no output digest, so replay has nothing to compare |
| `CF_AUDIT_NO_COMMIT` | warning | code revision unknown; set `CHRONOFENCE_COMMIT` |
| `CF_AUDIT_ENV_DRIFT` | warning | the replay environment differs from the recorded one |
| `CF_AUDIT_INPUT_OK` | note | a supplied store matches the pinned snapshot |
| `CF_AUDIT_INPUT_CHANGED` | violation | a supplied store is not the one the run consumed |
| `CF_AUDIT_INPUT_MISSING` | warning | a pinned input was not supplied |

### Ledger

| Code | Severity | Meaning |
| --- | --- | --- |
| `CF_LEDGER_OK` | note | manifest hashes to its recorded digest |
| `CF_LEDGER_TAMPERED` | violation | the file body no longer matches its digest |
| `CF_LEDGER_ID_MISMATCH` | violation | file name and body disagree about the run id |
| `CF_LEDGER_INPUT_CHANGED` | violation | a supplied store does not match the pinned snapshot |
| `CF_LEDGER_ID_NOT_DERIVED` | warning | the run id was supplied by hand rather than derived from content |
| `CF_LEDGER_NO_ACCESS_LOG` | warning | no journal summary in the manifest |
| `CF_LEDGER_NO_OUTPUT_DIGEST` | warning | no output digest |

### Execution

| Code | Severity | Meaning |
| --- | --- | --- |
| `CF_EXEC_INVARIANTS_OK` | note | every invariant held on the case grid |
| `CF_EXEC_BEFORE_ARRIVAL` | violation | a fill precedes the order's arrival |
| `CF_EXEC_TIME_ORDER` | violation | fills for one order are not chronological |
| `CF_EXEC_OVERSIZE` | violation | cumulative fill exceeds the order quantity |
| `CF_EXEC_NONDETERMINISTIC` | violation | an identical second call produced different fills |
| `CF_EXEC_PRICE_OUTSIDE_QUOTE` | violation | a declared quote-band assumption was broken |
| `CF_EXEC_PARTICIPATION_BREACH` | violation | a declared participation cap was exceeded |
| `CF_EXEC_NO_FILLS` | warning | the model filled nothing; invariants hold trivially |
| `CF_COST_OK` | note | fees are non-negative, deterministic and monotone |
| `CF_COST_NEGATIVE` | violation | a fee is negative |
| `CF_COST_NOT_MONOTONE` | violation | a larger trade is charged less at the same price |
| `CF_COST_NONDETERMINISTIC` | violation | the fee changed between identical calls |

## Stability

Codes are part of the public contract and will not be renamed in a patch or minor
release. The set may grow; a new code is a feature, not a breaking change. Anything
starting with `CF_` that is not on this page is internal -- see
`src/chronofence/` to confirm before depending on it.
