"""Corporate actions: the arithmetic, and the as-of discipline around it."""

from __future__ import annotations

import pytest

from chronofence import CorporateActions, PITStore
from chronofence.errors import ConfigError


@pytest.fixture()
def actions() -> tuple[PITStore, CorporateActions]:
    store = PITStore("px")
    store.define_table("prices", key=["symbol"], columns=[("close", "float")])
    CorporateActions.define(store)
    for session, close in (
        ("2024-01-02", 100.0),
        ("2024-02-01", 110.0),
        ("2024-03-01", 55.0),
    ):
        store.write("prices", "AAA", session, session + "T21:00:00Z", close=close)
    corporate = CorporateActions(store)
    corporate.record(
        "AAA",
        effective="2024-02-15T00:00:00Z",
        ratio=0.5,
        knowledge="2024-02-01T21:00:00Z",
        kind="split",
    )
    return store, corporate


def test_a_split_halves_every_price_before_it(actions) -> None:
    store, corporate = actions
    view = store.as_of("2024-03-02T00:00:00Z")
    assert corporate.adjusted_price(view, "AAA", event_time="2024-01-02") == pytest.approx(50.0)
    assert corporate.adjusted_price(view, "AAA", event_time="2024-02-01") == pytest.approx(55.0)
    assert corporate.adjusted_price(view, "AAA", event_time="2024-03-01") == pytest.approx(55.0)


def test_the_factor_only_exists_once_it_is_published(actions) -> None:
    store, corporate = actions
    before_announcement = store.as_of("2024-02-01T00:00:00Z")
    assert corporate.factor(before_announcement, "AAA", event_time="2024-01-02") == 1.0
    after_announcement = store.as_of("2024-02-02T00:00:00Z")
    assert corporate.factor(after_announcement, "AAA", event_time="2024-01-02") == pytest.approx(0.5)


def test_using_the_current_factor_file_for_a_historical_series_is_a_different_answer(actions) -> None:
    """The bug the knowledge time exists to prevent, shown as two numbers."""
    store, corporate = actions
    historical = store.as_of("2024-01-15T00:00:00Z")
    hindsight = store.as_of("2024-03-02T00:00:00Z")
    assert corporate.adjusted_price(historical, "AAA", event_time="2024-01-02") == 100.0
    assert corporate.adjusted_price(hindsight, "AAA", event_time="2024-01-02") == 50.0


def test_compounding_two_actions(actions) -> None:
    store, corporate = actions
    corporate.record(
        "AAA",
        effective="2024-04-01T00:00:00Z",
        ratio=0.5,
        knowledge="2024-03-20T00:00:00Z",
        kind="split",
    )
    view = store.as_of("2024-04-02T00:00:00Z")
    assert corporate.factor(view, "AAA", event_time="2024-01-02") == pytest.approx(0.25)


def test_series_and_its_unadjusted_twin(actions) -> None:
    store, corporate = actions
    view = store.as_of("2024-03-02T00:00:00Z")
    adjusted = corporate.adjusted_series(
        view, "AAA", event_start="2024-01-01", event_end="2024-03-01"
    )
    raw = corporate.unadjusted_series(
        view, "AAA", event_start="2024-01-01", event_end="2024-03-01"
    )
    assert [price for _, price in adjusted] == [50.0, 55.0, 55.0]
    assert [price for _, price in raw] == [100.0, 110.0, 55.0]


def test_an_unknown_symbol_adjusts_to_nothing_rather_than_raising(actions) -> None:
    store, corporate = actions
    view = store.as_of("2024-03-02T00:00:00Z")
    assert corporate.adjusted_price(view, "ZZZ", event_time="2024-01-02") is None
    assert corporate.factor(view, "ZZZ", event_time="2024-01-02") == 1.0


def test_a_negative_ratio_is_refused(actions) -> None:
    _, corporate = actions
    with pytest.raises(ConfigError):
        corporate.record(
            "AAA", effective="2024-04-01", ratio=0.0, knowledge="2024-03-01T00:00:00Z"
        )


def test_the_adjustments_table_needs_a_ratio_column() -> None:
    store = PITStore("px")
    store.define_table("adjustments", key=["symbol"], columns=[("factor", "float")])
    with pytest.raises(ConfigError):
        CorporateActions(store)
