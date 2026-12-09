"""chronofence -- a temporal fence for quantitative research.

The library exists to make one class of error impossible rather than unlikely:
using information before it existed.  You wrap a store in a clock, the clock
refuses to look ahead, and every run leaves a manifest that names the data it used
and a journal of every read it made.

Quick start::

    from chronofence import Clock, Fence, PITStore, use_fence

    store = PITStore("prices")
    store.define_table("prices", key=["symbol"], columns=[("close", "float")])
    store.write("prices", "AAPL", "2024-03-01", "2024-03-01T21:00:00Z", close=170.0)

    clock = Clock.at("2024-03-02T00:00:00Z")
    fence = Fence(clock)

    with use_fence(fence):
        view = store.as_of("2024-03-02T00:00:00Z")   # allowed
        view = store.as_of("2024-03-05T00:00:00Z")   # raises CF_LOOKAHEAD

The package is organised so that each concern can be adopted separately:

``store`` / ``schema`` / ``time``
    the bitemporal data model
``clock`` / ``fence`` / ``journal``
    the runtime guard and its evidence trail
``universe`` / ``corporate``
    derived series that are easy to get subtly wrong
``ledger``
    run manifests, replay and divergence reports
``execution``
    fill and cost models with a conformance suite
``audit``
    findings over a store, a journal or a manifest
"""

from __future__ import annotations

from .audit import audit_journal, audit_manifest, audit_store
from .clock import Clock
from .corporate import CorporateActions
from .errors import (
    ChronofenceError,
    ClockRegression,
    ConformanceFailure,
    ConfigError,
    ImmutabilityError,
    InvalidInstant,
    LedgerError,
    LookaheadViolation,
    ReplayDivergence,
    SchemaError,
    UniverseError,
    UnknownSymbolError,
    UnknownTableError,
)
from .execution import (
    FeeSchedule,
    Fill,
    FillModel,
    ImmediateModel,
    MarketEvent,
    NoFillModel,
    Order,
    QueueModel,
    check_cost_model,
    check_fill_model,
)
from .fence import Fence, Violation, active_fence, current_fence, use_fence
from .findings import Finding, Report
from .journal import AccessEntry, Journal
from .ledger import (
    Divergence,
    InputRef,
    Ledger,
    ReplayResult,
    RunManifest,
    build_manifest,
    code_identity,
    digest_result,
    environment_identity,
)
from .schema import Column, Frame, Schema
from .store import PITStore, PITView, Row, TableDef
from .time import Instant
from .universe import MembershipChange, Universe

__version__ = "0.1.0"

__all__ = [
    "__version__",
    # time & guard
    "Instant",
    "Clock",
    "Fence",
    "Violation",
    "use_fence",
    "current_fence",
    "active_fence",
    "Journal",
    "AccessEntry",
    # data
    "PITStore",
    "PITView",
    "TableDef",
    "Row",
    "Schema",
    "Column",
    "Frame",
    # derived series
    "Universe",
    "MembershipChange",
    "CorporateActions",
    # reproducibility
    "Ledger",
    "RunManifest",
    "InputRef",
    "Divergence",
    "ReplayResult",
    "build_manifest",
    "code_identity",
    "digest_result",
    "environment_identity",
    # execution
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
    # audits
    "audit_store",
    "audit_journal",
    "audit_manifest",
    "Report",
    "Finding",
    # errors
    "ChronofenceError",
    "LookaheadViolation",
    "ClockRegression",
    "SchemaError",
    "ImmutabilityError",
    "UnknownTableError",
    "UnknownSymbolError",
    "UniverseError",
    "ReplayDivergence",
    "LedgerError",
    "ConformanceFailure",
    "ConfigError",
    "InvalidInstant",
]
