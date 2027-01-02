# lhdfake2n

Use this synthetic technology for technology-independent synthesis, timing,
placement and routing regressions. [generate.py](generate.py) supplies the shared
technology and the lane examples. [sized.py](sized.py) uses the same technology
for a larger cell library. Both use only the Python standard library.

```sh
bazel build -c opt //lhd //tech/lhdfake2n:all
bazel test -c opt --config=all //tech/lhdfake2n:all //pass/route:lhdfake2n_smoke
```

In a Bazel test, add `//tech/lhdfake2n:base` to `data` and open
`tech/lhdfake2n/base/cells.lib`, `tech.lef` and `cells.lef` in that directory.
Read the technology LEF first. For an independent copy with another naming seed,
run `python3 tech/lhdfake2n/generate.py /tmp/mycells --profile mixed --seed 47`.

| Target | Logic masters | Intended use |
| --- | ---: | --- |
| `base` | 61 | Single-height cells, four usable buffer strengths, two timing engines and full flow replay |
| `sized` | 544 | Longer drive-strength ladders, clock gates and sequential cells for synthesis and placement |
| `single` | 58 | B17 is the sole usable noninverting single-output buffer |
| `tall` | 66 | B99 spans two rows and eight sites. B06 spans eight rows and sixteen sites. BANK4 holds four bits in three rows. POR0 and POR1 guarantee startup values. |
| `tracks` | 64 | One placement row equals one 28 nm M2 pitch. AND2 and B99 span two rows, BANK4 three, XOR2 four and B06 eight. Other logic spans six rows and ties span one. |
| `mixed` | 63 | B06 spans two reed rows and FD2 spans two fern rows. Both sites have the same dimensions. Only M1 through M3 have a one-via stack limit. |
| `renamed` | 63 | The mixed case with seed 19. Master and site names change and cell declarations are reordered. |

The detailed cell LEF of each lane profile also includes STRIP2, a two-row
spacer with local M2 ground strips. In 168 nm rows the I32 output is a short
M2 bar at the row edge. A uniform grid reaches it directly. With the interior
tracks of `mixed`, a via to M3 extends the pin by one database unit.

Every profile has the AO, AOI, OA and OAI gates of the groups 2222, 332 and 333,
with eight and nine inputs, for the paths that a six-input truth table cannot hold.

