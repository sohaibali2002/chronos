"""Execution assumptions, made checkable.

Every backtest contains an execution model: something decides what a signal
becomes at the venue.  In most systems that logic is prose in a document and a
few lines inside a loop, and its assumptions -- no fill before the order arrives,
never more than the order size, never a price outside the quote -- are maintained
by memory.

This module separates the model from the invariants and runs the invariants as a
test suite.  It does not tell you which model is realistic; that is an empirical
question about a venue, and no library can answer it.  It tells you whether a model
is *internally* sound and whether it honours the assumptions you declared, which is
the part a test can settle.

The reference models here are deliberately simple and are documented as
illustrations, not as calibrated simulations.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Protocol, Sequence, runtime_checkable

from .errors import ConfigError
from .findings import Report
from .time import Instant, parse_instant

__all__ = [
    "Order",
    "MarketEvent",
    "Fill",
    "FillModel",
    "ImmediateModel",
    "QueueModel",
    "NoFillModel",
    "FeeSchedule",
    "check_fill_model",
    "check_cost_model",
    "default_cases",
]

SIDES = ("buy", "sell")
ORDER_TYPES = ("market", "limit")


def _as_instant(value: Any) -> Instant:
    return parse_instant(value)


@dataclass(frozen=True, slots=True)
class Order:
    """A parent order as the model sees it."""

    order_id: str
    symbol: str
    side: str
    quantity: int
    arrival_time: Instant
    order_type: str = "market"
    limit_price: float | None = None

    def __post_init__(self) -> None:
        if self.side not in SIDES:
            raise ConfigError(f"side must be one of {SIDES}, got {self.side!r}")
        if self.order_type not in ORDER_TYPES:
            raise ConfigError(
                f"order_type must be one of {ORDER_TYPES}, got {self.order_type!r}"
            )
        if not isinstance(self.quantity, int) or self.quantity <= 0:
            raise ConfigError(f"quantity must be a positive int, got {self.quantity!r}")
        if self.order_type == "limit" and self.limit_price is None:
            raise ConfigError("a limit order needs a limit_price")
        object.__setattr__(self, "arrival_time", _as_instant(self.arrival_time))

    @property
    def signed_quantity(self) -> int:
        return self.quantity if self.side == "buy" else -self.quantity


@dataclass(frozen=True, slots=True)
class MarketEvent:
    """One observation of the book, at an instant."""

    symbol: str
    time: Instant
    bid: float
    ask: float
    available_size: int | None = None

    def __post_init__(self) -> None:
        object.__setattr__(self, "time", _as_instant(self.time))
        if self.bid <= 0 or self.ask <= 0:
            raise ConfigError("quotes must be positive")
        if self.ask < self.bid:
            raise ConfigError(
                f"crossed book: bid {self.bid} > ask {self.ask}",
                bid=self.bid,
                ask=self.ask,
            )
        if self.available_size is not None and self.available_size < 0:
            raise ConfigError("available_size cannot be negative")

    @property
    def mid(self) -> float:
        return (self.bid + self.ask) / 2.0

    @property
    def spread(self) -> float:
        return self.ask - self.bid


@dataclass(frozen=True, slots=True)
class Fill:
    """One execution."""

    time: Instant
    quantity: int
    price: float

    def __post_init__(self) -> None:
        object.__setattr__(self, "time", _as_instant(self.time))
        if self.quantity <= 0:
            raise ConfigError(f"fill quantity must be positive, got {self.quantity!r}")
        if self.price < 0:
            raise ConfigError(f"fill price must be non-negative, got {self.price!r}")

    @property
    def notional(self) -> float:
        return self.quantity * self.price


@runtime_checkable
class FillModel(Protocol):
    """Anything that turns an order and a book state into fills."""

    def fills(self, order: Order, market: MarketEvent) -> Sequence[Fill]: ...


# ------------------------------------------------------------ reference models
class NoFillModel:
    """Fills nothing.  The correct baseline for measuring a signal's gross edge."""

    def fills(self, order: Order, market: MarketEvent) -> tuple[Fill, ...]:
        return ()


