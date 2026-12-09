"""Columns, schemas and the immutable :class:`Frame`.

chronofence does not own a dataframe implementation.  A ``Frame`` is a small,
frozen, columnar value whose only job is to be *hashable* and *orderable*: every
result that leaves the fence can then be fingerprinted, compared across runs and
written to a manifest.  Convert to pandas (or anything else) at the boundary with
:meth:`Frame.to_pandas`.
"""

from __future__ import annotations

import hashlib
from dataclasses import dataclass
from typing import Any, Callable, Iterable, Sequence

from .errors import ConfigError, SchemaError
from .time import Instant, parse_instant

__all__ = ["Column", "Schema", "Frame", "DTYPES", "coerce_value", "encode_cell"]

DTYPES = ("int", "float", "str", "bool", "time")


def coerce_value(value: Any, dtype: str, *, column: str = "?") -> Any:
    """Validate one cell against a declared dtype.

    Explicit rather than forgiving: an int in a float column is accepted (exact),
    but ``"3.5"`` in a float column is not, and a :class:`~datetime.datetime`
    without a timezone is refused.  Type drift between vendor files is a real
    source of silent decimal errors, and a stricter schema is cheaper than a
    post-mortem.
    """
    if value is None:
        # An explicit null is a gap in the data -- a halted session, an unfilled
        # vendor field.  It is stored as null rather than dropped, because "we
        # knew there was no value" and "we knew nothing" are different facts.
        return None
    if dtype == "time":
        if isinstance(value, Instant):
            return value.ns
        if isinstance(value, int) and not isinstance(value, bool):
            return value
        try:
            return parse_instant(value).ns
        except Exception as exc:  # noqa: BLE001 - re-raised with context
            raise SchemaError(
                f"column {column!r} expects a timestamp, got {value!r}"
            ) from exc
    if dtype == "float":
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise SchemaError(f"column {column!r} expects a number, got {value!r}")
        return float(value)
    if dtype == "int":
        if isinstance(value, bool) or not isinstance(value, int):
            raise SchemaError(f"column {column!r} expects an int, got {value!r}")
        return value
    if dtype == "str":
        if not isinstance(value, str):
            raise SchemaError(f"column {column!r} expects a str, got {value!r}")
        return value
    if dtype == "bool":
        if not isinstance(value, bool):
            raise SchemaError(f"column {column!r} expects a bool, got {value!r}")
        return value
    raise SchemaError(f"column {column!r} has unknown dtype {dtype!r}")


def encode_cell(value: Any, dtype: str) -> bytes:
    """Byte encoding used by :meth:`Frame.content_hash`.

    Floats use ``float.hex()``: exact, and it distinguishes ``-0.0`` from
    ``0.0``, which the decimal repr does not.
    """
    if value is None:
        return b"~"
    if dtype == "float":
        return b"f" + float(value).hex().encode()
    if dtype == "bool":
        return b"b1" if value else b"b0"
    if dtype in ("int", "time"):
        return dtype.encode()[:1] + str(value).encode()
    if dtype == "str":
        raw = value.encode("utf-8")
        return b"s" + str(len(raw)).encode() + b":" + raw
    raise SchemaError(f"cannot encode dtype {dtype!r}")


@dataclass(frozen=True, slots=True)
class Column:
    name: str
    dtype: str

    def __post_init__(self) -> None:
        if not isinstance(self.name, str) or not self.name:
            raise SchemaError("column names must be non-empty strings")
        if self.dtype not in DTYPES:
            raise SchemaError(
                f"column {self.name!r} has dtype {self.dtype!r}; expected one of {DTYPES}"
            )


@dataclass(frozen=True, slots=True)
class Schema:
    columns: tuple[Column, ...]

    def __post_init__(self) -> None:
        names = [column.name for column in self.columns]
        if len(names) != len(set(names)):
            raise SchemaError(f"duplicate column name in {names}")
        if not names:
            raise SchemaError("a schema needs at least one column")

    @classmethod
    def from_pairs(cls, pairs: Iterable[Sequence[str] | Column]) -> "Schema":
        columns = []
        for pair in pairs:
            columns.append(pair if isinstance(pair, Column) else Column(pair[0], pair[1]))
        return cls(tuple(columns))

    @property
    def names(self) -> tuple[str, ...]:
        return tuple(column.name for column in self.columns)

    def index(self, name: str) -> int:
        for position, column in enumerate(self.columns):
            if column.name == name:
                return position
        raise SchemaError(f"no column named {name!r} in {self.names}")

    def dtype(self, name: str) -> str:
        return self.columns[self.index(name)].dtype

    def signature(self) -> str:
        return ",".join(f"{column.name}:{column.dtype}" for column in self.columns)


