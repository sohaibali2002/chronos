"""Fill-model conformance: sound models pass, broken ones are named."""

from __future__ import annotations

import random

import pytest

from chronofence import (
    Fill,
    FeeSchedule,
    ImmediateModel,
    Instant,
    MarketEvent,
    NoFillModel,
    Order,
    QueueModel,
    check_cost_model,
    check_fill_model,
)
from chronofence.errors import ConfigError

AT = Instant.from_iso8601("2024-03-04T14:30:00Z")


def codes(report) -> set[str]:
    return {finding.code for finding in report.findings}


def test_immediate_model_is_sound() -> None:
    report = check_fill_model(ImmediateModel(), assume_within_quote=True)
    assert report.ok
    assert "CF_EXEC_INVARIANTS_OK" in codes(report)


def test_queue_model_is_sound() -> None:
    report = check_fill_model(QueueModel(queue_ahead=100, participation=0.25))
    assert report.ok


def test_a_model_that_never_fills_passes_trivially_and_says_so() -> None:
    report = check_fill_model(NoFillModel())
    assert report.ok
    assert "CF_EXEC_NO_FILLS" in codes(report)


class EarlyFill:
    """Fills one second before the order arrives -- the classic simulator bug."""

    def fills(self, order: Order, market: MarketEvent):
        return (Fill(market.time.minus(seconds=1), min(order.quantity, 10), market.ask),)


class Oversize:
    def fills(self, order: Order, market: MarketEvent):
        return (Fill(market.time, order.quantity * 2, market.ask),)


class Nondeterministic:
    def __init__(self) -> None:
        self.rng = random.Random(0)

    def fills(self, order: Order, market: MarketEvent):
        return (Fill(market.time, 1, market.ask + self.rng.random()),)


class OutsideQuote:
    def fills(self, order: Order, market: MarketEvent):
        return (Fill(market.time, 1, market.ask * 1.5),)


class Unordered:
    def fills(self, order: Order, market: MarketEvent):
        return (
            Fill(market.time.plus(seconds=5), 1, market.ask),
            Fill(market.time, 1, market.ask),
        )


def test_a_fill_before_arrival_is_a_violation() -> None:
    report = check_fill_model(EarlyFill())
    assert not report.ok
    assert "CF_EXEC_BEFORE_ARRIVAL" in codes(report)


def test_filling_more_than_was_asked_is_a_violation() -> None:
    report = check_fill_model(Oversize())
    assert "CF_EXEC_OVERSIZE" in codes(report)


def test_a_stateful_model_is_caught_by_the_determinism_check() -> None:
    report = check_fill_model(Nondeterministic())
    assert "CF_EXEC_NONDETERMINISTIC" in codes(report)


def test_declared_quote_discipline_is_enforced() -> None:
    assert check_fill_model(OutsideQuote()).ok  # not declared, so not checked
    assert "CF_EXEC_PRICE_OUTSIDE_QUOTE" in codes(check_fill_model(OutsideQuote(), assume_within_quote=True))


def test_declared_participation_cap_is_enforced() -> None:
    report = check_fill_model(ImmediateModel(), participation_cap=0.5)
    assert "CF_EXEC_PARTICIPATION_BREACH" in codes(report)


def test_fills_out_of_order_are_a_violation() -> None:
    assert "CF_EXEC_TIME_ORDER" in codes(check_fill_model(Unordered()))


def test_order_validation() -> None:
    with pytest.raises(ConfigError):
        Order("x", "AAA", "hold", 10, AT)
    with pytest.raises(ConfigError):
        Order("x", "AAA", "buy", 0, AT)
    with pytest.raises(ConfigError):
        Order("x", "AAA", "buy", 10, AT, order_type="limit")
    assert Order("x", "AAA", "sell", 10, AT).signed_quantity == -10


def test_market_event_validation() -> None:
    with pytest.raises(ConfigError):
        MarketEvent("AAA", AT, bid=101.0, ask=100.0)
    with pytest.raises(ConfigError):
        MarketEvent("AAA", AT, bid=0.0, ask=1.0)
    event = MarketEvent("AAA", AT, bid=99.0, ask=101.0)
    assert event.mid == 100.0 and event.spread == 2.0


def test_fill_validation() -> None:
    with pytest.raises(ConfigError):
        Fill(AT, 0, 100.0)
    with pytest.raises(ConfigError):
        Fill(AT, 1, -1.0)
    assert Fill(AT, 10, 2.5).notional == 25.0


def test_immediate_model_respects_depth_and_sides() -> None:
    model = ImmediateModel()
    market = MarketEvent("AAA", AT, bid=99.0, ask=101.0, available_size=50)
    buy = model.fills(Order("1", "AAA", "buy", 200, AT), market)
    assert [(fill.quantity, fill.price) for fill in buy] == [(50, 101.0)]
    sell = model.fills(Order("2", "AAA", "sell", 10, AT), market)
    assert [(fill.quantity, fill.price) for fill in sell] == [(10, 99.0)]


def test_an_unmarketable_limit_does_not_fill() -> None:
    model = ImmediateModel()
    market = MarketEvent("AAA", AT, bid=99.0, ask=101.0)
    passive = Order("3", "AAA", "buy", 10, AT, order_type="limit", limit_price=100.0)
    assert model.fills(passive, market) == ()
    aggressive = Order("4", "AAA", "buy", 10, AT, order_type="limit", limit_price=102.0)
    assert model.fills(aggressive, market)[0].price == 101.0


def test_a_quote_that_precedes_the_order_fills_nothing() -> None:
    model = ImmediateModel()
    earlier = MarketEvent("AAA", AT.minus(seconds=30), bid=99.0, ask=101.0)
    assert model.fills(Order("5", "AAA", "buy", 10, AT), earlier) == ()


def test_queue_model_only_fills_behind_the_queue() -> None:
    model = QueueModel(queue_ahead=100, participation=0.5)
    market = MarketEvent("AAA", AT, bid=99.0, ask=101.0, available_size=150)
    fills = model.fills(Order("6", "AAA", "buy", 100, AT), market)
    assert fills[0].quantity == 25  # (150 - 100) * 0.5
    assert fills[0].price == 99.0


def test_fee_schedule_arithmetic_and_checks() -> None:
    schedule = FeeSchedule(taker_bps=5.0, maker_bps=1.0, minimum=0.01)
    fill = Fill(AT, 1_000, 20.0)  # notional 20,000
    assert schedule.cost(fill) == pytest.approx(10.0)
    assert schedule.cost(fill, maker=True) == pytest.approx(2.0)
    tiny = Fill(AT, 1, 1.0)
    assert schedule.cost(tiny) == pytest.approx(0.01)  # minimum applies
    report = check_cost_model(schedule)
    assert report.ok
    assert "CF_COST_OK" in codes(report)


def test_negative_fees_are_refused_at_construction() -> None:
    with pytest.raises(ConfigError):
        FeeSchedule(taker_bps=-1.0)


def test_default_grid_covers_both_sides_and_both_order_types() -> None:
    from chronofence.execution import default_cases

    grid = default_cases()
    assert {order.side for order, _ in grid} == {"buy", "sell"}
    assert {order.order_type for order, _ in grid} == {"market", "limit"}
