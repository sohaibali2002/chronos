# Check decision invariance

A replay produces one order. A trace usually admits many. The question this page
answers is whether the *decisions* depend on which admissible order you replay:
if they do not, they are a property of the evidence and can be cited; if they do,
the trace does not determine them and you need to know that before anyone quotes
a backtest number.

## 1. Run it

```console
$ chronos invariance demo.chronos --variants 3
verdict:      varies
variants:     3 run
decisions:    5 under the baseline order
  variant 1, decision 0: inputs_count differs (40 vs 0 events seen)
  variant 2, decision 0: inputs_count differs (40 vs 1 events seen)
$ echo $?
6
```

Read it as: under the scheduler's own preference the first decision was reached
after 40 events had been delivered; under a different legal order it was reached
after none -- the decision arrived before any market data, because nothing in the
trace orders the two streams against each other. The payload was identical. What
differed was what the decision could see, and that is the finding: this trace
does not pin down what the strategy knew.

Exit 6 is `indeterminate`. A diverging decision is not a crash and not a tool
failure; it is the honest answer "no".

## 2. What a variant is

Each variant is a legal linear extension of the proof graph, produced by the same
incremental scheduler a normal replay uses. Variant 0 takes the tie-break's first
choice at every step; variant `k` takes the `(k + position) % width`-th choice.
That samples the extension space deterministically: the same trace and variant
count always produce the same variants, which is what makes two runs comparable.

It is a **sample**, not a proof. A trace with `w` choice points of width 2 has
`2^w` extensions; `--variants 8` visits at most eight. When the sampler finds no
divergence it says so and says what it actually checked:

```console
$ chronos invariance demo.chronos --variants 1
verdict:      invariant
variants:     1 run
decisions:    5 under the baseline order
note:         invariant across the variants tried, not across all admissible orders
```

`--variants 1` cannot find a divergence by construction. The `note` exists so
nobody mistakes it for a proof.

The one case that *is* complete is a trace with a single admissible order: the
scheduler then never has a choice, the sampler stops after the baseline, and the
report says `variants: 1 run (the only admissible order)`.

## 3. What counts as the same decision

Two variants agree on a decision only when everything below agrees:

| Field | Why it is compared |
| --- | --- |
| `action`, `order`, `price`, `quantity` | what the strategy did |
| `inputs_hash` | the strategy's own claim about what it read |
| `inputs_count`, `inputs_digest` | the exact event ids the replay delivered before it |
| `position` | where it sat in the dispatch order |

Comparing only the payload would miss lookahead: the same order size reached with
a larger visible book is precisely the failure mode this project exists to catch.
Comparing only the inputs would miss a strategy that reacted differently to the
same world.

After the decisions, the final state digest is compared too. Two variants that
make the same decisions but end with different fills have still produced
different worlds.

## 4. What it does not claim

- It does not verify contracts. Run `chronos verify` for that, on one order.
- It does not prove invariance over all extensions unless `variants: 1 run (the
  only admissible order)` appears.
- It does not tell you which variant is right. If they disagree, the trace does
  not decide the question, and no choice of tie-break can change that.

## See also

- [Require a proven order](require-proven-order.md) -- the same distinction one
  level down, between deliveries.
- [CLI reference: `chronos invariance`](../reference/cli.md)
- [API reference: `invariance/invariance.hpp`](../reference/api.md)
