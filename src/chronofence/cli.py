"""Command line interface.

Exit codes are part of the contract; a CI gate branches on them:

==  ====  ==========================================================================
0   ok    nothing reached the failure threshold
1   find  the check found something: a violation, or a warning under ``--strict``
2   usage bad arguments, unreadable input, or a configuration error
3   crash an unexpected internal error (a bug in chronofence)
4   miss  a file, store or run does not exist
==  ====  ==========================================================================

Every command speaks human by default and JSON with ``--json``; the JSON envelope
is the same shape as :meth:`chronofence.ChronofenceError.to_dict` for errors, so a
caller parses one format for both outcomes.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any, Sequence

from . import __version__
from .audit import audit_journal, audit_manifest, audit_store
from .errors import ChronofenceError, LedgerError, error_envelope
from .execution import ImmediateModel, NoFillModel, QueueModel, check_fill_model
from .findings import Report
from .fixtures import DemoSpec, demo_store
from .ledger import Ledger, code_identity, environment_identity
from .store import PITStore

EXIT_OK = 0
EXIT_FINDINGS = 1
EXIT_USAGE = 2
EXIT_INTERNAL = 3
EXIT_NOT_FOUND = 4


class _Missing(Exception):
    """Raised by a command when the requested file or run does not exist."""


# ------------------------------------------------------------------ helpers
def _emit(payload: dict[str, Any]) -> None:
    print(json.dumps(payload, indent=2, sort_keys=True))


def _load_store(path: str) -> PITStore:
    target = Path(path)
    if not target.exists():
        raise _Missing(f"store file not found: {path}")
    return PITStore.load(target)


def _report_payload(
    reports: Sequence[Report], *, acknowledged: frozenset[str] = frozenset()
) -> dict[str, Any]:
    violations = sum(len(report.violations) for report in reports)
    warnings = sum(len(report.warnings) for report in reports)
    return {
        "ok": violations == 0,
        "violations": violations,
        "warnings": warnings,
        "acknowledged": sorted(acknowledged),
        "reports": [report.to_dict() for report in reports],
    }


def _allow_set(codes: Sequence[str]) -> frozenset[str]:
    """Validate ``--allow`` values once, so a typo cannot silently do nothing.

    An acknowledged code must be a real ``CF_*`` identifier; anything else is a
    usage error rather than an inert flag.  Acknowledgement is deliberately
    narrow: it covers ``warning`` findings only.  A violation is a broken
    guarantee, and no flag removes it.
    """
    allowed: set[str] = set()
    for code in codes:
        text = code.strip().upper()
        if not text.startswith("CF_"):
            raise ChronofenceError(
                "--allow expects a finding code such as CF_AUDIT_SURVIVORSHIP",
                code="CF_USAGE",
                value=code,
            )
        allowed.add(text)
    return frozenset(allowed)


def _exit_for(
    reports: Sequence[Report], *, strict: bool, acknowledged: frozenset[str] = frozenset()
) -> int:
    violations = sum(len(report.violations) for report in reports)
    warnings = sum(
        1
        for report in reports
        for finding in report.warnings
        if finding.code not in acknowledged
    )
    if violations or (strict and warnings):
        return EXIT_FINDINGS
    return EXIT_OK


def _finish(
    args: argparse.Namespace, reports: Sequence[Report], payload: dict[str, Any]
) -> int:
    """Emit a findings report and turn it into an exit code.

    Every command that reports findings ends here, so ``--json``, ``--quiet``,
    ``--strict`` and ``--allow`` behave identically whichever check ran.
    """
    try:
        acknowledged = _allow_set(getattr(args, "allow", ()))
    except ChronofenceError as exc:
        if getattr(args, "json", False):
            _emit({"ok": False, "command": args.command, "error": error_envelope(exc)})
            return EXIT_USAGE
        raise
    payload.update(_report_payload(reports, acknowledged=acknowledged))
    if getattr(args, "json", False):
        _emit(payload)
    else:
        for report in reports:
            print(report.render(show_notes=not getattr(args, "quiet", False)))
    return _exit_for(reports, strict=args.strict, acknowledged=acknowledged)


# ------------------------------------------------------------------ commands
def _cmd_version(args: argparse.Namespace) -> int:
    payload = {
        "command": "version",
        "version": __version__,
        "code": code_identity(),
        "environment": environment_identity(),
    }
    if args.json:
        _emit(payload)
    else:
        env = payload["environment"]
        print(f"chronofence {__version__}")
        print(f"commit     {payload['code']['commit']}")
        print(f"python     {env['python']} ({env['implementation']}) on {env['platform']}")
        print(f"pandas     {env['pandas']}")
    return EXIT_OK


def _cmd_demo(args: argparse.Namespace) -> int:
    spec = DemoSpec(seed=args.seed, start=args.start, sessions=args.sessions)
    store = demo_store(spec)
    target = Path(args.out)
    if target.is_dir():
        target = target / "demo-store.json"
    store.dump(target)
    span = store.event_span()
    payload = {
        "command": "demo",
        "ok": True,
        "path": str(target),
        "snapshot_id": store.snapshot_id,
        "rows": store.row_count,
        "tables": {name: len(store.rows(name)) for name in store.tables},
        "event_span": None
        if span is None
        else [span[0].to_iso8601(), span[1].to_iso8601()],
        "spec": spec.to_dict(),
        "notice": "synthetic fixture generated by a seeded random walk; not market data",
    }
    if args.json:
        _emit(payload)
    else:
        print(f"wrote {payload['rows']} rows to {payload['path']}")
        print(f"snapshot  {store.snapshot_id}")
        for name, count in payload["tables"].items():
            print(f"  {name:12s} {count:5d} rows")
        if span is not None:
            print(f"sessions  {span[0].to_iso8601()} .. {span[1].to_iso8601()}")
        print("notice    synthetic fixture, not market data")
    return EXIT_OK


def _cmd_store_info(args: argparse.Namespace) -> int:
    store = _load_store(args.store)
    span = store.event_span()
    latest = store.latest_knowledge()
    payload = {
        "command": "store-info",
        "ok": True,
        "name": store.name,
        "description": store.description,
        "snapshot_id": store.snapshot_id,
        "rows": store.row_count,
        "tables": {
            name: {
                "rows": len(store.rows(name)),
                "definition": store.table(name).signature(),
                "description": store.table(name).description,
            }
            for name in store.tables
        },
        "event_span": None if span is None else [span[0].to_iso8601(), span[1].to_iso8601()],
        "latest_knowledge": None if latest is None else latest.to_iso8601(),
    }
    if args.json:
        _emit(payload)
    else:
        print(f"{store.name}: {store.row_count} rows, snapshot {store.snapshot_id[:16]}")
        if store.description:
            print(f"  {store.description}")
        for name, info in payload["tables"].items():
            print(f"  {name:14s} {info['rows']:5d} rows  {info['definition']}")
        if payload["event_span"]:
            print(f"  events        {payload['event_span'][0]} .. {payload['event_span'][1]}")
        if payload["latest_knowledge"]:
            print(f"  newest knowledge {payload['latest_knowledge']}")
    return EXIT_OK


def _cmd_audit(args: argparse.Namespace) -> int:
    store = _load_store(args.store)
    reports = [
        audit_store(
            store,
            as_of=args.as_of,
            max_lag_seconds=None if args.max_lag_days is None else args.max_lag_days * 86_400,
            universe_table=None if args.universe_table == "none" else args.universe_table,
        )
    ]
    return _finish(args, reports, {"command": "audit", "store": args.store})


def _cmd_verify(args: argparse.Namespace) -> int:
    ledger = Ledger(args.ledger)
    if not Path(args.ledger).exists():
        raise _Missing(f"ledger directory not found: {args.ledger}")
    stores: dict[str, PITStore] = {}
    for item in args.store or []:
        if "=" not in item:
            raise ChronofenceError(
                "--store expects NAME=PATH", code="CF_USAGE", value=item
            )
        name, path = item.split("=", 1)
        stores[name] = _load_store(path)
    try:
        manifest = ledger.load(args.run)
    except LedgerError as exc:
        raise _Missing(str(exc.message)) from exc

    reports = [
        ledger.verify(args.run, stores=stores),
        audit_manifest(manifest, environment=environment_identity()),
    ]
    payload = {
        "command": "verify",
        "run_id": args.run,
        "ledger": str(ledger.root),
    }
    return _finish(args, reports, payload)


def _cmd_check_execution(args: argparse.Namespace) -> int:
    models = {
        "immediate": ImmediateModel,
        "queue": QueueModel,
        "no-fill": NoFillModel,
    }
    model = models[args.model]()
    report = check_fill_model(
        model,
        assume_within_quote=args.assume_within_quote,
        participation_cap=args.participation_cap,
    )
    return _finish(args, [report], {"command": "check-execution", "model": args.model})


def _cmd_audit_journal(args: argparse.Namespace) -> int:
    path = Path(args.journal)
    if not path.exists():
        raise _Missing(f"journal file not found: {args.journal}")
    from .journal import Journal  # noqa: PLC0415 - keeps CLI import cost near zero

    journal = Journal.from_dict(json.loads(path.read_text(encoding="utf-8")))
    report = audit_journal(journal, lag_budget_seconds=None)
    return _finish(args, [report], {"command": "audit-journal"})


# ------------------------------------------------------------------ parser
def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="chronofence",
        description="Point-in-time data contracts, lookahead detection and reproducible runs.",
        epilog="Exit codes: 0 ok, 1 findings, 2 usage, 3 crash, 4 missing input.",
    )
    parser.add_argument("--version", action="version", version=f"chronofence {__version__}")
    sub = parser.add_subparsers(dest="command", required=True, metavar="COMMAND")

    def common(name: str, help_text: str) -> argparse.ArgumentParser:
        child = sub.add_parser(name, help=help_text)
        child.add_argument("--json", action="store_true", help="emit machine-readable JSON")
        child.add_argument(
            "--strict", action="store_true", help="treat warnings as findings (exit 1)"
        )
        child.add_argument(
            "--quiet", action="store_true", help="hide informational notes in text output"
        )
        return child

    version = common("version", "print versions and the recorded code identity")
    version.set_defaults(func=_cmd_version)

    demo = common("demo", "write the synthetic fixture store (not market data)")
    demo.add_argument("--out", default="demo-store.json", help="file or directory to write")
    demo.add_argument("--seed", type=int, default=7, help="random seed (default 7)")
    demo.add_argument("--start", default="2024-01-02", help="first session date")
    demo.add_argument("--sessions", type=int, default=60, help="number of sessions")
    demo.set_defaults(func=_cmd_demo)

    info = common("store-info", "describe a store file")
    info.add_argument("--store", required=True, help="path to a store JSON file")
    info.set_defaults(func=_cmd_store_info)

    audit = common("audit", "audit a store for temporal and structural problems")
    audit.add_argument("--store", required=True, help="path to a store JSON file")
    audit.add_argument("--as-of", default=None, help="instant to audit as of (default: newest)")
    audit.add_argument(
        "--max-lag-days", type=float, default=None, help="staleness budget in days"
    )
    audit.add_argument(
        "--universe-table",
        default="listings",
        help="table holding membership events, or 'none'",
    )
    audit.set_defaults(func=_cmd_audit)

    verify = common("verify", "verify a run manifest in a ledger")
    verify.add_argument("--ledger", default=".chronofence/ledger", help="ledger directory")
    verify.add_argument("--run", required=True, help="run id")
    verify.add_argument(
        "--store",
        action="append",
        metavar="NAME=PATH",
        help="a recorded input store, to compare against the pinned snapshot",
    )
    verify.set_defaults(func=_cmd_verify)

    execution = common("check-execution", "run the fill-model conformance suite")
    execution.add_argument(
        "--model", default="immediate", choices=("immediate", "queue", "no-fill")
    )
    execution.add_argument(
        "--assume-within-quote",
        action="store_true",
        help="declare that fills stay inside the quoted band",
    )
    execution.add_argument(
        "--participation-cap", type=float, default=None, help="declared fill share cap"
    )
    execution.set_defaults(func=_cmd_check_execution)

    journal = common("audit-journal", "audit a saved access journal")
    journal.add_argument("--journal", required=True, help="path to a journal JSON file")
    journal.set_defaults(func=_cmd_audit_journal)

    # Commands that turn findings into an exit code accept --allow.  It is
    # attached here rather than in each branch so the set cannot drift from
    # the commands that call _finish.
    for child in (audit, verify, execution, journal):
        child.add_argument(
            "--allow",
            action="append",
            default=[],
            metavar="CODE",
            help=(
                "acknowledge a warning by code, repeatable (for example "
                "CF_AUDIT_SURVIVORSHIP); it is still reported, but no longer "
                "fails the command, even under --strict. Violations cannot be "
                "acknowledged"
            ),
        )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(list(argv) if argv is not None else None)
    wants_json = bool(getattr(args, "json", False))
    try:
        return args.func(args)
    except _Missing as exc:
        if wants_json:
            _emit({"ok": False, "command": args.command, "error": {"code": "CF_MISSING", "message": str(exc)}})
        else:
            print(f"missing: {exc}", file=sys.stderr)
        return EXIT_NOT_FOUND
    except ChronofenceError as exc:
        if wants_json:
            _emit({"ok": False, "command": args.command, "error": error_envelope(exc)})
        else:
            print(f"error: {exc}", file=sys.stderr)
        return EXIT_USAGE
    except BrokenPipeError:  # pragma: no cover - shell pipeline closed early
        return EXIT_OK
    except Exception as exc:  # noqa: BLE001 - last line of defence, reported as a bug
        if wants_json:
            _emit({"ok": False, "command": args.command, "error": error_envelope(exc)})
        else:
            print(f"internal error: {type(exc).__name__}: {exc}", file=sys.stderr)
        return EXIT_INTERNAL


if __name__ == "__main__":  # pragma: no cover
    raise SystemExit(main())
