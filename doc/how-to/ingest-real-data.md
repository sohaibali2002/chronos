# Ingest a real capture

The synthetic generator proves the machinery works. This page is about pointing
CHRONOS at bytes your system actually produced, and about what the result does
and does not claim.

Two adapters exist:

| `--adapter` | Input | Time source | Sequence numbers |
| --- | --- | --- | --- |
| `itch` | NASDAQ TotalView-ITCH 5.0, plain length-prefixed file or MoldUDP64 packet capture | 6-byte nanosecond tape counter | only with `--mold-udp64` |
| `fix` | FIX 4.4 session log, one session per file | `52=SendingTime`, UTC, milliseconds | `34=MsgSeqNum` |

Both write a normal segment, so everything downstream — `inspect`, `replay`,
`verify`, `autopsy`, `lab` — works unchanged.

## ITCH: market data

```console
$ chronos ingest --adapter itch --input tape.itch --out tape.chr --manifest tape.json
adapter: itch
input: tape.itch (168 bytes)
records: 5  events: 6  skipped: 0  rejected: 0
out: tape.chr
note: framing=plain (the wire carries no sequence; gap detection has no input and will report nothing)
note: projection=level_aggregate (book events carry level totals derived from the order-level messages, not a quantity the venue published)
note: price_scale=1e-4 (prices are stored unscaled, on the venue's integer grid)
```

Then:

```console
$ chronos verify tape.chr
verify:       evidence_only ordering, 6 events, 0 decisions
findings:     none
summary:      0 violation(s), 0 warning(s), 0 missing message(s)
```

`--mold-udp64` is the flag that matters most in practice. Nasdaq's historical
files carry no sequence number at all; only the MoldUDP64 transport framing does.
Without it, `inspect` will honestly report `sequence holes: 0` because there is
nothing to compare — not because the capture is complete. With it, each packet
supplies the sequence of its first message and the rest are consecutive, and the
verifier's gap detection has real input.

Other flags: `--day-start NS` maps the tape's `00:00:00` onto a UTC instant (leave
it at 0 and the trace is a pure ordering), `--tape-uncertainty NS` widens every
interval by your statement about the tape clock, `--price-decimals N` records the
venue price scale (default 4, not applied — prices stay integer).

### What the ITCH mapping actually does

ITCH describes individual orders. CHRONOS models price levels. Emitting one
`book_add` per order would state that a level appeared when one order arrived at
a level that may already hold a thousand. So the adapter does what a feed handler
does: it keeps the order references the wire gave it, computes the resulting level
total, and emits one event per level change.

- add for an empty level → `book_add`
- add, execute, cancel or replace that leaves the level populated → `book_update`
  carrying the new total
- a message that empties the level → `book_delete`
- an execution that printed → `trade`, plus the level change: two facts from one
  wire message
- a replace is applied atomically and reported as its net effect; the intermediate
  book state is never published, because it never existed on the wire

The quantity in a book event is therefore *derived*: it is computed from bytes on
the wire, not a number the venue published. That projection is named in the
manifest (`projection=level_aggregate`) rather than left for the reader to guess.

Message types with no market effect — system event, stock directory, trading
action, MWCB, Reg SHO, LULD, cross trades — are counted in `by_type` and skipped.

## FIX: your own order flow

```console
$ chronos ingest --adapter fix --input session.fix --out session.chr --symbols AAPL=7
adapter: fix
input: session.fix (426 bytes)
records: 4  events: 4  skipped: 0  rejected: 0
out: session.chr
note: clock=fix-session (SendingTime, UTC, 1 ms resolution, sender-side)
note: session=OMS->VENUE
note: price_scale=1e-4 (decimal text converted exactly or the message is rejected)
```

Mapped: `35=D` → `order_new`, `35=F` → `order_cancel`, and `35=8` by
`150=ExecType`: `0` → `order_ack`, `F`/`1` → `order_fill`, `4` → `order_cancel_ack`.

