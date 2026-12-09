"""Audits: findings over a store, a journal and a manifest."""

from __future__ import annotations

import pytest

from chronofence import (
    Clock,
    Fence,
    Instant,
    Journal,
    Ledger,
    PITStore,
    Universe,
    audit_journal,
    audit_manifest,
    audit_store,
    build_manifest,
    use_fence,
)
from chronofence.audit import audit_inputs


def codes(report) -> set[str]:
    return {finding.code for finding in report.findings}


def test_a_clean_store_has_no_violations(store: PITStore) -> None:
    report = audit_store(store)
    assert report.ok
    assert "CF_STORE_STRUCTURE_OK" in codes(report)
    assert "CF_AUDIT_LAG" in codes(report)


def test_survivorship_is_flagged_on_the_fixture(store: PITStore) -> None:
    """The fixture adds GAMMA and drops DELTA mid-period, on purpose."""
    report = audit_store(store)
    finding = next(f for f in report.findings if f.code == "CF_AUDIT_SURVIVORSHIP")
    assert finding.severity == "warning"
    assert finding.details["added_later"] == ["GAMMA"]
    assert finding.details["dropped_later"] == ["DELTA"]


def test_corrections_are_counted_and_named(store: PITStore) -> None:
    report = audit_store(store)
    finding = next(f for f in report.findings if f.code == "CF_AUDIT_CORRECTIONS")
    assert "revision" in finding.message


def test_empty_store_is_reported() -> None:
    report = audit_store(PITStore("empty"))
    assert "CF_AUDIT_EMPTY_STORE" in codes(report)


def test_a_stale_as_of_warns_against_the_budget(store: PITStore) -> None:
    report = audit_store(store, as_of="2024-01-05", max_lag_seconds=7 * 86_400)
    finding = next(f for f in report.findings if f.code == "CF_AUDIT_STALE_INPUT")
    assert finding.severity == "warning"


def test_a_stale_as_of_without_a_budget_is_only_a_note(store: PITStore) -> None:
    report = audit_store(store, as_of="2024-01-05")
    assert "CF_AUDIT_STALE_INPUT" not in codes(report)
    assert "CF_AUDIT_AS_OF_BEHIND" in codes(report)


def test_a_store_without_a_universe_says_so() -> None:
    store = PITStore("px")
    store.define_table("prices", key=["symbol"], columns=[("close", "float")])
    store.write("prices", "AAA", "2024-01-02", "2024-01-02T21:00:00Z", close=1.0)
    report = audit_store(store)
    assert "CF_AUDIT_NO_UNIVERSE" in codes(report)


def test_journal_with_refused_reads_is_a_violation(small_store: PITStore) -> None:
    fence = Fence(Clock.at("2024-01-02T00:00:00Z"), strict=False)
    with use_fence(fence):
        small_store.as_of("2024-01-09T00:00:00Z").frame("prices")
    report = audit_journal(fence.journal)
    assert not report.ok
    finding = next(f for f in report.findings if f.code == "CF_AUDIT_LOOKAHEAD")
    assert finding.details["examples"][0]["as_of"] == "2024-01-09T00:00:00Z"


def test_journal_without_an_event_horizon_warns(small_store: PITStore) -> None:
    fence = Fence(Clock.at("2024-03-01T00:00:00Z"))
    with use_fence(fence):
        small_store.as_of("2024-01-03T00:00:00Z").frame("prices")
    report = audit_journal(fence.journal)
    assert "CF_AUDIT_UNBOUNDED_HORIZON" in codes(report)


def test_a_bounded_journal_has_no_horizon_warning(small_store: PITStore) -> None:
    fence = Fence(Clock.at("2024-03-01T00:00:00Z"))
    with use_fence(fence):
        small_store.as_of("2024-01-03T00:00:00Z").frame("prices", event_end="2024-01-03")
    report = audit_journal(fence.journal)
    assert "CF_AUDIT_UNBOUNDED_HORIZON" not in codes(report)
    assert "CF_AUDIT_LONGEST_LAG" in codes(report)


def test_an_empty_journal_is_flagged_as_unverified() -> None:
    report = audit_journal(Journal(label="none"))
    assert "CF_AUDIT_NO_READS" in codes(report)


def test_manifest_audit_is_clean_for_a_complete_run(
    store: PITStore, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("CHRONOFENCE_COMMIT", "test-commit")
    clock = Clock.at("2024-03-27T00:00:00Z")
    journal = Journal(label="run")
    with use_fence(Fence(clock, journal=journal)):
        store.as_of(clock.now).frame("prices", event_end=clock.now)
    manifest = build_manifest(
        claim="momentum",
        clock=clock,
        params={"lookback": 20},
        seed=7,
        stores={"prices": store},
        outputs={"result": "a" * 64},
        journal=journal,
    )
    report = audit_manifest(manifest)
    assert report.ok
    assert "CF_AUDIT_RUN_OK" in codes(report)


def test_manifest_without_a_journal_or_output_is_flagged(store: PITStore) -> None:
    manifest = build_manifest(
        claim="momentum",
        clock=Clock.at("2024-03-27T00:00:00Z"),
        params={},
        seed=7,
        stores={"prices": store},
        outputs={},
    )
    report = audit_manifest(manifest)
    found = codes(report)
    assert {"CF_AUDIT_RUN_NO_JOURNAL", "CF_AUDIT_RUN_NO_OUTPUT"} <= found


def test_manifest_that_recorded_a_refused_read_is_a_violation(small_store: PITStore) -> None:
    clock = Clock.at("2024-01-02T00:00:00Z")
    fence = Fence(clock, strict=False)
    with use_fence(fence):
        small_store.as_of("2024-01-09T00:00:00Z").frame("prices")
    manifest = build_manifest(
        claim="leaky",
        clock=clock,
        params={},
        seed=0,
        stores={"prices": small_store},
        outputs={"result": "b" * 64},
        journal=fence.journal,
    )
    report = audit_manifest(manifest)
    assert "CF_AUDIT_RUN_LOOKAHEAD" in codes(report)


def test_input_mismatch_is_a_violation(store: PITStore) -> None:
    manifest = build_manifest(
        claim="x",
        clock=Clock.at("2024-03-27T00:00:00Z"),
        params={},
        seed=1,
        stores={"prices": store},
        outputs={"result": "c" * 64},
    )
    other = PITStore("prices")
    other.define_table("prices", key=["symbol"], columns=[("close", "float")])
    findings = audit_inputs(manifest, {"prices": other})
    assert [f.code for f in findings] == ["CF_AUDIT_INPUT_CHANGED"]
    assert audit_inputs(manifest, {"prices": store})[0].code == "CF_AUDIT_INPUT_OK"
    assert audit_inputs(manifest, {})[0].code == "CF_AUDIT_INPUT_MISSING"


def test_report_rendering_is_readable(store: PITStore) -> None:
    text = audit_store(store).render(show_notes=False)
    assert "warning" in text
    payload = audit_store(store).to_dict()
    assert payload["subject"].startswith("store demo")
    assert set(payload["counts"]) == {"violation", "warning", "note"}
