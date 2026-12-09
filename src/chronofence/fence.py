"""The fence: the only place a read is allowed to happen.

Conceptually the fence answers one question for every access -- *may this code
see this data at this instant?* -- and it answers it from outside the strategy.
That is the whole design idea: correctness about time is not a coding convention
that reviewers enforce, it is a runtime property that a library enforces, the way
a type checker or an address sanitiser enforces its property.

Two fences are checked:

``knowledge fence``
    A read may only claim an ``as_of`` at or before the clock's ``now``.  Data
    that will be published later cannot be read now, whatever the caller passes.

``event fence``
    No returned row may describe an event later than ``now``.  This catches the
    quieter failure: correct ``as_of``, but a row whose own timestamp is in the
    future because the vendor file was written with a forward-dated row.

Modes:

``strict=True``  (default) refuse the read by raising.
``strict=False`` collect the violation and continue, so that an existing codebase
                 can be measured before it is changed.
"""

from __future__ import annotations

from contextlib import contextmanager
from contextvars import ContextVar
from typing import Iterator

from .clock import Clock
from .errors import LookaheadViolation
from .journal import AccessEntry, Journal
from .time import Instant, parse_instant

__all__ = ["Fence", "Violation", "use_fence", "current_fence", "active_fence"]

_CONTEXT: ContextVar["Fence | None"] = ContextVar("chronofence_fence", default=None)


class Violation:
    """A refused read, as data (used by ``strict=False`` and by the audit)."""

    __slots__ = ("table", "action", "as_of", "clock_now", "code", "detail")

    def __init__(
        self,
        *,
        table: str,
        action: str,
        as_of: Instant,
        clock_now: Instant,
        code: str,
        detail: str,
    ) -> None:
        self.table = table
        self.action = action
        self.as_of = as_of
        self.clock_now = clock_now
        self.code = code
        self.detail = detail

    def to_dict(self) -> dict[str, object]:
        return {
            "code": self.code,
            "table": self.table,
            "action": self.action,
            "as_of": self.as_of.to_iso8601(),
            "clock_now": self.clock_now.to_iso8601(),
            "detail": self.detail,
        }

    def __repr__(self) -> str:  # pragma: no cover - debugging aid
        return f"Violation({self.code}, table={self.table!r}, as_of={self.as_of.to_iso8601()})"


