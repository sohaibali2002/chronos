"""Simulated time.

A run executes at a time it claims.  Keeping that time in an object the caller
injects -- rather than letting a strategy call ``datetime.now()`` -- is what makes
"the fence" enforceable and a run replayable: the guard compares every read
against ``clock.now()``, and replay re-enters the same instants in the same order.
"""

from __future__ import annotations

from dataclasses import dataclass, field

from .errors import ClockRegression, ConfigError
from .time import Instant, parse_instant

__all__ = ["Clock"]


@dataclass(slots=True)
class Clock:
    """A monotone instant that only moves forwards.

    ``advance_to`` refuses to move backwards.  That is not pedantry: a strategy
    that steps back in time can silently re-read data it has already consumed,
    which is exactly the class of bug the fence exists to make impossible.  If
    you need a second pass over the timeline, build a second ``Clock``.
    """

    start: Instant
    name: str = "clock"
    _now: Instant = field(init=False, repr=False)
    _advances: int = field(default=0, init=False, repr=False)

    def __post_init__(self) -> None:
        self.start = parse_instant(self.start)
        self._now = self.start

    @classmethod
    def at(cls, value: Instant | str) -> "Clock":
        return cls(parse_instant(value))

    @property
    def now(self) -> Instant:
        return self._now

    @property
    def advances(self) -> int:
        """How many times the clock has moved; recorded in run manifests."""
        return self._advances

    def advance_to(self, instant: Instant | str) -> Instant:
        target = parse_instant(instant)
        if target.ns < self._now.ns:
            raise ClockRegression(
                "clock cannot move backwards",
                clock=self.name,
                now=self._now.to_iso8601(),
                target=target.to_iso8601(),
            )
        if target.ns == self._now.ns:
            return self._now
        self._now = target
        self._advances += 1
        return self._now

    def advance(self, *, seconds: float = 0, days: float = 0, ns: int = 0) -> Instant:
        if seconds == 0 and days == 0 and ns == 0:
            raise ConfigError("advance() called with no duration")
        return self.advance_to(Instant(self._now.ns).plus(seconds=seconds, days=days, ns=ns))

    def tick(self, *, seconds: float = 0, days: float = 0, ns: int = 0) -> Instant:
        return self.advance(seconds=seconds, days=days, ns=ns)

    def __repr__(self) -> str:  # pragma: no cover - debugging aid
        return f"Clock({self.name}, now={self._now.to_iso8601()})"
