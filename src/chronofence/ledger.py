"""Run manifests and replay.

A result nobody can reproduce is an anecdote.  The ledger makes reproduction a
file format: every run writes a manifest naming the exact input snapshot, the
parameters, the seed, the code revision and the environment, plus a digest of its
output.  Replaying the run means re-entering the same inputs and seed and
comparing digests -- the comparison is exact, because every value that leaves the
fence is canonically serialised.

What the ledger cannot do, it says so: a manifest records *what* the code was, not
that the code was correct, and a digest proves the bytes agree, not that they were
computed honestly.  Reproducibility is a precondition for investigation, not a
substitute for it.
"""

from __future__ import annotations

import json
import os
import platform
import subprocess
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Iterable, Mapping

from .canonical import jsonable, stable_hash
from .errors import ConfigError, ImmutabilityError, LedgerError
from .findings import Report
from .journal import Journal
from .store import PITStore
from .time import Instant, parse_instant

__all__ = [
    "RunManifest",
    "InputRef",
    "Ledger",
    "Divergence",
    "ReplayResult",
    "build_manifest",
    "code_identity",
    "environment_identity",
    "digest_result",
    "MANIFEST_FORMAT",
]

MANIFEST_FORMAT = "chronofence.manifest/1"


# ---------------------------------------------------------------- helpers
def environment_identity() -> dict[str, Any]:
    """The interpreter and optional libraries a run depended on."""
    identity: dict[str, Any] = {
        "python": platform.python_version(),
        "implementation": platform.python_implementation(),
        "platform": platform.system().lower(),
        "machine": platform.machine(),
    }
    for name in ("chronofence", "numpy", "pandas"):
        try:
            module = __import__(name)
        except ImportError:
            identity[name] = None
            continue
        identity[name] = getattr(module, "__version__", "unknown")
    return identity


def code_identity(module_name: str = "chronofence") -> dict[str, Any]:
    """Package version plus the git commit of the checkout, when it can be read.

    ``CHRONOFENCE_COMMIT`` overrides the lookup, which is what CI sets when the
    source tree is not a git checkout.
    """
    try:
        module = __import__(module_name)
        version = getattr(module, "__version__", "unknown")
        root = Path(getattr(module, "__file__", "")).resolve().parent
    except Exception:  # noqa: BLE001 - provenance must never break a run
        version, root = "unknown", Path.cwd()
    commit = os.environ.get("CHRONOFENCE_COMMIT")
    if commit is None:
        commit = _git_commit(root)
    return {"package": module_name, "version": version, "commit": commit}


def _git_commit(root: Path) -> str:
    for candidate in (root, *root.parents):
        if (candidate / ".git").exists():
            try:
                completed = subprocess.run(
                    ["git", "-C", str(candidate), "rev-parse", "HEAD"],
                    capture_output=True,
                    text=True,
                    timeout=2,
                    check=False,
                )
            except (OSError, subprocess.SubprocessError):
                return "unknown"
            if completed.returncode == 0:
                found = completed.stdout.strip()
                return found if found else "unknown"
            return "unknown"
    return "unknown"


def digest_result(result: Any) -> str:
    """Fingerprint a run's result.

    Accepts anything hashable by :func:`chronofence.canonical.stable_hash`; a
    frame-like object with ``content_hash()`` is fingerprinted by that method,
    which is cheaper and is the intended path for large results.
    """
    if hasattr(result, "content_hash") and callable(result.content_hash):
        return result.content_hash()
    return stable_hash(result)


# ---------------------------------------------------------------- manifest
@dataclass(frozen=True, slots=True)
class InputRef:
    """One consumed input, pinned by content rather than by path."""

    name: str
    snapshot_id: str
    path: str | None = None
    rows: int | None = None

    def to_dict(self) -> dict[str, Any]:
        return {"name": self.name, "snapshot_id": self.snapshot_id, "path": self.path, "rows": self.rows}

    @classmethod
    def from_dict(cls, payload: Mapping[str, Any]) -> "InputRef":
        return cls(
            name=payload["name"],
            snapshot_id=payload["snapshot_id"],
            path=payload.get("path"),
            rows=payload.get("rows"),
        )

    @classmethod
    def of(cls, name: str, store: PITStore, *, path: str | None = None) -> "InputRef":
        return cls(name=name, snapshot_id=store.snapshot_id, path=path, rows=store.row_count)


