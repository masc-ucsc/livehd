# How much does color tell us about routing error?

In checkouts with the local report, open `repros/rc-histograms.html` to
explore prediction errors by design, process, fanout and color.

Rocket confirms the resistance shortfall on both technologies. The most useful
distinction is fanout. At two to four sinks, crossing a color boundary is a
second useful signal. At one sink, the median barely changes but the worst
errors are much larger across boundaries.

## Matched physical designs

The table gives worst setup slack in ps from OpenSTA in OpenROAD with ideal
clocks. Positive values mean the worst path has slack. The first two columns
run the synthesis model on the final flat mapped graph with sizing disabled.
This keeps the cells and physical buffers in the comparison. A normal
synthesis run has not seen those edits. Place and GR use the placement DEF,
and DR and OpenRCX use the same routed DEF. See the
[original PicoRV32 study](rcpred_picorv32.md) for the actual synthesis handoff.

| Design | Synthesis estimate | With spread | Place | GR | DR | OpenRCX |
|---|---:|---:|---:|---:|---:|---:|
| PicoRV32 ASAP7 | −76.25 | −107.80 | −104.08 | −123.81 | −116.87 | −137.87 |
| Rocket ASAP7 | −382.23 | −418.62 | −405.25 | −445.54 | −422.37 | −442.69 |
| PicoRV32 Sky130 HD | 4061.13 | 3671.78 | 2856.40 | 2510.41 | 2802.91 | 1734.97 |
| Rocket Sky130 HD | 696.69 | 141.32 | −472.29 | −1435.07 | −790.14 | −2278.78 |

Rocket is the TinyConfig Rocket core including CSR, IBuf, ALU, divider and
register file. PicoRV32 uses picorv32_top. Both use flop memories and 30%
requested utilization, the ASAP7 FF library at 500 ps or Sky130 HD TT at
10 ns, 20% I/O delays and a false reset path. The process RC files are
setRC.tcl and sky130hd.rc. The independent timing reads include the tools'
respective treatment of missing nets. For example, Rocket ASAP7 has 255
unannotated drivers with the LiveHD SPEF, 267 with OpenRCX and zero partial
annotations in either read. OpenRCX has no route for the 12 missing nets.
Only routed nets enter the error tables below.

## Color and fanout

Use `-d rcx-color --emit diagnostics:owners.jsonl` with synthesis RCX
on the hierarchical mapped graph. Repeat into `flat.jsonl` on the frozen
physical graph using `synth.input_mapped=true`, `synth.design_size=false`
and `synth.map.spef=flat.spef`. Save a second prediction with
`synth.wire_spread=true`. Keep the same mapping, seed, libraries and
constraints. Stable region IDs join the two runs. A design-local region
ID cannot be used to compare different mappings.

```sh
python3 synth/bsyn/compare_colors.py owners.jsonl flat.jsonl dr.spef \
  flat.spef spread.spef place.spef gr.spef \
  --findings work/synth/route/findings.tsv --csv edges.csv
```

Match unique driver and complete sink sets across all four predictions
and DR. A path is within a color when both endpoints have the same nonzero
owner. A net counts once for C and crosses colors if any known sink differs
from the driver. Ambiguous owners, missing tags and ports cannot establish
a crossing. The script reports these separately. The data have 43
represented nonzero owners on PicoRV32 and 50 on Rocket. The table shows
path counts and median predicted R divided by DR path R, before and after
enabling spread, a model that grew the footprint with the fanout and has since
been replaced by `synth.wire_spread=color`. Paths with zero reference R do not enter the median.

| Design | Same / crossing / unknown paths | Same | Crossing | One-sink p90 absolute error, same / crossing |
|---|---:|---:|---:|---:|
| PicoRV32 ASAP7 | 20,235 / 10,445 / 3,416 | .718 → .890 | .271 → .658 | 119 / 436 Ω |
| Rocket ASAP7 | 34,503 / 15,340 / 5,532 | .693 → .880 | .274 → .631 | 131 / 984 Ω |
| PicoRV32 Sky130 HD | 21,843 / 9,313 / 3,176 | .617 → .737 | .350 → .625 | 24 / 80 Ω |
| Rocket Sky130 HD | 32,751 / 12,697 / 5,803 | .622 → .746 | .338 → .584 | 30 / 118 Ω |

