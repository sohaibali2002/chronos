# Lab file reference

A lab file declares the variants `chronos lab` replays a trace under. It is
plain text, one directive per line, read with hard limits.

```text
# sweep how much queue position costs us
name queue-sensitivity
seed 7

variant baseline

variant pessimistic
queue pessimistic
queue_ahead 200
traded 2000
```

## Grammar

| Line | Meaning |
| --- | --- |
| `name <text>` | Experiment name, recorded in the manifest and the report header. Default `lab`. |
| `seed <uint>` | Lab seed. Variants that do not set `twin_seed` inherit it. |
| `variant <name>` | Begins a variant. The first one is the baseline. |
| `ordering captured\|evidence_only\|conservative` | Replay ordering policy. Default `evidence_only`. |
| `latency <ns>` | Modelled order-entry latency in nanoseconds. Default `0`. |
| `queue price_time\|pessimistic` | Queue-position model. Default `price_time`. |
| `twin_seed <uint>` | Seed for the execution twin's draws. Default: the lab seed. |
| `queue_ahead <uint>` | Quantity resting ahead of us at our price. Default `0`. |
| `traded <uint>` | Quantity printed at our price during the exposure window. Default `0`. |
| `price_tolerance <int>` | Tolerated absolute price difference before a decision counts as diverged. Default `0`. |
| `quantity_tolerance <uint>` | Tolerated absolute quantity difference. Default `0`. |

Blank lines are ignored. `#` starts a comment that runs to the end of the line.
A trailing carriage return from a CRLF file is accepted.

## Rules the parser enforces

- **A file must declare at least one variant.** There is no implicit baseline.
- **Directives that configure a variant must follow a `variant` line.** A stray
  `latency` before any `variant` is rejected rather than applied to an
  architecture nobody named.
- **Variant names are unique** within the file. The manifest keys are positional,
  so a duplicate would make a report line ambiguous.
- **Tolerances are non-negative.** A negative tolerance accepts everything.
- **At most 16 variants, 64 KiB per file, 512 bytes per line.**

Every rejection is a usage error (exit 2) whose message names the 1-based line:

```text
chronos: cannot read lab spec: line 3: ordering must be captured, evidence_only or conservative
```

## What each directive can and cannot change

`ordering` is the only directive that can change the decisions a replay reaches.
It decides which events were visible at each moment, so a variant that changes it
is testing whether the strategy's *inputs* survive.

`latency`, `queue`, `queue_ahead` and `traded` cannot change a recorded decision.
They feed the execution twin, so they change only the modelled fill attached to
identical decisions. A report that shows different fills with an `identical`
verdict is working as intended.

`price_tolerance` and `quantity_tolerance` apply to outputs only, never to
inputs. A decision taken on different information is a different decision however
close its price, so tolerance cannot launder an input change into a pass.

## Defaults describe an empty tape

`queue_ahead 0` and `traded 0` mean no queue and no traded volume, so a variant
that declares nothing produces **zero modelled fill**:

```text
decisions 10, modelled orders 2, filled 0/20 (modelled:price_time+fixed)
```

That is deliberate. A default that quietly assumed liquidity would produce a
flattering number nobody asked for. State the market your variant assumes.

## Relation to the scenario file

Both formats are line-oriented and both report failures by line number, but they
are separate on purpose: a scenario file damages a trace and asserts which
contract fires, while a lab file declares architectures and asserts semantic
equivalence. See the [scenario file reference](scenario-file.md).