class Fence:
    """Guards reads against a :class:`~chronofence.clock.Clock`.

    Parameters
    ----------
    clock:
        The run's notion of "now".
    strict:
        Raise on violation (default) or record and continue.
    journal:
        Where accepted and refused reads are logged.  Created on demand.
    max_lag_seconds:
        Optional budget in seconds.  Reads whose ``as_of`` trails ``now`` by more
        than this are marked stale.  Staleness is never an error -- many strategies
        legitimately use month-old fundamentals -- but a research platform that
        cannot report it cannot reason about it.
    label:
        Free text copied into the journal, e.g. the strategy name.
    """

    def __init__(
        self,
        clock: Clock,
        *,
        strict: bool = True,
        journal: Journal | None = None,
        max_lag_seconds: float | None = None,
        label: str = "",
    ) -> None:
        self.clock = clock
        self.strict = strict
        self.journal = journal if journal is not None else Journal(label=label)
        self.max_lag_ns = (
            None if max_lag_seconds is None else int(max_lag_seconds * 1_000_000_000)
        )
        self.label = label
        self._violations: list[Violation] = []

    # -- properties ------------------------------------------------------
    @property
    def now(self) -> Instant:
        return self.clock.now

    @property
    def violations(self) -> tuple[Violation, ...]:
        return tuple(self._violations)

    @property
    def raised(self) -> tuple[Violation, ...]:
        return tuple(v for v in self._violations)

    def reset_journal(self) -> Journal:
        self.journal = Journal(label=self.label)
        return self.journal

    # -- read lifecycle --------------------------------------------------
    def begin(
        self,
        *,
        table: str,
        action: str,
        as_of: Instant | str,
        event_end: Instant | str | None = None,
    ) -> AccessEntry:
        """Open a read.  Raises when the read would look ahead."""
        claimed = parse_instant(as_of)
        horizon = None if event_end is None else parse_instant(event_end)
        now = self.clock.now

        entry = self.journal.record(
            table=table,
            action=action,
            as_of=claimed.ns,
            clock_now=now.ns,
            event_end=None if horizon is None else horizon.ns,
            rows=0,
            allowed=True,
        )

        if claimed.ns > now.ns:
            self._refuse(
                entry,
                code="CF_LOOKAHEAD",
                detail="as_of is later than the run clock",
                table=table,
                action=action,
                as_of=claimed,
                now=now,
            )
        elif horizon is not None and horizon.ns > now.ns:
            self._refuse(
                entry,
                code="CF_LOOKAHEAD",
                detail="event horizon is later than the run clock",
                table=table,
                action=action,
                as_of=claimed,
                now=now,
            )
        return entry

    def finish(self, entry: AccessEntry, *, rows: int, max_event_ns: int | None) -> None:
        """Close a read: count the rows and apply the event fence."""
        entry.rows = rows
        now = self.clock.now
        # Only data reads can be stale.  The view-creation entry inherits the same
        # as_of, and flagging it too would double-count every stale read.
        if (
            self.max_lag_ns is not None
            and entry.action == "frame"
            and (now.ns - entry.as_of) > self.max_lag_ns
        ):
            entry.stale = True
        if max_event_ns is not None and max_event_ns > now.ns:
            self._refuse(
                entry,
                code="CF_LOOKAHEAD",
                detail=f"returned row dated {Instant(max_event_ns).to_iso8601()}",
                table=entry.table,
                action=entry.action,
                as_of=Instant(entry.as_of),
                now=now,
            )

    # -- helpers ---------------------------------------------------------
    def _refuse(
        self,
        entry: AccessEntry,
        *,
        code: str,
        detail: str,
        table: str,
        action: str,
        as_of: Instant,
        now: Instant,
    ) -> None:
        entry.allowed = False
        entry.code = code
        entry.detail = detail
        violation = Violation(
            table=table,
            action=action,
            as_of=as_of,
            clock_now=now,
            code=code,
            detail=detail,
        )
        self._violations.append(violation)
        if self.strict:
            raise LookaheadViolation(
                "read looks ahead of the run clock",
                code=code,
                table=table,
                action=action,
                as_of=as_of.to_iso8601(),
                clock_now=now.to_iso8601(),
                detail=detail,
            )

    def check_snapshot(self, *, label: str, created: Instant) -> None:
        """Refuse to consume an input produced after ``now``.

        A file written tomorrow cannot be an input to a run that claims to have
        finished today, even if every row inside it is old.
        """
        now = self.clock.now
        if created.ns > now.ns:
            entry = self.journal.record(
                table="<snapshot>",
                action="check_snapshot",
                as_of=created.ns,
                clock_now=now.ns,
                rows=0,
                allowed=False,
                code="CF_LOOKAHEAD",
                detail=f"snapshot {label} created after the run clock",
            )
            self._violations.append(
                Violation(
                    table="<snapshot>",
                    action="check_snapshot",
                    as_of=created,
                    clock_now=now,
                    code="CF_LOOKAHEAD",
                    detail=entry.detail,
                )
            )
            if self.strict:
                raise LookaheadViolation(
                    "input snapshot was created after the run clock",
                    table="<snapshot>",
                    label=label,
                    created=created.to_iso8601(),
                    clock_now=now.to_iso8601(),
                )

    def __repr__(self) -> str:  # pragma: no cover - debugging aid
        return (
            f"Fence(now={self.now.to_iso8601()}, strict={self.strict}, "
            f"reads={len(self.journal)}, violations={len(self._violations)})"
        )


@contextmanager
def use_fence(fence: Fence | None) -> Iterator[Fence | None]:
    """Activate a fence for the duration of a ``with`` block.

    Implemented with a :class:`~contextvars.ContextVar`, so threads and asyncio
    tasks each see their own fence.  Nested blocks restore the outer fence on
    exit, which lets a test run one guarded scenario inside a larger unguarded
    one.
    """
    token = _CONTEXT.set(fence)
    try:
        yield fence
    finally:
        _CONTEXT.reset(token)


def current_fence() -> Fence | None:
    return _CONTEXT.get()


def active_fence() -> Fence:
    """The current fence, or an error -- for code that cannot proceed without one."""
    fence = _CONTEXT.get()
    if fence is None:
        from .errors import ConfigError  # noqa: PLC0415 - local to avoid a cycle

        raise ConfigError(
            "no fence is active; wrap the call in chronofence.use_fence(fence)"
        )
    return fence
