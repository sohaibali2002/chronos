# Exit codes

Every command exits with one of seven codes. Scripts should branch on these,
not on the text of the message.

| Code | Name | Meaning |
| --- | --- | --- |
| 0 | `ok` | The command completed and the trace is acceptable under the requested policy. |
| 1 | `internal` | A bug or an impossible state. Report it with the trace that triggered it. |
| 2 | `usage` | The command line was wrong: unknown command, missing `--out`, unparseable number, unknown `--ordering`, or `--allow` naming a violation code. |
| 3 | `io_error` | A file could not be opened, created or read. |
| 4 | `corrupt_data` | The trace exists but cannot be read faithfully: bad magic, CRC mismatch, truncated block, missing footer, or an unsupported format version. |
| 5 | `violation` | The trace read fine and at least one contract was violated, a `chronos lab` variant did not preserve the baseline's semantics, or `chronos gate` found an unmet acceptance criterion. |
| 6 | `indeterminate` | The order of events could not be established: the causal graph contains a cycle, a required clock is uncalibrated, `chronos replay --require-proven-order` reached a delivery whose predecessor is not joined to it by a proven edge, or `chronos invariance` found decisions that differ between admissible orderings. |

Two distinctions matter in practice:

- **4 versus 5.** Exit 4 means CHRONOS could not see the run; exit 5 means it
  saw the run and the run is wrong. Reporting 4 as "clean" is a common CI bug.
- **5 versus 6.** Exit 5 names a specific contract and event. Exit 6 says the
  question itself is unanswerable for this trace — ordering is undefined — so
  the absence of violations is not evidence of correctness.

`inspect` exits 4 only when the file is unreadable *and* nothing could be
reported; a partial report with `status: corrupt_data` still exits 4, because
the trace is not intact.

## Mapping to statuses

| `Status` | Exit |
| --- | --- |
| `ok` | 0 |
| `invalid_argument` (usage path) | 2 |
| `io_error` | 3 |
| `corrupt_data`, `unsupported`, `duplicate` | 4 |
| `contract_violation` | 5 |
| `cycle_detected`, `indeterminate`, `not_found` (uncalibrated clock) | 6 |
| anything else (`internal`, `conflict`, `out_of_range`, `buffer_full`) | 1 |

The mapping lives in one function in `apps/chronos/main.cpp`, so the CLI and an
embedding application can agree on what a failure means.
