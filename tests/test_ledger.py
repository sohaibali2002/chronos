"""Manifests, replay and divergence reporting.

The runs here are toy computations, but the machinery is the point: a manifest
names its inputs by content hash, and replay compares digests exactly.
"""

from __future__ import annotations

import json
import random
from dataclasses import replace
from pathlib import Path

import pytest

from chronofence import Clock, Ledger, PITStore, build_manifest, digest_result
from chronofence.errors import ConfigError, ImmutabilityError, LedgerError
from chronofence.journal import Journal
from chronofence.ledger import diff


def momentum(params: dict, seed: int, stores: dict, manifest) -> dict:
    """A deterministic 'strategy': mean of seeded noise scaled by a parameter."""
    store = stores.get("prices") or next(iter(stores.values()), None)
    if store is None:
        return {"signal": 0.0}
    rng = random.Random(seed)
    closes = [row.payload[0] for row in store.rows("prices") if row.key[0] == "ALPHA"]
    noise = rng.random()
    signal = (closes[-1] - closes[0]) / closes[0] * params.get("scale", 1.0) + noise * 1e-12
    return {"signal": round(signal, 10), "n": len(closes)}


@pytest.fixture()
def ledger(tmp_path: Path) -> Ledger:
    return Ledger(tmp_path / "ledger")


def _manifest(store: PITStore, clock: Clock, ledger: Ledger, *, seed: int = 11, wrong: bool = False):
    journal = Journal(label="test")
    journal.record(table="prices", action="frame", as_of=clock.now.ns, clock_now=clock.now.ns, rows=3)
    result = momentum({"scale": 1.0}, seed, {"prices": store}, None)
    outputs = {"result": "0" * 64 if wrong else digest_result(result), "detail": result}
    manifest = build_manifest(
        claim="momentum smoke",
        clock=clock,
        params={"scale": 1.0},
        seed=seed,
        stores={"prices": store},
        outputs=outputs,
        journal=journal,
    )
    return manifest


def test_manifest_records_inputs_journal_and_output(store: PITStore, ledger: Ledger) -> None:
    clock = Clock.at("2024-03-27T00:00:00Z")
    manifest = _manifest(store, clock, ledger)
    path = ledger.record(manifest)
    assert path.exists()
    stored = ledger.load(manifest.run_id)
    assert stored.inputs[0].snapshot_id == store.snapshot_id
    assert stored.access["reads"] == 1
    assert stored.outputs["result"] == manifest.outputs["result"]
    assert stored.created_at.to_iso8601() == "2024-03-27T00:00:00Z"
    assert json.loads(path.read_text())["digest"] == manifest.digest()


def test_run_id_is_derived_from_inputs_not_from_time(store: PITStore, ledger: Ledger) -> None:
    first = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger)
    second = _manifest(store, Clock.at("2024-04-30T00:00:00Z"), ledger)
    assert first.run_id == second.run_id
    assert first.digest() != second.digest()  # created_at differs


def test_recording_is_idempotent_but_editing_is_refused(store: PITStore, ledger: Ledger) -> None:
    clock = Clock.at("2024-03-27T00:00:00Z")
    manifest = _manifest(store, clock, ledger)
    ledger.record(manifest)
    ledger.record(manifest)  # identical content: quietly idempotent
    forged = replace(manifest, outputs={"result": "f" * 64})
    with pytest.raises(ImmutabilityError):
        ledger.record(forged)


def test_verify_is_clean_for_a_fresh_manifest(store: PITStore, ledger: Ledger) -> None:
    manifest = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger)
    ledger.record(manifest)
    report = ledger.verify(manifest.run_id, stores={"prices": store})
    assert report.ok
    assert any(f.code == "CF_LEDGER_OK" for f in report.findings)


