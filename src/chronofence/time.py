"""Nanosecond instants.

Every timestamp in chronofence is an integer count of nanoseconds since the Unix
epoch, UTC.  Two reasons:

* ordering is total and exact -- floats lose nanoseconds and ``datetime`` only
  carries microseconds, which is not enough to order two revisions of the same
  tick;
* integer comparison and hashing are identical in every process and on every
  platform, which is a precondition for reproducible manifests.

The class deliberately has no ``now()``.  Clocks are injected (see
:mod:`chronofence.clock`) so that a run can be replayed at the time it claims.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from datetime import date as _date
from datetime import datetime, timedelta, timezone

from .errors import InvalidInstant

__all__ = ["Instant", "NS_PER_SECOND", "EPOCH", "parse_instant"]

NS_PER_SECOND = 1_000_000_000
NS_PER_MICROSECOND = 1_000
EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)

_ISO_RE = re.compile(
    r"^(?P<date>\d{4}-\d{2}-\d{2})"
    r"(?:[T ](?P<hour>\d{2}):(?P<minute>\d{2})"
    r"(?::(?P<second>\d{2})(?:\.(?P<frac>\d{1,9}))?)?"
    r"(?P<tz>Z|z|[+-]\d{2}:?\d{2})?)?$"
)
_DATE_ONLY_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")


def _parse_offset(text: str) -> timezone:
    if text in ("Z", "z"):
        return timezone.utc
    sign = 1 if text[0] == "+" else -1
    body = text[1:].replace(":", "")
    hours, minutes = int(body[:2]), int(body[2:])
    return timezone(sign * timedelta(hours=hours, minutes=minutes))


def _split_fraction(ns_text: str) -> int:
    """Return the fractional part of a second as whole nanoseconds."""
    return int(ns_text.ljust(9, "0"))


@dataclass(frozen=True, order=True, slots=True)
class Instant:
    """An instant in time, as integer nanoseconds since the epoch (UTC).

    ``Instant`` is hashable, orderable and cheap; sort a list of them and you
    have a chronological timeline.  Comparisons between an ``Instant`` and a
    plain ``int`` are refused rather than coerced, because a bare int is
    ambiguous: nanoseconds, seconds and a row index all look alike.
    """

    ns: int

    def __post_init__(self) -> None:
        if not isinstance(self.ns, int) or isinstance(self.ns, bool):
            raise InvalidInstant(
                f"Instant expects an integer nanosecond count, got {type(self.ns).__name__}"
            )

    # -- construction ----------------------------------------------------
    @classmethod
    def from_epoch_ns(cls, ns: int) -> "Instant":
        return cls(int(ns))

    @classmethod
    def from_epoch_seconds(cls, seconds: float | int) -> "Instant":
        return cls(int(round(float(seconds) * NS_PER_SECOND)))

    @classmethod
    def from_datetime(cls, value: datetime) -> "Instant":
        if value.tzinfo is None:
            raise InvalidInstant(
                "naive datetimes are ambiguous; attach a timezone or use Instant.from_date"
            )
        delta = value - EPOCH
        return cls(
            (delta.days * 86_400 + delta.seconds) * NS_PER_SECOND
            + delta.microseconds * NS_PER_MICROSECOND
        )

    @classmethod
    def from_date(cls, value: str | _date) -> "Instant":
        """Midnight UTC on that calendar date."""
        if isinstance(value, _date) and not isinstance(value, datetime):
            value = value.isoformat()
        if not isinstance(value, str) or not _DATE_ONLY_RE.match(value):
            raise InvalidInstant(f"expected an ISO date (YYYY-MM-DD), got {value!r}")
        try:
            parsed = datetime.fromisoformat(value)
        except ValueError as exc:
            raise InvalidInstant(f"invalid calendar date {value!r}: {exc}") from exc
        return cls.from_datetime(parsed.replace(tzinfo=timezone.utc))

    @classmethod
    def from_iso8601(cls, text: str) -> "Instant":
        """Parse ``2024-03-01``, ``2024-03-01T14:30:00Z`` or an offset form.

        A date alone means midnight UTC.  A time without an offset is rejected:
        silently assuming UTC is how research pipelines end up an hour or a day
        out of step with the venue they model.
        """
        if not isinstance(text, str):
            raise InvalidInstant(f"expected an ISO-8601 string, got {type(text).__name__}")
        match = _ISO_RE.match(text.strip())
        if match is None:
            raise InvalidInstant(f"not an ISO-8601 instant: {text!r}")
        if match.group("hour") is None:
            return cls.from_date(match.group("date"))
        if match.group("tz") is None:
            raise InvalidInstant(
                f"{text!r} has no UTC offset; append Z or +HH:MM"
            )
        hour, minute = int(match.group("hour")), int(match.group("minute"))
        second = int(match.group("second") or 0)
        frac_ns = _split_fraction(match.group("frac") or "0")
        tz = _parse_offset(match.group("tz"))
        try:
            day = datetime.fromisoformat(match.group("date"))
            stamp = day.replace(hour=hour, minute=minute, second=second, tzinfo=tz)
        except ValueError as exc:
            raise InvalidInstant(f"invalid calendar value in {text!r}: {exc}") from exc
        delta = stamp - EPOCH
        return cls(
            (delta.days * 86_400 + delta.seconds) * NS_PER_SECOND + frac_ns
        )

    # -- conversion ------------------------------------------------------
    def to_datetime(self) -> datetime:
        """Lossy in the last nanoseconds: ``datetime`` stops at microseconds."""
        return EPOCH + timedelta(
            seconds=self.ns // NS_PER_SECOND,
            microseconds=(self.ns % NS_PER_SECOND) // NS_PER_MICROSECOND,
        )

    def to_iso8601(self) -> str:
        """Canonical UTC form, fractional part trimmed to 0/3/6/9 digits."""
        seconds, nanos = divmod(self.ns, NS_PER_SECOND)
        stamp = (EPOCH + timedelta(seconds=seconds)).strftime("%Y-%m-%dT%H:%M:%S")
        if nanos == 0:
            frac = ""
        elif nanos % 1_000_000 == 0:
            frac = f".{nanos // 1_000_000:03d}"
        elif nanos % 1_000 == 0:
            frac = f".{nanos // 1_000:06d}"
        else:
            frac = f".{nanos:09d}"
        return f"{stamp}{frac}Z"

    @property
    def date(self) -> str:
        """The UTC calendar date, as ``YYYY-MM-DD``."""
        return self.to_iso8601()[:10]

    def day_start(self) -> "Instant":
        return Instant(self.ns - self.ns % (86_400 * NS_PER_SECOND))

    def day_end(self) -> "Instant":
        """Last nanosecond of the UTC day (inclusive)."""
        return Instant(self.day_start().ns + 86_400 * NS_PER_SECOND - 1)

    # -- arithmetic ------------------------------------------------------
    def plus(self, *, seconds: float = 0, days: float = 0, ns: int = 0) -> "Instant":
        total = int(round(seconds * NS_PER_SECOND)) + int(round(days * 86_400 * NS_PER_SECOND))
        return Instant(self.ns + total + int(ns))

    def minus(self, *, seconds: float = 0, days: float = 0, ns: int = 0) -> "Instant":
        return self.plus(seconds=-seconds, days=-days, ns=-ns)

    def delta_seconds(self, other: "Instant") -> float:
        """``self - other`` in seconds."""
        return (self.ns - other.ns) / NS_PER_SECOND

    def __str__(self) -> str:  # pragma: no cover - trivial
        return self.to_iso8601()


def parse_instant(value: Instant | str | datetime | _date | int) -> Instant:
    """Coerce the common timestamp spellings to an :class:`Instant`."""
    if isinstance(value, Instant):
        return value
    if isinstance(value, datetime):
        return Instant.from_datetime(value)
    if isinstance(value, _date):
        return Instant.from_date(value)
    if isinstance(value, int) and not isinstance(value, bool):
        return Instant.from_epoch_ns(value)
    if isinstance(value, str):
        return Instant.from_iso8601(value)
    raise InvalidInstant(f"cannot interpret {value!r} as an instant")