@dataclass(frozen=True, slots=True)
class Frame:
    """Immutable columnar table.

    Rows are tuples of already-coerced values in schema order.  The only
    mutations are functional: :meth:`filter`, :meth:`select`, :meth:`sort_by`,
    :meth:`head` each return a new frame.
    """

    schema: Schema
    rows: tuple[tuple[Any, ...], ...]

    def __post_init__(self) -> None:
        width = len(self.schema.columns)
        for index, row in enumerate(self.rows):
            if len(row) != width:
                raise SchemaError(
                    f"row {index} has {len(row)} values, schema has {width} columns"
                )
        object.__setattr__(self, "rows", tuple(tuple(row) for row in self.rows))

    # -- construction ----------------------------------------------------
    @classmethod
    def from_dicts(
        cls, rows: Iterable[dict[str, Any]], *, pairs: Iterable[Sequence[str] | Column]
    ) -> "Frame":
        schema = Schema.from_pairs(pairs)
        built = []
        for row in rows:
            missing = [name for name in schema.names if name not in row]
            if missing:
                raise SchemaError(f"row is missing columns {missing}")
            built.append(
                tuple(
                    coerce_value(row[column.name], column.dtype, column=column.name)
                    for column in schema.columns
                )
            )
        return cls(schema, tuple(built))

    # -- access ----------------------------------------------------------
    def __len__(self) -> int:
        return len(self.rows)

    def __iter__(self):
        return iter(self.rows)

    @property
    def columns(self) -> tuple[str, ...]:
        return self.schema.names

    def column(self, name: str) -> tuple[Any, ...]:
        index = self.schema.index(name)
        return tuple(row[index] for row in self.rows)

    def column_typed(self, name: str) -> tuple[Any, ...]:
        """Like :meth:`column`, but ``time`` columns come back as ``Instant``."""
        values = self.column(name)
        if self.schema.dtype(name) == "time":
            return tuple(Instant(value) for value in values)
        return values

    def to_dicts(self) -> list[dict[str, Any]]:
        names = self.columns
        out = []
        for row in self.rows:
            record = {}
            for name, value in zip(names, row):
                record[name] = (
                    Instant(value).to_iso8601() if self.schema.dtype(name) == "time" else value
                )
            out.append(record)
        return out

    # -- functional transforms ------------------------------------------
    def filter(self, predicate: Callable[[tuple[Any, ...]], bool]) -> "Frame":
        return Frame(self.schema, tuple(row for row in self.rows if predicate(row)))

    def where(self, **equals: Any) -> "Frame":
        """Keep rows where each named column equals the given value."""
        indexes = [(self.schema.index(name), value) for name, value in equals.items()]
        return self.filter(lambda row: all(row[i] == v for i, v in indexes))

    def select(self, *names: str) -> "Frame":
        indexes = [self.schema.index(name) for name in names]
        schema = Schema(tuple(self.schema.columns[i] for i in indexes))
        return Frame(schema, tuple(tuple(row[i] for i in indexes) for row in self.rows))

    def sort_by(self, *names: str, descending: bool = False) -> "Frame":
        indexes = [self.schema.index(name) for name in names]

        def key(row: tuple[Any, ...]) -> tuple[Any, ...]:
            return tuple(row[i] for i in indexes)

        return Frame(self.schema, tuple(sorted(self.rows, key=key, reverse=descending)))

    def head(self, count: int) -> "Frame":
        return Frame(self.schema, self.rows[: max(count, 0)])

    def limit(self, count: int) -> "Frame":
        return self.head(count)

    # -- identity --------------------------------------------------------
    def content_hash(self) -> str:
        digest = hashlib.sha256()
        digest.update(b"chronofence.frame/1\n")
        digest.update(self.schema.signature().encode())
        digest.update(b"\n")
        dtypes = [column.dtype for column in self.schema.columns]
        for row in self.rows:
            for cell, dtype in zip(row, dtypes):
                encoded = encode_cell(cell, dtype)
                digest.update(len(encoded).to_bytes(4, "big"))
                digest.update(encoded)
            digest.update(b"\n")
        return digest.hexdigest()

    # -- interop ---------------------------------------------------------
    def to_pandas(self):
        """Materialise as a pandas ``DataFrame`` (requires the ``pandas`` extra)."""
        try:
            import pandas as pd  # noqa: PLC0415 - optional dependency
        except ImportError as exc:  # pragma: no cover - depends on env
            raise ConfigError(
                "pandas is not installed; install chronofence[pandas] to use to_pandas()"
            ) from exc
        data = {}
        for column in self.schema.columns:
            values = self.column(column.name)
            if column.dtype == "time":
                values = tuple(
                    Instant(value).to_datetime() for value in values
                )
            data[column.name] = list(values)
        return pd.DataFrame(data)

    def describe(self) -> str:
        return f"Frame({len(self)} rows x {len(self.schema.columns)} cols: {self.schema.signature()})"
