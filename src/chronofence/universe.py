"""Index membership through time, reconstructed rather than remembered.

Survivorship bias is not a modelling choice that goes wrong; it is a data shape
that goes wrong.  If the universe for 2015 is today's list of members, then every
company that failed simply is not there, and the backtest is measuring the
survivors.  The usual fix -- "store the members per date" -- is fragile because
memberships are revised retroactively and no one records the revision.

Here membership is a stream of ``add``/``remove`` events, each with an effective
time and a knowledge time.  The members at any instant are a fold over the events
that were knowable then, so the universe for a past date is derived, never stored,
and a later correction cannot leak backwards into it.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Iterable, Iterator

from .errors import ConfigError, UniverseError
from .store import PITStore, PITView
from .time import Instant, parse_instant

__all__ = ["Universe", "MembershipChange", "LISTINGS_TABLE"]

LISTINGS_TABLE = "listings"
ACTIONS = ("add", "remove")


@dataclass(frozen=True, slots=True)
class MembershipChange:
    """One transition, with the knowledge instant that made it visible."""

    symbol: str
    action: str
    effective: Instant
    knowledge: Instant

    def __str__(self) -> str:
        sign = "+" if self.action == "add" else "-"
        return f"{sign}{self.symbol} @ {self.effective.to_iso8601()} (known {self.knowledge.to_iso8601()})"


class Universe:
    """Point-in-time membership derived from a listings event stream."""

    def __init__(
        self,
        store: PITStore,
        *,
        table: str = LISTINGS_TABLE,
        symbol_key: str = "symbol",
        action_column: str = "action",
    ) -> None:
        self.store = store
        self.table = table
        self.symbol_key = symbol_key
        self.action_column = action_column
        definition = store.table(table)
        if action_column not in definition.payload.names:
            raise ConfigError(
                f"table {table!r} has no {action_column!r} column; "
                f"columns are {definition.payload.names}"
            )

    # -- writing ---------------------------------------------------------
    @staticmethod
    def define(store: PITStore, *, table: str = LISTINGS_TABLE) -> None:
        """Declare the listings table on a fresh store."""
        store.define_table(
            table,
            key=["symbol"],
            columns=[("action", "str")],
            description="index membership events: add/remove at an effective instant",
        )

    def record(
        self,
        symbol: str,
        action: str,
        effective: Instant | str,
        knowledge: Instant | str,
    ) -> int:
        """Append one membership event and return its revision."""
        if action not in ACTIONS:
            raise UniverseError(
                f"unknown membership action {action!r}; expected one of {ACTIONS}", action=action
            )
        return self.store.write(
            self.table,
            symbol,
            parse_instant(effective),
            parse_instant(knowledge),
            {self.action_column: action},
        )

    # -- reading ---------------------------------------------------------
    def _events(self, view: PITView) -> Iterator[MembershipChange]:
        frame = view.frame(self.table)
        symbol_at = frame.columns.index(self.symbol_key)
        effective_at = frame.columns.index("event_time")
        knowledge_at = frame.columns.index("knowledge_time")
        action_at = frame.columns.index(self.action_column)
        rows = sorted(
            frame.rows,
            key=lambda row: (row[effective_at], row[knowledge_at], row[symbol_at]),
        )
        for row in rows:
            yield MembershipChange(
                symbol=row[symbol_at],
                action=row[action_at],
                effective=Instant(row[effective_at]),
                knowledge=Instant(row[knowledge_at]),
            )

    def changes(
        self,
        *,
        as_of: Instant | str,
        start: Instant | str | None = None,
        end: Instant | str | None = None,
        fence: Any | None = None,
    ) -> tuple[MembershipChange, ...]:
        """Membership events knowable at ``as_of`` whose effective date is in range."""
        view = self.store.as_of(as_of, fence=fence)
        start_ns = None if start is None else parse_instant(start).ns
        end_ns = None if end is None else parse_instant(end).ns
        selected = []
        for change in self._events(view):
            if start_ns is not None and change.effective.ns < start_ns:
                continue
            if end_ns is not None and change.effective.ns > end_ns:
                continue
            selected.append(change)
        return tuple(selected)

    def members_at(
        self,
        *,
        as_of: Instant | str,
        on: Instant | str | None = None,
        fence: Any | None = None,
    ) -> tuple[str, ...]:
        """Members as of one instant.

        ``as_of`` is what the researcher could know; ``on`` (defaulting to
        ``as_of``) is the date being asked about.  Separating them is what makes
        a retroactive correction safe: correcting the 2015 membership in 2019
        changes ``members_at(as_of=2019, on=2015)`` but leaves every
        ``members_at(as_of=2015, on=2015)`` exactly as it was.
        """
        horizon = parse_instant(on) if on is not None else parse_instant(as_of)
        view = self.store.as_of(as_of, fence=fence)
        members: set[str] = set()
        for change in sorted(
            self._events(view), key=lambda item: (item.effective, item.knowledge)
        ):
            if change.effective.ns > horizon.ns:
                break
            if change.action == "add":
                members.add(change.symbol)
            else:
                members.discard(change.symbol)
        return tuple(sorted(members))

    def members_now(self, *, fence: Any | None = None) -> tuple[str, ...]:
        """Membership at the newest knowledge in the store -- i.e. "today's list"."""
        latest = self.store.latest_knowledge()
        if latest is None:
            return ()
        return self.members_at(as_of=latest, on=None, fence=fence)

    def survivorship_gap(self, *, as_of: Instant | str, on: Instant | str) -> dict[str, Any]:
        """Symbols present in one membership but not the other.

        The interesting direction is ``added_later``: names in today's list that
        were not members on ``on``.  A backtest that uses them for ``on`` has
        chosen its winners in advance.
        """
        historical = set(self.members_at(as_of=as_of, on=on))
        current = set(self.members_now())
        return {
            "on": parse_instant(on).to_iso8601(),
            "as_of": parse_instant(as_of).to_iso8601(),
            "historical": sorted(historical),
            "current": sorted(current),
            "added_later": sorted(current - historical),
            "dropped_later": sorted(historical - current),
            "overlap": len(historical & current),
        }

    def timeline(self, *, as_of: Instant | str) -> tuple[tuple[Instant, tuple[str, ...]], ...]:
        """Membership after each effective event, useful for plotting a panel."""
        view = self.store.as_of(as_of)
        members: set[str] = set()
        timeline: list[tuple[Instant, tuple[str, ...]]] = []
        for change in sorted(self._events(view), key=lambda item: (item.effective, item.knowledge)):
            if change.action == "add":
                members.add(change.symbol)
            else:
                members.discard(change.symbol)
            timeline.append((change.effective, tuple(sorted(members))))
        return tuple(timeline)

    def seed(self, events: Iterable[tuple[str, str, str, str]]) -> tuple[int, ...]:
        """Convenience for fixtures: ``(symbol, action, effective, knowledge)`` tuples."""
        return tuple(
            self.record(symbol, action, effective, knowledge)
            for symbol, action, effective, knowledge in events
        )
