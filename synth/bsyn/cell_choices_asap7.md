# Timing-driven cell choices in BSYN

Enable the experiment with `--set synth.backsynth.cell_work=1000000`.
Zero is the default. The extra rounds run on the selected, sized and fanout-repaired
netlist, so they can also see logic produced by arithmetic generators. They need
an active backward search, at least one configured round and at least four
remaining timer calls. They skip placement, DEF timing and replay-only or recovery runs.

## How a path is chosen

A cell is never judged alone at the loads of the moment. What a form is worth
depends on its neighbours: the cell in front slows down with the capacitance
the form puts on it, and the form slows down with the load the cells behind
present. A choice that looks bad now can be the best one once the next stage
is resized, so no candidate is dropped by rank, by an area allowance or by a
count per window.

Each traced path is a chain of stages, launch first. A window replaces one to
three consecutive stages with an equivalent implementation on two or three
leaves. The index includes one gate and pairs of gates whose inputs can
overlap. For example, `!(a & b | !(a | b))` implements XOR with a NOR2 and
an AOI21. Every form of every window competes at every drive strength and pin
order, next to the present cell at every strength.

The selection walks the path once. At each stage it keeps every solution that
no other one beats in arrival at both ends of the load range its reader can
present, in output slew and in area. The path is chosen at its last stage,
where the load is known, and the choices of all its stages come back as one
plan. Only hard limits remove a candidate: the fanout cap of a net (a clock
net takes no new load, a reset net has its own cap) and the Liberty
`max_fanout` of a strength. A front wider than 24 solutions is thinned to
solutions that differ by more than a tolerance, and `merged_stages` counts the
stages where that happened.

The plan of a path is one transaction. A path offers the timer up to four
plans spread across its final front of area against arrival, and up to eight
changes of a single window on their own. A proposed batch must survive timing
on the design, including the existing endpoint setup and hold checks. It must
keep or improve maximum endpoint arrival, WNS, TNS, cell area and electrical
violation count, and pass the fanout check. The search preserves distribution
buffers and uses the wire scale of final STA.

The rounds repeat on the new netlist until no path gains (`stop` is
`converged`). Three ceilings bound the time: 64 rounds (`rounds`), the timer
call limit shared with the main search (`calls`) and the work budget, which
charges one credit per window looked at (`work`). A budget below the cost of
the index searches nothing. `interrupted` counts paths whose selection ended
on the budget: such a path changes nothing.

Counters and before/after timing appear under `qor.bsyn.cell_choices`:
`rounds`, `stop`, `paths`, `windows`, `candidates` (solutions priced),
`plans`, `commits`, `two_cell` (committed two-gate plans, including
replacements of existing pairs) and `pin_swaps` (single-cell edits that keep
the master).

## Results

[Per-design baseline and trial](cell_choices_asap7.csv) include the final
native STA results, synthesis wall time, search counters and equivalence verdict.
Delays, WNS and TNS are in ps. Area uses the Liberty units. `gain_pct` is
100 × (baseline maximum delay / trial maximum delay − 1). WNS uses endpoint
requirements, so it can improve even when maximum delay stays unchanged.
Hold WNS and electrical violation counts come from the cell search's own
before and after snapshots. The hold check protects the zero floor for passing
endpoints and the existing slack for failing ones.

All 22 pairs passed full, unbounded mapped-to-mapped LEC with zero trusted
definitions and no ignored memories. Maximum delay fell and setup WNS improved
in every pair. Area fell on 18 and tied on four. TNS held steady or improved.
The trial's maximum delay and WNS matched the published report within
0.001 ps in every case.

| Design | Maximum delay (ps) | Setup WNS (ps) | Liberty area | Synthesis (s) | Extra rounds (s) |
| --- | ---: | ---: | ---: | ---: | ---: |
| PicoRV32 | 896.60 → 881.79 | +95.88 → +104.55 | 1308.45 → 1307.91 | 12.08 → 13.87 | 1.40 |
| RocketTile, design sizing off | 1409.70 → 1353.55 | −415.68 → −378.41 | 111219.49 → 111218.82 | 48.23 → 62.45 | 13.59 |

The existing electrical violation counts of 25 on PicoRV32 and 325 on
RocketTile were unchanged. Three small designs had negative hold slack
in both runs. Neither CPU had negative hold slack.

