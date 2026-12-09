#!/usr/bin/env python3
"""A complete guarded run: signal, fill, manifest, replay.

The strategy is deliberately trivial -- a five-session momentum signal on the
synthetic fixture -- because the subject of the example is the machinery around
it: a clock that cannot look ahead, a journal of every read, a manifest that pins
the data, and a replay that either reproduces the result byte for byte or says
where it diverged.

Nothing here is a performance claim.  The price series is a seeded random walk.

Usage::

    python examples/guarded_backtest.py                       # run and record
    python examples/guarded_backtest.py --lookahead           # show the fence bite
    python examples/guarded_backtest.py --replay RUN_ID       # reproduce a run
    python examples/guarded_backtest.py --json                # machine-readable
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from chronofence import (
    Clock,
    Fence,
    ImmediateModel,
    Instant,
    Ledger,
    LookaheadViolation,
    MarketEvent,
    Order,
    PITStore,
    build_manifest,
    digest_result,
    use_fence,
)
from chronofence.fixtures import DemoSpec, demo_store

PARAMS = {"lookback": 5, "notional_per_trade": 5_000.0, "fee_bps": 1.0}
SEED = 20240301
DEFAULT_STORE = Path(".chronofence/demo-store.json")
DEFAULT_LEDGER = Path(".chronofence/ledger")


def compute(params: dict, stores: dict, fence: Fence, clock: Clock) -> dict:
    """The computation, against a fence its caller owns.

    The fence is a parameter rather than something created here, so the caller can
    record the journal of the reads that actually happened.  A run that built its
    own fence could report a read count in its summary while handing the manifest an
    empty journal -- exactly the kind of unverifiable claim this project exists to
    remove.
    """
    store: PITStore = stores["prices"]
    lookback = int(params["lookback"])
    notional = float(params["notional_per_trade"])
    fee_rate = float(params["fee_bps"]) / 10_000.0
    model = ImmediateModel()

    span = store.event_span()
    if span is None:
        return {"trades": 0, "pnl": 0.0, "sessions": 0, "reads": 0, "refused": 0}
    # The session calendar is metadata, not market data: it is derived from the row
    # keys themselves, so it is read outside the fence on purpose.  Everything that
    # carries a *value* goes through a guarded view.
    sessions = sorted({Instant(row.event) for row in store.rows("prices")})
    symbols = sorted({row.key[0] for row in store.rows("prices")})

    trades = 0
    pnl = 0.0
    open_positions: list[tuple[str, int, float]] = []
    for session in sessions:
        # Stand at 21:30 UTC on the session date: the close (published 21:00) is
        # knowable and nothing later is.  Moving the clock forward is the only way
        # to reach later data.
        clock.advance_to(session.plus(seconds=3600 + 1800))
        view = store.as_of(clock.now)

        # Settle yesterday's positions at today's close, then decide today's trade.
        # Holding for one session keeps the example honest: every price it uses was
        # published before the decision it informs.
        for symbol, quantity, entry_price in open_positions:
            mark = view.record("prices", symbol, session)
            if mark is not None and mark["close"] is not None:
                pnl += (mark["close"] - entry_price) * quantity
        open_positions = []

        for symbol in symbols:
            history = [
                row
                for row in view.frame("prices", keys=[symbol]).to_dicts()
                if row["close"] is not None
            ]
            if len(history) < lookback + 1:
                continue
            closes = [row["close"] for row in history[-(lookback + 1) :]]
            momentum = (closes[-1] - closes[0]) / closes[0]
            if momentum <= 0:
                continue
            market = MarketEvent(
                symbol=symbol,
                time=clock.now,
                bid=closes[-1] - 0.01,
                ask=closes[-1] + 0.01,
                available_size=10_000,
            )
            order = Order(
                order_id=f"{symbol}-{session.date}",
                symbol=symbol,
                side="buy",
                quantity=max(int(notional / closes[-1]), 1),
                arrival_time=market.time,
            )
            fills = model.fills(order, market)
            if not fills:
                continue
            fill = fills[0]
            trades += 1
            pnl -= fill.notional * fee_rate
            open_positions.append((symbol, fill.quantity, fill.price))

    # Close anything still open at the last session's close, which the final view
    # has already seen.
    last_view = store.as_of(clock.now)
    for symbol, quantity, entry_price in open_positions:
        mark = last_view.latest("prices", symbol)
        if mark is not None and mark["close"] is not None:
            pnl += (mark["close"] - entry_price) * quantity

    return {
        "trades": trades,
        "pnl": round(pnl, 4),
        "sessions": len(sessions),
        "reads": len(fence.journal),
        "refused": len(fence.journal.refused),
        "tables": list(fence.journal.tables_read()),
    }


def run(params: dict, seed: int, stores: dict, manifest=None) -> dict:
    """The recorded computation, as a replay runner.

    Deterministic by construction: no wall-clock reads and no unseeded randomness.
    ``seed`` is accepted and unused, which is itself worth knowing when you read a
    manifest.
    """
    store: PITStore = stores["prices"]
    span = store.event_span()
    clock = Clock(span[0] if span is not None else Instant(0), name="backtest")
    fence = Fence(clock, max_lag_seconds=14 * 86_400, label="momentum-demo")
    with use_fence(fence):
        return compute(params, stores, fence, clock)


def min_instant(left: Instant, right: Instant) -> Instant:
    return left if left.ns <= right.ns else right


def leaky_run(params: dict, seed: int, stores: dict, manifest=None) -> dict:
    """The same strategy written the way a backtest usually is: one view for all time."""
    store: PITStore = stores["prices"]
    clock = Clock(store.event_span()[0], name="backtest")
    fence = Fence(clock, label="leaky")
    with use_fence(fence):
        everything = store.as_of(store.event_span()[1])  # the whole history, at once
        frame = everything.frame("prices")
    return {"rows": len(frame)}


def ensure_store(path: Path) -> PITStore:
    if path.exists():
        return PITStore.load(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    store = demo_store(DemoSpec())
    store.dump(path)
    return store


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--store", type=Path, default=DEFAULT_STORE)
    parser.add_argument("--ledger", type=Path, default=DEFAULT_LEDGER)
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--lookahead", action="store_true", help="run the leaky variant")
    parser.add_argument("--replay", metavar="RUN_ID", default=None)
    args = parser.parse_args(argv)

    store = ensure_store(args.store)
    stores = {"prices": store}
    ledger = Ledger(args.ledger)

    if args.replay:
        result = ledger.replay(args.replay, run, stores=stores)
        if args.json:
            print(json.dumps(result.to_dict(), indent=2, sort_keys=True))
        else:
            print(result.render())
        return 0 if result.ok else 1

    if args.lookahead:
        try:
            leaky_run(PARAMS, SEED, stores)
        except LookaheadViolation as violation:
            if args.json:
                print(json.dumps(violation.to_dict(), indent=2, sort_keys=True))
            else:
                print("refused: the fence caught a lookahead read")
                print(f"  {violation}")
            return 1
        print("no violation: the fence did not fire (this would be a bug)")
        return 3

    clock = Clock(store.event_span()[0], name="manifest")
    fence = Fence(clock, max_lag_seconds=14 * 86_400, label="momentum-demo")
    with use_fence(fence):
        outputs = compute(PARAMS, stores, fence, clock)
    manifest = build_manifest(
        claim="five-session momentum, guarded",
        clock=clock,
        params=PARAMS,
        seed=SEED,
        stores=stores,
        outputs={"result": digest_result(outputs), "detail": outputs},
        journal=fence.journal,
        notes="synthetic fixture; illustration, not a performance claim",
    )
    path = ledger.record(manifest)
    if args.json:
        print(json.dumps({"manifest": manifest.to_dict(), "path": str(path)}, indent=2, sort_keys=True))
    else:
        print(f"trades      {outputs['trades']} over {outputs['sessions']} sessions")
        print(f"pnl         {outputs['pnl']}")
        print(f"reads       {outputs['reads']} ({outputs['refused']} refused)")
        print(f"input       {store.snapshot_id[:16]}")
        print(f"run         {manifest.run_id}")
        print(f"manifest    {path}")
        print(f"replay with python {Path(sys.argv[0]).as_posix()} --replay {manifest.run_id}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