class ImmediateModel:
    """Cross the spread at the touch, bounded by displayed size.

    Assumptions, stated so they can be argued with:

    * the order is marketable and takes liquidity at the far side of the book;
    * it cannot take more than ``available_size`` (``None`` means unbounded);
    * latency is a fixed delay before the fill is stamped.

    This is the "optimistic but not absurd" model: it pays the spread and cannot
    exceed displayed depth, but it assumes the depth is still there when the order
    lands.
    """

    def __init__(self, *, latency_seconds: float = 0.0, participation: float = 1.0) -> None:
        if not 0 < participation <= 1:
            raise ConfigError("participation must be in (0, 1]")
        self.latency_seconds = latency_seconds
        self.participation = participation

    def fills(self, order: Order, market: MarketEvent) -> tuple[Fill, ...]:
        if market.time.ns < order.arrival_time.ns:
            return ()
        price = market.ask if order.side == "buy" else market.bid
        if order.order_type == "limit":
            limit = order.limit_price or 0.0
            if order.side == "buy" and limit < market.ask:
                return ()
            if order.side == "sell" and limit > market.bid:
                return ()
            price = min(price, limit) if order.side == "buy" else max(price, limit)
        capacity = order.quantity
        if market.available_size is not None:
            capacity = min(capacity, market.available_size)
        capacity = int(capacity * self.participation)
        if capacity <= 0:
            return ()
        return (Fill(market.time.plus(seconds=self.latency_seconds), capacity, price),)


class QueueModel:
    """Passive execution behind a queue, with a participation cap.

    Assumptions:

    * the order joins the back of a queue of ``queue_ahead`` shares at the touch;
    * only the traded volume beyond that queue can reach it;
    * at most ``participation`` of that volume is ours.

    The queue is a parameter, not a forecast; measuring it is the hard part of
    execution research and is out of scope here.
    """

    def __init__(self, *, queue_ahead: int = 0, participation: float = 0.2) -> None:
        if queue_ahead < 0:
            raise ConfigError("queue_ahead cannot be negative")
        if not 0 < participation <= 1:
            raise ConfigError("participation must be in (0, 1]")
        self.queue_ahead = queue_ahead
        self.participation = participation

    def fills(self, order: Order, market: MarketEvent) -> tuple[Fill, ...]:
        if market.time.ns < order.arrival_time.ns:
            return ()
        traded = market.available_size if market.available_size is not None else 0
        reachable = max(traded - self.queue_ahead, 0)
        quantity = min(order.quantity, int(reachable * self.participation))
        if quantity <= 0:
            return ()
        price = market.bid if order.side == "buy" else market.ask
        return (Fill(market.time, quantity, price),)


# ------------------------------------------------------------ costs
@dataclass(frozen=True, slots=True)
class FeeSchedule:
    """Proportional fees in basis points, with optional per-fill minimums."""

    taker_bps: float = 0.0
    maker_bps: float = 0.0
    minimum: float = 0.0

    def __post_init__(self) -> None:
        for name in ("taker_bps", "maker_bps", "minimum"):
            if getattr(self, name) < 0:
                raise ConfigError(f"{name} cannot be negative")

    def cost(self, fill: Fill, *, maker: bool = False) -> float:
        rate = self.maker_bps if maker else self.taker_bps
        return max(self.minimum, fill.notional * rate / 10_000.0)


# ------------------------------------------------------------ conformance
def default_cases() -> tuple[tuple[Order, MarketEvent], ...]:
    """A small deterministic grid: both sides, both order types, three sizes."""
    at = Instant.from_iso8601("2024-03-04T14:30:00Z")
    cases: list[tuple[Order, MarketEvent]] = []
    markets = (
        MarketEvent("XYZ", at, bid=99.5, ask=100.5, available_size=1_000),
        MarketEvent("XYZ", at, bid=99.5, ask=100.5, available_size=10),
        MarketEvent("XYZ", at, bid=99.5, ask=100.5, available_size=None),
    )
    for market_index, market in enumerate(markets):
        for side in SIDES:
            for quantity in (1, 100, 5_000):
                cases.append(
                    (
                        Order(f"m{market_index}-{side}-{quantity}", "XYZ", side, quantity, at),
                        market,
                    )
                )
            limit = 100.6 if side == "buy" else 99.4
            cases.append(
                (
                    Order(f"m{market_index}-{side}-limit", "XYZ", side, 100, at, "limit", limit),
                    market,
                )
            )
    return tuple(cases)