For Rocket ASAP7 with spread, median DR/prediction is 1.06 within a
color and 1.14 across colors for one sink. It is 1.06 and 1.83 at
fanout 2–4, then 1.58 and 1.58 at fanout 5–16. For Sky130 HD the
corresponding pairs are 1.25 and 1.30, 1.33 and 1.80, 1.63 and 1.73.
The large crossing population at high fanout explains much of the
apparent color effect before controlling for fanout.

## Transfer from PicoRV32 to Rocket

An offline check used the median DR/spread ratio from PicoRV32 separately
for R and C on each process, first by fanout (1, 2–4, 5–16), then by
fanout and color. It multiplies each Rocket spread prediction by that
factor, without fitting any Rocket data. Restrict to paths or nets with
known color class and at most 16 sinks. The last column counts predictions
below half the reference and above twice it, comparing spread with the
color and fanout correction.

| Rocket quantity | Samples | Default MAE | Spread | Fanout | Fanout + color | Low / high before → after |
|---|---:|---:|---:|---:|---:|---:|
| ASAP7 R, Ω | 49,843 | 287.89 | 223.76 | 205.59 | 204.87 | 13,728 / 2,678 → 8,028 / 6,298 |
| Sky130 R, Ω | 45,448 | 57.58 | 45.55 | 38.34 | 38.24 | 12,629 / 487 → 4,989 / 3,069 |
| ASAP7 wire C, fF | 18,621 | .791 | .660 | .649 | .639 | 3,431 / 6,323 → 4,691 / 2,781 |
| Sky130 wire C, fF | 17,496 | 6.652 | 5.082 | 4.939 | 4.896 | 5,032 / 2,056 → 4,113 / 3,072 |

A global resistance multiplier would miss the boundary effect and the
long tail. A separate color factor adds little to aggregate R accuracy.
The ASAP7 correction makes severe C underestimates more frequent even
as mean absolute error falls. These are wire capacitances. Liberty pin
loads must be added once to assess actual buffer loads. No fitted factors
or changes to default spread are installed.

## Independent detailed extraction

OpenROAD read the same LEFs, Liberty and routed DEF, then ran
`define_process_corner -ext_model_index 0 X`,
`extract_parasitics -ext_model_file $deck -coupling_threshold 0.000001`
and `write_spef`. Decks were rcx_patterns.rules and sky130hd.rcx_rules.
The ASAP7 test technology LEF omitted via resistance. With that LEF,
LiveHD / OpenRCX summed Rmax was 1.889 on PicoRV32 and 1.757 on Rocket.
For the table and timing above, a temporary copy supplied the same via
resistances as setRC.tcl, in Ω from bottom to top, 17.2, 17.2, 17.2,
11.8, 11.8, 8.2, 8.2 and 6.3. No technology file in either checkout changed.

Ratios divide LiveHD sums by OpenRCX sums on identical routed nets.
Rmax is the maximum over shortest driver-to-sink resistance paths on
each net. Incident C includes a coupling at each endpoint. The last
two columns show fF, with each coupled pair counted only once.

| Design | Matched / DR | Rmax ratio | Rmax MAE, Ω | C ratio | Ground LiveHD / OpenRCX | Coupling LiveHD / OpenRCX |
|---|---:|---:|---:|---:|---:|---:|
| PicoRV32 ASAP7 | 12,066 / 12,102 | 1.114 | 25.70 | .719 | 7,291 / 6,321 | 1,053 / 3,375 |
| Rocket ASAP7 | 20,246 / 20,258 | 1.109 | 28.38 | .706 | 15,046 / 12,502 | 2,456 / 7,882 |
| PicoRV32 Sky130 HD | 12,441 / 12,441 | 1.022 | 6.22 | .624 | 58,464 / 65,706 | 11,658 / 32,684 |
| Rocket Sky130 HD | 19,214 / 19,222 | 1.013 | 7.06 | .623 | 115,454 / 130,370 | 26,787 / 70,534 |
| SHA3 ASAP7, initial GR trial | 15,658 / 15,658 | 1.086 | 26.68 | .648 | 13,661 / 11,960 | 3,845 / 10,503 |
| SHA3 ASAP7, after GP retry | 15,733 / 15,733 | 1.086 | 25.83 | .650 | 13,051 / 11,373 | 3,591 / 9,884 |
| NVDLA partition A ASAP7 | 45,322 / 45,394 | 1.105 | 25.46 | .692 | 29,959 / 25,865 | 5,421 / 16,537 |