@dataclass(frozen=True, slots=True)
class RunManifest:
    """A complete, hashable description of one research run."""

    run_id: str
    claim: str
    created_at: Instant
    seed: int
    params: dict[str, Any] = field(default_factory=dict)
    inputs: tuple[InputRef, ...] = ()
    code: dict[str, Any] = field(default_factory=dict)
    environment: dict[str, Any] = field(default_factory=dict)
    outputs: dict[str, Any] = field(default_factory=dict)
    access: dict[str, Any] = field(default_factory=dict)
    notes: str = ""
    schema: str = MANIFEST_FORMAT

    # -- identity --------------------------------------------------------
    def to_dict(self) -> dict[str, Any]:
        return {
            "schema": self.schema,
            "run_id": self.run_id,
            "claim": self.claim,
            "created_at": self.created_at.to_iso8601(),
            "seed": self.seed,
            "params": jsonable(self.params),
            "inputs": [ref.to_dict() for ref in self.inputs],
            "code": jsonable(self.code),
            "environment": jsonable(self.environment),
            "outputs": jsonable(self.outputs),
            "access": jsonable(self.access),
            "notes": self.notes,
        }

    def digest(self) -> str:
        """Hash of the manifest as stored (``created_at`` included)."""
        return stable_hash(self.to_dict())

    def identity(self) -> dict[str, Any]:
        """The part of a manifest that defines a run, excluding wall-clock data."""
        return {
            "claim": self.claim,
            "seed": self.seed,
            "params": jsonable(self.params),
            "inputs": [ref.to_dict() for ref in self.inputs],
            "code": jsonable(self.code),
        }

    @classmethod
    def from_dict(cls, payload: Mapping[str, Any]) -> "RunManifest":
        if payload.get("schema") != MANIFEST_FORMAT:
            raise ConfigError(
                f"unsupported manifest schema {payload.get('schema')!r}; expected {MANIFEST_FORMAT}"
            )
        return cls(
            run_id=payload["run_id"],
            claim=payload.get("claim", ""),
            created_at=parse_instant(payload["created_at"]),
            seed=int(payload.get("seed", 0)),
            params=dict(payload.get("params", {})),
            inputs=tuple(InputRef.from_dict(ref) for ref in payload.get("inputs", [])),
            code=dict(payload.get("code", {})),
            environment=dict(payload.get("environment", {})),
            outputs=dict(payload.get("outputs", {})),
            access=dict(payload.get("access", {})),
            notes=payload.get("notes", ""),
            schema=payload["schema"],
        )

    def to_json(self) -> str:
        return json.dumps(self.to_dict(), indent=2, sort_keys=True) + "\n"

    @classmethod
    def load(cls, path: str | Path) -> "RunManifest":
        return cls.from_dict(json.loads(Path(path).read_text(encoding="utf-8")))


def build_manifest(
    *,
    claim: str,
    clock: Any,
    params: Mapping[str, Any],
    seed: int,
    stores: Mapping[str, PITStore] | Iterable[PITStore],
    outputs: Mapping[str, Any],
    journal: Journal | None = None,
    notes: str = "",
    run_id: str | None = None,
) -> RunManifest:
    """Assemble a manifest, deriving a run id from the inputs when none is given.

    The derived id is deliberately *not* a function of the creation time: two
    runs of the same code, parameters, seed and data get the same id, which is
    what makes "the result changed" a question with an answer.
    """
    if isinstance(stores, Mapping):
        refs = tuple(InputRef.of(name, store) for name, store in sorted(stores.items()))
    else:
        refs = tuple(InputRef.of(store.name, store) for store in stores)
    access = (
        {
            "reads": len(journal),
            "refused": len(journal.refused),
            "stale": len(journal.stale),
            "rows": journal.total_rows,
            "tables": list(journal.tables_read()),
            "digest": journal.digest(),
        }
        if journal is not None
        else {}
    )
    identity = {
        "claim": claim,
        "seed": int(seed),
        "params": jsonable(dict(params)),
        "inputs": [ref.to_dict() for ref in refs],
        "code": code_identity(),
    }
    return RunManifest(
        run_id=run_id or stable_hash(identity)[:16],
        claim=claim,
        created_at=parse_instant(clock.now),
        seed=int(seed),
        params=dict(params),
        inputs=refs,
        code=identity["code"],
        environment=environment_identity(),
        outputs=dict(outputs),
        access=access,
        notes=notes,
    )


