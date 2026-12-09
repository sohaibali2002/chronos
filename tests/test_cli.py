"""The CLI: exit codes, JSON envelope, and the commands a CI gate calls."""

from __future__ import annotations

import contextlib
import io
import json
import subprocess
import sys
from pathlib import Path

import pytest

from chronofence import Clock, Ledger, PITStore, build_manifest
from chronofence.cli import (
    EXIT_FINDINGS,
    EXIT_NOT_FOUND,
    EXIT_OK,
    EXIT_USAGE,
    main,
)


@pytest.fixture()
def demo_file(tmp_path: Path) -> Path:
    target = tmp_path / "demo.json"
    sink = io.StringIO()
    with contextlib.redirect_stdout(sink):
        assert main(["demo", "--out", str(target), "--sessions", "45"]) == EXIT_OK
    return target


def test_version(capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["version"]) == EXIT_OK
    out = capsys.readouterr().out
    assert "chronofence 0.1.0" in out
    assert "python" in out


def test_version_json(capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["version", "--json"]) == EXIT_OK
    payload = json.loads(capsys.readouterr().out)
    assert payload["command"] == "version"
    assert payload["environment"]["python"].startswith("3.")


def test_demo_writes_a_store_and_reports_it(demo_file: Path) -> None:
    assert demo_file.exists()
    payload = json.loads(demo_file.read_text(encoding="utf-8"))
    assert payload["format"] == "chronofence.store/1"
    assert len(payload["rows"]) > 0
    assert {table["name"] for table in payload["tables"]} == {"prices", "listings", "adjustments"}


def test_demo_prints_a_synthetic_notice(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["demo", "--out", str(tmp_path / "d.json")]) == EXIT_OK
    assert "synthetic fixture, not market data" in capsys.readouterr().out


def test_store_info(demo_file: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["store-info", "--store", str(demo_file), "--json"]) == EXIT_OK
    payload = json.loads(capsys.readouterr().out)
    assert payload["rows"] > 0
    assert "prices" in payload["tables"]


def test_audit_on_the_fixture_reports_survivorship(demo_file: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["audit", "--store", str(demo_file), "--json"]) == EXIT_OK
    payload = json.loads(capsys.readouterr().out)
    codes = {finding["code"] for report in payload["reports"] for finding in report["findings"]}
    assert "CF_AUDIT_SURVIVORSHIP" in codes
    assert payload["violations"] == 0


def test_strict_turns_a_warning_into_a_finding(demo_file: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["audit", "--store", str(demo_file), "--strict", "--json"]) == EXIT_FINDINGS
    payload = json.loads(capsys.readouterr().out)
    assert payload["warnings"] >= 1


def test_missing_store_is_exit_4(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["audit", "--store", str(tmp_path / "nope.json")]) == EXIT_NOT_FOUND
    assert "missing" in capsys.readouterr().err


def test_allow_acknowledges_one_warning_and_keeps_strict(
    demo_file: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    code = ["audit", "--store", str(demo_file)]
    assert main([*code, "--strict", "--json"]) == EXIT_FINDINGS
    capsys.readouterr()

    assert main([*code, "--strict", "--allow", "CF_AUDIT_SURVIVORSHIP", "--json"]) == EXIT_OK
    payload = json.loads(capsys.readouterr().out)
    assert payload["acknowledged"] == ["CF_AUDIT_SURVIVORSHIP"]
    # Acknowledged, not hidden: the finding is still counted and still reported.
    assert payload["warnings"] >= 1
    codes = {finding["code"] for report in payload["reports"] for finding in report["findings"]}
    assert "CF_AUDIT_SURVIVORSHIP" in codes


def test_allow_is_case_insensitive(demo_file: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert (
        main(
            [
                "audit",
                "--store",
                str(demo_file),
                "--strict",
                "--allow",
                "cf_audit_survivorship",
                "--json",
            ]
        )
        == EXIT_OK
    )
    assert json.loads(capsys.readouterr().out)["acknowledged"] == ["CF_AUDIT_SURVIVORSHIP"]


def test_allow_cannot_hide_a_violation(capsys: pytest.CaptureFixture[str]) -> None:
    flagged = [
        "check-execution",
        "--model",
        "queue",
        "--participation-cap",
        "0.5",
        "--quiet",
    ]
    assert main(flagged) == EXIT_FINDINGS
    capsys.readouterr()
    assert main([*flagged, "--allow", "CF_EXEC_PARTICIPATION_BREACH"]) == EXIT_FINDINGS


def test_allow_rejects_a_code_that_is_not_a_finding_code(
    demo_file: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    assert main(["audit", "--store", str(demo_file), "--allow", "SURVIVORSHIP", "--json"]) == EXIT_USAGE
    payload = json.loads(capsys.readouterr().out)
    assert payload["error"]["code"] == "CF_USAGE"


def test_check_execution_immediate_passes(capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["check-execution", "--model", "immediate"]) == EXIT_OK
    assert "all invariants hold" in capsys.readouterr().out


def test_check_execution_no_fill_is_a_warning_not_a_failure(capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["check-execution", "--model", "no-fill"]) == EXIT_OK
    capsys.readouterr()
    assert main(["check-execution", "--model", "no-fill", "--strict"]) == EXIT_FINDINGS


def test_verify_round_trip(demo_file: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    store = PITStore.load(demo_file)
    ledger = Ledger(tmp_path / "ledger")
    manifest = build_manifest(
        claim="cli smoke",
        clock=Clock.at("2024-03-26T00:00:00Z"),
        params={"lookback": 20},
        seed=3,
        stores={"prices": store},
        outputs={"result": "d" * 64},
    )
    ledger.record(manifest)
    assert main(["verify", "--ledger", str(ledger.root), "--run", manifest.run_id]) == EXIT_OK
    out = capsys.readouterr().out
    assert "manifest is internally consistent" in out


def test_verify_with_a_changed_store_is_a_finding(demo_file: Path, tmp_path: Path) -> None:
    store = PITStore.load(demo_file)
    ledger = Ledger(tmp_path / "ledger")
    manifest = build_manifest(
        claim="cli smoke",
        clock=Clock.at("2024-03-26T00:00:00Z"),
        params={},
        seed=3,
        stores={"prices": store},
        outputs={"result": "e" * 64},
    )
    ledger.record(manifest)
    other = tmp_path / "other.json"
    PITStore("prices").dump(other)
    code = main(
        ["verify", "--ledger", str(ledger.root), "--run", manifest.run_id, "--store", f"prices={other}"]
    )
    assert code == EXIT_FINDINGS


def test_verify_missing_run_is_exit_4(tmp_path: Path) -> None:
    (tmp_path / "ledger").mkdir()
    assert main(["verify", "--ledger", str(tmp_path / "ledger"), "--run", "abc"]) == EXIT_NOT_FOUND


def test_usage_errors_exit_2() -> None:
    with pytest.raises(SystemExit) as caught:
        main(["audit"])
    assert caught.value.code == EXIT_USAGE


def test_bad_store_argument_is_a_configuration_error(tmp_path: Path) -> None:
    (tmp_path / "ledger").mkdir()
    assert main(["verify", "--ledger", str(tmp_path / "ledger"), "--run", "abc", "--store", "nonsense"]) == EXIT_USAGE


def test_the_installed_console_script_runs(demo_file: Path) -> None:
    completed = subprocess.run(
        [sys.executable, "-m", "chronofence.cli", "store-info", "--store", str(demo_file)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert completed.returncode == EXIT_OK
    assert "prices" in completed.stdout