On the 20 lhdtrack designs the geometric mean of trial/baseline was 0.9739
for maximum delay and 0.9864 for area. Maximum delay fell and WNS improved on
all 20. The largest gains were `br_shift_rotate` (11.8%), `xls_add64` (6.8%),
`mul` (6.4%) and `add_mul_uns` (6.1%). The smallest was `br_counter` (0.2%).
Eight improved TNS, with the rest unchanged. The ECC decoder went from −0.345
to +11.970 ps WNS. Seven designs still missed setup. Area fell on 16 and tied
on four within 0.000001. Cell count increased on 15 designs.

Summed synthesis times were 76.36 s and 104.82 s. The extra rounds took
27.16 s summed across the 20 cases, two thirds of it on `add_mul_uns`, `fma`
and `carry_save_select`. The
rounds price many more solutions than a ranked search: 55.8 million across the
22 designs, on 3645 traced paths. Nineteen designs ended because no path
gained, after two to 22 rounds. `fma`, `carry_save_compare` and
`xls_overflow_detect` ended on the shared timer call limit after 22, 16 and 19
rounds. No selection was interrupted, and the largest work spent was 131337
of the 1000000 credits. The 1672 accepted edits on the 20 designs included
362 two-cell plans and 755 pin swaps.

The reported maximum-delay path on PicoRV32 kept the same number of stages.
Strength moved along it: one segment changed from
`NOR2x2 NAND2x2 NOR2xp33` to `NOR2xp33 NAND2xp5 NOR2xp33`, the `OR2x4` behind
it became an `OR2x2` and an `OAI22xp33` in front became an `OAI22xp5`. Smaller
cells in the middle unload their drivers by more than they lose themselves.
On `mul`, the reported path kept ten stages while its `MAJIxp5` and the last
`XNOR2xp5` gave way to an `XOR2xp5` and an `OAI21xp5`, and delay fell from
381.54 to 358.71 ps. Path membership can change. These examples support
choosing the cells of a path together and give little reason to penalize an
entire gate family.

## Measurement procedure

This is an engineering panel using mapped STA, without placement, routing
or an external timing judge. Both sides used the same optimized binary and
fresh workdirs. The lhdtrack designs and PicoRV32 ran with up to four
synthesis processes in flight, and the Rocket pair ran alone. Single-run wall
times include contention.

* LiveHD base `9af8067f66ba61e19cdd4099b9695c80a3dbfda0` with the local
  changes that introduce the path-wide selection. Binary SHA-256
  `4d6909e57435f40ed10736aa6d1bba522fb7ac0f87ad33c4af613a90a0ba1b43`.
* lhdtrack `62e07b38b354807505c46a6b1ce3f3b7176098b6`. Use each listed
  test’s design.toml top, verilog/filelist.f and constraints/asap7.sdc (400 ps).
* lhdsuite `3506e98e8d81aee04667913a1b5c913642a0f12a`. Use
  picorv32_top and RocketTile with each design’s verilog/filelist.f and
  synth/constraint.sdc (1000 ps).
* Merge ASAP7 RVT TT NLDM AO, INVBUF, OA, SIMPLE and SEQ in that order
  with lhdtrack's merge_liberty.py. Merged Liberty SHA-256
  `01c72c559a01128db5a83134d28bd5b7c8e411851488599fc3417bf849d0d1a7`.

Run `lhd synth --reader slang --top TOP --emit-dir lg:netlist --workdir W
--result-json synth.json --stats` with the following settings, each passed
using `--set`. End with `-- -F FILELIST -DSYNTHESIS -DBR_PPA_SYNTHESIS`.

```text
synth.mapper=bsyn
synth.liberty=LIBERTY
synth.delay=PERIOD_PS
synth.sdc=SDC
pass.satopt=true
lhd.incremental=false
pass.usyn.tmap=native
synth.backsynth.seed=balanced
synth.tech_node_nm=7
synth.wire_rc=auto
synth.io_load=auto
lhd.jobs=4
```

Add `synth.design_size=false` on both Rocket runs for fast iteration. Rocket
with design sizing on takes tens of minutes per side, and that pair was not
run: the extra rounds remain unverified after normal Rocket sizing.
Add `synth.backsynth.cell_work=1000000` on the trial side only.
Read `qor.sta.designs[0]` and `synthesis_invocation.wall_ms` from the result.
Generate cell models with `lhd pass liberty gensim` on the merged library
and compare each pair of mapped netlists with `lhd lec` using those models
and `formal.effort=proof`. This checks equivalence to the mapped control.
