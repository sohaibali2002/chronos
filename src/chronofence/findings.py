"""Findings and reports.

One vocabulary for "something is wrong or worth knowing" across the store
verifier, the audit and the conformance suite, so JSON output from all three can
be concatenated and filtered by the same CI gate.

Severities:

``violation``
    A property the library guarantees has been broken.  A CI gate should fail.
``warning``
    A risk the library cannot settle on its own; a human decides.
``note``
    Information a reviewer will want (counts, lags, coverage).
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any, Iterable

__all__ = ["Finding", "Report", "SEVERITIES"]

SEVERITIES = ("violation", "warning", "note")
_RANK = {name: position for position, name in enumerate(SEVERITIES)}


@dataclass(frozen=True, slots=True)
class Finding:
    code: str
    severity: str
    message: str
    details: dict[str, Any] = field(default_factory=dict)

    def __post_init__(self) -> None:
        if self.severity not in SEVERITIES:
            raise ValueError(f"severity must be one of {SEVERITIES}, got {self.severity!r}")

    def to_dict(self) -> dict[str, Any]:
        return {
            "code": self.code,
            "severity": self.severity,
            "message": self.message,
            "details": self.details,
        }

    def __str__(self) -> str:
        return f"[{self.severity:9s}] {self.code}: {self.message}"


@dataclass(slots=True)
class Report:
    """An ordered bag of findings about one subject."""

    subject: str
    findings: list[Finding] = field(default_factory=list)

    def add(self, finding: Finding) -> "Report":
        self.findings.append(finding)
        return self

    def extend(self, findings: Iterable[Finding]) -> "Report":
        self.findings.extend(findings)
        return self

    def violation(
        self, code: str, message: str, **details: Any
    ) -> "Report":
        return self.add(Finding(code, "violation", message, details))

    def warning(self, code: str, message: str, **details: Any) -> "Report":
        return self.add(Finding(code, "warning", message, details))

    def note(self, code: str, message: str, **details: Any) -> "Report":
        return self.add(Finding(code, "note", message, details))

    @property
    def violations(self) -> tuple[Finding, ...]:
        return tuple(f for f in self.findings if f.severity == "violation")

    @property
    def warnings(self) -> tuple[Finding, ...]:
        return tuple(f for f in self.findings if f.severity == "warning")

    @property
    def ok(self) -> bool:
        """True when nothing reached ``violation`` severity."""
        return not self.violations

    def counts(self) -> dict[str, int]:
        return {name: sum(1 for f in self.findings if f.severity == name) for name in SEVERITIES}

    def sorted_findings(self) -> tuple[Finding, ...]:
        return tuple(sorted(self.findings, key=lambda f: (_RANK[f.severity], f.code)))

    def to_dict(self) -> dict[str, Any]:
        return {
            "subject": self.subject,
            "ok": self.ok,
            "counts": self.counts(),
            "findings": [f.to_dict() for f in self.sorted_findings()],
        }

    def render(self, *, show_notes: bool = True) -> str:
        lines = [f"{self.subject}: {self._summary()}"]
        for finding in self.sorted_findings():
            if finding.severity == "note" and not show_notes:
                continue
            lines.append(f"  {finding}")
            for key, value in finding.details.items():
                lines.append(f"      {key}: {value}")
        return "\n".join(lines)

    def _summary(self) -> str:
        counts = self.counts()
        return (
            f"{counts['violation']} violation(s), {counts['warning']} warning(s), "
            f"{counts['note']} note(s)"
        )
