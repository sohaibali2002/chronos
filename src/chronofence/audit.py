"""Audits: turning the guarantees into a report a reviewer can read.

The library can refuse a bad read at the moment it happens.  The audit answers
the next question, the one that gets asked in review and in a post-mortem: *what
did this run actually touch, and were the temporal assumptions sound?*  It reads
three things -- the store, the access journal, and the manifest -- and produces
findings with severities a CI gate can act on.

An audit is evidence, not a proof.  It can show that a run never read the future;
it cannot show that a strategy is sound, and it cannot see reads that bypassed the
store entirely (a ``pd.read_csv`` of a vendor file, for instance).  The journal's
coverage is exactly the coverage of the fence.
"""

from __future__ import annotations

import statistics
from typing import Any, Iterable, Mapping

from .errors import ChronofenceError
from .findings import Finding, Report
from .journal import Journal
from .ledger import RunManifest
from .store import PITStore
from .time import Instant, parse_instant
from .universe import LISTINGS_TABLE, Universe

__all__ = ["audit_store", "audit_journal", "audit_manifest", "audit_inputs"]


def _median(values: Iterable[float]) -> float | None:
    collected = list(values)
    if not collected:
        return None
    return statistics.median(collected)


def audit_store(
    store: PITStore,
    *,
    as_of: Instant | str | None = None,
    max_lag_seconds: float | None = None,
    universe_table: str | None = LISTINGS_TABLE,
) -> Report:
    """Structural and point-in-time checks over one store."""
    report = Report(subject=f"store {store.name} (snapshot {store.snapshot_id[:12]})")
    report.extend(store.verify())

    latest = store.latest_knowledge()
    horizon = parse_instant(as_of) if as_of is not None else latest
    if latest is None:
        report.warning("CF_AUDIT_EMPTY_STORE", "store holds no rows")
        return report
    assert horizon is not None

    report.note(
        "CF_AUDIT_COVERAGE",
        f"{store.row_count} rows in {len(store.tables)} table(s)",
        tables={name: len(store.rows(name)) for name in store.tables},
        latest_knowledge=latest.to_iso8601(),
    )

    if horizon.ns < latest.ns:
        gap_seconds = (latest.ns - horizon.ns) / 1_000_000_000
        if max_lag_seconds is not None and gap_seconds > max_lag_seconds:
            report.warning(
                "CF_AUDIT_STALE_INPUT",
                "the requested as-of trails the newest knowledge in the store by more than the lag budget",
                as_of=horizon.to_iso8601(),
                latest_knowledge=latest.to_iso8601(),
                lag_days=round(gap_seconds / 86_400, 3),
                budget_days=round(max_lag_seconds / 86_400, 3),
            )
        else:
            report.note(
                "CF_AUDIT_AS_OF_BEHIND",
                "the requested as-of predates the newest knowledge in the store",
                as_of=horizon.to_iso8601(),
                lag_days=round(gap_seconds / 86_400, 3),
            )

    # corrections: how much of this history is a revision of something earlier
    corrections: list[dict[str, Any]] = []
    for table in store.tables:
        definition = store.table(table)
        for row in store.rows(table):
            if row.revision > 1:
                corrections.append(
                    {
                        "table": table,
                        "key": list(row.key),
                        "event_time": row.event_time.to_iso8601(),
                        "revision": row.revision,
                        "knowledge_time": row.knowledge_time.to_iso8601(),
                    }
                )
                if len(corrections) > 25:
                    break
    if corrections:
        report.note(
            "CF_AUDIT_CORRECTIONS",
            f"{len(corrections)} fact(s) are revisions of earlier ones; "
            "the earlier values are still stored and still visible to runs that predate the revision",
            examples=corrections[:3],
        )
    else:
        report.note("CF_AUDIT_NO_CORRECTIONS", "no fact in this store has been revised")

    # lag between an event and the moment it became knowable
    lags: dict[str, list[float]] = {}
    for table in store.tables:
        for row in store.rows(table):
            lags.setdefault(table, []).append((row.knowledge - row.event) / 86_400_000_000_000)
    report.note(
        "CF_AUDIT_LAG",
        "median days between an event and the moment it became knowable",
        by_table={table: _median(values) for table, values in lags.items()},
    )

    # survivorship: is the historical universe different from today's?
    if universe_table is not None and universe_table in store.tables:
        try:
            universe = Universe(store, table=universe_table)
            span = store.event_span()
            # Comparing today's list with today's membership is vacuous, so the
            # comparison is made at the start of the store's history, which is
            # the case that actually biases a backtest.
            on = span[0] if span is not None and span[0].ns < horizon.ns else horizon
            gap = universe.survivorship_gap(as_of=horizon, on=on)
            if gap["added_later"] or gap["dropped_later"]:
                report.warning(
                    "CF_AUDIT_SURVIVORSHIP",
                    "membership differs between this as-of and today's list; "
                    "a universe built from today's members would be biased",
                    on=gap["on"],
                    added_later=gap["added_later"][:10],
                    dropped_later=gap["dropped_later"][:10],
                    members_then=len(gap["historical"]),
                    members_now=len(gap["current"]),
                )
            else:
                report.note(
                    "CF_AUDIT_UNIVERSE_STABLE",
                    "membership at the start of the period equals today's list",
                    members=len(gap["current"]),
                )
        except ChronofenceError as exc:
            report.warning(
                "CF_AUDIT_UNIVERSE_UNREADABLE",
                "the listings table could not be interpreted as a membership stream",
                error=str(exc),
            )
    elif universe_table is not None:
        report.note(
            "CF_AUDIT_NO_UNIVERSE",
            f"no {universe_table!r} table; survivorship cannot be checked in this store",
        )
    return report


