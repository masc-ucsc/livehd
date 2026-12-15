# Trading slack in BSYN on ASAP7

The first question is whether *already late* endpoints can give up slack
when WNS and TNS both improve. A separate experiment tests narrowly
bounded *new* failures. Neither experiment spends WNS or presumes that
placement can eliminate a wire delay.

## Current option and direct architecture selection

Use `--set synth.backsynth.critical_band_percent=5` to test a band
of 5% of each reference endpoint's setup budget. The default is zero.
This example protects 5% of the launch-to-capture interval above WNS.
A half-cycle capture gets half the width of a full-cycle capture on
the same clock. Unknown budgets keep the ordinary guard. The timer
chooses the budget of the limiting launch group and transition.
The thresholds below are experimental, including the example percentage.

The [architecture and percentage runs](critical_band_choices.csv)
record both the controls and alternatives. The 1,000 ps direct Rocket
runs below used identical timing settings, `seed=balanced`, the original
80-call budget, no area limit and `synth.covers=false` to isolate the
generator choices. Only the multiplier changes within each row.
These runs used optimized build `2615dfc1cda0111b` (repaired).

| Rocket, array → TDM | WNS ps | TNS ps | Standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| RCA | -1646.97 → 75.56 | -26,084 → 0 | 3,468.30 → 3,247.01 | 122.2 → 62.6 |
| Automatic carries | -1884.87 → 69.32 | -28,296 → 0 | 3,428.66 → 3,199.96 | 115.9 → 62.8 |

With automatic carries and covers enabled at 1,000 ps, the old direct
path produced −1,885.26 ps WNS in 166.0 s. The new direct path gave
+69.32 ps in 61.4 s. Its emitted Verilog matched the pinned TDM run.
The direct path now shares the width-dependent carry choices with USYN,
starts products with TDM and supports a critical CSA retry. Neither
Rocket win requires an accepted CSA retry. The old array-to-TDM mapped
Rocket proof timed out at 600 s. The small direct regression exercises
an accepted CSA retry and proves its output against RTL.

### Same percentage at two clocks

These runs used optimized build `defc79ec07c99118` (scaled), automatic
covers, a cold workdir per run and the same STA settings in each pair.
Arrows compare zero with 5%. The full-cycle band is 40 ps for Rocket at
800 ps and 20 ps for PicoRV32 at 400 ps. The native rows use one or two
USYN mapping profiles. Balanced is direct BSYN. All rows report final
unplaced timing, including local edits. Wall times include contention
with other experiments.

| Design and seed | WNS ps | TNS ps | Standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| Rocket balanced | -102.21 → -82.32 | -37,736 → -27,927 | 3,211.83 → 3,214.13 | 98.5 → 76.9 |
| Rocket native ×1 | -78.63 → -78.63 | -29,526 → -29,526 | 2,938.51 → 2,938.51 | 224.3 → 147.9 |
| Rocket native ×2 | -95.47 → -83.64 | -33,213 → -28,663 | 2,951.30 → 2,947.67 | 305.0 → 872.2 |
| PicoRV32 balanced | -169.36 → -168.11 | -21,464 → -21,287 | 1,020.40 → 1,020.51 | 39.5 → 42.1 |
| PicoRV32 native ×1 | -131.90 → -131.90 | -19,022 → -19,022 | 829.67 → 829.67 | 111.3 → 77.9 |
| PicoRV32 native ×2 | -148.28 → -124.09 | -21,355 → -16,559 | 827.79 → 817.60 | 105.5 → 83.0 |

The 800 ps direct Rocket trial chose reverse shift stages. Its sized
cover improved WNS from −123.20 to −100.55 ps. The original guard
rejected it when `core.ex_ctrl_alu_fn[0]:D` moved from −39.10 to
−43.24 ps. The percentage rule allowed that change and the final
direct WNS improved by 19.89 ps. The native one-profile run still
had better WNS and lower area. The two direct PicoRV32 runs reproduced
their earlier Verilog despite the extra shift trial.

The 5% runs emitted byte-identical mapped Verilog to the corresponding
fixed-width 40 ps runs on both CPUs. For the direct rows, compare with
the repaired build. For the native rows, compare with the historical
experiment below. The two-profile improvements repeated, and single
native trials still matched the disabled controls. The two-profile Rocket
wall time includes a long gap in host activity. Do not infer algorithmic
cost from that one comparison.

The two scaled direct Rocket graphs passed full mapped equivalence in
116 s. For the physical check, the corresponding repaired-build Verilog
files were placed independently at 30% requested utilization with seed 1
using the procedure below. Both were legal, converged and fully timed.
WNS improved from −986.98 to −904.64 ps, but TNS fell from −557,696
to −597,005 ps. Total HPWL rose from 280,744 to 320,628 µm. Wall times
were 1,219 and 1,229 s respectively. This single pair points to a WNS
versus TNS trade after placement. It does not justify relaxing the
default.

