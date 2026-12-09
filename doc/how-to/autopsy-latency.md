# Autopsy a trace's latency

`chronos autopsy` reports the latency between pairs of events that are known to
be causally linked — decision to submit, submit to ack, ack to fill — and it
reports each as an **interval**, not a number.

```bash
chronos autopsy TRACE [--json]
```

## Why intervals

Clocks are not exact. A timestamp is a point with a resolution and a measured
floor, and two different clock domains cannot be subtracted naively. For a pair
`from -> to`, CHRONOS uses the conservative bounds:

```text
lower = to.earliest   - from.latest
upper = to.latest     - from.earliest
```

`lower` is the smallest latency consistent with both stamps; `upper` is the
largest. A *negative* lower bound means the pair is implausible: under the
stated clock uncertainty, the effect could have preceded the cause. Those pairs
are not recorded — a latency series polluted by impossible samples is worse than
a shorter one.

## Worked example

```text
$ chronos autopsy look.chronos
autopsy:      look.chronos
submit_to_ack      n=7      lower p50=232.448 us p99=253.967 us p99.9=253.967 us | upper p50=234.496 us max=255.449 us
decision_to_submit n=7      lower p50=78 ns      p99=578 ns     p99.9=578 ns     | upper p50=924 ns     max=1.422 us
ack_to_fill        n=5      lower p50=40.704 us  p99=68.740 us  p99.9=68.740 us  | upper p50=42.752 us  max=70.860 us
```

Three series, each with a sample count. `n` is the number of *paired* events;
unpaired submits, acks or fills are counted separately and reported in `--json`
as `unpaired_acks` and `unpaired_fills`.

The gap between `lower` and `upper` at the same percentile is the clock
uncertainty, not jitter. If `lower p50` and `upper p50` are far apart, the trace
does not pin down the latency better than that, and no amount of statistics will
narrow it.

## Machine-readable output

```bash
chronos autopsy look.chronos --json
```

```json
{
  "command": "autopsy",
  "unpaired_acks": 0,
  "unpaired_fills": 0,
  "series": [
    {
      "name": "submit_to_ack",
      "samples": 7,
      "p50_lower_ns": 232448,
      "p99_lower_ns": 253967,
      "p99_9_lower_ns": 253967,
      "p50_upper_ns": 234496,
      "max_upper_ns": 255449
      },
    {
      "name": "decision_to_submit",
      "samples": 7,
      "p50_lower_ns": 78,
      "p99_lower_ns": 578,
      "p99_9_lower_ns": 578,
      "p50_upper_ns": 924,
      "max_upper_ns": 1422
      },
    {
      "name": "ack_to_fill",
      "samples": 5,
      "p50_lower_ns": 40704,
      "p99_lower_ns": 68740,
      "p99_9_lower_ns": 68740,
      "p50_upper_ns": 42752,
      "max_upper_ns": 70860
      }
    ]
  }
```

All values are nanoseconds. Use the `_lower_ns` fields for "the latency was at
least this", and `max_upper_ns` for "it was never worse than this under the
recorded clocks".

## Empty series

A series with `samples: 0` means the trace contains no causally linked pairs of
that kind — for example a trace with decisions but no orders. That is a property
of the trace, not an error, and the command still exits 0.