The low total C is dominated by coupling. Ground C is already high on
ASAP7. Increasing all wire capacitances would make that term worse.
The default model considers immediate parallel neighbors on the same
layer. A useful next calibration would include spacing beyond one track,
other metal layers and via enclosures, and validate ground and coupling
separately against each process deck.

A local adapter also exercised RustEDA RustRCX (a8486dd6) directly on
Sky130 DEF centerlines and LEF vias, then used its SPEF writer. It kept
two-terminal nets with two li1 contacts and no li1 wire, using contacts as
endpoints. Exchanging endpoints leaves two-terminal resistance unchanged.
With common layer and via resistances, LiveHD versus RustRCX mean absolute
R error was 0.000014 Ω on 8,183 PicoRV32 nets and 0.000016 Ω on 10,632
Rocket nets. This isolates geometry, connectivity and unit conversion.
Only the retained conductors and substrate-context spacing tables were
provided to RustRCX. The resulting C ratios of .993 and 1.050 do not
validate full-chip coupling.

## Placement and GR at higher utilization

These runs exercise the separate placement-feedback changes on HighTide
ASAP7 at seed 1. Both use the design SDC, flop memories and M2–M7
routing. The initial core utilization and, for SHA3, placement density
come from HighTide's design configuration. The measured fill below is
the sum of LEF component areas in the pre-legal DEF divided by the
available row area after buffer, clock and tie edits. The planned
utilization and measured fill need not coincide.

| Design | Requested utilization | Row area µm² | Measured fill | GP resumes | Peak pins / density / route | Overflow tracks / unrouted |
|---|---:|---:|---:|---:|---:|---:|
| Rocket | 30% | 8,722 | 35.4% | 3 | 100% / 55.1% / 71.7% | 0 / 0 |
| NVDLA partition A | 61% | 13,903 | 59.2% | 4 | 38.5% / 70.8% / 53.3% | 0 / 0 |
| SHA3 | 70% | 2,972 | 79.1% | 3 | 53.6% / 89.5% / 97.5% | 0 / 0 |

Rocket's original failure came after buffer and clock edits. An isolated
retry at the same requested utilization changed one of 21,264 component
locations. A tie-low moved 0.903 µm in Manhattan distance. The die and
row dimensions were identical. The resulting full run supplies the
Rocket ASAP7 SPEFs above. The table uses the later GR checkpoints with
the in-loop feedback as well. Synthesis changed slightly across the
upstream merge, so that later Rocket placement has 21,258 components.

SHA3 uses a placement density of 0.75. Its first proposal moved 212
cells and raised HPWL by 5.4%. The planner rejected the trial, restored
the pose and resumed timing-driven GP with local inflation. Both the
initial run and the retry completed DR with no entries in findings.tsv.
On the retry the 15,552 common place/GR/DR nets had summed C ratios of
.834 and .974 and Rmax ratios of .684 and .809 for place and GR
respectively. On 14,013 normalized matches the original synthesis
handoff predicted .158 of DR wire C and .324 of DR Rmax. It misses
long two-to-four sink nets especially badly. This again argues for
tracking both the size of the load error and the fraction of nets affected.

| SHA3 worst setup slack, ps | Place | GR | DR | OpenRCX |
|---|---:|---:|---:|---:|
| Initial trial | −51.07 | −87.11 | −82.90 | −155.69 |
| With GP retry | 14.69 | −6.01 | −30.23 | −70.75 |

The comparison spans an upstream merge and different physical edits.
It illustrates the impact on the final estimate, without isolating a
causal timing gain from a single code change. The two HighTide runs
replayed through GR produced byte-identical placement DEFs to their
respective full flows. Retaining pin access tiles in the early-stop
guides eliminated 1,220 SHA3 and 2,775 NVDLA placement-RC fallbacks.
Rocket likewise went from 1,428 fallbacks to zero.

NVDLA partition A had 45,322 routed nets. On these, placement and GR
predicted .849 and 1.077 of summed DR capacitance, and .615 and .781
of summed DR Rmax, respectively. A separate hierarchical synthesis
replay matched 36,299 nets after endpoint normalization. On that subset
the ratios were .511 for C and .591 for Rmax. The different populations
limit direct comparisons with the placement and GR figures.

