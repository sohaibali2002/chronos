"""The access journal: an evidence trail of every read a run performed.

The fence can refuse a bad read.  The journal goes further: it records every read
that was *allowed*, so that after the fact -- in code review, in a quarterly
audit, in a post-mortem -- you can answer "what exactly did this run know, and
when did it claim to know it" without re-reading the strategy.

Each entry is one read: which table, which ``as_of`` the caller claimed, which
event horizon it asked for, the clock when it happened, how many rows came back,
whether it was refused, and whether it was stale with respect to the fence's lag
budget.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any, Iterable

from .canonical import stable_hash
from .time import Instant

__all__ = ["AccessEntry", "Journal"]


@dataclass(slots=True)
class AccessEntry:
    seq: int
    table: str
    action: str
    as_of: int
    clock_now: int
    event_end: int | None = None
    rows: int = 0
    allowed: bool = True
    code: str | None = None
    stale: bool = False
    detail: str = ""

    def to_dict(self) -> dict[str, Any]:
        return {
            "seq": self.seq,
            "table": self.table,
            "action": self.action,
            "as_of": Instant(self.as_of).to_iso8601(),
            "event_end": None if self.event_end is None else Instant(self.event_end).to_iso8601(),
            "clock_now": Instant(self.clock_now).to_iso8601(),
            "rows": self.rows,
            "allowed": self.allowed,
            "code": self.code,
            "stale": self.stale,
            "detail": self.detail,
        }

    @classmethod
    def from_dict(cls, payload: dict[str, Any]) -> "AccessEntry":
        return cls(
            seq=payload["seq"],
            table=payload["table"],
            action=payload["action"],
            as_of=Instant.from_iso8601(payload["as_of"]).ns,
            clock_now=Instant.from_iso8601(payload["clock_now"]).ns,
            event_end=(
                None
                if payload.get("event_end") is None
                else Instant.from_iso8601(payload["event_end"]).ns
            ),
            rows=payload.get("rows", 0),
            allowed=payload.get("allowed", True),
            code=payload.get("code"),
            stale=payload.get("stale", False),
            detail=payload.get("detail", ""),
        )


@dataclass(slots=True)
class Journal:
    """Append-only list of :class:`AccessEntry` values."""

    label: str = ""
    _entries: list[AccessEntry] = field(default_factory=list, repr=False)

    @property
    def entries(self) -> tuple[AccessEntry, ...]:
        return tuple(self._entries)

    def __iter__(self):
        return iter(self._entries)

    def __len__(self) -> int:
        return len(self._entries)

    def record(self, **fields: Any) -> AccessEntry:
        entry = AccessEntry(seq=len(self._entries) + 1, **fields)
        self._entries.append(entry)
        return entry

    def extend(self, entries: Iterable[AccessEntry]) -> None:
        for entry in entries:
            self.record(
                table=entry.table,
                action=entry.action,
                as_of=entry.as_of,
                clock_now=entry.clock_now,
                event_end=entry.event_end,
                rows=entry.rows,
                allowed=entry.allowed,
                code=entry.code,
                stale=entry.stale,
                detail=entry.detail,
            )

    # -- queries ---------------------------------------------------------
    @property
    def refused(self) -> tuple[AccessEntry, ...]:
        return tuple(entry for entry in self._entries if not entry.allowed)

    @property
    def stale(self) -> tuple[AccessEntry, ...]:
        return tuple(entry for entry in self._entries if entry.stale)

    @property
    def total_rows(self) -> int:
        return sum(entry.rows for entry in self._entries)

    def tables_read(self) -> tuple[str, ...]:
        """Data tables touched.  Pseudo-entries such as ``<store>`` are excluded."""
        return tuple(
            sorted({entry.table for entry in self._entries if not entry.table.startswith("<")})
        )

    def longest_lag(self) -> AccessEntry | None:
        """The read whose ``as_of`` trailed its clock by the most."""
        if not self._entries:
            return None
        return max(self._entries, key=lambda entry: entry.clock_now - entry.as_of)

    # -- serialisation ---------------------------------------------------
    def to_dict(self) -> dict[str, Any]:
        return {
            "label": self.label,
            "entries": [entry.to_dict() for entry in self._entries],
        }

    @classmethod
    def from_dict(cls, payload: dict[str, Any]) -> "Journal":
        journal = cls(label=payload.get("label", ""))
        for item in payload.get("entries", []):
            journal._entries.append(AccessEntry.from_dict(item))
        return journal

    def digest(self) -> str:
        return stable_hash({"label": self.label, "entries": self.to_dict()["entries"]})
