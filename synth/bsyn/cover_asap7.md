# BSYN cover selection and critical slack on four ASAP7 CPUs

**Recommendation.** Test redistribution among already late endpoints
outside the critical band first. Keep the WNS guard for now. The two
smaller designs recovered timing under tight clocks without spending
any presumed RC headroom. No measured WNS concession passed the
conservative wire screen.

## What changed on the suite clocks

The arrows compare the optimized builds immediately before and after
BSYN began scoring whole-design covers on the same area scale as local
edits. Both builds still had the old population cutoffs. The
[run table](cover_asap7.csv) records calls, timing by phase, coverage,
area including SRAM separately, multiplier decisions and netlist hashes.
The clocks here are all 1,000 ps. Times are individual cold runs that
overlapped other jobs. Small runtime differences are inconclusive.

| Design | WNS ps | TNS ps | Projected standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| Minion | -176.53 → -176.53 | -127,175 → -127,175 | 61,055.98 → 61,055.98 | 805.88 → 542.20 |
| BOOM | -292.92 → -292.92 | -141,068 → -141,068 | 54,665.96 → 54,665.96 | 1,100.21 → 882.93 |
| Rocket | +77.71 → +76.75 | 0 → 0 | 2,929.98 → 2,930.04 | 45.62 → 43.93 |
| PicoRV32 | +354.11 → +354.11 | 0 → 0 | 822.66 → 822.66 | 17.17 → 18.36 |

* **BOOM** accepted the local carry-save multiplier. The generator
  improved WNS from −961.78 to −333.39 ps and the backward edits reached
  −292.92 ps. The [earlier virtual-buffer study](virtual_buffers_asap7.md)
  rejected the local change and finished at −927.06 ps. That is a
  different baseline. Its forced global CSA run reached −219.63 ps.
* **Minion** has partial timing. The report times 51,985 of 56,800
  endpoints with 740 unresolved sinks and 1,015 loop cuts. The older
  [ordinary-tree measurements](cross_color_asap7.md) had different
  coverage and a different buffer model. Their WNS values were −116.43 ps
  for Minion, +110.10 ps for Rocket and +453.15 ps for PicoRV32.
* **Rocket** went from 53 local trials to 52. Two of the 80 timer calls
  went to verifying the already passing baseline. The only netlist change
  was an AND2 x2 becoming x4. An 82-call diagnostic recovered the previous
  53 trials and byte-identical Verilog. Reusing the validated baseline
  when no alternatives run is worth testing.
* **PicoRV32** also lost one trial and emitted identical Verilog.

The matched BOOM, Minion and PicoRV32 pairs had byte-identical Verilog.
BOOM and Minion had 270,620 and 338,691 editable timed combinational
instances. Both recorded zero cover calls under the old 100,000-instance
cutoff. Rocket and PicoRV32 had positive slack after sizing. Thus none
of the four ordinary runs actually compared alternative mappings.

## Triggering the cover comparison

The first two pairs change the seed to direct balanced synthesis. The
last two use the then-default native seed with a shorter period and the SDC's
original I/O percentages. The arrows compare the same two builds as above.

| Design | WNS ps | TNS ps | Projected standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| Rocket balanced, 1000 ps | -1,754.17 → -1,885.26 | -44,773 → -28,964 | 2,986.55 → 3,433.52 | 104.14 → 100.59 |
| PicoRV32 balanced, 1000 ps | +308.68 → +308.68 | 0 → 0 | 1,016.04 → 1,016.04 | 7.29 → 7.75 |
| Rocket native, 800 ps | -36.38 → -95.47 | -12,126 → -33,213 | 2,907.63 → 2,951.30 | 240.74 → 315.26 |
| PicoRV32 native, 400 ps | -124.09 → -148.28 | -16,559 → -21,355 | 818.19 → 827.79 | 107.17 → 126.54 |

