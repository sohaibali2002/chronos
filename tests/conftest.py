"""Shared fixtures.

The store is the synthetic one from :mod:`chronofence.fixtures`: a seeded random
walk with a vendor correction, a mid-period index change and a split.  Tests that
need an exact shape build their own stores instead.
"""

from __future__ import annotations

import pytest

from chronofence import Clock, Fence
from chronofence.fixtures import DemoSpec, demo_store
from chronofence.store import PITStore


@pytest.fixture()
def store() -> PITStore:
    return demo_store(DemoSpec())


@pytest.fixture()
def clock() -> Clock:
    return Clock.at("2024-03-26T00:00:00Z")


@pytest.fixture()
def fence(clock: Clock) -> Fence:
    return Fence(clock)


@pytest.fixture()
def small_store() -> PITStore:
    """Two rows, one table -- the smallest store that can still be wrong."""
    built = PITStore("tiny")
    built.define_table("prices", key=["symbol"], columns=[("close", "float")])
    built.write("prices", "AAA", "2024-01-02", "2024-01-02T21:00:00Z", close=10.0)
    built.write("prices", "AAA", "2024-01-03", "2024-01-03T21:00:00Z", close=11.0)
    return built