| NVDLA A worst setup slack, ps | Place | GR | DR | OpenRCX |
|---|---:|---:|---:|---:|
| With GP retry | 477.71 | 477.31 | 476.75 | 475.85 |

GR connected every net. DR left 72 without wires, including 63 on buffer
nets. The router reported 56 blocked sources, 12 expansion limits,
three blocked pockets and one missing path. OpenRCX also warned of loops
on five cacc2sdp_pd output nets. The ratios include those five nets and
exclude the 72 without wires. Removing just those 72 networks from the
LiveHD SPEF raised the unannotated driver count from 68 to 140, matching
OpenRCX. Worst setup slack remained 476.74570 ps. This check applies
only to the worst path and does not establish route completeness.

## Checking the extraction deck

### Reflection as a consistency check

The nominal-width rules option is experimental. A geometric reflection
in an otherwise symmetric dielectric stack should permute the entries
of its capacitance matrix. It should preserve each capacitance after
the corresponding nets are relabeled. This check requires no knowledge
of dielectric constants.

The test uses two 10 µm M2 wires on adjacent 36 nm tracks. The upper
wire is directly above one of them. Reflect the three wires about the
midline and relabel the two M2 nets. Run each case twice with opposite
DEF declaration order. These synthetic patterns test extraction,
including a nonpreferred-direction M3 run. They are not routed cells.

Generate the eight DEFs with
`python3 synth/bsyn/rcx_symmetry.py --write-defs /tmp/rcx-patterns`.
Read the ASAP7 technology LEF and one DEF into a fresh OpenROAD process.
Use the extraction commands above. No vias or instance pins are required.
Read the mutual entries in the upper net's SPEF section, in pF, and
multiply by 1000. OpenROAD 26Q4-1473-ga3bffd1769 gave these values in fF.

| Upper layer | Upper position | Aligned M2 pair | Offset M2 pair |
|---|---|---:|---:|
| M3 | Lower Y | .580000 | .254711 |
| M3 | Higher Y | .290000 | .509422 |
| M4 | Lower Y | .307152 | .152477 |
| M4 | Higher Y | .153576 | .304954 |

Reversing declaration order did not change the values. In a separate
two-wire control with no third conductor, the M2/M3 pairs measured
.580000 aligned and .509422 offset. The nominal-width LiveHD model gives
.186 and .163 for M3 and .098 for both on M4, the same for both
orientations and both orders. It charges half of a two-wire value, because
that is what a pair adds to each of its wires, and lets the neighbors on the
wire's own layer screen it as much as its ground. The sums per wire are
meant to be right. The coupling itself is low by the other half, which stays
in the ground.

For a lateral M2 pair at nominal pitch, the coupling in fF was .961991
in LiveHD and OpenRCX and .963723 in RustRCX. The RustRCX adapter
supplied OVER and UNDER contexts, routed centerlines and via shapes.
It had no separate overlap-area model and returned zero for the aligned
parallel interlayer pair. That limitation applies to this configuration.
It prevents using the earlier three-way totals as a reference for
individual coupling capacitors.

### Independent calculation of screening

Run `python3 synth/bsyn/rcx_symmetry.py` with NumPy and SciPy installed.
It solves a two-dimensional electrostatic boundary integral with image
charges above a grounded plane. Rectangular wires are 18 nm wide and
longitudinal end effects are neglected. For each trial thickness,
fit the height and homogeneous dielectric constant to isolated M2
capacitance (.626320 fF) and M2 pair coupling (.961991 fF). Choose the
interlayer gap to match the aligned two-wire coupling (.580000 fF).
The three-wire results are held out of all three fits.

| Assumed metal thickness, nm | Aligned fF | Offset fF | Aligned / pair | Offset / pair |
|---:|---:|---:|---:|---:|
| 18 | .417 | .295 | .719 | .583 |
| 36 | .442 | .261 | .762 | .569 |
| 54 | .460 | .235 | .794 | .563 |
| 72 | .474 | .213 | .817 | .559 |
| 104 | .490 | .181 | .844 | .553 |

