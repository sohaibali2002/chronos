"""Universe reconstruction: additions, deletions and retroactive corrections."""

from __future__ import annotations

import pytest

from chronofence import PITStore, Universe
from chronofence.errors import ConfigError, UniverseError


@pytest.fixture()
def members() -> Universe:
    store = PITStore("idx")
    Universe.define(store)
    universe = Universe(store)
    universe.seed(
        [
            ("AAA", "add", "2020-01-02", "2020-01-02T22:00:00Z"),
            ("BBB", "add", "2020-01-02", "2020-01-02T22:00:00Z"),
            ("CCC", "add", "2021-06-01", "2021-05-28T22:00:00Z"),
            ("AAA", "remove", "2022-03-01", "2022-03-01T22:00:00Z"),
        ]
    )
    return universe


def test_membership_at_a_past_date(members: Universe) -> None:
    assert members.members_at(as_of="2020-02-01", on="2020-02-01") == ("AAA", "BBB")
    assert members.members_at(as_of="2021-07-01", on="2021-07-01") == ("AAA", "BBB", "CCC")


def test_before_the_addition_the_name_is_absent(members: Universe) -> None:
    """A 2020 backtest cannot see a name that joined in 2021."""
    assert "CCC" not in members.members_at(as_of="2021-07-01", on="2020-02-01")


def test_a_deletion_removes_the_name_from_then_on(members: Universe) -> None:
    assert "AAA" in members.members_at(as_of="2022-03-02", on="2022-02-01")
    assert "AAA" not in members.members_at(as_of="2022-03-02", on="2022-04-01")


def test_knowing_later_does_not_let_you_see_a_later_addition(members: Universe) -> None:
    """The as-of/knowledge split is the whole point: a 2020 run stays 2020."""
    assert members.members_at(as_of="2021-05-01", on="2020-02-01") == ("AAA", "BBB")
    assert "CCC" in members.members_at(as_of="2021-07-01", on="2021-07-01")


def test_a_retroactive_correction_does_not_rewrite_the_past(members: Universe) -> None:
    before = members.members_at(as_of="2021-07-01", on="2021-07-01")
    # the provider reclassifies CCC: it was never admitted, published in 2023
    members.record("CCC", "remove", "2021-06-01", "2023-01-05T22:00:00Z")
    assert members.members_at(as_of="2021-07-01", on="2021-07-01") == before
    revised = members.members_at(as_of="2023-06-01", on="2021-07-01")
    assert "CCC" not in revised


def test_survivorship_gap_names_both_directions(members: Universe) -> None:
    gap = members.survivorship_gap(as_of="2023-01-01", on="2020-02-01")
    assert gap["historical"] == ["AAA", "BBB"]
    assert gap["current"] == ["BBB", "CCC"]
    assert gap["added_later"] == ["CCC"]
    assert gap["dropped_later"] == ["AAA"]
    assert gap["overlap"] == 1


def test_timeline_shows_each_transition(members: Universe) -> None:
    timeline = members.timeline(as_of="2023-01-01")
    assert timeline[1][1] == ("AAA", "BBB")
    assert timeline[-1][1] == ("BBB", "CCC")


def test_unknown_action_is_refused(members: Universe) -> None:
    with pytest.raises(UniverseError):
        members.record("DDD", "suspend", "2022-01-01", "2022-01-01T22:00:00Z")


def test_listings_table_needs_an_action_column() -> None:
    store = PITStore("idx")
    store.define_table("listings", key=["symbol"], columns=[("note", "str")])
    with pytest.raises(ConfigError):
        Universe(store)


def test_empty_universe() -> None:
    store = PITStore("idx")
    Universe.define(store)
    assert Universe(store).members_now() == ()
