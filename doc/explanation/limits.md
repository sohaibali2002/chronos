# Limits

CHRONOS answers questions about causality and reproducibility. This page lists
what it does not answer, so no reader has to infer it from absence.

## No market realism

The execution twin is not a matching engine. It has latency and queue models
and it labels every fill `modelled`. It does not model:

- queue position from message-level order-book dynamics,
- adverse selection, or
- venue-specific auction and halt behaviour.

A strategy's profitability cannot be concluded from CHRONOS output. It can be
concluded that a backtest did or did not consume evidence from its own future,
and that a replay is or is not reproducible.

## No P&L, no risk

There is no position accounting, no margin, no exposure, no drawdown. Those
belong to the strategy and the risk system; CHRONOS verifies the inputs they
consume.

## Calibration is not inferred

If a clock domain is never calibrated, CHRONOS does not estimate its relationship
to the reference clock. It either refuses (exit 6) or widens the interval by a
stated penalty when `ReplayPolicy::allow_uncalibrated` is set. An estimate
invented from data would be indistinguishable from evidence.

## Single-process, whole-file in memory

The CLI reads a whole segment into memory. For traces of hundreds of millions
of events, use the library and a streaming reader of your own; the segment
format supports sequential scanning without the index precisely for that case,
but the CLI does not implement it.

## Platform coverage

Tested on Linux with GCC 12 and Clang. The `__int128` fallback for wide clock
arithmetic is `long double` on compilers without it; that path compiles but is
**not covered by the test suite on MSVC**, so a Windows build should be treated
as unverified until it has run `ctest` there.

## Checksums are not signatures

CRC-32 and FNV-1a detect accidental damage. They do not prevent an adversary
with write access from editing a trace and its checksums. If you need
tamper-evidence, sign the manifest fingerprint with a key you control; CHRONOS
does not ship a signing scheme.

## Contracts and their evidence

Every contract CF-01…CF-09 now has a test that shows it firing on a trace that
carries the defect it names. CF-01, CF-02, CF-07, CF-08 and CF-09 are provoked
through `chronos scenario`; CF-03, CF-05 and CF-06 come from replay tests over the
synthetic feed's planted defects; CF-04 `book_overflow` needs a hand-built trace
of 129 price levels, because overflow is a property of the reconstructed book
rather than of arrival order.

That is a statement about the suite, not about every possible trace: the tests
show each check can fire, not that each check fires on every trace that deserves
it. Contract coverage of a particular production trace is still a matter of
inspecting its findings.

## Determinism boundaries

Results are bit-identical for a fixed trace, policy and build. They are not
guaranteed across different floating-point settings in the execution twin's
models, and timing-based benchmark numbers are not reproducible at all — they
are measurements of a moment.
