"""The shipped example, run as a user would run it.

This is the only test that exercises the example end to end, and it exists because
of a bug it would have caught: the example used to build its manifest from a
different fence than the strategy used, so the manifest claimed zero reads while the
run printed the true count.  A manifest that under-reports its own reads is worse
than no manifest.
"""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[1]
EXAMPLE = REPO / "examples" / "guarded_backtest.py"


def run_example(cwd: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(EXAMPLE), *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        check=False,
        timeout=120,
    )


def test_example_records_replays_and_refuses(tmp_path: Path) -> None:
    first = run_example(tmp_path)
    assert first.returncode == 0, first.stderr
    assert "reads" in first.stdout
    run_id = next(
        line.split()[1] for line in first.stdout.splitlines() if line.startswith("run ")
    )

    manifest = json.loads((tmp_path / ".chronofence" / "ledger" / f"{run_id}.json").read_text())
    assert manifest["access"]["reads"] > 0, "the manifest must record the reads that happened"
    assert manifest["access"]["refused"] == 0
    assert manifest["access"]["tables"] == ["prices"]
    assert manifest["inputs"][0]["snapshot_id"] == manifest["inputs"][0]["snapshot_id"].lower()
    assert manifest["outputs"]["result"]

    replay = run_example(tmp_path, "--replay", run_id)
    assert replay.returncode == 0, replay.stderr
    assert "reproduced exactly" in replay.stdout

    leaky = run_example(tmp_path, "--lookahead")
    assert leaky.returncode == 1
    assert "CF_LOOKAHEAD" in leaky.stdout

    again = run_example(tmp_path)
    assert again.returncode == 0
    assert run_id == next(
        line.split()[1] for line in again.stdout.splitlines() if line.startswith("run ")
    )