Rocket's balanced `clean` cover gained 134.76 ps of WNS but worsened
TNS by 13,504 ps and introduced 405 new setup failures. The 800 ps
native run previously chose `flat_unshared`. In the comparison against
the hierarchical graph, 247 reference endpoints lacked matching keys.
Resolve those identities before treating flat timing as comparable.
The `unshared` cover turned a passing divider endpoint into a failure.
These vetoes are distinct from small changes in estimated wire delay.

## Measuring the critical part of TNS

For a given clock period P, choose a width B such as 0.05 P. Freeze
the edge at the **incumbent** for both graphs. Use one setup slack per
endpoint, including its actual capture requirement. All sums below are
in ps.

```
edge = min(0, WNS_incumbent + B)
shortfall(graph) = sum(max(0, edge - slack(graph, endpoint)))
gain = shortfall(incumbent) - shortfall(candidate)
```

A positive gain means the near-worst endpoints collectively got better.
A path moving up 3 ps earns up to 3 ps even if it never leaves the band.
A newly critical endpoint adds its shortfall. Moving the edge separately
for each candidate would reward some regressions. For several clocks,
compute a threshold per launch/capture group and use the effective
edge-to-edge setup window for the width. These measurements use a single
period per design.

* **Rocket balanced, duplicate.** TNS improved by 1,173.29 ps, but WNS
  fell 1.214 ps. The 10, 50 and 100 ps bands worsened by 1.21, 2.43 and
  3.58 ps. The gains were away from the worst paths.
* **PicoRV32 balanced, 400 ps, trial 28.** TNS improved by 757.24 ps
  while WNS fell 4.09 ps and the 40 ps band worsened by 79.33 ps.
* **PicoRV32 native, 400 ps, balance.** TNS improved by 1,646.31 ps.
  The 40 ps band improved by 747.18 ps, but the 4 ps band worsened by
  22.26 ps and WNS lost 16.72 ps. A broad band alone can hide a large loss.

The [candidate table](cover_candidates.csv) includes 264 nonwinning cover and
window trials in the traced runs, omitting local scores equal to the
committed WNS, TNS and area in their round. It includes displaced leaders
and rank losses, so its count differs from the rejection counter. The trace
compared each cover with the original and each edit with the current
incumbent before any additional spacing control. `edit-r-i` identifies
zero-based round r and one-based cumulative trial number i.
`delta` columns are candidate minus reference. `gain` columns are reductions
in critical shortfall, with fixed widths and percentages of the clock.
The 800 ps traces did not sample 8 ps, so their 1% column is empty.
`other_guard_worse` flags more loop cuts, unresolved sinks, unsupported
timing, unclocked endpoints or physical fanout excess. `max_uncovered_loss_ps`
is the largest positive residual after the one-wire screen below.
Do not compare slack sums when endpoint identities or coverage change.

Of 264 nonwinning trials, 243 had no new setup failure, hold loss,
missing endpoint or other recorded coverage or fanout regression. Ten
improved total TNS while losing WNS by more than the timer tolerance.
Six of those improved the 10% band and three improved the 5% band.
Only one lost at most 0.50 ps, and none cleared the one-wire screen.
The comparisons include related variants and repeated paths, so the
observations are statistically dependent.

The closest case was BOOM trial 3 in round zero. WNS lost 0.231 ps,
TNS improved by 160.66 ps and the 100 ps shortfall fell 11.02 ps.
The 50 ps and 10 ps shortfalls **grew** 0.46 and 0.23 ps. The largest
direct non-tree wire on the worst losing path was just 0.037 ps. Even
that wire's entire delay was smaller than the loss. The winning edit
gained 26.66 ps WNS and 846.73 ps TNS in the same round.

## What one uncertain wire can buy

[rcpred](../formal/docs/rcpred.md) fits the spread of whole paths.
At zero supplied distance its ASAP7 gate-sink formula gives estimated
wire delays of 0.133, 0.295 and 0.513 ps for fanouts 1, 2 and 4.
Applying the path RMS formula to those single stages gives 0.258, 0.500
and 0.792 ps. These are sensitivity scales. There is no calibrated
per-edit error distribution here. A 0.50 ps screen alone would sometimes
credit more than the entire wire delay.

