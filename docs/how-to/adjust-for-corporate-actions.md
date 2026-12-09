# Adjust prices for corporate actions

A split changes the share count, not the company. If you compare a pre-split close
with a post-split close you are measuring the split, not the market. This guide
applies adjustment factors **as of** the moment they were published, which is the
part that usually goes wrong.

## The factor model

chronofence stores one row per action:

| Field | Meaning |
| --- | --- |
| `symbol` (key) | the instrument |
| `ratio` | multiply every price dated **before** `event_time` by this |
| `kind` | `split`, `dividend`, `spin`, ... (free text) |
| `event_time` | when the action took effect |
| `knowledge_time` | when it was announced or restated |

A 2-for-1 split has `ratio = 0.5`: the pre-split price is halved so the series is
continuous. A 4-for-1 split is `0.25`. Cash dividends are the same shape with the
vendor's proportional factor; chronofence does not compute dividend factors from
dividend amounts, because that requires a convention (gross, net, reinvested) you
should choose in your own pipeline.

## Apply it under a view

```python
from chronofence import CorporateActions, PITStore

store = PITStore.load("demo-store.json")
actions = CorporateActions(store)
day = {"event_start": "2024-01-10T00:00:00Z", "event_end": "2024-01-11T00:00:00Z"}

early = store.as_of("2024-02-01T00:00:00Z")   # before the split was announced
late = store.as_of("2024-03-26T00:00:00Z")    # after

print("announced by 2024-02-01:", actions.known_at(early, "ALPHA"))
for adjustment in actions.known_at(late, "ALPHA"):
    print("announced by 2024-03-26:", adjustment)
for label, view in (("early", early), ("late ", late)):
    for when, price in actions.adjusted_series(view, "ALPHA", **day):
        print(label, when.to_iso8601(), "adjusted close", price)
```

```console
$ python corporate_demo.py
announced by 2024-02-01: ()
announced by 2024-03-26: split ALPHA x0.5 effective 2024-02-13T13:00:00Z (known 2024-02-05T21:00:00Z)
early 2024-01-10T20:00:00Z adjusted close 39.1172
late  2024-01-10T20:00:00Z adjusted close 19.5586
```

Same date, same raw price, two answers -- and both are correct for their moment. A
backtest clocked on 2024-02-01 could not have known about a split announced on
2024-02-05, so it gets the unadjusted number. A backtest run today gets the adjusted
one. The difference between them is a fact about the world, not a bug.

That is the whole argument for attaching a knowledge time to a factor: the "correct"
adjusted series depends on when you are standing.

## Reading a series

| Call | Returns |
| --- | --- |
| `adjusted_price(view, symbol, event_time=...)` | one adjusted close, or `None` |
| `adjusted_series(view, symbol, event_start=..., event_end=...)` | `((Instant, price), ...)` |
| `unadjusted_series(...)` | the same range before factors, for comparison |
| `factor(view, symbol, event_time=...)` | the product of applicable ratios, `1.0` if none |
| `known_at(view, symbol)` | every adjustment the view can see |
| `factors(view, symbol, event_time=...)` | the individual adjustments that apply |

`event_start` and `event_end` are **instants, not dates**. A session dated
`2024-01-10T20:00:00Z` is excluded by `event_end="2024-01-10"` (that is midnight), and
the call returns an empty series rather than an error. Use
`event_end="2024-01-11T00:00:00Z"`, or `Instant.from_date("2024-01-10").day_end()`.

## Nulls are preserved

`adjusted_price` returns `None` when the raw price is `None` -- a halted session, a
vendor gap stored as an explicit null. It does not substitute the previous close,
because that substitution is a modelling decision, and silently making it inside an
adjustment helper is how fake zero-volume days enter a research dataset.

## Batch conversion for your own store

If your engine wants one adjusted column rather than a call per row:

```python
from chronofence import CorporateActions

actions = CorporateActions(store)
view = store.as_of("2024-03-26T00:00:00Z")
frame = view.frame("prices", event_end=view.as_of)
series = actions.adjusted_series(view, "ALPHA", event_start=frame.column("event_time")[0],
                                 event_end=frame.column("event_time")[-1])
```

For a whole venue's worth of history, `factor()` per row is O(actions) each; the
factor list per symbol is small (tens of rows), so this stays cheap in practice. If
it does not, cache `actions.known_at(view, symbol)` per view and multiply yourself.

## Known limits

* Factors are applied multiplicatively and compounded; the model has no notion of a
  partial adjustment or a rounding convention.
* Only the `close` column is adjusted by default (`price_column="close"`); adjust
  other columns by calling the helpers with a different instance.
* A factor published with a wrong `knowledge_time` produces a wrong series silently.
  The audit shows the median event-to-knowledge lag per table, so a `-7.7` day median
  on `adjustments` (a pre-announcement) is visible and checkable rather than hidden.

Next: [replay a run](replay-a-run.md) to keep the numbers you just computed.