def audit_journal(journal: Journal, *, lag_budget_seconds: float | None = None) -> Report:
    """Check the reads a run performed, as recorded by the fence."""
    report = Report(subject=f"access journal ({journal.label or 'unlabelled'})")
    if len(journal) == 0:
        report.warning(
            "CF_AUDIT_NO_READS",
            "the journal is empty: either nothing was read, or the run did not use the fence",
        )
        return report

    report.note(
        "CF_AUDIT_READS",
        f"{len(journal)} reads, {journal.total_rows} rows, tables {list(journal.tables_read())}",
        digest=journal.digest()[:16],
    )

    if journal.refused:
        report.violation(
            "CF_AUDIT_LOOKAHEAD",
            f"{len(journal.refused)} read(s) were refused for looking ahead; "
            "the run continued in non-strict mode and its results are contaminated",
            examples=[entry.to_dict() for entry in journal.refused[:5]],
        )

    unbounded = [
        entry for entry in journal if entry.action == "frame" and entry.event_end is None
    ]
    if unbounded:
        report.warning(
            "CF_AUDIT_UNBOUNDED_HORIZON",
            f"{len(unbounded)} read(s) had no event horizon, so a mis-stamped future row "
            "would have been admitted; the event fence caught none",
            tables=sorted({entry.table for entry in unbounded}),
        )

    if journal.stale:
        report.warning(
            "CF_AUDIT_STALE_READS",
            f"{len(journal.stale)} read(s) exceeded the lag budget",
            worst=journal.stale[0].to_dict(),
        )

    longest = journal.longest_lag()
    if longest is not None:
        lag_days = (longest.clock_now - longest.as_of) / 86_400_000_000_000
        severity_note = (
            "read whose as-of trailed the run clock by the most"
            if lag_budget_seconds is None or lag_days * 86_400 <= lag_budget_seconds
            else "read beyond the lag budget"
        )
        report.note(
            "CF_AUDIT_LONGEST_LAG",
            severity_note,
            table=longest.table,
            as_of=Instant(longest.as_of).to_iso8601(),
            clock_now=Instant(longest.clock_now).to_iso8601(),
            lag_days=round(lag_days, 3),
        )
    return report


def audit_manifest(manifest: RunManifest, *, environment: Mapping[str, Any] | None = None) -> Report:
    """Check that a manifest records enough to reproduce and to audit its run."""
    report = Report(subject=f"run {manifest.run_id}")
    report.note(
        "CF_AUDIT_RUN",
        manifest.claim or "(no claim recorded)",
        created_at=manifest.created_at.to_iso8601(),
        seed=manifest.seed,
        params=sorted(manifest.params),
    )
    if not manifest.inputs:
        report.warning(
            "CF_AUDIT_NO_INPUTS",
            "the run recorded no input snapshots, so its data cannot be pinned",
        )
    for ref in manifest.inputs:
        if ref.rows == 0:
            report.warning("CF_AUDIT_EMPTY_INPUT", f"input {ref.name!r} was empty", snapshot=ref.snapshot_id)
    refused = int(manifest.access.get("refused", 0) or 0)
    if refused:
        report.violation(
            "CF_AUDIT_RUN_LOOKAHEAD",
            f"the recorded access journal contains {refused} refused read(s)",
            run_id=manifest.run_id,
        )
    if not manifest.access:
        report.warning(
            "CF_AUDIT_RUN_NO_JOURNAL",
            "the manifest carries no access journal; the run's reads cannot be reviewed",
        )
    if manifest.outputs.get("result") is None:
        report.warning(
            "CF_AUDIT_RUN_NO_OUTPUT",
            "the manifest records no output digest; the run cannot be replayed",
        )
    if not manifest.code.get("commit") or manifest.code.get("commit") == "unknown":
        report.warning(
            "CF_AUDIT_NO_COMMIT",
            "the code revision is unknown; set CHRONOFENCE_COMMIT in CI to record it",
            code=manifest.code,
        )
    if environment:
        recorded = manifest.environment.get("python")
        current = environment.get("python")
        if recorded and current and recorded != current:
            report.warning(
                "CF_AUDIT_ENV_DRIFT",
                "the replay environment differs from the recorded one",
                recorded_python=recorded,
                current_python=current,
            )
    if report.ok:
        report.note("CF_AUDIT_RUN_OK", "manifest carries inputs, journal and output digest")
    return report


def audit_inputs(
    manifest: RunManifest, stores: Mapping[str, PITStore]
) -> tuple[Finding, ...]:
    """Compare supplied stores against the snapshots a manifest pinned."""
    findings: list[Finding] = []
    for ref in manifest.inputs:
        supplied = stores.get(ref.name)
        if supplied is None:
            findings.append(
                Finding(
                    code="CF_AUDIT_INPUT_MISSING",
                    severity="warning",
                    message=f"input {ref.name!r} was not supplied to the audit",
                    details={"recorded": ref.snapshot_id},
                )
            )
        elif supplied.snapshot_id != ref.snapshot_id:
            findings.append(
                Finding(
                    code="CF_AUDIT_INPUT_CHANGED",
                    severity="violation",
                    message=f"input {ref.name!r} does not match the recorded snapshot",
                    details={"recorded": ref.snapshot_id, "supplied": supplied.snapshot_id},
                )
            )
        else:
            findings.append(
                Finding(
                    code="CF_AUDIT_INPUT_OK",
                    severity="note",
                    message=f"input {ref.name!r} matches the recorded snapshot",
                    details={"snapshot": ref.snapshot_id},
                )
            )
    return tuple(findings)