As a second, conservative screen, take the largest direct non-tree
sink wire delay D on each losing candidate path. Using the ASAP7
path log spread of 0.59 as a scenario, leave at least exp(−0.59) D
in place. Cap recovery at min(0.50 ps, 0.4457 D). This excludes virtual
buffer stages and cell delay. It can overstate what is movable if the
wire is shared, or understate changes in driver delay through capacitance.
The unplaced timer uses the footprint model in
[report.cpp](../../pass/timing/report.cpp). Its D differs from rcpred.
No delay was subtracted from a published timing score.

For a future WNS concession, require positive critical gain, preserve
hold and coverage, and protect passing endpoints. Bound cumulative loss
against the initial reference as well as the incumbent. Use matched
candidate and control placements to measure residuals before enabling
such a rule. Reduce the budget with measured residuals after placement
and give no speculative credit to extracted wires. Shared nets correlate timing
errors. Use shortfall to rank candidates. Estimating the probability of
closure would require a model of those correlations.

## A separate experiment for endpoints outside the band

Keep the existing WNS and TNS checks. Only when **both strictly improve**
allow an already late endpoint outside the worst 40 ps to give up slack
down to the frozen band edge. Endpoints inside the band retain the existing
spacing controls. Passing setup, hold, coverage, fanout, area and call
limits remain enforced. Check both the reference and the incumbent.
This tests redistribution away from the critical paths without assuming
any wire will get faster. The 40 ps width is a common sensitivity setting,
10% on PicoRV32 at 400 ps and 5% on Rocket at 800 ps.

The arrows compare the instrumented control and this scratch rule after
the full backward pass. The rule is experimental and is absent from the
production binary.

| Design | WNS ps | TNS ps | Projected standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| Minion | -176.53 → -176.53 | -127,175 → -127,175 | 61,055.98 → 61,055.98 | 827.81 → 842.53 |
| BOOM | -292.92 → -292.90 | -141,068 → -140,974 | 54,665.96 → 54,665.59 | 1,269.79 → 1,101.96 |
| Rocket native, 800 ps | -95.47 → -83.64 | -33,213 → -28,663 | 2,951.30 → 2,947.67 | 380.38 → 351.54 |
| PicoRV32 native, 400 ps | -148.28 → -124.09 | -21,355 → -16,559 | 827.79 → 817.60 | 106.26 → 129.19 |
| PicoRV32 balanced, 400 ps | -169.36 → -168.11 | -21,464 → -21,287 | 1,020.40 → 1,020.51 | 24.80 → 25.02 |

* **PicoRV32 at 400 ps.** The native unshared cover improved 209 of 241
  previously failing endpoints. All 32 losses stayed outside the critical
  band. It won the experiment, gaining 24.19 ps WNS and 4,796 ps TNS after
  local edits, recovering the previous build's timing. The balanced run
  kept the base and gained 1.25 ps from local edits. Both mapped comparisons
  against the traced controls were proven in full by `lhd lec`.
* **Rocket at 800 ps.** The balance cover improved 587 of 588 late
  endpoints. The remaining divider endpoint went from −24.345 to −25.703 ps,
  comfortably above the frozen −95.028 ps threshold. Accepting it improved
  final WNS by 11.83 ps and TNS by 4,550 ps. The earlier flattened
  result was still faster but had the endpoint comparison issue above.
  Mapped equivalence on the 800 ps experiment was inconclusive.
  The second run proved 178 of 183 definitions before the formal work
  budget ran out. The top-level verdict was `timeout-budget`.
* **Minion and BOOM.** Minion emitted identical Verilog. BOOM accepted one
  extra cross-color edit. It improved internal WNS by 0.01794 ps and
  TNS by 94.25 ps. Final STA gained 0.01770 ps and 94.125 ps respectively.
  The WNS change is too small to claim a physical improvement. BOOM
  mapped equivalence remained inconclusive at the 125 s wall limit.

