"""The bitemporal store.

Every row carries two timestamps:

``event_time``
    when the fact was true in the world -- the session date of a price, the
    effective date of an index change.

``knowledge_time``
    when the system could first have known it -- the vendor file timestamp, the
    announcement date, the moment a revision landed.

A read states a ``knowledge_time`` ("as of") and sees only rows that were knowable
by then, each at its latest revision as of then.  That single rule removes the
need for a separate "point-in-time database": the correctness condition is
expressed in the store's interface rather than left to the analyst's discipline.

Rows are never updated or deleted.  A correction is a new row with the same
``(key, event_time)``, a higher ``revision`` and a later ``knowledge_time``.  The
old row stays, so a run that used it can be replayed and a correction can be
measured rather than merely suffered.
"""

from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable, Mapping, Sequence

from .canonical import stable_hash
from .errors import (
    ConfigError,
    ImmutabilityError,
    SchemaError,
    UnknownSymbolError,
    UnknownTableError,
)
from .fence import Fence, current_fence
from .findings import Finding
from .schema import Column, Frame, Schema, coerce_value
from .time import Instant, parse_instant

__all__ = ["PITStore", "PITView", "TableDef", "Row", "STORE_FORMAT"]

STORE_FORMAT = "chronofence.store/1"


def _as_schema(pairs: Iterable[Any], *, what: str) -> Schema:
    """Accept ``["symbol"]``, ``[("symbol", "str")]`` or ``[Column(...)]``."""
    columns: list[Column] = []
    for item in pairs:
        if isinstance(item, Column):
            columns.append(item)
        elif isinstance(item, str):
            columns.append(Column(item, "str"))
        elif isinstance(item, tuple) and len(item) == 2:
            columns.append(Column(item[0], item[1]))
        else:
            raise SchemaError(f"cannot read {what} column spec {item!r}")
    return Schema(tuple(columns))


@dataclass(frozen=True, slots=True)
class TableDef:
    name: str
    key: tuple[Column, ...]
    payload: Schema
    description: str = ""

    def signature(self) -> str:
        keys = ",".join(f"{column.name}:{column.dtype}" for column in self.key)
        return f"{self.name}[{keys}]({self.payload.signature()})"

    def key_index(self, name: str) -> int:
        for position, column in enumerate(self.key):
            if column.name == name:
                return position
        raise UnknownSymbolError(f"{self.name} has no key column {name!r}", table=self.name)

    def to_dict(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "key": [{"name": column.name, "dtype": column.dtype} for column in self.key],
            "payload": [{"name": column.name, "dtype": column.dtype} for column in self.payload.columns],
            "description": self.description,
        }

    @classmethod
    def from_dict(cls, payload: dict[str, Any]) -> "TableDef":
        return cls(
            name=payload["name"],
            key=tuple(Column(item["name"], item["dtype"]) for item in payload["key"]),
            payload=Schema(
                tuple(Column(item["name"], item["dtype"]) for item in payload["payload"])
            ),
            description=payload.get("description", ""),
        )


@dataclass(frozen=True, slots=True)
class Row:
    """One immutable bitemporal fact."""

    table: str
    key: tuple[Any, ...]
    event: int
    knowledge: int
    revision: int
    payload: tuple[Any, ...]

    @property
    def event_time(self) -> Instant:
        return Instant(self.event)

    @property
    def knowledge_time(self) -> Instant:
        return Instant(self.knowledge)

    def to_dict(self) -> dict[str, Any]:
        return {
            "table": self.table,
            "key": list(self.key),
            "event": Instant(self.event).to_iso8601(),
            "knowledge": Instant(self.knowledge).to_iso8601(),
            "revision": self.revision,
            "payload": list(self.payload),
        }

    @classmethod
    def from_dict(cls, payload: dict[str, Any]) -> "Row":
        return cls(
            table=payload["table"],
            key=tuple(payload["key"]),
            event=Instant.from_iso8601(payload["event"]).ns,
            knowledge=Instant.from_iso8601(payload["knowledge"]).ns,
            revision=payload["revision"],
            payload=tuple(payload["payload"]),
        )


