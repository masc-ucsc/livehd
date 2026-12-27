# PicoRV32 on ASAP7 · RC prediction and sizing risk

In checkouts with the local report, open `repros/rc-histograms.html` and
select “PicoRV32 · original load study” to explore errors by fanout.

The largest remaining load surprises are long, single-sink nets.
On 386 of 7,242 such nets, the routed load reached at least twice
the estimate. Fanout spread (`synth.wire_spread=true`, a model since
replaced by `color`) cannot change those estimates.

## Which timing comparison to use

OpenSTA in OpenROAD read each SPEF with the same FF Liberty, 500 ps clock,
ideal clock network, 100 ps I/O delay and false reset path. All timing
entries below are in ps. The physical snapshots share the same 12,102 nets.
For the first two rows I ran the unplaced estimator on that exact mapped
graph without coordinates. This isolates RC error from cell and buffer edits.
All five runs found 35 unannotated drivers (32 IRQ inputs and three gate
outputs), zero partial annotations and zero missing SPEF net warnings.

| Estimate on identical cells | Setup WNS | Setup TNS | Hold WNS | Incident wire C (fF) | Unique explicit coupling (fF) |
|---|---:|---:|---:|---:|---:|
| Density | −76.25 | −2,974 | +33.18 | 3,118 | 0 |
| Density with `synth.wire_spread=true` | −107.80 | −5,288 | +33.83 | 7,735 | 0 |
| Placed Steiner trees | −104.08 | −5,530 | +33.76 | 8,119 | folded into ground |
| Global guides with corrected access C | −123.81 | −7,719 | +33.76 | 10,708 | 464 |
| Detailed tracks | −116.87 | −6,762 | +33.96 | 9,599 | 1,053 |

All five worst paths start at `cpu.latched_store` and end at
`cpu.mem_rdata_q[27]`. With propagated clocks DR gives −113.24 ps WNS.
Timing includes the 36 unrouted nets with their prior estimates. The
router stopped post-sizing on an incomplete route. LiveHD models parallel
neighbors one track away on the same layer, using the default 50% ground
and 25% per neighbor split. The DR reference is approximate. A calibrated
process extraction deck could change both ground and coupling.

**Actual synthesis handoff.** Before physical edits, the full flow has
12,332 nets, 3,096 fF and −440.65 ps WNS (−53,196 ps TNS). The worst
path goes from `cpu.cpu_state[0]` to `cpu.reg_next_pc[10]`.
The physical flow defers sizing and buffer realization. Standalone
synthesis with cover selection and sizing produces another design with
12,059 nets, 3,047 fF and −23.55 ps WNS (−105 ps TNS). The unplaced
handoff and DR share 9,831 unambiguous driver and sink sets after
normalizing generated wrapper names. On those, wire C totals 52.5% of
DR, with mean absolute errors of 0.220 fF and 72.8 Ω. Holding the DR pin
loads fixed, 407 nets reach twice the total load estimate and 331 of
these have one sink. This subset misses nets split by physical edits.

## Underprediction on the fixed graph

The comparison excludes all 36 no-wire nets, leaving 12,066 exact matches.
C is the sum of the ground and incident coupling capacitors on each net.
Summing that value over all nets counts each coupling twice. For cell
load, add the same Liberty input pin capacitances to both estimates,
with no extra port load. This is a nominal load proxy. Effective C during
switching also depends on slew, shielding and aggressor timing.
R is the maximum of the shortest resistive paths from driver to sinks.
Parallel paths can reduce effective resistance.

| Prediction | C MAE (fF) | R MAE (Ω) | Missing ≥5 fF | Missing ≥500 Ω | Load ≥2× prediction | Load ≥4× prediction |
|---|---:|---:|---:|---:|---:|---:|
| Density | 0.595 | 168 | 352 | 1,286 | 491 | 116 |
| Spread | 0.475 | 141 | 137 | 1,060 | 464 | 116 |
| Placement | 0.151 | 109 | 0 | 93 | 0 | 0 |
| Global | 0.201 | 91 | 0 | 80 | 0 | 0 |

