# Choosing BOOM's multiplier before backward window search

This records the original electrical veto. The [virtual buffering follow-up](virtual_buffers_asap7.md) evaluates its removal.

The isolated multiplier benefits from choosing carry-save (CSA). On the
full tile, the same local change improves worst setup slack by 693 ps
before window search, but fails the design-wide acceptance checks.
The opt-in trial therefore keeps TDM on the tile. For the best measured
tile WNS, an explicit design-wide `synth.multiplier=csa` is still useful.
That setting changes other logic and carries three extra electrical
violations in the seed.

## Separate the generator from later edits

All slack values are in ps. Seed and edited columns use the BSYN timer.
The final report rebinds the emitted graph at its own area. Area below
is standard-cell area in µm² after edits. Wall time includes synthesis,
timing and Verilog emission. The [measurements](generator_asap7.csv)
also include timing coverage, total area with SRAM, cell counts,
the decision log and SHA-256 of each emitted netlist.

| Design | Multiplier | Seed WNS | Edited WNS | Final WNS | Final TNS | Area | Wall s |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| PipelinedMultiplier | auto | −864.80 | −864.18 | −864.18 | −31,451 | 3,417.14 | 196.11 |
| PipelinedMultiplier | TDM | −864.80 | −864.18 | −864.18 | −31,451 | 3,417.14 | 170.20 |
| PipelinedMultiplier | CSA | +89.27 | +93.43 | +93.43 | 0 | 3,289.74 | 23.78 |
| PipelinedMultiplier | auto + timing | +89.27 | +93.43 | +93.43 | 0 | 3,289.74 | 61.39 |
| BoomTile | auto | −953.05 | −917.20 | −917.20 | −142,213 | 52,375.89 | 479.65 |
| BoomTile | TDM | −953.05 | −917.20 | −917.20 | −142,213 | 52,375.89 | 518.33 |
| BoomTile | CSA | −237.72 | −218.32 | −218.32 | −26,120 | 51,794.06 | 514.53 |
| BoomTile | auto + timing | −953.05 | −917.20 | −917.20 | −142,213 | 52,375.89 | 678.90 |

* **Isolated.** Generator selection recovered 954.08 ps. Three later
  edits recovered 4.16 ps. The auto + timing result matched forced CSA
  byte for byte. The generator comparison took 6.49 s. Meeting setup
  at the seed also avoided the remaining cover trials. The original
  failing seed tried four covers. All 325 endpoints were timed.
* **Tile.** The requested definition was `BoomTile__a_4dcaa2fb336038e2`.
  Changing only this product gave WNS −260.19, TNS −56,093 and area
  51,948.26 before any window edit. The incumbent had WNS −953.05,
  TNS −142,268 and area 52,375.63. Both had 1,746 electrical violations
  and zero over-limit fanout nets. The rejected candidate is excluded
  from the published QoR. Both the ordinary automatic result and the
  rollback matched pinned TDM byte for byte. Two window edits recovered
  35.85 ps. The tile timed 61,079 of 61,170 endpoints.
* **Work.** The tile generator phase took 85.50 s, nested in USYN. On
  the retry 2,307 of 2,314 mapping regions hit the cache. One miss outside
  the requested definition rebuilt 169,929 gates in 15.61 s. The whole
  design still passes through preparation, cache validation, fanout
  repair, sizing and timing. The wall-time difference also includes
  machine contention. Forcing CSA globally changed the large region
  as well, from 169,929 to 168,015 mapped gates on the first recipe.

## Why the tile kept TDM

The diagnostic repeat found zero missing endpoint names and zero
setup or hold floor losses. Total electrical excess rose from 1525.24297
to 1525.24734. The increase of 0.00437 exceeds the 0.000001 allowance
in [the BSYN guard](backtiming.cpp). A constant violation count can
hide more severe violations. This check alone is sufficient to veto
the candidate. It is independent of the optional hard area cap.

The [timer](../../pass/timing/engine.cpp) sums positive fractional
overruns of pin transition, driver capacitance and constrained fanout.
The units are dimensionless. The difference does not identify a
specific pin or prove that there is just one offender. A tolerance
proportional to whole-chip excess would give a poor design more license
to degrade, and would change the acceptance policy.

The next experiment should record the two per-pin excess lists, compare
stable loads and isolate new or worsened drivers. Try a bounded drive
strength change or fanout repair there. Publish the combined candidate
only if a full rebind recovers the excess and preserves every other guard.
Also measure the cost of reusing the large unaffected body directly.

## Method and evidence

Used LiveHD `939ca7360` plus working-tree changes, lhdsuite `1fbeee2`,
the [six-master ASAP7 Liberty](lhdsuite_asap7.md#method) and BOOM's
1,000 ps constraint file for both tops. The isolated source was
`boom4/exe/verilog/PipelinedMultiplier.sv`. The tile used the ordered
`boom4/verilog/filelist.f` sources. Each cold run used a separate empty
workdir, `-DSYNTHESIS`, `--stats`, the default covers, no area cap, no
placement or routing, and these common settings.

```
--set synth.mapper=bsyn --set synth.backsynth.seed=native --set pass.usyn.tmap=native
--set synth.memory=sram --set synth.memory.max_bits=257
--set synth.tech_node_nm=7 --set synth.fanout.audit=true
--set lhd.jobs=6 --set lhd.incremental=true --set synth.backsynth.replay=off
```

Set the same `synth.liberty` and `synth.sdc` for every run. To select
the historical tree mode today, set `synth.backsynth.virtual_buffers=false`.
The controls vary `synth.multiplier=auto|tdm|csa` with
`synth.backsynth.generator=off`. The timing rows use
`synth.backsynth.generator=timing` with auto. The table uses optimized
control binary `b593fc2b8d6f8ae7` and prototype `ee078bae4fbdab6e`.
The diagnostic repeat used `c7b28baaeaf61820`, which also excludes launch
flops from stage counts and charges the retry against remaining work.
The full-tile path count changed from 130 to 129 with the same request.
Both repeats reproduced the corresponding Verilog hash and timing. The
tile took 666.03 s (71.39 s in generator selection) and the isolated
case took 61.09 s (6.10 s in selection).
Later changes to the CLI and native trial report were checked by the
small regression. Jobs overlapped. All comparisons use the same unplaced 7 nm RC proxy.

The [end-to-end regression](generator_smoke.py) uses only LiveHD inputs.
It covers CLI and Pyrope pins, automatic selection, the area cap, loose
timing, warm replay and unbounded RTL-to-mapped LEC on small products.
The [arithmetic tests](../../pass/synth/arith_test.cpp) compare both
implementations with integer multiplication for every input combination
at widths 1 through 5, independent signedness and four output widths,
plus random cases through 64 bits. The local Lean study
`synth/formal/Multiplier.lean` proves that any sequence of the modeled
compression, addition, permutation and high-carry discard steps preserves
the product modulo the result width. The model admits independent input
widths and signedness. A proof connecting the C++ implementation to those
steps and cross-generator LEC on the full BOOM multiplier remain open.