class PITStore:
    """An append-only, bitemporal, content-addressable set of tables."""

    FORMAT = STORE_FORMAT

    def __init__(self, name: str = "store", *, description: str = "") -> None:
        self.name = name
        self.description = description
        self._tables: dict[str, TableDef] = {}
        self._rows: dict[str, list[Row]] = {}
        self._revisions: dict[tuple[str, tuple[Any, ...], int], int] = {}
        self._last_knowledge: dict[tuple[str, tuple[Any, ...], int], int] = {}
        self._snapshot: str | None = None

    # -- schema ----------------------------------------------------------
    def define_table(
        self,
        name: str,
        *,
        key: Sequence[Any],
        columns: Sequence[Any] = (),
        description: str = "",
    ) -> TableDef:
        """Declare a table.  Redefining a table with a different shape raises."""
        definition = TableDef(
            name=name,
            key=tuple(_as_schema(key, what=f"{name}.key").columns),
            payload=_as_schema(columns, what=f"{name}.payload") if columns else Schema((Column("value", "float"),)),
            description=description,
        )
        existing = self._tables.get(name)
        if existing is not None:
            if existing.signature() != definition.signature():
                raise SchemaError(
                    f"table {name!r} is already defined as {existing.signature()}; "
                    f"refusing to redefine as {definition.signature()}"
                )
            return existing
        overlapping = {column.name for column in definition.key} & set(
            definition.payload.names
        )
        if overlapping:
            raise SchemaError(f"table {name!r} reuses key names as payload: {sorted(overlapping)}")
        self._tables[name] = definition
        self._rows[name] = []
        self._snapshot = None
        return definition

    def table(self, name: str) -> TableDef:
        try:
            return self._tables[name]
        except KeyError:
            raise UnknownTableError(
                f"no table named {name!r}", table=name, known=sorted(self._tables)
            ) from None

    @property
    def tables(self) -> tuple[str, ...]:
        return tuple(self._tables)

    @property
    def row_count(self) -> int:
        return sum(len(rows) for rows in self._rows.values())

    def rows(self, table: str | None = None) -> tuple[Row, ...]:
        """Every row, including superseded revisions.  Unfiltered by design."""
        if table is None:
            return tuple(row for name in self._tables for row in self._rows[name])
        return tuple(self._rows[self.table(table).name])

    # -- writing ---------------------------------------------------------
    def write(
        self,
        table: str,
        key: Any,
        event_time: Instant | str,
        knowledge_time: Instant | str,
        values: Mapping[str, Any] | None = None,
        **payload: Any,
    ) -> int:
        """Append a fact.  Returns the revision number it was stored at.

        Writing the *same* key, event and payload at the *same* knowledge time is
        a no-op returning the existing revision, which makes data loaders safe to
        re-run.  Writing at an earlier knowledge time is refused: history is
        append-only.
        """
        definition = self.table(table)
        fields = dict(values or {})
        fields.update(payload)
        if not fields:
            raise SchemaError(f"write to {table!r} carried no payload values")

        normalised_key = self._normalise_key(definition, key)
        event = parse_instant(event_time).ns
        knowledge = parse_instant(knowledge_time).ns
        stored = []
        for column in definition.payload.columns:
            if column.name not in fields:
                raise SchemaError(
                    f"{table}: missing payload column {column.name!r}; "
                    f"pass None to record an explicit gap",
                    table=table,
                    missing=column.name,
                )
            stored.append(coerce_value(fields[column.name], column.dtype, column=column.name))
        unknown = set(fields) - set(definition.payload.names)
        if unknown:
            raise SchemaError(f"{table}: unknown payload columns {sorted(unknown)}", table=table)
        payload_tuple = tuple(stored)

        stamp = (table, normalised_key, event)
        previous_knowledge = self._last_knowledge.get(stamp)
        if previous_knowledge is not None:
            if knowledge < previous_knowledge:
                raise ImmutabilityError(
                    "revision is older than the one already stored",
                    table=table,
                    key=list(normalised_key),
                    event_time=Instant(event).to_iso8601(),
                    existing_knowledge=Instant(previous_knowledge).to_iso8601(),
                    offered_knowledge=Instant(knowledge).to_iso8601(),
                )
            if knowledge == previous_knowledge:
                existing = self._rows[table][-1]
                candidate = existing
                for row in self._rows[table]:
                    if (
                        row.key == normalised_key
                        and row.event == event
                        and row.knowledge == knowledge
                    ):
                        candidate = row
                        break
                if candidate.payload != payload_tuple:
                    raise ImmutabilityError(
                        "two different payloads claim the same event and knowledge time",
                        table=table,
                        key=list(normalised_key),
                        event_time=Instant(event).to_iso8601(),
                        knowledge=Instant(knowledge).to_iso8601(),
                    )
                return candidate.revision

        revision = self._revisions.get(stamp, 0) + 1
        row = Row(
            table=table,
            key=normalised_key,
            event=event,
            knowledge=knowledge,
            revision=revision,
            payload=payload_tuple,
        )
        self._rows[table].append(row)
        self._revisions[stamp] = revision
        self._last_knowledge[stamp] = knowledge
        self._snapshot = None
        return revision

    def write_many(
        self, table: str, records: Iterable[Mapping[str, Any]]
    ) -> tuple[int, ...]:
        """Write rows from dicts carrying ``event_time``/``knowledge_time``/key/value."""
        definition = self.table(table)
        revisions = []
        for record in records:
            item = dict(record)
            try:
                event = item.pop("event_time")
                knowledge = item.pop("knowledge_time")
            except KeyError as exc:
                raise SchemaError(
                    f"{table}: record is missing {exc.args[0]!r}", table=table
                ) from None
            key = {column.name: item.pop(column.name) for column in definition.key}
            revisions.append(self.write(table, key, event, knowledge, item))
        return tuple(revisions)

    def _normalise_key(self, definition: TableDef, key: Any) -> tuple[Any, ...]:
        if isinstance(key, Mapping):
            missing = [c.name for c in definition.key if c.name not in key]
            if missing:
                raise SchemaError(f"{definition.name}: key is missing {missing}")
            values = [key[column.name] for column in definition.key]
        elif isinstance(key, (str, int)) and not isinstance(key, bool):
            if len(definition.key) != 1:
                raise SchemaError(
                    f"{definition.name} has a {len(definition.key)}-column key; pass a mapping or sequence"
                )
            values = [key]
        elif isinstance(key, Sequence):
            if len(key) != len(definition.key):
                raise SchemaError(
                    f"{definition.name}: key needs {len(definition.key)} value(s), got {len(key)}"
                )
            values = list(key)
        else:
            raise SchemaError(f"{definition.name}: cannot read key {key!r}")
        return tuple(
            coerce_value(value, column.dtype, column=column.name)
            for column, value in zip(definition.key, values)
        )

    # -- reading ---------------------------------------------------------
    def as_of(
        self,
        at: Instant | str,
        *,
        fence: Fence | None = None,
        event_end: Instant | str | None = None,
    ) -> "PITView":
        """Create a view of everything knowable at ``at``.

        If a fence is active (explicitly, or via :func:`chronofence.use_fence`),
        the claim is checked before the view exists.  That ordering is the point:
        you cannot construct an illegal view and then read from it.
        """
        instant = parse_instant(at)
        guard = fence if fence is not None else current_fence()
        refused = False
        if guard is not None:
            entry = guard.begin(table="<store>", action="as_of", as_of=instant)
            guard.finish(entry, rows=0, max_event_ns=None)
            refused = not entry.allowed
        return PITView(self, instant, guard, refused)

    def latest_knowledge(self) -> Instant | None:
        """The newest knowledge time anywhere in the store."""
        times = [row.knowledge for row in self.rows()]
        return Instant(max(times)) if times else None

    def event_span(self) -> tuple[Instant, Instant] | None:
        times = [row.event for row in self.rows()]
        return (Instant(min(times)), Instant(max(times))) if times else None

    # -- identity --------------------------------------------------------
    @property
    def snapshot_id(self) -> str:
        """Content hash of the whole store.

        Two stores with the same ``snapshot_id`` hold the same facts and the same
        revisions.  Manifests record it, so "which data did this run use" has an
        exact answer that does not depend on file paths or modification times.
        """
        if self._snapshot is None:
            self._snapshot = stable_hash(
                {
                    "format": self.FORMAT,
                    "name": self.name,
                    "tables": [self._tables[name].to_dict() for name in sorted(self._tables)],
                    "rows": [row.to_dict() for row in self._ordered_rows()],
                }
            )
        return self._snapshot

    def _ordered_rows(self) -> list[Row]:
        rows = list(self.rows())
        rows.sort(key=lambda row: (row.table, row.key, row.event, row.revision))
        return rows

    # -- serialisation ---------------------------------------------------
    def to_dict(self) -> dict[str, Any]:
        return {
            "format": self.FORMAT,
            "name": self.name,
            "description": self.description,
            "snapshot_id": self.snapshot_id,
            "tables": [self._tables[name].to_dict() for name in sorted(self._tables)],
            "rows": [row.to_dict() for row in self._ordered_rows()],
        }

    def to_json(self, *, indent: int = 2) -> str:
        return json.dumps(self.to_dict(), indent=indent, sort_keys=False) + "\n"

    def dump(self, path: str | Path) -> Path:
        target = Path(path)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(self.to_json(), encoding="utf-8")
        return target

    @classmethod
    def from_dict(cls, payload: Mapping[str, Any]) -> "PITStore":
        if payload.get("format") != cls.FORMAT:
            raise ConfigError(
                f"unsupported store format {payload.get('format')!r}; expected {cls.FORMAT}"
            )
        store = cls(payload.get("name", "store"), description=payload.get("description", ""))
        for table in payload.get("tables", []):
            definition = TableDef.from_dict(table)
            store._tables[definition.name] = definition
            store._rows[definition.name] = []
        for item in payload.get("rows", []):
            row = Row.from_dict(item)
            if row.table not in store._tables:
                raise ConfigError(f"row references undefined table {row.table!r}")
            store._rows[row.table].append(row)
        for table, rows in store._rows.items():
            definition = store._tables[table]
            for row in rows:
                if len(row.key) != len(definition.key):
                    raise SchemaError(f"{table}: row key width mismatch")
                if len(row.payload) != len(definition.payload.columns):
                    raise SchemaError(f"{table}: row payload width mismatch")
                stamp = (table, row.key, row.event)
                store._revisions[stamp] = max(store._revisions.get(stamp, 0), row.revision)
                store._last_knowledge[stamp] = max(
                    store._last_knowledge.get(stamp, 0), row.knowledge
                )
        return store

    @classmethod
    def load(cls, path: str | Path, *, verify: bool = True) -> "PITStore":
        """Load a store file and, by default, check its content hash."""
        target = Path(path)
        if not target.exists():
            raise ConfigError(f"store file not found: {target}")
        payload = json.loads(target.read_text(encoding="utf-8"))
        claimed = payload.get("snapshot_id")
        store = cls.from_dict(payload)
        if verify and claimed is not None and store.snapshot_id != claimed:
            raise ImmutabilityError(
                "store file does not match its recorded snapshot id (edited by hand?)",
                path=str(target),
                recorded=claimed,
                actual=store.snapshot_id,
            )
        return store

    # -- structural checks ----------------------------------------------
    def verify(self) -> tuple[Finding, ...]:
        """Cheap structural checks over the raw rows."""
        findings: list[Finding] = []
        for name in self._tables:
            definition = self._tables[name]
            seen: dict[tuple[Any, ...], list[int]] = {}
            for row in self._rows[name]:
                seen.setdefault((row.key, row.event), []).append(row.revision)
            for (key, event), revisions in seen.items():
                ordered = sorted(revisions)
                if ordered != list(range(1, len(ordered) + 1)):
                    findings.append(
                        Finding(
                            code="CF_STORE_REVISION_GAP",
                            severity="violation",
                            message=f"{name}: revisions are not a contiguous run from 1",
                            details={
                                "key": list(key),
                                "event_time": Instant(event).to_iso8601(),
                                "revisions": ordered,
                            },
                        )
                    )
            if not definition.payload.columns:  # pragma: no cover - guarded at define
                findings.append(
                    Finding("CF_STORE_EMPTY_TABLE", "note", f"{name} has no payload columns")
                )
        if not any(f.severity == "violation" for f in findings):
            findings.append(
                Finding(
                    code="CF_STORE_STRUCTURE_OK",
                    severity="note",
                    message=f"{self.row_count} rows across {len(self._tables)} table(s) are structurally sound",
                    details={"snapshot_id": self.snapshot_id},
                )
            )
        return tuple(findings)

    def __repr__(self) -> str:  # pragma: no cover - debugging aid
        return (
            f"PITStore({self.name!r}, tables={list(self._tables)}, "
            f"rows={self.row_count}, snapshot={self.snapshot_id[:12]})"
        )