Spread reduces the 99th percentile of missing C from 8.14 to 5.20 fF.
193 nets still miss by both 2× in total load and at least 500 Ω.
A stronger driver can help with load but leaves the interconnect resistance
in place. For example, `cpu.alu_out_q[23]:QN` drives one sink. Its load
goes from 0.60 to 5.83 fF and R from 87 to 788 Ω. The worst ratio occurs
on an inserted buffer, `__gr_buffer_5316_2:Y`, at 0.68 versus 8.33 fF and
86 versus 2,626 Ω. None of the 12,000 matched cell outputs with a positive
Liberty max-capacitance limit exceeded it on the final cells. This check
does not guarantee slew or timing closure.

A useful next predictor feature is whether an edge leaves a memory bank.
Of the single-sink nets, excluding port and global-buffer connections, 50
of 62 crossing the `cpu.cpuregs` boundary have a 2× load miss, versus 76
of 2,558 internal to the bank. Median routed wire C is 1.77 versus 0.076 fF.
Validate the distinction on other designs before changing synthesis costs.
For placement R, many small estimates omit via resistance. Although 9,244
nets have a 2× R miss, just nine of those also miss by at least 500 Ω.

## Changes and experiments

* The equivalent unplaced RC tree now preserves the estimated total wire
  capacitance as well as the branch delay moments. Before this fix the
  density and spread WNS estimates were −70.82 and −94.15 ps respectively.
  Spread is still opt-in. The final RCX report uses the new tree. The
  synthesis sizer continues to use its existing wire model.
* Full nominal pin access C on top of the grid crossings gave 13,186 fF,
  −147.82 ps WNS and −9,983 ps TNS. Replaying the ground-only access
  correction on all 7,164 crossing guides removed 2,478 fF. The table
  uses that SPEF replay with the saved topology, resistors and coupling.
  The original DR run took 514 s. It was not rerouted with the updated
  timing feedback, so the comparison holds route decisions fixed.
* In two separate `synth.covers=false` runs, changing only spread during
  synthesis used 5 versus 6 sizing sweeps and 4,054 versus 4,558 trials.
  Placing both mapped results with real buffers yielded −176.79 versus
  −171.38 ps WNS and −16,067 versus −13,872 ps TNS. Placed area increased
  from 1,731.7 to 1,735.3 µm². This one seed shows a modest placement
  timing gain. Fewer iterations and better final routed QoR remain unproven.

## Reproduction

LiveHD base `f85d1365e` with the RCX changes, suite `3506e98e8`,
OpenROAD `a3bffd176`. Use the suite's `picorv32.v` and `picorv32_top.v`
with top `picorv32_top`, flop memory, uncompressed `asap7-rvt-ff.lib`
and the suite SDC with `clk_period` set to 500. Use OpenROAD's ASAP7
`asap7_tech_1x_201209.lef`, `asap7sc7p5t_28_R_1x_220121a.lef`,
`setRC.tcl` and `asap7.tracks.tcl`. Set `lhd.seed=1`,
`synth.place.utilization=0.30`, `synth.route.layers=M2:M7` and
`synth.place.tie_low` and `tie_high` to the ASAP7 RVT TIELOx1 and TIEHIx1 cells.

Use the [four-output flow](../../pass/place/README.md#parasitic-extraction).
For the synthesis handoff, the mapped graph was saved before placement
with `--until fp_plan.frame` and its SPEF regenerated after fixing hierarchy
aliases. For the frozen comparison use `lg:WORK/synth/net` from the routed
run with `synth.input_mapped=true`, `synth.design_size=false`, no placement,
`synth.map.spef=frozen.spef` and `--emit verilog:frozen.v`. Repeat with spread.
Link each synthesis SPEF against its emitted Verilog, place and GR against
the matching placed DEF, DR against the routed DEF. Use `read_spef`,
`report_parasitic_annotation`, `report_worst_slack` and `report_tns`.
For independent placement of a mapped result set
`synth.place.virtual_data_buffers.realize=true`.

```sh
python3 synth/bsyn/compare_spef.py frozen.spef place.spef gr.spef dr.spef \
  --flat --findings WORK/synth/route/findings.tsv --pin-loads loads.csv --csv errors.csv
```

The optional loads file has columns `name,pin_ff`. For each DR net name,
sum `capacitance` in fF on its Liberty sink pins using the DEF instance
masters. Omit both `--flat` and `--pin-loads` for the hierarchical handoff.
The comparator accepts LiveHD distributed SPEFs in fF and ohms.
