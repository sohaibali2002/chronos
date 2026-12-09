# Verify a fill model

Every backtest contains an execution model. This guide runs the invariants that no
fill model may break, states which extra assumptions yours makes, and turns the
result into a CI step.

## The invariants that always hold

| Code | Invariant |
| --- | --- |
| `CF_EXEC_BEFORE_ARRIVAL` | no fill is stamped before the order arrived |
| `CF_EXEC_TIME_ORDER` | fills for one order come back in chronological order |
| `CF_EXEC_OVERSIZE` | cumulative fill quantity never exceeds the order quantity |
| `CF_EXEC_NONDETERMINISTIC` | two identical calls produce identical fills |

These are not modelling opinions. A model that violates one is broken, whatever
venue it is trying to imitate. The determinism check catches the common real bug: a
model that mutates its own state, or iterates an unordered collection, so the second
call in a loop silently differs from the first.

## The assumptions you declare

| Code | Checked only when you ask |
| --- | --- |
| `CF_EXEC_PRICE_OUTSIDE_QUOTE` | `assume_within_quote=True` -- every fill price is between bid and ask |
| `CF_EXEC_PARTICIPATION_BREACH` | `participation_cap=0.5` -- no fill exceeds that share of the parent |

A slippage model legitimately trades outside the touch, and a sweep model legitimately
exceeds a participation cap. Declaring the assumption is what makes the check
meaningful: you are asserting a property of your model, and the suite tests it.

## Built-in models

```console
$ chronofence check-execution --model immediate
fill model ImmediateModel: 0 violation(s), 0 warning(s), 1 note(s)
  [note     ] CF_EXEC_INVARIANTS_OK: 24 cases, 24 fills: all invariants hold
      declared_assumptions: []

$ chronofence check-execution --model queue --participation-cap 0.5
fill model QueueModel: 1 violation(s), 0 warning(s), 0 note(s)
  [violation] CF_EXEC_PARTICIPATION_BREACH: 8 order(s) exceeded the declared participation cap
      examples: [{'order': 'm0-buy-1', 'share': 1.0, 'cap': 0.5}, {'order': 'm0-buy-100', 'share': 1.0, 'cap': 0.5}, {'order': 'm0-buy-limit', 'share': 1.0, 'cap': 0.5}]
```

That second result is correct behaviour, not a bug in `QueueModel`: the model caps
its fills at `participation` of *reachable* volume, which for a one-share order with
zero queue is the whole order. Declaring a 50% cap on the parent is a different
assumption, and the suite says so.

`--model no-fill` always produces the `CF_EXEC_NO_FILLS` warning: invariants hold
trivially on an empty set, which proves nothing, and the suite says that too.

## Your own model

Implement `fills(order, market) -> Sequence[Fill]` and run the suite:

```python
from chronofence import Fill, check_fill_model


class BpsSlippage:
    """Crosses the spread, then pays 5 bps for impact. Trades outside the quote by design."""

    def __init__(self, bps: float = 5.0) -> None:
        self.bps = bps

    def fills(self, order, market):
        touch = market.ask if order.side == "buy" else market.bid
        sign = 1 if order.side == "buy" else -1
        return (Fill(market.time, order.quantity, touch * (1 + sign * self.bps / 10_000)),)


report = check_fill_model(BpsSlippage())
print(report.render())
print("ok:", report.ok)
```

```console
$ python custom_model.py
fill model BpsSlippage: 0 violation(s), 0 warning(s), 1 note(s)
  [note     ] CF_EXEC_INVARIANTS_OK: 24 cases, 24 fills: all invariants hold
      declared_assumptions: []
ok: True
```

Add `assume_within_quote=True` and this model fails immediately -- which is the
point. Either the model does not have that property, or the assumption is wrong;
the suite will not let you hold both.

The default grid is 24 cases: three depth profiles (1,000 shares, 10 shares,
unbounded) x two sides x three sizes, plus one limit order per side. Supply your own
with `check_fill_model(model, cases=[(Order(...), MarketEvent(...))])`.

## Costs

`FeeSchedule` is a proportional model with a per-fill minimum:

```python
from chronofence import FeeSchedule, Fill, Instant, check_cost_model

schedule = FeeSchedule(taker_bps=5.0, maker_bps=1.0, minimum=0.01)
report = check_cost_model(schedule)
print(report.ok)                                   # True
print(schedule.cost(Fill(Instant.from_date("2024-03-04"), 1_000, 20.0)))   # 10.0
```

`check_cost_model` verifies non-negative fees, determinism, and that a larger trade
is never charged less at the same price. It does not verify that 5 bps is the right
number for your venue -- that is a data question, and no test can settle it.

## In CI

```yaml
- name: Fill model conformance
  run: chronofence check-execution --model immediate --assume-within-quote --strict
```

`--strict` makes warnings fail, which is what you want for the `no-fill` case: a
model that fills nothing should not pass silently.

## What this does not tell you

* Whether the model is **realistic**. Conformance is internal consistency; a
  perfectly consistent model can be wrong about a venue.
* Whether the fill **size** is achievable against real liquidity. The suite checks
  declared bounds, not market impact.
* Anything about queue dynamics you did not encode. `QueueModel` takes a
  `queue_ahead` parameter; measuring it is execution research, out of scope here.

Next: [audit a pipeline](audit-a-pipeline.md) to see store, journal and manifest
findings in one place.