# ---------------------------------------------------------------- ledger
@dataclass(frozen=True, slots=True)
class Divergence:
    path: str
    expected: Any
    actual: Any

    def to_dict(self) -> dict[str, Any]:
        return {"path": self.path, "expected": jsonable(self.expected), "actual": jsonable(self.actual)}

    def __str__(self) -> str:
        return f"{self.path}: expected {self.expected!r}, got {self.actual!r}"


@dataclass(slots=True)
class ReplayResult:
    run_id: str
    ok: bool
    expected_digest: str | None
    actual_digest: str
    divergences: tuple[Divergence, ...] = ()

    def to_dict(self) -> dict[str, Any]:
        return {
            "run_id": self.run_id,
            "ok": self.ok,
            "expected_digest": self.expected_digest,
            "actual_digest": self.actual_digest,
            "divergences": [item.to_dict() for item in self.divergences],
        }

    def render(self) -> str:
        if self.ok:
            return f"run {self.run_id}: reproduced exactly ({self.actual_digest[:16]})"
        lines = [f"run {self.run_id}: DIVERGED"]
        for item in self.divergences:
            lines.append(f"  {item}")
        return "\n".join(lines)


def diff(expected: Any, actual: Any, *, prefix: str = "", limit: int = 20) -> tuple[Divergence, ...]:
    """Structural comparison producing readable paths instead of one digest mismatch."""
    found: list[Divergence] = []

    def walk(left: Any, right: Any, path: str) -> None:
        if len(found) >= limit:
            return
        if isinstance(left, Mapping) and isinstance(right, Mapping):
            for key in sorted(set(left) | set(right)):
                child = f"{path}.{key}" if path else str(key)
                if key not in left:
                    found.append(Divergence(child, "<absent>", right[key]))
                elif key not in right:
                    found.append(Divergence(child, left[key], "<absent>"))
                else:
                    walk(left[key], right[key], child)
            return
        if isinstance(left, (list, tuple)) and isinstance(right, (list, tuple)):
            if len(left) != len(right):
                found.append(Divergence(f"{path}.length", len(left), len(right)))
            for index, (a, b) in enumerate(zip(left, right)):
                walk(a, b, f"{path}[{index}]")
            for index in range(len(right), len(left)):
                found.append(Divergence(f"{path}[{index}]", left[index], "<absent>"))
            for index in range(len(left), len(right)):
                found.append(Divergence(f"{path}[{index}]", "<absent>", right[index]))
            return
        if left != right:
            found.append(Divergence(path or "<root>", left, right))

    walk(expected, actual, prefix)
    return tuple(found)