Each denominator uses that model's two-wire control at the corresponding
offset. Doubling the panels per face from 12 to 24 changed the reported
couplings by less than 0.2%. All five cases pass reflection, reciprocity
and positive-energy checks. These illustrate the sensitivity to an
unknown stack. They are neither ASAP7 process parameters nor bounds on
the true capacitances. A process-specific reference needs the metal
heights, thicknesses, dielectric interfaces, surrounding conductors and
the same convention for handling small couplings.

### Same-route replay

For each design, read the saved routed DEF with its original technology
and cell LEFs. Replay each routed net using its driver from the saved
SPEF and access points derived from DEF and LEF. Compare to the same
OpenRCX extraction and RustRCX CPU reference library on that geometry.
LiveHD and RustRCX use the nominal-width RESOVER coefficient and common
via resistances here. LiveHD reports maximum driver-to-sink resistance
on its reduced timing tree. The OpenRCX column uses shortest resistance
paths in its SPEF. These may differ for loops.

| ASAP7 design | Common nets | Mean Rmax Ω, LiveHD / OpenRCX / RustRCX | Total incident wire C pF, LiveHD / OpenRCX / RustRCX | LiveHD C MAE to OpenRCX fF, original → deck |
|---|---:|---:|---:|---:|
| Rocket | 20,081 | 255.91 / 259.46 / 255.93 | 26.77 / 28.08 / 27.14 | .411 → .096 |
| NVDLA A | 45,322 | 238.69 / 242.63 / 238.73 | 55.85 / 58.94 / 57.97 | .401 → .081 |
| SHA3 | 15,733 | 293.34 / 298.77 / 293.34 | 31.04 / 31.14 / 32.15 | .693 → .080 |

| ASAP7 design | Ground pF, LiveHD / OpenRCX / RustRCX | Incident mutual pF, LiveHD / OpenRCX / RustRCX |
|---|---:|---:|
| Rocket | 8.80 / 12.42 / 6.84 | 17.97 / 15.67 / 20.30 |
| NVDLA A | 17.69 / 25.87 / 12.90 | 38.16 / 33.07 / 45.07 |
| SHA3 | 7.34 / 11.37 / 4.01 | 23.70 / 19.77 / 28.15 |

Incident mutual C counts a capacitor at both of its endpoints when both
are in the sample. The totals omit Liberty pin capacitance. Relative to
OpenRCX, the number of nets with predicted wire C below half the
reference fell from 33 to zero. Nets above twice the reference increased
from 6 to 51, including 50 on NVDLA A. The largest absolute error among
those 51 nets was .070 fF. Neither count measures total buffer load.

For a quiet neighbor, the unit Miller load is ground plus incident
mutual C. In the idealized limit where adjacent drivers switch together
with identical waveforms, the coupling term contributes no load.
Opposite transitions of equal slope can double that term. On SHA3 the
three tools agree within 4% on the quiet-neighbor sum, yet their ground
totals range from 4.01 to 11.37 pF. This matters for SI and switching
power, even with good agreement on nominal load.

The fixed-geometry sample excludes 12 unwired Rocket nets and 72 unwired
NVDLA nets. An additional 165 Rocket nets had disconnected centerline
graphs in the RustRCX adapter. Their metal was retained as separate
connected components for coupling. All 15,733 SHA3 nets participated.
The RustRCX adapter reads the M1–M7 portion of the deck because the full
file contains an empty M9 UNDER 10 block.

On Sky130 HD, the original LEF also lacked via resistance. After applying
the same cut resistances as sky130hd.rc to a temporary LEF for OpenRCX,
LiveHD deck / OpenRCX summed resistance was .980 for PicoRV32 and .981
for Rocket. With the original LEF it had been 1.166 and 1.174. The
incident C ratios were .968 and .978. Ground ratios were .569 and .538,
and incident mutual ratios were 1.369 and 1.384. This is further evidence
that total C alone cannot validate a crosstalk model.

### Comparison on other routed layouts

The replays above were made before these corrections of the deck model. A
crossing wire now stands for its width and half a space on both sides, and
not for its metal alone, because the tables were made under a full grid at
the routing pitch. A pair on two layers is charged as described above. The
power wires are neighbors and layers, below a signal as well as above it. A
via landing on a cell pin adds nothing, and those of stacked vias count once.

The table compares the corrected model with OpenRCX at its default options
(a pair below .1 fF is ground). It has one row per router and technology.
The ranges are over the layouts of a row.