## Historical fixed-width experiment

Start from the [earlier suite setup](cover_asap7.md#setup-and-limits).
Use one of the following groups of `--set` options. The first is the
main comparison. The second reproduces the earlier two-profile study.
The third tests the direct balanced path.

```
synth.mapper=bsyn pass.usyn.tmap=native synth.backsynth.seed=native pass.usyn.tmap_trials=1
synth.mapper=bsyn pass.usyn.tmap=native synth.backsynth.seed=native pass.usyn.tmap_trials=2
synth.mapper=bsyn pass.usyn.tmap=native synth.backsynth.seed=balanced
```

The native seed uses USYN synthesis and native mapping before BSYN.
The balanced seed uses the direct blast and XAG balancing before native
mapping and BSYN. The selected *cover* can change after that. For
example, Rocket's `balance` cover in the two-profile run began with
`seed=native`. It differs from starting the whole run with `seed=balanced`.

The following data predates both the automatic direct architecture
changes and the percentage option. The pinned experimental binary
compared zero against a fixed 40 ps band across all clocks. The
production option uses percentages only.
For each reference freeze the edge at WNS + 40 ps. Grant extra slack
only to endpoints between that edge and zero. They may give up slack
down to the edge when both WNS and TNS strictly improve. Preserve the
ordinary spacing allowance. Check the initial and incumbent designs
separately, including the hold, area, fanout and coverage guards.
Strict mode disables the experiment. See the [option description](README.md#trading-slack-outside-the-critical-band).

## Historical unplaced timing

Arrows run from band disabled to 40 ps. Timing uses the same unplaced
STA and virtual buffers in both runs. Area includes projected standard
cells and virtual buffers, excludes SRAM and has no explicit cap.
Wall times are seconds per cold invocation. Concurrent jobs and builds
make the timings indicative. The [run data](critical_band_asap7.csv)
also includes cover decisions, search scores, cell counts, timing
coverage, trial counts and emitted Verilog hashes.

### Suite clocks, native seed, one mapping trial, 1,000 ps

| Design | WNS ps | TNS ps | Standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| Minion | -176.53 → -176.53 | -134,819 → -134,819 | 60,826.94 → 60,826.94 | 3,155.3 → 3,254.2 |
| BOOM | -909.12 → -912.60 | -294,657 → -294,878 | 54,842.17 → 54,841.85 | 5,590.6 → 5,745.4 |
| Rocket | 99.05 → 99.05 | 0 → 0 | 2,922.07 → 2,922.07 | 32.1 → 42.1 |
| PicoRV32 | 344.53 → 344.53 | 0 → 0 | 821.63 → 821.63 | 14.6 → 18.9 |

Rocket and PicoRV32 met timing at this clock in both runs. Minion
kept the original cover and produced identical mapped Verilog in both
runs. It has partial timing coverage with 51,985 of 56,800 endpoints
timed, 740 unresolved sinks, three unsupported items and 1,015 loop
cuts. Its balance candidate reached −166.06 ps WNS and −107,139 ps
TNS, but failed the fanout or coverage check. Flattening changed
the endpoint count.

Both BOOM runs kept the same −915.63 ps starting cover. Even with the
band, the unshared alternative moved an SRAM write input from +67.36
to −3.40 ps, and prefix moved an FMA endpoint from +66.82 to −33.27 ps.
The flattened alternative changed endpoint counts. Both searches tried
53 edits. The control committed three using 78 calls, the band committed
two using 76 calls. Each improved its starting point, but the band
finished 3.48 ps worse in WNS and 221 ps worse in TNS than the control.
A locally acceptable trade does not guarantee a better final sequence.
Both searches exhausted their work budget. A useful control for future
experiments is to retain the ordinary search winner as a finalist.
The full BOOM comparison has no completed equivalence or placement
check. Both runs reported 61,079 timed endpoints out of 61,170, no
unresolved sinks and no loop cuts.

### Stress clocks

Rocket uses 800 ps and PicoRV32 uses 400 ps, preserving the original I/O
percentages. ×1 and ×2 refer to `pass.usyn.tmap_trials`. The balanced
rows map each seed once.

| Design | WNS ps | TNS ps | Standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| Rocket native ×1 | -78.63 → -78.63 | -29,526 → -29,526 | 2,938.51 → 2,938.51 | 172.9 → 181.3 |
| Rocket native ×2 | -95.47 → -83.64 | -33,213 → -28,663 | 2,951.30 → 2,947.67 | 300.8 → 316.8 |
| Rocket balanced | -2095.83 → -2095.83 | -131,145 → -131,145 | 3,437.60 → 3,437.60 | 112.1 → 142.5 |
| PicoRV32 native ×1 | -131.90 → -131.90 | -19,022 → -19,022 | 829.67 → 829.67 | 65.2 → 67.8 |
| PicoRV32 native ×2 | -148.28 → -124.09 | -21,355 → -16,559 | 827.79 → 817.60 | 91.1 → 95.3 |
| PicoRV32 balanced | -169.36 → -168.11 | -21,464 → -21,287 | 1,020.40 → 1,020.51 | 18.7 → 22.1 |

* With one native trial, 20, 40 and 80 ps each reproduced the
  corresponding zero-band Verilog for both designs. PicoRV32's
  unshared cover took `cpu.mem_do_prefetch:D` from +6.987 to −0.035 ps.
  Rocket's unshared cover took divider bit 61 from +14.975 to −5.151 ps.
  Both violated the passing-endpoint rule. Rocket's flattened cover
  changed the endpoint count.
* With two trials, the 40 ps rule selected `balance` on Rocket and
  `unshared` on PicoRV32. Rocket divider bit 65 gave up 1.358 ps,
  from −24.345 to −25.703 ps, far from the −95.028 ps edge. These runs
  reproduce the earlier gains. Rocket still had better final WNS with
  a single native trial. The engineering choice between one and two
  profiles matters more than a small adjustment of the band.
* Balanced PicoRV32 produced the same gain at 20 and 40 ps. At 80 ps
  the result matched the zero-band control. Balanced Rocket matched
  its own control at both 800 and 1,000 ps. At 1,000 ps WNS was
  −1,885.26 ps in both runs.

## Historical placement check

| Design | Utilization | Legal WNS ps | Δ WNS ps | Δ TNS ps | HPWL µm | Wall s |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| PicoRV32 native ×2 | 30% | -252.93 → -244.56 | +8.37 | +1,038 | 36,141 → 38,383 | 69.7 → 65.0 |
| PicoRV32 native ×2 | 35% | -266.82 → -245.62 | +21.20 | +1,859 | 37,735 → 37,212 | 63.1 → 64.2 |
| PicoRV32 native ×2 | 40% | -247.75 → -218.14 | +29.62 | +6,169 | 36,002 → 36,774 | 57.0 → 57.8 |
| PicoRV32 balanced | 30% | -324.38 → -292.89 | +31.49 | +9,081 | 39,987 → 39,843 | 52.5 → 55.8 |
| PicoRV32 balanced | 35% | -299.26 → -322.86 | -23.60 | -2,456 | 42,522 → 42,620 | 50.9 → 50.6 |
| PicoRV32 balanced | 40% | -346.40 → -320.70 | +25.70 | +3,419 | 40,201 → 40,238 | 47.3 → 57.0 |
| Rocket native ×2 | 30% | -787.77 → -956.10 | -168.33 | -97,974 | 281,614 → 253,423 | 608.1 → 602.4 |
| Rocket native ×2 | 35% | -610.43 → -884.34 | -273.91 | -107,873 | 247,825 → 252,747 | 704.2 → 767.1 |
| Rocket native ×2 | 40% | -552.49 → -604.90 | -52.42 | +7,751 | 219,160 → 233,175 | 741.6 → 765.7 |

Each row compares a pair of independently placed mapped graphs at the
same requested utilization. Positive changes improve slack. The
[placement data](critical_band_placed.csv) includes coverage, legal
status, estimated wirelength, physical cell area, timing model and runtime.
No detailed routing or extracted parasitics were used.

The two-profile native PicoRV32 win survived at all three densities.
The balanced PicoRV32 gain reversed at 35%. The PicoRV32 runs legalized
despite incomplete global placement convergence.

Rocket's 11.83 ps synthesis gain reversed at all three densities. At 30%
the worst path changed from a frontend queue to the fragmenter. The sum
of timing increments between adjacent pins on different instances on
the worst path rose from about 290 to 812 ps even while total HPWL fell.
At 35%, both worst paths involved the queue and the corresponding sum
rose from about 160 to 394 ps. The increments are timing estimates. Keep the trade opt-in. Recheck the finalists with placement feedback
before committing to an alternative based on a small predicted gain.

## A separate budget for new failures

This scratch-only variant also allows a passing endpoint to become
slightly late, outside the frozen band. For each comparison, sum the
negative slack magnitudes of **all** newly failing endpoints. Cap that
sum at the smaller of 2.5 ps and 1% of the WNS improvement. The 2.5 ps
ceiling probes the observed 2.20 ps maximum floor loss in BOOM's
generator comparison. It is a sensitivity test with no RC calibration.
Apply the same checks against both references. The calculations use
actual trial slack with no timing discount.

The arrows below start at the normal 40 ps band. BOOM disables
`synth.covers` on both sides to isolate the generator and local edits
at 1,000 ps. Rocket and PicoRV32 keep automatic covers and the stress
clocks above. All use the single-profile native seed.

| Design | WNS ps | TNS ps | Standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| PicoRV32 native ×1 | -131.90 → -103.35 | -19,022 → -12,102 | 829.67 → 812.86 | 67.8 → 106.9 |
| Rocket native ×1 | -78.63 → -78.63 | -29,526 → -29,526 | 2,938.51 → 2,938.51 | 181.3 → 245.8 |
| BOOM native ×1 | -909.12 → -331.54 | -294,657 → -198,144 | 54,842.04 → 54,462.77 | 1,149.8 → 1,039.4 |

| Design | WNS ps | TNS ps | Standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| PicoRV32 native ×1 | -131.90 → -103.35 | -19,022 → -12,102 | 829.67 → 812.86 | 67.8 → 106.9 |
| Rocket native ×1 | -78.63 → -78.63 | -29,526 → -29,526 | 2,938.51 → 2,938.51 | 181.3 → 245.8 |
| BOOM native ×1 | -909.12 → -331.54 | -294,657 → -198,144 | 54,842.04 → 54,462.77 | 1,149.8 → 1,039.4 |_placed

| Design | WNS ps | TNS ps | Standard area µm² | Wall s |
| --- | ---: | ---: | ---: | ---: |
| PicoRV32 native ×1 | -131.90 → -103.35 | -19,022 → -12,102 | 829.67 → 812.86 | 67.8 → 106.9 |
| Rocket native ×1 | -78.63 → -78.63 | -29,526 → -29,526 | 2,938.51 → 2,938.51 | 181.3 → 245.8 |
| BOOM native ×1 | -909.12 → -331.54 | -294,657 → -198,144 | 54,842.04 → 54,462.77 | 1,149.8 → 1,039.4 |_analysis

## Reproduction and limits

* LiveHD `69505e4d7` plus the changes here. Pinned optimized lhd SHA-256
  prefixes are `f112fa1fb03cd4dd` (original), `d08c5028629956c2` (band),
  `ab30211d39490b11` (band with generator diagnostics using the same
  floor), and `2dcc5a45a61868b6` (new-failure probe). The CSV build field
  distinguishes these as control, experiment, final and debt. A zero
  width on the experiment binary also measures the ordinary policy.
  Synthesis used 80 timing calls, six jobs per design, automatic timing
  generator, replay off, fresh workdirs and no population cutoffs.
* lhdsuite `1fbeee2` and the [six nine-input masters](lhdsuite_asap7.md#method)
  in Liberty `044efdec00038447`. Use the same clocks for placement as
  synthesis. Reimport the selected graph with `synth.input_mapped=true`,
  `synth.place=true`, `synth.place.legalize=true`,
  `synth.place.legalize.multirow=true`,
  `synth.place.policy.no_resynthesis=true`, `synth.route=false`,
  `lhd.incremental=false` and `lhd.jobs=4`. Use the ORFS ASAP7
  `asap7_tech_1x_201209.lef`, `asap7sc7p5t_28_R_1x_220121a.lef`,
  `setRC.tcl`, `openRoad/make_tracks.tcl` and TIELOx1/TIEHIx1 RVT.
  Placement may resize and realize buffers. The post-placement area
  includes macros. A legalized result can still have an unconverged
  global placement objective.
* PicoRV32 used the mapped LGraph and generated SRAM model. Rocket
  LGraph reimport failed the bitwidth proof for the 31-entry register
  file. Both Rocket placements instead used the emitted mapped Verilog
  with `compile.slang.liberty_cells=true` and the run's generated SRAM
  Liberty and LEF files. Compare within each pair. The placement check
  uses the same utilization policy, allowing different die sizes.
* Use `lhd.seed=1` at 30%, 35% and 40% utilization. Extra seeds 2 and 3
  on the two PicoRV32 band pairs at 30% repeated the same scores.
  Count those as one observation. Placement timing is a proxy and
  these utilization sweeps do not estimate a probability of closure.
* Mapped-to-mapped `lhd lec` in proof mode with Liberty-generated models
  proved the changed balanced and two-profile PicoRV32 pairs, the
  one-profile PicoRV32 new-failure pair and the two-profile Rocket
  pair in full. Rocket used `formal.work_budget=900` and finished in
  402 seconds. The isolated BOOM multiplier proof timed out at 900 seconds.
  No placement result or equivalence claim is available for that change.
