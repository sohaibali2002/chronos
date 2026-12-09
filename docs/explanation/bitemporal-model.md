# The bitemporal model

Every fact chronofence stores has two times, and keeping them apart is the single
idea the rest of the library rests on.

| Time | Question it answers | Example |
| --- | --- | --- |
| `event_time` | when was this true in the world? | the session date of a close |
| `knowledge_time` | when could we first have known it? | the vendor file's publication stamp |

A row is a statement about the world at `event_time`, asserted at `knowledge_time`.
A read states one `as_of`, and sees the rows whose `knowledge_time` is at or before
it, each at its latest revision by then.

```mermaid
timeline
    title One fact, three revisions
    section Wall clock
        Jan 10 : Session close 100.00 (published 21:00)
        Jan 12 : Vendor restates the close to 100.50
        Jan 15 : Second restatement, 99.80
    section What a view sees
        as_of Jan 11 : 100.00, revision 1
        as_of Jan 13 : 100.50, revision 2
        as_of Jan 20 : 99.80, revision 3
```

A backtest clocked on Jan 11 is entitled to 100.00 and nothing else, forever. That
is not a convenience: it is the property that makes a past result reproducible after
the vendor has changed their mind three times.

## Why not one timestamp

Most systems store `updated_at` and overwrite. That collapses the two times into one
and loses both answers:

* the event time is gone, so you cannot tell which session a correction belonged to;
* the earlier value is gone, so a run that used it cannot be reproduced;
* the knowledge time is gone, so nothing can tell whether a backtest was entitled to
  the value it used.

Adding a second timestamp does not fix it either. Overwriting means there is only one
row to carry timestamps, and the older assertions are gone.

## Revisions, not updates

A correction is a new row with the same `(key, event_time)`, a higher `revision` and a
later `knowledge_time`:

```text
(key=ALPHA, event=2024-01-16T20:00Z, knowledge=2024-01-16T21:00Z, revision=1, close=38.5666)
(key=ALPHA, event=2024-01-16T20:00Z, knowledge=2024-01-22T21:00Z, revision=2, close=40.4949)
```

Both stay. A view as of 2024-01-17 sees revision 1; a view as of 2024-01-23 sees
revision 2. The store is append-only for a reason that is more than aesthetic: any
mutable history is a history that can be edited out from under a result.

The library refuses three things:

| Attempt | Result |
| --- | --- |
| write a revision with a knowledge time older than the last one | `CF_IMMUTABLE` |
| write two different payloads for the same event and knowledge time | `CF_IMMUTABLE` |
| write the same payload at the same knowledge time again | no-op, returns the existing revision |

The no-op matters in practice: it makes a data loader safe to re-run.

## Two fences, because there are two ways to look ahead

The knowledge fence is the obvious one: a read claiming an `as_of` after the clock is
refused. The event fence is subtler: even with a legal `as_of`, a *row* may be dated
after the clock, because files contain mis-stamped rows and forecasts. So a read may
also be refused because the rows it returned include an event from the future.

That is why `frame()` accepts `event_end` and why the audit warns about reads without
one. `as_of` protects you from what was not published; `event_end` protects you from
what is dated ahead of where you stand.

## Pre-announcements: knowledge before event

`knowledge_time` may be **earlier** than `event_time`, and often is: an index provider
announces a constituent change a month before it takes effect; a dividend is declared
before its ex-date. That is not a data error, and no rule should treat it as one.

It is also why the fence cannot be simplified to "knowledge must not precede event".
The check that matters is against the *clock*, not against the other timestamp.

## Deletions

A row can be superseded but not removed. Membership removals are `remove` events,
vendor deletions are new revisions with a null payload or a status column -- whatever
your schema says "gone" is. The store does not have a delete operation and will not
gain one; an audit that cannot see what was deleted cannot audit anything.

## What the model costs

| Cost | Reality |
| --- | --- |
| Storage | every revision is kept; correction-heavy feeds grow |
| Up-front work | every row needs a defensible `knowledge_time` |
| Query shape | you must say when you stood; there is no "just read the table" |
| Schema | keys and payloads are declared, and writes are checked against them |

The third is the one people notice. It is also the one that pays: the compiler-style
objection, "I have to think about time on every read", is exactly the discipline the
bug required in the first place.

## The thing this does not solve

`knowledge_time` is only as good as the column you fill it from. A timestamp invented
to make the fence pass produces a system that is self-consistent and wrong, and no
test inside this library can detect it. The honest claim is narrower: **given a
faithful `knowledge_time`, chronofence makes lookahead impossible rather than
unlikely**. Filling that column is a data-engineering job, and the
[store format](../reference/store-format.md) page lists the sources in the order you
should prefer them.

Next: [why a fence, not a convention](why-a-fence.md).