class PITView:
    """A read-only projection of a store as of one knowledge instant."""

    __slots__ = ("store", "as_of", "fence", "refused")

    def __init__(
        self,
        store: PITStore,
        as_of: Instant,
        fence: Fence | None = None,
        refused: bool = False,
    ) -> None:
        self.store = store
        self.as_of = as_of
        self.fence = fence
        # In non-strict mode a fence reports an illegal claim and lets the view
        # exist.  Marking it here stops every later read through the view from
        # re-reporting the same violation.
        self.refused = refused

    def __repr__(self) -> str:  # pragma: no cover - debugging aid
        return f"PITView({self.store.name!r}, as_of={self.as_of.to_iso8601()})"

    # -- visibility ------------------------------------------------------
    def rows(self, table: str) -> tuple[Row, ...]:
        """Latest revision per ``(key, event)`` that was knowable by ``as_of``."""
        definition = self.store.table(table)
        cutoff = self.as_of.ns
        latest: dict[tuple[Any, ...], Row] = {}
        for row in self.store.rows(table):
            if row.knowledge > cutoff:
                continue
            stamp = (row.key, row.event)
            current = latest.get(stamp)
            if current is None or row.revision > current.revision:
                latest[stamp] = row
        ordered = sorted(latest.values(), key=lambda row: (row.event, row.key, row.revision))
        return tuple(ordered)

    def frame(
        self,
        table: str,
        *,
        event_start: Instant | str | None = None,
        event_end: Instant | str | None = None,
        keys: Iterable[Any] | None = None,
        payload: Sequence[str] | None = None,
    ) -> Frame:
        """Rows as a :class:`~chronofence.schema.Frame`, fenced and sorted.

        The fence is applied twice: once on entry (the claimed ``as_of`` and event
        horizon may not lie in the future) and once on exit (no returned row may
        be dated after the clock).
        """
        definition = self.store.table(table)
        start = None if event_start is None else parse_instant(event_start).ns
        end = None if event_end is None else parse_instant(event_end).ns
        if start is not None and end is not None and start > end:
            raise ConfigError(
                f"event_start {Instant(start).to_iso8601()} is after event_end {Instant(end).to_iso8601()}"
            )

        entry = None
        if self.fence is not None:
            if self.refused:
                entry = self.fence.journal.record(
                    table=table,
                    action="frame",
                    as_of=self.as_of.ns,
                    clock_now=self.fence.now.ns,
                    event_end=end,
                    rows=0,
                    allowed=False,
                    code="CF_LOOKAHEAD",
                    detail="view was already refused by the fence when it was created",
                )
            else:
                entry = self.fence.begin(
                    table=table, action="frame", as_of=self.as_of, event_end=end
                )

        wanted_keys = None
        if keys is not None:
            wanted_keys = {self.store._normalise_key(definition, key) for key in keys}

        selected_payload = (
            tuple(definition.payload.columns)
            if payload is None
            else tuple(definition.payload.columns[definition.payload.index(name)] for name in payload)
        )
        columns = (
            list(definition.key)
            + [Column("event_time", "time"), Column("knowledge_time", "time"), Column("revision", "int")]
            + list(selected_payload)
        )
        schema = Schema(tuple(columns))

        payload_index = {column.name: position for position, column in enumerate(definition.payload.columns)}
        kept: list[tuple[Any, ...]] = []
        for row in self.rows(table):
            if start is not None and row.event < start:
                continue
            if end is not None and row.event > end:
                continue
            if wanted_keys is not None and row.key not in wanted_keys:
                continue
            kept.append(
                tuple(row.key)
                + (row.event, row.knowledge, row.revision)
                + tuple(row.payload[payload_index[column.name]] for column in selected_payload)
            )

        frame = Frame(schema, tuple(kept))
        if entry is not None:
            self.fence.finish(
                entry,
                rows=len(frame),
                max_event_ns=max((row.event for row in self.rows(table)), default=None),
            )
        return frame

    # -- convenience -----------------------------------------------------
    def record(self, table: str, key: Any, event_time: Instant | str) -> dict[str, Any] | None:
        """The payload of one fact, or ``None`` if not knowable at ``as_of``."""
        definition = self.store.table(table)
        normalised = self.store._normalise_key(definition, key)
        event = parse_instant(event_time).ns
        for row in self.rows(table):
            if row.key == normalised and row.event == event:
                return {
                    **dict(zip(definition.payload.names, row.payload)),
                    "event_time": row.event_time,
                    "knowledge_time": row.knowledge_time,
                    "revision": row.revision,
                }
        return None

    def latest(self, table: str, key: Any, *, at_or_before: Instant | str | None = None) -> dict[str, Any] | None:
        """The most recent fact for a key at or before an event instant."""
        definition = self.store.table(table)
        normalised = self.store._normalise_key(definition, key)
        cutoff = None if at_or_before is None else parse_instant(at_or_before).ns
        best: Row | None = None
        for row in self.rows(table):
            if row.key != normalised:
                continue
            if cutoff is not None and row.event > cutoff:
                continue
            if best is None or row.event > best.event:
                best = row
        if best is None:
            return None
        return {
            **dict(zip(definition.payload.names, best.payload)),
            "event_time": best.event_time,
            "knowledge_time": best.knowledge_time,
            "revision": best.revision,
        }

    def keys(self, table: str) -> tuple[Any, ...]:
        definition = self.store.table(table)
        seen = []
        for row in self.rows(table):
            value = row.key if len(definition.key) > 1 else row.key[0]
            if value not in seen:
                seen.append(value)
        return tuple(seen)

    def event_span(self, table: str) -> tuple[Instant, Instant] | None:
        rows = self.rows(table)
        if not rows:
            return None
        return (Instant(min(row.event for row in rows)), Instant(max(row.event for row in rows)))
