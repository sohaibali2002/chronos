"""Corporate actions as point-in-time factors.

Split and dividend adjustments are multiplicative.  A 2-for-1 split means every
price *before* the split date must be divided by two if you want a series you can
compute a return on.  That is a factor of ``0.5`` applied to prices dated before
the effective instant.

The subtle part is not the arithmetic, it is the timing.  A factor is published
some time after the event is announced, and vendors restate it after corrections.
Applying today's factor table to a historical series silently reshapes the past:
a 2021 backtest run on 2024's factor file knows about splits that had not
happened yet.  The store already solves this -- factors are rows with a knowledge
time -- so this module is only the arithmetic plus a view that refuses to leak.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any

from .errors import ConfigError
from .store import PITStore, PITView
from .time import Instant, parse_instant

__all__ = ["CorporateActions", "Adjustment", "ADJUSTMENTS_TABLE"]

ADJUSTMENTS_TABLE = "adjustments"


@dataclass(frozen=True, slots=True)
class Adjustment:
    symbol: str
    effective: Instant
    ratio: float
    knowledge: Instant
    kind: str = "split"

    def __str__(self) -> str:
        return (
            f"{self.kind} {self.symbol} x{self.ratio} effective {self.effective.to_iso8601()} "
            f"(known {self.knowledge.to_iso8601()})"
        )


class CorporateActions:
    """Adjustment factors with a knowledge time, applied as-of."""

    def __init__(
        self,
        store: PITStore,
        *,
        table: str = ADJUSTMENTS_TABLE,
        prices: str = "prices",
        price_column: str = "close",
    ) -> None:
        self.store = store
        self.table = table
        self.prices = prices
        self.price_column = price_column
        definition = store.table(table)
        if "ratio" not in definition.payload.names:
            raise ConfigError(f"table {table!r} needs a 'ratio' column")
        self._has_kind = "kind" in definition.payload.names

    # -- writing ---------------------------------------------------------
    @staticmethod
    def define(store: PITStore, *, table: str = ADJUSTMENTS_TABLE) -> None:
        store.define_table(
            table,
            key=["symbol"],
            columns=[("ratio", "float"), ("kind", "str")],
            description="corporate action factors; ratio multiplies prices before `event_time`",
        )

    def record(
        self,
        symbol: str,
        *,
        effective: Instant | str,
        ratio: float,
        knowledge: Instant | str,
        kind: str = "split",
    ) -> int:
        if ratio <= 0:
            raise ConfigError(f"adjustment ratio must be positive, got {ratio!r}")
        payload: dict[str, Any] = {"ratio": float(ratio)}
        if self._has_kind:
            payload["kind"] = kind
        return self.store.write(
            self.table, symbol, parse_instant(effective), parse_instant(knowledge), payload
        )

    # -- reading ---------------------------------------------------------
    def factors(
        self, view: PITView, symbol: str, *, event_time: Instant | str
    ) -> tuple[Adjustment, ...]:
        """Adjustments knowable at ``view.as_of`` that apply to ``event_time``."""
        event = parse_instant(event_time)
        definition = self.store.table(self.table)
        out: list[Adjustment] = []
        for row in view.rows(self.table):
            if row.key[0] != symbol:
                continue
            effective = Instant(row.event)
            if effective.ns <= event.ns:
                continue
            payload = dict(zip(definition.payload.names, row.payload))
            out.append(
                Adjustment(
                    symbol=symbol,
                    effective=effective,
                    ratio=float(payload["ratio"]),
                    knowledge=row.knowledge_time,
                    kind=str(payload.get("kind", "split")),
                )
            )
        return tuple(sorted(out, key=lambda item: item.effective))

    def factor(self, view: PITView, symbol: str, *, event_time: Instant | str) -> float:
        """Product of the applicable ratios; ``1.0`` when nothing applies."""
        product = 1.0
        for adjustment in self.factors(view, symbol, event_time=event_time):
            product *= adjustment.ratio
        return product

    def adjusted_price(
        self, view: PITView, symbol: str, *, event_time: Instant | str
    ) -> float | None:
        """Raw close at ``event_time`` multiplied by the factors known at ``view.as_of``.

        Returns ``None`` when no price is knowable -- which is different from a
        price of zero, and different again from a factor that has not been
        published yet.
        """
        record = view.record(self.prices, symbol, event_time)
        if record is None:
            return None
        raw = record[self.price_column]
        if raw is None:
            return None
        return float(raw) * self.factor(view, symbol, event_time=event_time)

    def adjusted_series(
        self, view: PITView, symbol: str, *, event_start: Instant | str, event_end: Instant | str
    ) -> tuple[tuple[Instant, float | None], ...]:
        """Every adjusted close in a range, in event order."""
        frame = view.frame(self.prices, event_start=event_start, event_end=event_end, keys=[symbol])
        series: list[tuple[Instant, float | None]] = []
        for row in frame.rows:
            event = Instant(row[frame.columns.index("event_time")])
            raw = row[frame.columns.index(self.price_column)]
            if raw is None:
                series.append((event, None))
                continue
            series.append((event, float(raw) * self.factor(view, symbol, event_time=event)))
        return tuple(series)

    def unadjusted_series(
        self, view: PITView, symbol: str, *, event_start: Instant | str, event_end: Instant | str
    ) -> tuple[tuple[Instant, float | None], ...]:
        """The same range without adjustment, for comparison and for tests."""
        frame = view.frame(self.prices, event_start=event_start, event_end=event_end, keys=[symbol])
        out = []
        for row in frame.rows:
            out.append(
                (
                    Instant(row[frame.columns.index("event_time")]),
                    row[frame.columns.index(self.price_column)],
                )
            )
        return tuple(out)

    def known_at(self, view: PITView, symbol: str) -> tuple[Adjustment, ...]:
        """Every adjustment for a symbol that the view can see."""
        definition = self.store.table(self.table)
        out = []
        for row in view.rows(self.table):
            if row.key[0] != symbol:
                continue
            payload = dict(zip(definition.payload.names, row.payload))
            out.append(
                Adjustment(
                    symbol=symbol,
                    effective=row.event_time,
                    ratio=float(payload["ratio"]),
                    knowledge=row.knowledge_time,
                    kind=str(payload.get("kind", "split")),
                )
            )
        return tuple(sorted(out, key=lambda item: item.effective))