def test_verify_detects_a_changed_input(store: PITStore, ledger: Ledger) -> None:
    manifest = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger)
    ledger.record(manifest)
    other = PITStore("prices")
    other.define_table("prices", key=["symbol"], columns=[("close", "float")])
    other.write("prices", "ZZZ", "2024-01-02", "2024-01-02T21:00:00Z", close=1.0)
    report = ledger.verify(manifest.run_id, stores={"prices": other})
    assert [f.code for f in report.violations] == ["CF_LEDGER_INPUT_CHANGED"]


def test_verify_detects_a_hand_edited_manifest(store: PITStore, ledger: Ledger) -> None:
    manifest = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger)
    path = ledger.record(manifest)
    payload = json.loads(path.read_text())
    payload["claim"] = "a better result than we actually got"
    path.write_text(json.dumps(payload), encoding="utf-8")
    report = ledger.verify(manifest.run_id)
    assert [f.code for f in report.violations] == ["CF_LEDGER_TAMPERED"]


def test_replay_reproduces_exactly(store: PITStore, ledger: Ledger) -> None:
    manifest = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger)
    ledger.record(manifest)
    result = ledger.replay(manifest.run_id, momentum, stores={"prices": store})
    assert result.ok
    assert result.actual_digest == manifest.outputs["result"]
    assert "reproduced" in result.render()


def test_replay_reports_a_divergence_with_a_path(store: PITStore, ledger: Ledger) -> None:
    manifest = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger, wrong=True)
    ledger.record(manifest)
    result = ledger.replay(manifest.run_id, momentum, stores={"prices": store})
    assert not result.ok
    assert result.divergences[0].path == "outputs.result"
    assert "DIVERGED" in result.render()


def test_replay_names_a_changed_input_rather_than_a_bare_digest(store: PITStore, ledger: Ledger) -> None:
    manifest = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger)
    ledger.record(manifest)
    other = PITStore("prices")
    other.define_table("prices", key=["symbol"], columns=[("close", "float")])
    other.write("prices", "ALPHA", "2024-01-02", "2024-01-02T21:00:00Z", close=1.0)
    other.write("prices", "ALPHA", "2024-01-03", "2024-01-03T21:00:00Z", close=1.1)
    result = ledger.replay(manifest.run_id, momentum, stores={"prices": other})
    assert not result.ok
    assert result.divergences[0].path == "inputs.prices.snapshot_id"


def test_compare_shows_only_real_differences(store: PITStore, ledger: Ledger) -> None:
    first = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger, seed=1)
    second = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger, seed=2)
    ledger.record(first)
    ledger.record(second)
    changes = ledger.compare(first.run_id, second.run_id)
    paths = {change.path for change in changes}
    assert "seed" in paths
    assert "created_at" not in paths
    assert all(change.expected != change.actual for change in changes)


def test_diff_reports_absent_keys_and_lengths() -> None:
    changes = diff({"a": 1, "b": [1, 2]}, {"a": 1, "b": [1, 2, 3], "c": True})
    paths = {change.path for change in changes}
    assert paths == {"b.length", "b[2]", "c"}


def test_a_runner_that_raises_propagates(store: PITStore, ledger: Ledger) -> None:
    manifest = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger)
    ledger.record(manifest)

    def broken(params, seed, stores, recorded):
        raise RuntimeError("strategy blew up")

    with pytest.raises(RuntimeError):
        ledger.replay(manifest.run_id, broken, stores={"prices": store})


def test_missing_run_is_a_ledger_error(ledger: Ledger) -> None:
    with pytest.raises(LedgerError):
        ledger.load("doesnotexist")


def test_ledger_lists_runs(store: PITStore, ledger: Ledger) -> None:
    manifest = _manifest(store, Clock.at("2024-03-27T00:00:00Z"), ledger)
    ledger.record(manifest)
    assert ledger.runs() == (manifest.run_id,)


def test_bad_run_id_is_refused(ledger: Ledger) -> None:
    with pytest.raises(ConfigError):
        ledger.path_for("../escape")