| Router, technology | Layouts | Nets | Total wire C ratio | Median C ratio above 1 fF | 10 to 90% of these nets | Sinks with R within 5% |
|---|---|---:|---:|---:|---:|---:|
| LiveHD, ASAP7 | SHA3, NVDLA M and P, BlackParrot | 254,664 | 1.009–1.020 | 1.006–1.010 | .979–1.043 | 98.4–100% |
| LiveHD, Nangate45 | SHA3, NVDLA M | 43,480 | .999–1.005 | 1.001 | .992–1.015 | 99.8–99.9% |
| OpenROAD, ASAP7 | SHA3, NVDLA A and P, TPU | 174,872 | 1.030–1.040 | 1.023–1.035 | .986–1.067 | 99.4–100% |
| OpenROAD, Nangate45 | SHA3, NVDLA A and P, TPU, Eyeriss | 508,890 | 1.006–1.024 | 1.004–1.019 | .981–1.052 | 96.4–99.5% |
| OpenROAD, Sky130 HD | gcd, AES, Ibex | 33,387 | 1.024–1.043 | 1.055–1.080 | 1.009–1.157 | 99.9–100% |

Before the corrections the totals of the LiveHD layouts were .951 to 1.028,
and the middle 80% of their nets above 1 fF reached from .88 to 1.11.
Between 5 and 100% of the nets of an OpenROAD layout were refused, for
landings and pins that touch beside a centerline. Now only open nets are. The
summed R is .976 to .990 of OpenRCX, which adds half a width at the ends of
each wire piece.

Two things that OpenRCX leaves out explain most of what LiveHD has more:

- *Via landings.* That extractor sees no metal of a via. OpenROAD's router
  leaves the landings of stacked vias uncovered, and LiveHD counts these as
  wire. On its ASAP7 and Nangate45 layouts the median net of .2 to .5 fF is 5
  to 10% above OpenRCX. Without landings it is between 3% below and 3% above
  (Eyeriss not measured). In Sky130 the landings are wider than the wires.
  Without them its totals are .997 to 1.009, and 80% of the nets above 1 fF
  are between .986 and 1.038. A three-dimensional field calculation of a
  140 nm landing gives the C of 90 nm of wire when it is alone and of 160 nm
  between two neighbors, so they stay counted.
- *Power wires on other layers.* OpenRCX counts one only where it is within a
  track of the signal. LiveHD takes the table of a signal pair at any distance.
  The power wires below the signals alone are .9 to 2.6% of the total on
  ASAP7. A two-dimensional field calculation gives a wire about as much from a
  grounded one two layers below as from one two layers above, and still four
  fifths of it with two tracks between their centers. The Nangate45 deck has
  no such tables.

The field of 449 ASAP7 nets with their surroundings, calculated on an invented
homogeneous stack, gave 6 to 8% more than the extractor with a deck made from
that stack. Most of it is on wires with few crossings: a lone wire across
collects the field of more than half a space on each side. No table of a deck
has that case, so the model has no term for it.

For four of the layouts the clock period that OpenSTA finds with either
set of wires agrees within .6%. Read each SPEF in a process of its own.
A second `read_spef` keeps the coupling capacitors of the first one.

## Predicting the deck extraction

The reference below is LiveHD's detailed extraction with the same deck
on the saved routed DEF. It is a comparison between stages, with no change
to utilization or cell sizing. The earlier independent comparisons show
why this reference still carries uncertainty. The baseline is the deck
model in `96448feaa`. Both versions use the same placement DEF, GCell
guides and layer capacities. The updated model includes pin access
and discounts excess length caused by routing through GCell centers.

Each entry is the **median absolute percentage error** before → after.
R is the maximum driver-to-load path resistance of the timing tree per
net. C is the ground plus incident coupling load counted once per net.
Only positive references with identical drivers and all sinks enter a
comparison. The placement and route endpoint sets differ on six PicoRV32
Sky130 nets and 181 SHA3 nets. Results exclude these and unwired nets.