Each target generates the three library views above, [wireframe LEFs](#wireframe-placement-and-routing) and functional Verilog in
`cells.v`. All except `sized` also supply a five-instance circuit as mapped `lane.v`, placed `lane.def`
and a 500 ps constraint in `lane.sdc`. The mapped and placed forms share a
connectivity description. The DEF supplies legal row bands, tracks and M4 ports.
The Verilog lets the tool generate its own rows.

## Wireframe placement and routing

Use the `sized` target for a core with registers, clock gates and generated
SRAMs. Each target supplies a `wireframe.tech.lef` and a matching
`wireframe.lef` alongside its `cells.lib`. The `sized` target also supplies
`wireframe_dual.lef` for a mixed-height run with the same Liberty and Verilog.
Choose one cell LEF. Leave `tech.lef`, `cells.lef` and `grid.lef` out of this
bundle.

```sh
bazel build -c opt //lhd //tech/lhdfake2n:sized
t=bazel-bin/tech/lhdfake2n/sized
bazel-bin/lhd/lhd synth design.v --top top --workdir work --result-json result.json \
  --set synth.liberty="$t/cells.lib" --set synth.sdc=design.sdc \
  --set synth.lef="$t/wireframe.tech.lef,$t/wireframe_dual.lef" --set synth.rcx_rules="" \
  --set synth.memory=sram --set synth.place=true --set synth.place.utilization=0.40 \
  --set synth.route=true
```

The Liberty time unit is ns. Use a period of `1.0` for 1 GHz. For a
single-height comparison use `wireframe.lef` with a fresh work directory.
The dual view folds 143 of the 544 masters into two rows. A candidate needs
an even width of at least 16 sites and room for one site per signal after
folding. Halving the width preserves the Liberty area exactly.

The abstract pin layer `AP` exposes only landing rectangles and supply
alignment shapes. Signal pins are spread across the width on 24 nm centers.
In each 168 nm row, data inputs alternate between the lower and upper three
interior M2 tracks. Clocks and outputs can use all four. The `tracks` profile
uses continuous landings across its 28 nm rows and leaves the outer columns
for supply stubs. Multiple rectangles in one port give the router a choice
of access points. M2 through M6 keep the pitches and wire RC of the shared
technology with simple spacing rules and one square via per layer pair.
These views omit cell internals, power distribution and manufacturing checks.

Check `qor.place.global_route.verdict` and `qor.place.route.complete` in the
result JSON. The router assigns final sites, so inspect
`work/synth/route/routed.def` and `findings.tsv` for the finished layout.
Timing closure is a separate check.

Generated SRAMs get their own LEF in the work directory. By default the
area estimate uses eleven minimum inverters per bit. For a compact synthetic
array the smoke test uses `--set synth.memory.inverters_per_bit=0.75`, or
one and a half placement sites per bit before rounding and pin clearance.

## Detailed rule fixtures

In the original `tech.lef` and `cells.lef` views all profiles share the M4 and M5 routing rules. Boundary strips exclude the
outermost tracks. Offset line-end bands allow pins to reach the die edge.
A 24 nm wide pin needs 100 nm of length to meet the conditional minimum area.
The corner keepout prevents adjacent tracks from holding aligned pin ends.
Use `--set synth.route.io_layers=M4:M5` to exercise these rules in IO handoff.

The LEF58 rules of the deck make wires and vias differ from the plain defaults on every layer above the pins:

| Layer | Rules | What changes |
| --- | --- | --- |
| C1 | EOLENCLOSURE, SPACINGTABLE | Vias on cell pins stay 5 nm away from the ends of the pin and M2 wires go on 5 nm past the cut |
| M2 | PITCH with FIRSTLASTPITCH, in `mixed` only | Four tracks in every cell row, the first and the last 42 nm from its edges, where the uniform grid of the other profiles has six |
| C2 | ENCLOSURE with PARALLEL, SPACINGTABLE against C1 | The router uses the padded landing |
| M3 | MASK 2, SAMEMASK spacing table, SPACING for line ends, CORNERSPACING, MINLENGTHWITHCUT with a width range | Wires with a cut below are 36 nm long. Line ends keep 22 nm on one track and 24 nm to the corners of wires and via pads of the next one |
| C3 | CUTCLASS, ENCLOSURE, KEEPOUTZONE | Two bar cuts do not fit on neighbouring M3 tracks along one M4 wire |
| M4, M5 | AREA with an exemption, EOLKEEPOUT, boundary strips and bands | See above |
| C4 | ENCLOSURE for line ends, SPACING to C3 with STACK | M4 and M5 wires go on 6 nm past the cut. A cut sits on a C3 cut of its net or 10 nm from it |
| C5 | ENCLOSURETABLE, ARRAYSPACING, SPACING to C4 | M6 wires go on 9 nm past the cut. Power vias of three by three cuts and more spread out and never sit over C4 cuts |
| M6 | WIDTHTABLE, MINWIDTH, MINSTEP, spacing table by width and run | Width and outline of power straps and vias |

`mixed` and `renamed` also have `grid.lef`, to be read after the other two: a supply grid with rails on M1, straps on M5
and M6, the via rules for them and a tap cell.

MINLENGTHWITHCUT appears with both spellings that the reader accepts. To try another rule, add it to
`technology()` in [generate.py](generate.py) and run `bazel run -c opt //tools:lef_coverage -- tech.lef cells.lef`
on the generated views: it reports which rules are read, enforced and left unchecked, and any pin that can no longer be reached.

## The sized library

The other profiles have few cells and one strength per gate, so a pass that is
slow on a large library looks fast on them. Measure synthesis on `sized`:

```sh
python3 tech/lhdfake2n/sized.py /tmp/sized
bazel-bin/lhd/lhd synth design.v --set synth.liberty=/tmp/sized/cells.lib --set synth.sdc=design.sdc
```

- Inverters, buffers, gates of up to four inputs, XOR2, MUX2 and the plain
  clock gate come in X1, X2, X3, X4, X6, X8, X10 and X12. Wider gates, adders,
  registers, latches and the other clock gates come in X1, X2, X4, X6 and X8.
- The AO, AOI, OA and OAI gates have the groups 21, 22, 31, 32, 33, 211, 221,
  222, 332, 333 and 2222.
- `CG` holds its enable in a latch. `CGT` and `CGP` add a test pin before and
  after that latch. `CGN` parks its clock high for falling edge registers. The
  mapper uses `CG` and `CGT`.
- An intrinsic delay, the drive resistance times the load and a share of the
  input slew make up each delay. Strong gates with many inputs have a small
  input stage and an output buffer, so their input load drops and their delay
  jumps between two strengths.
- Clock pins state the shortest high and low pulse they accept, about 11 and
  13 ps, so the clock audits of a routed design are complete.
- A fixed pseudo random factor moves every function, strength, pin and edge.
  About one gate in eight is slow, heavy on its inputs or too wide. The
  numbers are the same on every host.
- A gate with the groups 2222, 332 or 333 is a little faster than the best
  build from smaller gates at most strengths, with less area. The random
  slowdown of a whole function is capped for them, and single strengths can
  still be poor. A mapper that seldom uses them on a design with wide
  selections leaves speed and area behind.

## Reproduce fresh floorplan generation

Run from the repository root after building. Change `mixed` to `base` for the
single-height control or `renamed` to repeat with opaque names.

```sh
t=bazel-bin/tech/lhdfake2n/mixed
bazel-bin/lhd/lhd synth "$t/lane.v" --top lane --workdir "$(mktemp -d)" \
  --set synth.input_mapped=true --set compile.slang.liberty_cells=true \
  --set synth.liberty="$t/cells.lib" --set synth.rcx_rules="" --set synth.lef="$t/tech.lef,$t/cells.lef" \
  --set synth.sdc="$t/lane.sdc" --set synth.place=true --set synth.place.legalize=true
```

The technology LEF gives square cuts 12 ohms and double-area bar cuts 6 ohms for routed extraction.
The generated DEF has separate row bands for reed and fern. In the mapped
example, optimization may bypass the output buffer. The fresh-floorplan
test puts it on the clock branch to exercise both multi-row masters together.
Use `--set synth.route=true --until global_router` for the global routing
checkpoint. Read `qor.place.global_route.verdict` in the result JSON to check
real capacity independently of the step status.

## What the regressions measure

- `rows_smoke` checks the generated site, orientation and placement grid for
  both naming schemes. It exercises three-row access metadata, catches
  impossible heights and access patterns, and runs a mixed-height register
  bus through the automatic mesh fallback and global routing. A connected
  circuit in `tracks` mixes one-, two-, three-, four-, six- and eight-row
  cells, checks every occupied site for overlaps and verifies the AND2 to
  XOR2 to BANK4 connections in the detailed route. Both routing stages
  must connect every net with zero overflow or routing findings. A separate
  fanout tree exercises three-row buffers inserted after global routing
  and checks every occupied site in the routed DEF.
- `clocks_smoke` follows inverter paths from all 32 sinks to the clock
  input. It routes a named `dont_use` buffer, checks the fallback when its
  LEF is missing, and exercises a missing site, a single-size library and
  a tree with both two-row and eight-row buffers. In `tall`,
  eight FD2 clock pins total 40 fF before wire load.
- `icg_smoke` checks that a gated register bank uses the available gate
  strength and that a missing gate LEF only blocks designs needing the gate.
- `startup_smoke` maps four initialized bits through each enabled mapper,
  tests a missing startup guarantee, exercises explicit init dropping and
  checks failures for missing physical and timing pins.
- `supplies_smoke` routes a fanout tree under the supply grid of `mixed` and
  compares the cuts of the via stacks in the routed DEF with those of the layer
  below.
- `capacity_smoke` checks one overflowing edge with no disconnected nets.
  A second pair of runs checks the same planned tree with insertion blocked
  by capacity and with successful insertion and a fresh capacity verdict.

* [sized_smoke.py](sized_smoke.py) checks the combinational models against Liberty,
  verifies the mapped design, checks all 28 legalized M4 and M5 port rectangles
  and routes an XOR and register with both wireframe footprints. It also
  routes a generated SRAM with automatic perimeter pin assignment.
* [views_smoke.cpp](views_smoke.cpp) checks the footprint area, direction and
  clock binding of every Liberty cell against LEF. It enumerates wireframe pin
  access in all four row orientations and retries with one escape blocked.
  It verifies fixed port geometry
  and spacing in each generated lane DEF. It checks horizontal
  ROWPATTERN phase and orientation, and blocks the only access point of one
  HA pin with a neighbouring cut while leaving the other pin accessible.
* [logic_smoke.py](logic_smoke.py) proves instantiated AND8, FA and HA against
  independent RTL using both Verilog and Liberty models. It proves the synthesized
  implementations for BSYN and (when enabled) ABC. A virtual
  clock constrains the combinational logic for backward search. The mapper
  may decompose a function. A separate mapped
  import checks clocked STA through the HA sum output under each profile.
* [lhdfake2n_smoke.cpp](../../pass/route/lhdfake2n_smoke.cpp) displaces the two
  double-height cells, checks rail phase and site compatibility, and removes
  one required row to test atomic rejection. It then routes the original DEF,
  checks all eight nets and reads back the vias. C2 has a parallel enclosure
  and a spacing table against C1. The router must use the padded landing.
  M4 needs two cuts from below, so only the upright bar class qualifies.
  The deck also includes a width-qualified EXCEPTEXTRACUT enclosure, end-of-line
  rules, a cut obstruction, split pin shapes and a PRL spacing table.
  [The focused cut tests](../../pass/route/cut_rules_route_test.cpp) isolate
  individual rule variants.

At a 16 ps input slew the lowest rising delays among permitted buffers are
9 ps for B17 at 1 fF, 14.2 ps for B03 at 4 fF, 24.6 ps for B99 at 16 fF
and 37.4 ps for B06 at 48 fF. B00 beats all four but carries `dont_use`.
The NAND2 B arc adds 18 ps and the FA sum adds 12 ps over carry. These are
lookup checks. Physical eligibility and the actual choice made by CTS require
a placed tree and its load.

## Scale and limitations

The public [GT2N platform used by HighTide](https://github.com/The-OpenROAD-Project/OpenROAD-flow-scripts/tree/3f8ab4ebeb3a886a88fc0774b176c77a18905718/flow/platforms/gt2n)
informed the scale. The synthetic site is 48 by 168 nm with a 1 nm grid,
six frontside metals, a 0.5 fF minimum inverter input and approximately
0.1 fF/µm local wire capacitance. Cell geometry, functions, rules and 3 by 4
slew/load tables are generated locally. There are no transistors or process
models. Use the numbers for controlled comparisons within the fixture.
Power pins model rail alignment. The placed example has no routed power grid.