class Ledger:
    """An append-only directory of run manifests."""

    def __init__(self, root: str | Path = ".chronofence/ledger") -> None:
        self.root = Path(root)

    # -- storage ---------------------------------------------------------
    def path_for(self, run_id: str) -> Path:
        if not run_id or "/" in run_id or "\\" in run_id or run_id.startswith("."):
            raise ConfigError(f"invalid run id {run_id!r}")
        return self.root / f"{run_id}.json"

    def record(self, manifest: RunManifest) -> Path:
        """Write a manifest; identical rewrites are idempotent, edits are refused."""
        target = self.path_for(manifest.run_id)
        if target.exists():
            existing = RunManifest.load(target)
            if existing.digest() == manifest.digest():
                return target
            raise ImmutabilityError(
                "a different manifest already claims this run id",
                run_id=manifest.run_id,
                existing_digest=existing.digest(),
                offered_digest=manifest.digest(),
            )
        self.root.mkdir(parents=True, exist_ok=True)
        payload = manifest.to_dict()
        payload["digest"] = manifest.digest()
        target.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        return target

    def load(self, run_id: str) -> RunManifest:
        target = self.path_for(run_id)
        if not target.exists():
            raise LedgerError(f"no run {run_id!r} in the ledger", ledger=str(self.root))
        return RunManifest.load(target)

    def runs(self) -> tuple[str, ...]:
        if not self.root.exists():
            return ()
        return tuple(sorted(path.stem for path in self.root.glob("*.json")))

    # -- verification ----------------------------------------------------
    def verify(
        self,
        run_id: str,
        *,
        stores: Mapping[str, PITStore] | None = None,
        digests: Mapping[str, str] | None = None,
    ) -> Report:
        """Check that a stored manifest still describes itself and its inputs."""
        report = Report(subject=f"ledger run {run_id}")
        manifest = self.load(run_id)
        target = self.path_for(run_id)
        on_disk = json.loads(target.read_text(encoding="utf-8"))
        stored = on_disk.pop("digest", None)
        recomputed = stable_hash(on_disk)
        if stored is not None and stored != recomputed:
            report.violation(
                "CF_LEDGER_TAMPERED",
                "manifest file does not match its recorded digest",
                expected=stored,
                actual=recomputed,
            )
        if manifest.run_id != run_id:
            report.violation(
                "CF_LEDGER_ID_MISMATCH",
                "manifest body names a different run id than its file",
                file=run_id,
                body=manifest.run_id,
            )
        identity_digest = stable_hash(manifest.identity())[:16]
        if identity_digest != manifest.run_id:
            report.warning(
                "CF_LEDGER_ID_NOT_DERIVED",
                "run id was supplied explicitly rather than derived from the manifest",
                expected=identity_digest,
                actual=manifest.run_id,
            )
        seen: dict[str, str] = dict(digests or {})
        if stores:
            for name, store in stores.items():
                seen[name] = store.snapshot_id
        for ref in manifest.inputs:
            if ref.name in seen and seen[ref.name] != ref.snapshot_id:
                report.violation(
                    "CF_LEDGER_INPUT_CHANGED",
                    f"input {ref.name!r} is not the one this run consumed",
                    recorded=ref.snapshot_id,
                    supplied=seen[ref.name],
                )
        if not manifest.access:
            report.warning(
                "CF_LEDGER_NO_ACCESS_LOG",
                "manifest carries no access journal, so the run's reads cannot be audited",
                run_id=run_id,
            )
        if manifest.outputs.get("result") is None:
            report.warning(
                "CF_LEDGER_NO_OUTPUT_DIGEST",
                "manifest records no output digest, so replay has nothing to compare",
            )
        if report.ok:
            report.note("CF_LEDGER_OK", "manifest is internally consistent", digest=manifest.digest())
        return report

    def compare(self, left_id: str, right_id: str) -> tuple[Divergence, ...]:
        """Where two runs differ, by manifest path."""
        left = self.load(left_id).to_dict()
        right = self.load(right_id).to_dict()
        for volatile in ("created_at", "run_id"):
            left.pop(volatile, None)
            right.pop(volatile, None)
        return diff(left, right)

    # -- replay ----------------------------------------------------------
    def replay(
        self,
        run_id: str,
        runner: Callable[[Mapping[str, Any], int, Mapping[str, PITStore], RunManifest], Any],
        *,
        stores: Mapping[str, PITStore] | None = None,
    ) -> ReplayResult:
        """Re-execute a recorded run and compare the result digest.

        ``runner`` receives ``(params, seed, stores, manifest)`` and returns the
        same kind of value the original run produced.  Divergence is reported
        structurally where possible: a changed input snapshot is named as such
        rather than surfacing as an unexplained digest mismatch.
        """
        manifest = self.load(run_id)
        supplied = dict(stores or {})
        problems = [
            Divergence(
                f"inputs.{ref.name}.snapshot_id", ref.snapshot_id, supplied[ref.name].snapshot_id
            )
            for ref in manifest.inputs
            if ref.name in supplied and supplied[ref.name].snapshot_id != ref.snapshot_id
        ]
        result = runner(manifest.params, manifest.seed, supplied, manifest)
        actual = digest_result(result)
        expected = manifest.outputs.get("result")
        if problems:
            return ReplayResult(run_id, False, expected, actual, tuple(problems))
        if expected is not None and actual != expected:
            detail = manifest.outputs.get("detail")
            if detail is not None and isinstance(result, Mapping):
                changes = diff(detail, result)[:10]
                if changes:
                    return ReplayResult(run_id, False, expected, actual, changes)
            return ReplayResult(
                run_id,
                False,
                expected,
                actual,
                (Divergence("outputs.result", expected, actual),),
            )
        return ReplayResult(run_id, True, expected, actual)

    def replay_from(
        self,
        run_id: str,
        rebuild: Callable[[], Mapping[str, PITStore]],
        runner: Callable[[Mapping[str, Any], int, Mapping[str, PITStore], RunManifest], Any],
    ) -> ReplayResult:
        """Convenience: rebuild stores from a loader, then replay."""
        return self.replay(run_id, runner, stores=rebuild())

    def __repr__(self) -> str:  # pragma: no cover - debugging aid
        return f"Ledger({str(self.root)!r}, runs={len(self.runs())})"