Everything else is counted and skipped, including session traffic (Logon,
Logout, Heartbeat, TestRequest, ResendRequest, SequenceReset) and execution
reports that CHRONOS has no payload for: Rejected, CancelPending, Replaced,
Expired. A rejected order is *not* reported as a cancel ack — that would claim
the venue confirmed a cancel that never happened.

`--symbols AAPL=7,MSFT=8` is the symbol → instrument table. Without it the adapter
hashes the symbol, which is deterministic but will not match ids from another
source; the manifest says so.

### The three structural checks

Every message must pass, or the import stops with `corrupt_data` and the byte
offset:

- **BodyLength** equals the bytes from just after the `9=` delimiter up to and
  including the delimiter before `10=`.
- **CheckSum** equals the sum of every preceding byte, mod 256.
- **No duplicate tags.** FIX forbids them; taking "last one wins" is how a spliced
  field reads as plausible nonsense.

The parser does not try to resynchronise after a bad record. Guessing where the
next message starts is the guessing CHRONOS exists to prevent.

### Prices are converted exactly, or the message is rejected

FIX carries prices as decimal text. At `--price-decimals 4`, `150.25` becomes
`1502500`; `150.25001` cannot be represented and is *rejected*, not rounded. One
message can be unusable while the rest of the capture is fine, so this shows up in
`rejected`, with a note, and the import continues.

### Verification consequence you should expect

A drop copy that contains execution reports but not the outbound `35=F` cancel
requests will produce a `CF-03` finding on each `ExecType=4`:

```console
$ chronos verify session.chr
verify:       evidence_only ordering, 4 events, 0 decisions
findings:
  CF-03  violation  event 3      stream 1   illegal order transition or overfill
summary:      1 violation(s), 0 warning(s), 0 missing message(s)
state digest: 520c8dfaf1abf20b
```

Exits 5. That is the contract working as designed: `cancel_ack` without a preceding request
means the trace's request stream is missing. Capture the outbound leg as well if
you want the lifecycle to close cleanly. The adapter does not paper over it by
inventing a request event.

## What the report counts

Every record the parser read lands in exactly one counter:

- `events` — events written to the trace
- `skipped` — no event by design (session message, unmodelled type, non-printable
  execution)
- `rejected` — structurally unusable evidence: an execution for an order reference
  that is not live, a quantity larger than the resting order, a price that will
  not fit the declared scale

and `records_seen + extra_events == events + skipped + rejected`, where
`extra_events` counts the second fact carried by one wire message. Tests assert
this identity on mixed captures, because a parser that drops records silently
still "works".

A non-zero `rejected` is a statement about the *capture*, not the parser: it is
incomplete or out of order there. The CLI prints a warning saying so.

## Honest limitations

- **Framing**: plain ITCH and MoldUDP64 only. A `pcap` file is not read; extract
  the MoldUDP64 payloads first. SoupBinTCP is not implemented.
- **Protocol versions**: ITCH 5.0 layouts and FIX 4.4. ITCH 4.1 and FIX 4.2/5.0SP2
  have different fields and are not claimed.
- **FIX recovery**: the adapter reads a log; it does not replay session recovery,
  resend requests or gap fills. A log with holes stays a log with holes, and gap
  detection reports them.
- **One session per file.** Two `49`/`56` pairs in one file produce a note, and
  their sequence numbers are not comparable.
- **Timestamps are the sender's.** `52` says when the message was written, not when
  it arrived. Without a receive-side stamp there is no second domain to calibrate
  against, and the adapter does not claim one.
- **Fixtures are specification-built.** The tests construct messages field by field
  from the published layouts; they have not been run against a licensed production
  capture, and this page does not claim they have. What is proven is the mapping,
  the structural checks and the accounting, not conformance to a particular venue's
  quirks.

## Where the code is

- `include/chronos/adapters/itch.hpp`, `src/adapters/itch.cpp`
- `include/chronos/adapters/fix.hpp`, `src/adapters/fix.cpp`
- `include/chronos/adapters/import.hpp` — the shared report, accounting identity
  and segment writer
- `tests/test_adapters_itch.cpp`, `tests/test_adapters_fix.cpp`
