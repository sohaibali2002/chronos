"""Canonical serialisation and hashing.

Reproducibility rests on one property: the same logical value must serialise to
the same bytes in every process.  ``json.dumps`` alone does not give that --
key order, float formatting, set iteration order and ``datetime`` objects all
vary or fail.  Everything that hashes goes through :func:`canonical_json`.
"""

from __future__ import annotations

import dataclasses
import hashlib
import json
import math
from typing import Any

from .errors import ConfigError
from .time import Instant

__all__ = ["canonical_json", "stable_hash", "hash_bytes", "jsonable", "short_hash"]


def jsonable(value: Any) -> Any:
    """Convert a value tree into JSON-native types, deterministically.

    Rules that matter for hashing:

    * ``Instant`` becomes ``{"$instant": "<iso8601>"}`` so the text form is the
      hashed form;
    * tuples become lists, sets become sorted lists;
    * floats must be finite -- NaN has many bit patterns and no canonical text;
    * ``bytes`` become ``{"$bytes": "<hex>"}``.
    """
    if value is None or isinstance(value, (bool, int, str)):
        return value
    if isinstance(value, float):
        if not math.isfinite(value):
            raise ConfigError(f"cannot hash a non-finite float: {value!r}")
        return value
    if isinstance(value, Instant):
        return {"$instant": value.to_iso8601()}
    if isinstance(value, bytes):
        return {"$bytes": value.hex()}
    if isinstance(value, dict):
        out: dict[str, Any] = {}
        for key in value:
            if not isinstance(key, str):
                raise ConfigError(
                    f"hashable mappings must have string keys, got {type(key).__name__}"
                )
            out[key] = jsonable(value[key])
        return out
    if isinstance(value, (list, tuple)):
        return [jsonable(item) for item in value]
    if isinstance(value, (set, frozenset)):
        return sorted(jsonable(item) for item in value)
    if dataclasses.is_dataclass(value) and not isinstance(value, type):
        return jsonable(dataclasses.asdict(value))
    if hasattr(value, "to_manifest_dict"):
        return jsonable(value.to_manifest_dict())
    raise ConfigError(f"value of type {type(value).__name__} is not hashable")


def canonical_json(value: Any) -> bytes:
    """UTF-8 JSON with sorted keys and no insignificant whitespace."""
    return json.dumps(
        jsonable(value),
        sort_keys=True,
        separators=(",", ":"),
        ensure_ascii=False,
        allow_nan=False,
    ).encode("utf-8")


def hash_bytes(payload: bytes) -> str:
    return hashlib.sha256(payload).hexdigest()


def stable_hash(value: Any) -> str:
    """``sha256`` of the canonical form, hex encoded."""
    return hash_bytes(canonical_json(value))


def short_hash(value: Any, length: int = 12) -> str:
    return stable_hash(value)[:length]
