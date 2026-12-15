# BOOM with virtual data buffers

The [original BOOM study](generator_asap7.md) rejected a local multiplier
change because aggregate electrical excess grew by 0.00437. Removing that
veto let the ordinary flow improve final BoomTile WNS from −917.20 to
−250.75 ps. With virtual buffers, the same local request fails a different
check. Nineteen already late endpoints lose up to 0.25281 ps. No
passing endpoint fails. That small loss blocks a 653.24 ps WNS gain.

## Cold runs

WNS and TNS are in ps. The seed is the design retained after generator
selection, before backward edits. Final timing comes from a fresh STA of
the emitted graph. Area is standard-cell area in µm² after edits, including
estimated buffers once and excluding SRAM. Wall time includes Verilog
emission. The [CSV](virtual_buffers_asap7.csv) also records time by phase,
coverage, buffer counts, area with SRAM, the decision and netlist hashes.

| Top | Trees | Multiplier | Seed WNS | Final WNS | Final TNS | Area | Wall s |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| PipelinedMultiplier | ordinary | auto + timing | +89.27 | +93.43 | 0 | 3,289.74 | 63.45 |
| PipelinedMultiplier | virtual | auto | −882.13 | −854.22 | −30,854 | 3,425.13 | 132.58 |
| PipelinedMultiplier | virtual | TDM | −882.13 | −854.22 | −30,854 | 3,425.13 | 141.16 |
| PipelinedMultiplier | virtual | CSA | +14.04 | +33.00 | 0 | 3,334.01 | 25.14 |
| PipelinedMultiplier | virtual | auto + timing | +14.04 | +33.00 | 0 | 3,334.01 | 51.30 |
| BoomTile | ordinary | auto + timing | −260.19 | −250.75 | −49,053 | 51,948.32 | 767.29 |
| BoomTile | virtual | auto | −962.17 | −927.06 | −261,353 | 56,595.67 | 494.98 |
| BoomTile | virtual | TDM | −962.17 | −927.06 | −261,353 | 56,595.67 | 488.34 |
| BoomTile | virtual | CSA | −220.28 | −219.63 | −129,735 | 56,005.44 | 473.60 |
| BoomTile | virtual | auto + timing | −962.17 | −927.06 | −261,353 | 56,595.67 | 617.51 |

Use rows with the same tree model to compare multiplier choices. Both
models use the same unplaced wire proxy. The ordinary flow times emitted
trees. The virtual flow retains the original consumers and estimates
branching, strength and delay. Switching the model changes both what the
mapper chooses and how it is scored.

## What changed the choice

* **Ordinary trees.** The local change in `BoomTile__a_4dcaa2fb336038e2`
  improved seed WNS from −953.05 to −260.19 ps with 1,746 electrical
  violations on each side. Two backward edits recovered another 9.43 ps.
  The generator comparison took 86.67 s. On the isolated multiplier the
  final netlist matched the [earlier CSA result](generator_asap7.csv).
* **Virtual trees, isolated.** CSA gained 896.16 ps at the seed. Three
  window edits recovered another 18.96 ps. Automatic timing selection and
  pinned CSA produced identical Verilog. All 325 endpoints were timed.
* **Virtual trees, tile.** The requested local change improved WNS from
  −962.17 to −308.94 ps and TNS from −261,481 to −153,534 ps. Projected
  area fell from 56,595.26 to 56,161.44 µm², so no growth penalty applied.
  Both sides had 278 electrical violations, 12.65355 aggregate excess to
  five decimals and zero over-limit physical nets. The comparison found
  no missing endpoints and no hold losses. It rejected the change on
  setup. The 69.19 s generator comparison therefore left the same
  Verilog as automatic synthesis without a retry and forced TDM.
* **Global CSA** changes other multipliers as well. With virtual trees
  it recovered 707.42 ps of final WNS relative to TDM and saved
  590.23 µm² of projected area. The critical endpoint moved from the
  multiplier to a branch predictor SRAM address register. Each tile
  run timed 61,079 of 61,170 endpoints. No tile met the 1,000 ps target.

## What blocked local CSA

A diagnostic repeat with binary `e165e11eaaaf4e02`, `synth.covers=false`
and `synth.backsynth.rounds=0` reproduced the virtual tile decision and
both seed scores. It took 391.11 s including 56.88 s in the generator.
The largest floor loss was 0.25281 ps at `lsu.REG_1:D`. All 19 losses
were at previously failing endpoints. The decision uses a 0.0001 ps
comparison tolerance. The existing spacing control grants no allowance
for a shrinking design.

The next experiment should protect all passing endpoints and hold
floors, then compare the current rule with a small **cumulative** setup
allowance for already late endpoints. Check both the initial design
and the incumbent so repeated edits cannot spend the allowance again.
Require WNS improvement, nondecreasing TNS and unchanged coverage. A
0.3 ps allowance would clear the observed setup shortfalls in this
one comparison. It has not been applied or validated on other designs.

## Buffer accounting and physical validation

On BoomTile the virtual TDM result emitted 362,765 cells. The timer
estimated 51,857 buffers across 6,741 nets, adding 6,758.54 µm² to
49,837.12 µm² of standard cells. Global CSA estimated 50,741 buffers
across 6,608 nets. Neither netlist contained identity buffers in the
mapped fanout audit. The TDM graph still had a data driver with 2,065
readers against a limit of 16 and a reset driver with 2,339 against 18.
The limit controls modeled branching. It does not truncate the sink list.

The [handoff regression](virtual_buffer_smoke.py) proves a small mapped
design against RTL, switches representations in one workdir and checks
warm replay. With Sky130 and a cap of four, synthesis estimated 22
buffers for two trees. The global router realized 14 with zero remaining
fanout violations. Each stage has different geometry information. This
check gives no calibration factor for BOOM. A useful next measurement
is the change in the same endpoints' slack from the balanced estimate
to placement and global-route realization, with SRAM timing enabled.

## Reproduction

Used LiveHD `939ca7360` plus working changes, lhdsuite `1fbeee2`, and
the [six nine-input ASAP7 masters](lhdsuite_asap7.md#method) in Liberty
`044efdec00038447` (SHA-256 prefix). Use the [earlier inputs and
settings](generator_asap7.md#method-and-evidence) for both tops.
In particular, use BOOM's SDC, memory threshold 257, six jobs per
invocation, fresh workdirs, default covers, 7 nm unplaced RC, no area
cap, no placement or routing. Each row used these mapper options.

```
--set synth.mapper=bsyn --set synth.backsynth.seed=native --set pass.usyn.tmap=native
--set synth.backsynth.replay=off --set synth.fanout.audit=true
```

BSYN now defaults to `virtual_buffers=true` and `generator=timing`.
For ordinary rows set `--set synth.backsynth.virtual_buffers=false`.
For rows without the timing retry set `--set synth.backsynth.generator=off`. Pin
a global choice with `--set synth.multiplier=tdm` or
`--set synth.multiplier=csa`. Runs overlapped, so the wall times
include contention. The two optimized binaries isolate electrical
acceptance alone (`086b58d09da0f5f6`) and the combined virtual flow
(`b083d1c3b649dfbf`). The sweep predates the extra virtual cache tag,
the direct-input audit correction and extended rejection diagnostics.
No BOOM placement, routing or cross-generator equivalence proof was
performed in this experiment.
