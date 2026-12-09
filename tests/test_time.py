"""Instant parsing, canonical form and ordering."""

from __future__ import annotations

from datetime import date, datetime, timedelta, timezone

import pytest

from chronofence import Instant
from chronofence.errors import InvalidInstant
from chronofence.time import NS_PER_SECOND, parse_instant


def test_iso_z_and_offset_agree() -> None:
    plain = Instant.from_iso8601("2024-03-01T14:30:00Z")
    offset = Instant.from_iso8601("2024-03-01T16:30:00+02:00")
    assert plain == offset


def test_negative_offset_crosses_the_day() -> None:
    late = Instant.from_iso8601("2024-03-01T23:30:00-05:00")
    assert late.to_iso8601() == "2024-03-02T04:30:00Z"


def test_date_only_is_midnight_utc() -> None:
    assert Instant.from_iso8601("2024-03-01").to_iso8601() == "2024-03-01T00:00:00Z"
    assert Instant.from_date(date(2024, 3, 1)) == Instant.from_iso8601("2024-03-01T00:00:00Z")


def test_sub_second_precision_survives() -> None:
    stamp = Instant.from_iso8601("2024-03-01T14:30:00.123456789Z")
    assert stamp.ns % NS_PER_SECOND == 123_456_789
    assert stamp.to_iso8601() == "2024-03-01T14:30:00.123456789Z"


@pytest.mark.parametrize(
    "text,expected",
    [
        ("2024-03-01T00:00:00.100Z", "2024-03-01T00:00:00.100Z"),
        ("2024-03-01T00:00:00.100000Z", "2024-03-01T00:00:00.100Z"),
        ("2024-03-01T00:00:00.000Z", "2024-03-01T00:00:00Z"),
        ("2024-03-01T00:00:00.123456Z", "2024-03-01T00:00:00.123456Z"),
    ],
)
def test_fraction_trimming_is_canonical(text: str, expected: str) -> None:
    assert Instant.from_iso8601(text).to_iso8601() == expected


def test_round_trip_is_idempotent() -> None:
    once = Instant.from_iso8601("2024-03-01T14:30:00.5Z")
    assert Instant.from_iso8601(once.to_iso8601()) == once


@pytest.mark.parametrize(
    "text",
    [
        "2024-03-01T14:30:00",  # no offset: ambiguous on purpose
        "01/03/2024",
        "2024-13-01",
        "yesterday",
        "",
    ],
)
def test_bad_input_is_rejected(text: str) -> None:
    with pytest.raises(InvalidInstant):
        Instant.from_iso8601(text)


def test_naive_datetime_is_rejected() -> None:
    with pytest.raises(InvalidInstant):
        Instant.from_datetime(datetime(2024, 3, 1, 14, 30))
    aware = datetime(2024, 3, 1, 14, 30, tzinfo=timezone.utc)
    assert Instant.from_datetime(aware).to_iso8601() == "2024-03-01T14:30:00Z"


def test_ordering_is_chronological() -> None:
    stamps = [
        Instant.from_iso8601("2024-03-01T00:00:00Z"),
        Instant.from_iso8601("2024-03-01T00:00:00.000000001Z"),
        Instant.from_iso8601("2023-12-31T23:59:59.999999999Z"),
    ]
    assert sorted(stamps)[0].to_iso8601() == "2023-12-31T23:59:59.999999999Z"


def test_arithmetic_and_day_bounds() -> None:
    start = Instant.from_date("2024-03-01")
    assert start.plus(days=1) == Instant.from_date("2024-03-02")
    assert start.plus(seconds=90).minus(seconds=30).ns == start.ns + 60 * NS_PER_SECOND
    assert start.day_end().to_iso8601() == "2024-03-01T23:59:59.999999999Z"
    assert start.day_end().date == "2024-03-01"
    assert start.day_end().plus(ns=1) == Instant.from_date("2024-03-02")


def test_datetime_conversion_is_microsecond_accurate() -> None:
    stamp = Instant.from_iso8601("2024-03-01T14:30:00.123456Z")
    assert stamp.to_datetime() == datetime(2024, 3, 1, 14, 30, 0, 123456, tzinfo=timezone.utc)


def test_parse_instant_accepts_the_common_spellings() -> None:
    expected = Instant.from_iso8601("2024-03-01T00:00:00Z")
    assert parse_instant("2024-03-01") == expected
    assert parse_instant(date(2024, 3, 1)) == expected
    assert parse_instant(datetime(2024, 3, 1, tzinfo=timezone.utc)) == expected
    assert parse_instant(expected) == expected
    assert parse_instant(expected.ns) == expected
    with pytest.raises(InvalidInstant):
        parse_instant(3.5)


def test_instant_refuses_float_nanoseconds() -> None:
    with pytest.raises(InvalidInstant):
        Instant(1.5)  # type: ignore[arg-type]


def test_delta_seconds() -> None:
    later = Instant.from_date("2024-03-02")
    earlier = Instant.from_date("2024-03-01")
    assert later.delta_seconds(earlier) == 86_400.0
    assert later.ns - earlier.ns == 86_400 * NS_PER_SECOND
    assert earlier.plus(days=1) == later
