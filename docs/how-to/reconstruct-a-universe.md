# Reconstruct a point-in-time universe

Survivorship bias enters through the universe, not through the strategy. This guide
derives membership from an event stream so a past date gets the members that existed
then, and a later correction cannot leak backwards.

## The membership table

Membership is a stream of events, never a list:

| Column | Meaning |
| --- | --- |
| `symbol` (key) | the instrument |
| `action` | `add` or `remove` |
| `event_time` | when the change took effect |
| `knowledge_time` | when the change became public |

```python
from chronofence import PITStore, Universe

store = PITStore("index")
Universe.define(store)                       # creates the `listings` table
universe = Universe(store)

universe.record("ALPHA", "add", "2023-01-03", "2023-01-03T22:00:00Z")
universe.record("DELTA", "add", "2023-01-03", "2023-01-03T22:00:00Z")
universe.record("GAMMA", "add", "2024-02-01", "2024-01-31T22:00:00Z")   # announced early
universe.record("DELTA", "remove", "2024-02-26", "2024-02-23T22:00:00Z")
```

An `add` announced before it takes effect is normal (index providers pre-announce
changes), which is why `knowledge_time` and `event_time` are independent. Both a
deletion and its pre-announcement are ordinary facts.

## Ask the two questions separately

```python
universe.members_at(as_of="2024-01-10T21:30:00Z", on="2024-01-10")
universe.members_at(as_of="2024-03-26T00:00:00Z", on="2024-01-10")
```

`as_of` is what you could know; `on` is the date you are asking about. Keeping them
apart is what makes retroactive corrections safe: a correction published in March
changes the second call and leaves the first untouched, so a run clocked in January
still reproduces.

On the tutorial fixture:

```console
$ python universe_demo.py
on 2024-01-10: ('ALPHA', 'BETA', 'DELTA')
on 2024-03-01: ('ALPHA', 'BETA', 'GAMMA')
today      : ('ALPHA', 'BETA', 'GAMMA')
added later: ['GAMMA'] dropped later: ['DELTA']
```

`members_now()` uses the newest knowledge in the store -- "today's list". That is the
list you must **not** use for January.

## Measure the bias before you trust a result

```python
gap = universe.survivorship_gap(as_of="2024-03-26T00:00:00Z", on="2024-01-10")
```

| Key | Meaning |
| --- | --- |
| `historical` | members on `on`, knowable at `as_of` |
| `current` | today's members |
| `added_later` | names in today's list that were not members then -- the winners you would have pre-selected |
| `dropped_later` | names that were members then and are not now |
| `overlap` | how many names both lists share |

A backtest that used `current` for `on` has `len(added_later)` free selections. If
that number is large relative to the universe, the result is not comparable to a
point-in-time run, whatever the Sharpe ratio says.

## Rebuild the panel

```python
timeline = universe.timeline(as_of="2024-03-26T00:00:00Z")
for instant, members in timeline[:3]:
    print(instant.to_iso8601(), members)
```

Each entry is the membership *after* that event, so consecutive entries give you the
constituent set for any window without storing a panel. For a daily panel, snapshot
`members_at` at your rebalance dates -- computing it is cheap and storing it invites
the staleness bug you are trying to avoid.

## The three mistakes this prevents

**Today's list, historical dates.** The plain version of survivorship bias. Caught by
`added_later` and by the fence: reading a `listings` row whose `knowledge_time` is
after the clock raises `CF_LOOKAHEAD`.

**Applying a correction backwards.** A provider restates 2019 membership in 2023. A
stored panel quietly changes and every historical backtest shifts. Here the old
values remain visible to old `as_of` views, so a change is a *new* revision you can
see and date.

**Confusing announcement with effect.** An `add` announced in January, effective in
February: using it in January is a lookahead of one month that no price file will
ever reveal.

## Interaction with the audit

`chronofence audit` treats a `listings` table as a membership stream and compares
membership at the earliest event in the store with `members_now()`. That is the
warning on the fixture:

```text
[warning  ] CF_AUDIT_SURVIVORSHIP: membership differs between this as-of and today's list; a universe built from today's members would be biased
    added_later: ['GAMMA']
    dropped_later: ['DELTA']
```

If your membership table has a different name or columns, pass
`--universe-table none` to silence the check rather than letting it guess.

Next: [adjust prices for corporate actions](adjust-for-corporate-actions.md), the
other place a derived series quietly changes the past.