| Design | Matched nets | Place R | Place C | GR R | GR C |
|---|---:|---:|---:|---:|---:|
| PicoRV32 ASAP7 | 12,066 | 73.2 → 10.2 | 34.4 → 25.4 | 56.5 → 12.2 | 45.7 → 25.7 |
| Rocket ASAP7 | 20,246 | 69.1 → 11.5 | 30.2 → 23.9 | 51.4 → 13.9 | 39.3 → 24.8 |
| PicoRV32 Sky130 HD | 12,435 | 76.5 → 13.7 | 23.3 → 21.7 | 46.9 → 13.5 | 37.5 → 23.5 |
| Rocket Sky130 HD | 19,214 | 78.1 → 14.9 | 24.4 → 21.4 | 48.2 → 14.6 | 33.3 → 22.5 |
| NVDLA A ASAP7 | 45,322 | 72.7 → 11.9 | 31.0 → 24.1 | 68.2 → 14.1 | 41.2 → 26.2 |
| SHA3 ASAP7 | 15,552 | 80.1 → 12.2 | 34.8 → 26.3 | 70.5 → 13.0 | 44.3 → 28.6 |

On NVDLA A the fraction of GR estimates below half the routed R fell
from 47.3% to 3.7%. The corresponding C fraction fell from 15.5% to
12.0%. Center-distance correction removes many large overestimates but
can also lose aggregate load. For example, the GR sum of C on NVDLA A
fell from 94% to 81% of the routed sum. Long, heavily loaded nets remain
important for both buffering and power estimates.

### Synthesis and timing

The synthesis runs read the saved flat mapped graphs with sizing disabled
and no placement coordinates. The standard density estimate and the
`synth.wire_spread=true` variant each ran with and without the deck.
The histograms compare the
same 63,961 CPU nets and 175,054 driver-to-sink connections across all
four stages. Here each sink gets its own R sample. The table gives
median absolute percentage errors, with the standard footprint estimate.

| Design | Sink paths | Synth R | Synth wire C | Place R | GR R |
|---|---:|---:|---:|---:|---:|
| PicoRV32 ASAP7 | 34,096 | 48.4 → 39.0 | 57.2 → 55.7 | 52.1 → 16.4 | 33.2 → 18.1 |
| Rocket ASAP7 | 55,375 | 49.2 → 40.2 | 62.2 → 59.8 | 49.9 → 17.5 | 34.0 → 20.3 |
| PicoRV32 Sky130 HD | 34,332 | 52.7 → 32.2 | 61.9 → 49.4 | 66.0 → 17.7 | 46.8 → 19.2 |
| Rocket Sky130 HD | 51,251 | 53.5 → 34.2 | 63.8 → 57.0 | 66.1 → 18.5 | 46.5 → 19.9 |

With spread enabled, the median per-sink R errors on ASAP7 increased
from 36.0% to 38.5% for PicoRV32 and from 37.8% to 40.2% for Rocket.
On Sky130 they fell from 39.2% to 32.2% and from 40.0% to 35.2%.
Wire C remains the larger uncertainty in synthesis. For example, on
Rocket Sky130 with spread, 29.4% of nets still have less than half
the routed load in the estimate, down from 47.7%.

Worst setup slack in ps from OpenSTA in OpenROAD, with ideal clocks
and the original constraints, follows. Synthesis uses its emitted
Verilog, place and GR use the placement DEF, and DR uses the routed
DEF, including any late hold buffers. The slack comparisons include
each stage's unmatched nets. All four DR reads have zero partially
annotated drivers. Unwired nets can still be unannotated.

| Design | Synth | Synth with spread | Place | GR | DR |
|---|---:|---:|---:|---:|---:|
| PicoRV32 ASAP7 | −76.3 → −82.8 | −107.8 → −116.7 | −116.3 → −125.9 | −133.3 → −124.6 | −129.2 |
| Rocket ASAP7 | −382.2 → −389.1 | −418.6 → −436.4 | −412.2 → −427.1 | −450.2 → −432.2 | −434.5 |
| PicoRV32 Sky130 HD | 4061 → 3794 | 3672 → 3179 | 1647 → 1497 | 1303 → 1644 | 1714 |
| Rocket Sky130 HD | 697 → 227 | 141 → −661 | −2250 → −2482 | −3454 → −2560 | −2435 |

The GR slack estimate moves closer on three designs. On PicoRV32 ASAP7
the error grows from 4.1 to 4.6 ps. For placement, PicoRV32 Sky130
moves from 67 to 217 ps of error. These are prediction measurements
on frozen designs. Measuring changes to sizing, convergence and final
QoR requires a new end-to-end optimization run.
