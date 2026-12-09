"""Bitemporal semantics: revisions, visibility, snapshot identity."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from chronofence import Frame, Instant, PITStore, Schema
from chronofence.errors import ImmutabilityError, SchemaError, UnknownTableError


def test_write_and_read_back(small_store: PITStore) -> None:
    view = small_store.as_of("2024-01-03T22:00:00Z")
    frame = view.frame("prices")
    assert len(frame) == 2
    assert frame.to_dicts()[0] == {
        "symbol": "AAA",
        "event_time": "2024-01-02T00:00:00Z",
        "knowledge_time": "2024-01-02T21:00:00Z",
        "revision": 1,
        "close": 10.0,
    }


def test_a_later_view_sees_a_revision_an_earlier_view_does_not(small_store: PITStore) -> None:
    small_store.write(
        "prices", "AAA", "2024-01-02", "2024-01-05T09:00:00Z", close=10.5
    )
    before = small_store.as_of("2024-01-04T00:00:00Z")
    after = small_store.as_of("2024-01-06T00:00:00Z")
    assert before.record("prices", "AAA", "2024-01-02")["close"] == 10.0
    assert before.record("prices", "AAA", "2024-01-02")["revision"] == 1
    assert after.record("prices", "AAA", "2024-01-02")["close"] == 10.5
    assert after.record("prices", "AAA", "2024-01-02")["revision"] == 2


def test_history_is_never_forgotten(small_store: PITStore) -> None:
    small_store.write("prices", "AAA", "2024-01-02", "2024-01-05T09:00:00Z", close=10.5)
    assert len(small_store.rows("prices")) == 3
    assert [row.revision for row in small_store.rows("prices") if row.event == Instant.from_date("2024-01-02").ns] == [1, 2]


def test_rewriting_history_at_an_earlier_instant_is_refused(small_store: PITStore) -> None:
    with pytest.raises(ImmutabilityError):
        small_store.write("prices", "AAA", "2024-01-02", "2024-01-01T00:00:00Z", close=9.0)


def test_conflicting_writes_at_the_same_instant_are_refused(small_store: PITStore) -> None:
    small_store.write("prices", "AAA", "2024-01-02", "2024-01-04T00:00:00Z", close=10.2)
    with pytest.raises(ImmutabilityError):
        small_store.write("prices", "AAA", "2024-01-02", "2024-01-04T00:00:00Z", close=10.3)


def test_identical_rewrite_is_idempotent(small_store: PITStore) -> None:
    revision = small_store.write("prices", "AAA", "2024-01-02", "2024-01-02T21:00:00Z", close=10.0)
    assert revision == 1
    assert len(small_store.rows("prices")) == 2


def test_unknown_table_and_bad_schema(small_store: PITStore) -> None:
    with pytest.raises(UnknownTableError):
        small_store.as_of("2024-01-03T00:00:00Z").frame("nope")
    with pytest.raises(SchemaError):
        small_store.write("prices", "AAA", "2024-01-04", "2024-01-04T21:00:00Z", turnover=1.0)
    with pytest.raises(SchemaError):
        small_store.write("prices", "AAA", "2024-01-04", "2024-01-04T21:00:00Z", close="eleven")


def test_null_is_a_fact_not_an_absence(small_store: PITStore) -> None:
    small_store.define_table("volume", key=["symbol"], columns=[("size", "int")])
    small_store.write("volume", "AAA", "2024-01-04", "2024-01-04T21:00:00Z", size=None)
    assert small_store.as_of("2024-01-05T00:00:00Z").record("volume", "AAA", "2024-01-04")["size"] is None
    assert small_store.as_of("2024-01-03T00:00:00Z").record("volume", "AAA", "2024-01-04") is None


def test_redefining_a_table_with_a_different_shape_is_refused(small_store: PITStore) -> None:
    with pytest.raises(SchemaError):
        small_store.define_table("prices", key=["symbol"], columns=[("close", "str")])
    # the same definition is a no-op
    assert small_store.define_table("prices", key=["symbol"], columns=[("close", "float")])


def test_snapshot_is_independent_of_write_order() -> None:
    def build(order: list[str]) -> PITStore:
        store = PITStore("s")
        store.define_table("t", key=["k"], columns=[("v", "float")])
        for symbol in order:
            store.write("t", symbol, "2024-01-02", "2024-01-02T21:00:00Z", v=1.5)
        return store

    assert build(["A", "B"]).snapshot_id == build(["B", "A"]).snapshot_id


def test_snapshot_changes_when_a_fact_changes(small_store: PITStore) -> None:
    before = small_store.snapshot_id
    small_store.write("prices", "AAA", "2024-01-04", "2024-01-04T21:00:00Z", close=12.0)
    assert small_store.snapshot_id != before


def test_dump_and_load_preserve_identity(small_store: PITStore, tmp_path: Path) -> None:
    target = small_store.dump(tmp_path / "store.json")
    reloaded = PITStore.load(target)
    assert reloaded.snapshot_id == small_store.snapshot_id
    assert reloaded.row_count == small_store.row_count
    assert reloaded.as_of("2024-01-03T22:00:00Z").frame("prices").content_hash() == (
        small_store.as_of("2024-01-03T22:00:00Z").frame("prices").content_hash()
    )


def test_hand_editing_a_store_file_is_detected(small_store: PITStore, tmp_path: Path) -> None:
    target = small_store.dump(tmp_path / "store.json")
    payload = json.loads(target.read_text(encoding="utf-8"))
    payload["rows"][0]["payload"][0] = 99.0
    target.write_text(json.dumps(payload), encoding="utf-8")
    with pytest.raises(ImmutabilityError):
        PITStore.load(target)
    # and the check can be waived deliberately, e.g. while repairing a file
    assert PITStore.load(target, verify=False).row_count == 2


def test_event_range_and_key_filters(small_store: PITStore) -> None:
    view = small_store.as_of("2024-01-10T00:00:00Z")
    assert len(view.frame("prices", event_start="2024-01-03")) == 1
    assert len(view.frame("prices", event_end="2024-01-02")) == 1
    assert len(view.frame("prices", keys=["AAA"])) == 2
    assert len(view.frame("prices", keys=["ZZZ"])) == 0
    assert view.event_span("prices")[0] == Instant.from_date("2024-01-02")


def test_payload_projection_keeps_the_envelope(small_store: PITStore) -> None:
    frame = small_store.as_of("2024-01-10T00:00:00Z").frame("prices", payload=["close"])
    assert frame.columns == ("symbol", "event_time", "knowledge_time", "revision", "close")


def test_latest_and_keys(small_store: PITStore) -> None:
    view = small_store.as_of("2024-01-10T00:00:00Z")
    assert view.latest("prices", "AAA")["close"] == 11.0
    assert view.latest("prices", "AAA", at_or_before="2024-01-02")["close"] == 10.0
    assert view.latest("prices", "ZZZ") is None
    assert view.keys("prices") == ("AAA",)


def test_frame_hash_distinguishes_negative_zero() -> None:
    schema = Schema.from_pairs([("x", "float")])
    positive = Frame(schema, ((0.0,),))
    negative = Frame(schema, ((-0.0,),))
    assert positive.content_hash() != negative.content_hash()


def test_frame_hash_is_stable_and_value_sensitive() -> None:
    schema = Schema.from_pairs([("symbol", "str"), ("close", "float")])
    first = Frame(schema, (("AAA", 10.1),))
    second = Frame(schema, (("AAA", 10.1),))
    changed = Frame(schema, (("AAA", 10.2),))
    assert first.content_hash() == second.content_hash()
    assert first.content_hash() != changed.content_hash()
    assert len(first.content_hash()) == 64


def test_frame_to_dicts_renders_instants(small_store: PITStore) -> None:
    record = small_store.as_of("2024-01-10T00:00:00Z").frame("prices").to_dicts()[0]
    assert record["event_time"].endswith("Z")


def test_structural_verify_passes_on_a_fresh_store(small_store: PITStore) -> None:
    findings = small_store.verify()
    assert [f.code for f in findings] == ["CF_STORE_STRUCTURE_OK"]


def test_verify_reports_a_broken_revision_run(small_store: PITStore, tmp_path: Path) -> None:
    payload = json.loads(small_store.to_json())
    payload["rows"][0]["revision"] = 3
    broken = PITStore.from_dict(payload)
    assert any(f.code == "CF_STORE_REVISION_GAP" for f in broken.verify())