def check_fill_model(
    model: FillModel,
    *,
    cases: Sequence[tuple[Order, MarketEvent]] | None = None,
    assume_within_quote: bool = False,
    participation_cap: float | None = None,
) -> Report:
    """Run the invariants every fill model must satisfy, plus declared assumptions.

    Three checks always run -- no fill before arrival, never more than the order
    size, deterministic output -- because no execution model may break them.
    The quote-band and participation-cap checks run only when the caller declares
    them, because a slippage model legitimately trades outside the touch and a
    sweep model legitimately exceeds a participation cap.
    """
    name = type(model).__name__
    report = Report(subject=f"fill model {name}")
    grid = tuple(cases) if cases is not None else default_cases()

    early: list[dict[str, Any]] = []
    oversize: list[dict[str, Any]] = []
    non_causal: list[dict[str, Any]] = []
    band: list[dict[str, Any]] = []
    participation: list[dict[str, Any]] = []
    nondeterministic: list[dict[str, Any]] = []
    total_fills = 0

    for order, market in grid:
        fills = tuple(model.fills(order, market))
        total_fills += len(fills)

        for fill in fills:
            if fill.time.ns < order.arrival_time.ns:
                early.append(
                    {
                        "order": order.order_id,
                        "fill_time": fill.time.to_iso8601(),
                        "arrival": order.arrival_time.to_iso8601(),
                    }
                )
        times = [fill.time.ns for fill in fills]
        if times != sorted(times):
            non_causal.append({"order": order.order_id, "times": [Instant(t).to_iso8601() for t in times]})

        filled = sum(fill.quantity for fill in fills)
        if filled > order.quantity:
            oversize.append({"order": order.order_id, "filled": filled, "quantity": order.quantity})

        if assume_within_quote:
            for fill in fills:
                if not (market.bid <= fill.price <= market.ask):
                    band.append(
                        {
                            "order": order.order_id,
                            "price": fill.price,
                            "bid": market.bid,
                            "ask": market.ask,
                        }
                    )

        if participation_cap is not None and order.quantity:
            share = filled / order.quantity
            if share > participation_cap:
                participation.append(
                    {
                        "order": order.order_id,
                        "share": round(share, 6),
                        "cap": participation_cap,
                    }
                )

        again = tuple(model.fills(order, market))
        if again != fills:
            nondeterministic.append(
                {
                    "order": order.order_id,
                    "first": [(f.time.to_iso8601(), f.quantity, f.price) for f in fills],
                    "second": [(f.time.to_iso8601(), f.quantity, f.price) for f in again],
                }
            )

    if early:
        report.violation(
            "CF_EXEC_BEFORE_ARRIVAL",
            f"{len(early)} fill(s) stamped before the order arrived",
            examples=early[:3],
        )
    if non_causal:
        report.violation(
            "CF_EXEC_TIME_ORDER",
            f"{len(non_causal)} order(s) returned fills out of chronological order",
            examples=non_causal[:3],
        )
    if oversize:
        report.violation(
            "CF_EXEC_OVERSIZE",
            f"{len(oversize)} order(s) filled more than requested",
            examples=oversize[:3],
        )
    if nondeterministic:
        report.violation(
            "CF_EXEC_NONDETERMINISTIC",
            f"{len(nondeterministic)} order(s) produced different fills on an identical second call "
            "(stateful model, or iteration over an unordered collection)",
            examples=nondeterministic[:3],
        )
    if band:
        report.violation(
            "CF_EXEC_PRICE_OUTSIDE_QUOTE",
            f"{len(band)} fill(s) priced outside the quoted band, which the model declared it would not do",
            examples=band[:3],
        )
    if participation:
        report.violation(
            "CF_EXEC_PARTICIPATION_BREACH",
            f"{len(participation)} order(s) exceeded the declared participation cap",
            examples=participation[:3],
        )
    if not (early or non_causal or oversize or nondeterministic or band or participation):
        report.note(
            "CF_EXEC_INVARIANTS_OK",
            f"{len(grid)} cases, {total_fills} fills: all invariants hold",
            declared_assumptions=[
                name
                for name, enabled in (
                    ("within_quote", assume_within_quote),
                    ("participation_cap", participation_cap is not None),
                )
                if enabled
            ],
        )
    if total_fills == 0:
        report.warning(
            "CF_EXEC_NO_FILLS",
            "the model produced no fills at all on the standard grid; "
            "invariants hold trivially and prove little",
        )
    return report


def check_cost_model(schedule: FeeSchedule) -> Report:
    """Fees must be non-negative, deterministic and non-decreasing in size."""
    report = Report(subject=f"cost model {type(schedule).__name__}")
    at = Instant.from_iso8601("2024-03-04T14:30:00Z")
    small = Fill(at, 100, 100.0)
    large = Fill(at, 10_000, 100.0)
    for label, fill in (("small", small), ("large", large)):
        for maker in (False, True):
            cost = schedule.cost(fill, maker=maker)
            if cost < 0:
                report.violation(
                    "CF_COST_NEGATIVE",
                    f"{label} {'maker' if maker else 'taker'} fee is negative",
                    cost=cost,
                )
    if schedule.cost(large) < schedule.cost(small):
        report.violation(
            "CF_COST_NOT_MONOTONE",
            "a larger trade is charged less than a smaller one at the same price",
            small=schedule.cost(small),
            large=schedule.cost(large),
        )
    if schedule.cost(small) != schedule.cost(small):
        report.violation("CF_COST_NONDETERMINISTIC", "fee changed between identical calls")
    if report.ok:
        report.note(
            "CF_COST_OK",
            "fees are non-negative, deterministic and monotone in notional",
            taker_bps=schedule.taker_bps,
            maker_bps=schedule.maker_bps,
        )
    return report