## Setup and limits

* LiveHD `57924ad6a` and the working changes. SHA-256 prefixes were
  `dccf9d4fc6a18bf7` before, `f9194a2427bbc43e` after,
  `26cd1df8bc6ab61d` for the band trace and `8c276dcc24bd8e83` for
  the 40 ps experiment. These pinned binaries predate subsequent
  concurrent changes to the USYN profile count. Use `pass.usyn.tmap_trials=2`
  to reproduce the earlier native profile comparison on a newer checkout.
* lhdsuite `1fbeee2`. Use the [file lists, defines and six nine-input
  masters](lhdsuite_asap7.md#method) with the same experimental ASAP7
  RVT FF Liberty `044efdec00038447`. PicoRV32 uses `picorv32.v` and
  `picorv32_top.v`, top `picorv32_top` and `-Dassert(assert_expr)=`.
  Use each design's `synth/constraint.sdc`. Only the period changes
  for the stress tests.
* Fresh workdirs, optimized lhd, `--stats`, result JSON and Verilog
  emission. Each option below is passed with `--set`. No placement,
  routing, explicit area cap or replay. Native means USYN plus native
  technology mapping followed by BSYN. The direct balanced seed also
  uses native mapping. The native generator runs in timing mode.

```
synth.mapper=bsyn  pass.usyn.tmap=native  synth.backsynth.seed=native
synth.backsynth.replay=off  synth.backsynth.virtual_buffers=true
synth.memory=sram  synth.memory.max_bits=257  synth.fanout.audit=true
synth.tech_node_nm=7  synth.liberty=LIB  synth.sdc=SDC
lhd.jobs=6  lhd.incremental=false
```

The headline numbers use final unplaced STA. Per-trial values come from
BSYN's common area scale. Projected standard area includes estimated
virtual buffers once and excludes SRAM. Only compare WNS and TNS across
matching constraints and endpoint populations.

## Removing the population cutoffs

The production change after the CPU comparison removes both population
checks for unplaced BSYN pricing. A failing sized baseline with an open
recipe and sufficient calls can try it at any size. The explicit
`synth.backsynth.max_area` limit still applies to new candidates. A single
region or explicit `synth.flatten` still suppresses flat alternatives.
The 100,000 and 20,000 instance cutoffs remain for flows that use only
the design sizer to choose a cover. Neither cutoff applied to generator
selection or local edits.

The following independent scratch designs exercise the actual CLI above
the old cutoffs. They use ASAP7 as above, one 10 ps clock, zero I/O delay,
and the native seed. The comparison uses the pinned after build and the
updated optimized binary `39baedbfa3851654` with concurrent workspace
edits. These checks establish eligibility. They do not isolate runtime.

| Circuit | Timed combinational instances | Call budget | Old cover calls | New cover calls | New result |
| --- | ---: | ---: | ---: | ---: | --- |
| 160 feedback lanes | 266,400 | 8 | 0 | 3 | Unshared tied, base kept |
| 256 wide I/O lanes | 227,840 | 8 | 0 | 3 | Unshared tied, base kept |
| 16 feedback lanes | 26,640 | 10 | — | 5 | Flat tried, rejected on TNS |

Each feedback lane updates two 128-bit registers with rotated sums
`s <= {s[126:0],a} + {t[0],t[127:1]}` and
`t <= {t[126:0],b} + {s[0],s[127:1]}`, with single-bit inputs and
output `(^s) ^ (^t)`. Each wide lane uses 64-bit inputs and registers
`s <= a + (b ^ y)` and `y <= s + (a ^ {b[15:0],b[63:16]})`, with
output y. Instance inputs and outputs use disjoint top-level lanes.
The full four-CPU comparison has not been repeated with unrestricted
cover eligibility. Each additional recipe can cost another complete map
and sizing pass, including a multiplier retry where applicable.
