"""The exception hierarchy.

Every error carries a stable machine-readable ``code`` and a dict of structured
``details``.  Codes are part of the public contract: a CI gate greps for
``CF_LOOKAHEAD`` rather than for prose that changes between releases.  The same
envelope is used for JSON output from the CLI, so a violation raised inside a
library call and one reported by ``chronofence audit`` can be compared.
"""

from __future__ import annotations

from typing import Any, Mapping

__all__ = [
    "ChronofenceError",
    "InvalidInstant",
    "SchemaError",
    "ImmutabilityError",
    "LookaheadViolation",
    "ClockRegression",
    "UnknownTableError",
    "UnknownSymbolError",
    "UniverseError",
    "ReplayDivergence",
    "LedgerError",
    "ConformanceFailure",
    "ConfigError",
]


class ChronofenceError(Exception):
    """Base class.  ``str(err)`` is ``CODE: message (k=v, ...)``."""

    code = "CF_ERROR"

    def __init__(self, message: str, *, code: str | None = None, **details: Any) -> None:
        super().__init__(message)
        self.message = message
        self.details: dict[str, Any] = details
        if code is not None:
            # Instance-level override; subclasses keep a class-level default so
            # `except ChronofenceError` handlers can still dispatch on `.code`.
            self.code = code

    def to_dict(self) -> dict[str, Any]:
        return {"code": self.code, "message": self.message, "details": self.details}

    def __str__(self) -> str:
        if not self.details:
            return f"{self.code}: {self.message}"
        rendered = ", ".join(f"{key}={value!r}" for key, value in self.details.items())
        return f"{self.code}: {self.message} ({rendered})"

    def __repr__(self) -> str:  # pragma: no cover - debugging aid
        return f"{type(self).__name__}({self.message!r}, code={self.code!r})"


class InvalidInstant(ChronofenceError, ValueError):
    code = "CF_BAD_TIME"

    def __init__(self, message: str, **details: Any) -> None:
        super().__init__(message, **details)


class SchemaError(ChronofenceError):
    """A table definition or a row does not match the declared schema."""

    code = "CF_SCHEMA"


class UnknownTableError(ChronofenceError):
    code = "CF_UNKNOWN_TABLE"


class UnknownSymbolError(ChronofenceError):
    code = "CF_UNKNOWN_SYMBOL"


class ImmutabilityError(ChronofenceError):
    """An append-only structure was asked to forget or rewrite history."""

    code = "CF_IMMUTABLE"


class LookaheadViolation(ChronofenceError):
    """A read asked for data that did not yet exist at the clock's ``now``.

    This is the error the whole project exists to raise: it names the table, the
    instant the read claimed, the clock's instant, and the offending row when
    one is known.
    """

    code = "CF_LOOKAHEAD"


class ClockRegression(ChronofenceError):
    """A clock was asked to move backwards."""

    code = "CF_CLOCK_REGRESSION"


class UniverseError(ChronofenceError):
    code = "CF_UNIVERSE"


class ReplayDivergence(ChronofenceError):
    """A replayed run produced a different result than the recorded one."""

    code = "CF_REPLAY_DIVERGENCE"


class LedgerError(ChronofenceError):
    code = "CF_LEDGER"


class ConformanceFailure(ChronofenceError):
    """A fill or cost model broke an invariant."""

    code = "CF_CONFORMANCE"


class ConfigError(ChronofenceError):
    code = "CF_CONFIG"


def error_envelope(err: BaseException) -> Mapping[str, Any]:
    """Normalise any exception into the ``{code, message, details}`` shape."""
    if isinstance(err, ChronofenceError):
        return err.to_dict()
    return {"code": "CF_UNEXPECTED", "message": str(err), "details": {"type": type(err).__name__}}
