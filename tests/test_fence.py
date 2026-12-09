"""The fence: lookahead is refused, recorded, and scoped."""

from __future__ import annotations

import threading

import pytest

from chronofence import Clock, Fence, Instant, LookaheadViolation, PITStore, use_fence
from chronofence.errors import ClockRegression, ConfigError
from chronofence.journal import Journal


def test_reading_the_future_raises(clock: Clock, small_store: PITStore) -> None:
    fence = Fence(clock)
    with use_fence(fence):
        with pytest.raises(LookaheadViolation) as caught:
            small_store.as_of("2024-06-01T00:00:00Z")
    assert caught.value.code == "CF_LOOKAHEAD"
    assert caught.value.details["as_of"] == "2024-06-01T00:00:00Z"


def test_reading_exactly_now_is_allowed(clock: Clock, small_store: PITStore) -> None:
    with use_fence(Fence(clock)):
        view = small_store.as_of(clock.now)
    assert view.as_of == clock.now


def test_an_explicit_fence_argument_works_without_the_context(small_store: PITStore) -> None:
    fence = Fence(Clock.at("2024-01-02T12:00:00Z"))
    with pytest.raises(LookaheadViolation):
        small_store.as_of("2024-01-03T00:00:00Z", fence=fence)

def test_event_horizon_in_the_future_raises(clock: Clock, small_store: PITStore) -> None:
    with use_fence(Fence(clock)):
        view = small_store.as_of("2024-01-03T00:00:00Z")
        with pytest.raises(LookaheadViolation) as caught:
            view.frame("prices", event_end="2024-04-01T00:00:00Z")
    assert "event horizon" in caught.value.details["detail"]


def test_a_row_dated_in_the_future_is_caught_even_when_the_claim_is_legal() -> None:
    """The quiet failure: correct as_of, a mis-stamped row inside it."""
    store = PITStore("bad")
    store.define_table("prices", key=["symbol"], columns=[("close", "float")])
    store.write("prices", "AAA", "2024-03-10", "2024-03-01T00:00:00Z", close=1.0)
    clock = Clock.at("2024-03-05T00:00:00Z")
    with use_fence(Fence(clock)):
        with pytest.raises(LookaheadViolation) as caught:
            store.as_of("2024-03-05T00:00:00Z").frame("prices")
    assert "2024-03-10T00:00:00Z" in str(caught.value)


def test_soft_mode_records_and_continues(clock: Clock, small_store: PITStore) -> None:
    fence = Fence(clock, strict=False)
    with use_fence(fence):
        view = small_store.as_of("2024-06-01T00:00:00Z")  # after the clock
        frame = view.frame("prices")
    assert len(frame) == 2
    assert len(fence.violations) == 1
    assert fence.journal.refused[0].code == "CF_LOOKAHEAD"
    assert fence.journal.refused[0].allowed is False
    # the read through the refused view is logged, but is not counted twice
    assert fence.journal.refused[1].detail.startswith("view was already refused")


def test_the_journal_counts_what_was_read(clock: Clock, small_store: PITStore) -> None:
    fence = Fence(clock, label="unit")
    with use_fence(fence):
        small_store.as_of("2024-01-03T22:00:00Z").frame("prices")
        small_store.as_of("2024-01-03T22:00:00Z").frame("prices")
    frames = [entry for entry in fence.journal if entry.action == "frame"]
    assert len(frames) == 2
    assert frames[0].rows == 2
    assert fence.journal.tables_read() == ("prices",)
    assert len(fence.journal.digest()) == 64


def test_staleness_is_flagged_but_never_fatal(small_store: PITStore) -> None:
    clock = Clock.at("2024-03-01T00:00:00Z")
    fence = Fence(clock, max_lag_seconds=7 * 86_400)
    with use_fence(fence):
        small_store.as_of("2024-01-03T00:00:00Z").frame("prices")
    assert len(fence.journal.stale) == 1
    assert fence.journal.stale[0].table == "prices"


def test_clock_cannot_run_backwards() -> None:
    clock = Clock.at("2024-03-02T00:00:00Z")
    clock.advance(days=1)
    assert clock.now.to_iso8601() == "2024-03-03T00:00:00Z"
    assert clock.advances == 1
    with pytest.raises(ClockRegression):
        clock.advance_to("2024-03-01T00:00:00Z")


def test_advance_needs_a_duration() -> None:
    with pytest.raises(ConfigError):
        Clock.at("2024-03-01T00:00:00Z").advance()


def test_nested_fences_restore_the_outer_one() -> None:
    outer = Fence(Clock.at("2024-01-01T00:00:00Z"))
    inner = Fence(Clock.at("2025-01-01T00:00:00Z"))
    with use_fence(outer):
        with use_fence(inner):
            from chronofence.fence import current_fence

            assert current_fence() is inner
        from chronofence.fence import current_fence

        assert current_fence() is outer
    from chronofence.fence import current_fence

    assert current_fence() is None


def test_without_a_fence_reads_are_unguarded(small_store: PITStore) -> None:
    assert len(small_store.as_of("2100-01-01T00:00:00Z").frame("prices")) == 2


def test_active_fence_demands_one() -> None:
    from chronofence.fence import active_fence

    with pytest.raises(ConfigError):
        active_fence()


def test_fences_are_per_thread(small_store: PITStore) -> None:
    """A contextvar, not a global: two threads cannot borrow each other's clock."""
    results: dict[str, str] = {}
    barrier = threading.Barrier(2)

    def worker(label: str, now: str) -> None:
        fence = Fence(Clock.at(now))
        with use_fence(fence):
            barrier.wait()
            try:
                small_store.as_of("2024-01-03T00:00:00Z").frame("prices")
                results[label] = "allowed"
            except LookaheadViolation:
                results[label] = "refused"

    early = threading.Thread(target=worker, args=("early", "2024-01-01T00:00:00Z"))
    late = threading.Thread(target=worker, args=("late", "2024-12-01T00:00:00Z"))
    early.start()
    late.start()
    early.join()
    late.join()
    assert results == {"early": "refused", "late": "allowed"}


def test_snapshot_created_after_the_clock_is_refused() -> None:
    soft = Fence(Clock.at("2024-03-01T00:00:00Z"), strict=False)
    soft.check_snapshot(label="prices", created=Instant.from_iso8601("2024-03-02T00:00:00Z"))
    assert len(soft.violations) == 1
    assert soft.journal.refused[0].table == "<snapshot>"
    with pytest.raises(LookaheadViolation):
        Fence(Clock.at("2024-03-01T00:00:00Z")).check_snapshot(
            label="prices", created=Instant.from_iso8601("2024-03-02T00:00:00Z")
        )


def test_journal_round_trip() -> None:
    journal = Journal(label="x")
    journal.record(
        table="prices",
        action="frame",
        as_of=1_000,
        clock_now=2_000,
        rows=3,
        event_end=1_500,
    )
    restored = Journal.from_dict(journal.to_dict())
    assert restored.digest() == journal.digest()
    assert restored.entries[0].rows == 3
