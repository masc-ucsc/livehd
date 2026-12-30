# Physical ware generators

Use a native mapper and a Liberty file. The default `synth.ware.direct=auto` lets
timing select the circuit. `synth.ware.direct=false` keeps
the generic flow. Use the following command to inspect BSYN selection.

```sh
bazel-bin/lhd/lhd synth design.v --top top --workdir W --stats \
  --set synth.mapper=bsyn --set synth.liberty=cells.lib --set synth.sdc=top.sdc \
  -d ware-direct,ware-window
```

`synth.mapper=abc` does not dispatch these generators.

* **auto** starts with a native BSYN reference, including logic shared
  across operator boundaries. For the ware trial, BSYN maps the surrounding
  logic with provisional minimum-area implementations at the block ports.
  The assembled timer measures the latest arriving input and earliest
  required output of each occurrence, separately per launch group. The
  narrowest interval sets the local budget for a timing trial. This works
  with an explicit mapping delay and before placement. A missing interval
  falls back to the mapping target adjusted by the measured slack.
  A setup violation or a path inside `synth.timing.window_percent` (15% by
  default) advances the affected block from `smallest` to `auto`, then to
  `fastest` if it remains critical. A failing `fastest` operator can return to
  `logic`. A failing register file first tries two other read structures. The window uses each launch and capture relation, even when
  `synth.timing.targets` is off. Set the window to zero to advance only on
  violations. The window controls which alternatives run. A memory-only trial can
  retain a good bank while returning arithmetic to the mapper.
  Under [relaxed setup](../bsyn/README.md#relaxed-setup), BSYN also tries
  generated arithmetic with the register file mapped as logic. The cover
  budget limits the search to six generated rounds. When the design meets
  its clocks and no generated block is in the timing window, the limit is
  two rounds. A block with small positive slack inside that window can
  still try a faster implementation. Two results end the rounds early. A cover
  refused for its endpoint set stays refused: the generator moves no
  register. A step to `fastest` is not mapped when every
  `auto` block already selected its fastest form, since the cover would be
  the same; a block that is still late goes straight to the next step. When an
  unplaced generated cover closes setup and enough timing calls remain,
  BSYN keeps the native alternative through final sizing and fanout
  realization. Both designs pay the estimated area and delay of deferred
  data buffers, including isolation for multiple loads across a color
  boundary below the fanout cap. After realization the timer uses the
  physical cells. If both meet setup, the smaller design wins. The final
  decision is in the `synth.ware.auto` recipe entry. A leading
  generated trial saves its block keys, objectives, arrival, required time,
  local budget and measured slack in `W/synth/ware_plan.json`. An
  incremental search with the same options tries that plan first and can
  step down a block with spare slack. An unchanged invocation can reuse the
  whole result.
  Use `-d ware-window` to inspect the intervals of individual trials.

  For an unplaced, single-clock design whose only logic is a registered
  sum with one literal and one variable, a passing native cover outside
  the critical window can avoid the whole-design ware trial. The mapper
  prices the generated circuits locally against the native combinational
  area (including virtual data buffers) and the time from launch Q to
  capture D. The local estimate can differ from the assembled, sized
  design. A predicted area saving within `synth.timing.window_percent`
  above that time also gets a full trial. The trial must meet the same
  setup checks as any other cover.
  `-d ware-screen` reports this decision. Explicit recipes, mixed logic,
  multiple variable operands and missing timing data bypass the screen.
  When a single generated arithmetic block already selected its fastest
  candidate under `auto`, the search skips the identical `fastest` retry.
* With `synth.covers=false` the mapper selects locally. In automatic mode
  with no explicit delay target or paired adder cells, BSYN keeps arithmetic
  in its native search. Memory and explicit block choices remain eligible.
  [Local pricing](pricing.cpp) builds trial
  graphs in private libraries, evaluates pin-specific Liberty delay and slew
  at the downstream load, and adds wire load and delay. Unplaced BSYN uses
  the design's wire-load table or footprint model. Placement can use relative
  slot spans and measured port times. The physical estimate uses `synth.lef` dimensions when available and
  scaled Liberty area otherwise. For excessive fanout or capacitance it
  budgets the larger of the local repair count and the balanced tree
  with input isolation. Before sizing, virtual stages use the largest
  eligible Liberty buffer area. The smallest feasible candidate wins. When all
  candidates miss, the least late one wins. An explicit source delay takes
  precedence over the default budget. Measured port times from a prior
  placement can refine local timing on a remap, also after
  [another option](../bsyn/README.md#after-another-option).
* **smallest** minimizes area and **fastest** maximizes setup slack,
  even for a clock that both alternatives meet. With timed BSYN covers
  the driver compares the native implementation against the generated
  contender after backward optimization and synthesis fanout realization.
  The reference gets its ordinary search budget. The contender uses the
  remaining calls and work credits. If too few calls remain the reference
  wins. `--stats` reports the decision, both areas and both slacks.
  The explicit area objective can trade setup for area. Use `auto` to
  require closure on a previously passing design. Source pins, explicit
  arithmetic choices and seed proofs keep their own paths.
  For isolated generator measurements set `synth.covers=false` and
  `synth.backsynth.rounds=0`. The local area recipe uses ripple arithmetic
  and the least-area feasible bank. Local speed pricing evaluates the
  generated candidates only.
* **false** keeps the generic mapping for every block without its own attribute.
* **::[synth.ware.direct=auto|false|smallest|fastest]** sets the same choice
  for one block: an addition, a product or a memory (in Verilog,
  `(* \synth.ware.direct = "fastest" *) reg [31:0] rf [0:31];`). A module or
  block attribute applies to every such operation inside it. The attribute wins
  over the option, over every plan of the `auto` search and over the
  operation's other source attributes. `false` keeps the block generic.
  Without an attribute, an addition or product that only computes the place of a
  word in an array (`index * width + offset`) gets no circuit: the select decodes
  the index itself, and behind an adder it would be a shifter over all the bits.
* **synth.ware.seed** defaults to true. Set it to false to measure the same
  generated design with the ordinary initial placement. On a fresh cell placement
  the placer can apply relative positions after the quadratic seed. A supplied
  start map, restart, previous placement or fixed cell takes precedence.
  `-d ware-seed` reports how many occurrence groups it initialized.
* **synth.place.macro.ware_as_macro** selects which generated blocks to
  group during an existing whole-design macro plan. The default
  `all` groups both register files and adders, equivalent to
  `memory,add`. Choose `memory` or `add` to group just that kind, or
  `--set synth.place.macro.ware_as_macro=` for floating cells. This option
  leaves the SRAM threshold and the decision to run macro placement unchanged.

  Each zero-halo rectangle encloses the packed LEF footprints. External
  pins retain their offsets inside the packed cells, including pins in
  the interior. The solver skips purely internal nets. The native macro
  alignment and snap stages see equal-sized blocks. Macro legalization
  keeps the rectangles disjoint from one another and from SRAMs. SRAMs
  retain their normal halo and routing-track constraints. After track
  alignment, a conflict triggers a second legalization with SRAMs held
  in place. At handoff each cell inherits its translated position and
  can move independently during final placement.

  Grouping applies to batch macro placement with deferred cell
  legalization. Interactive, H2D, bus untangling and constrained solves
  that need individual nodes keep the full model. Check `-d ware-macro`
  for block and cell counts and `W/synth/place/flow.json` for macro and
  final-stage costs. With snap or alignment on, `macro/alignment.json`
  records the temporary rectangles in `temporary_ware_macros`. Only
  actual macros appear in `macro/fixed.def`.
* **synth.place.macro.measure** writes the area and placement-RC setup
  estimate after the grouped cells have their own pin positions. To screen a
  floorplan without final placement or routing, add
  `--set synth.place.final=false --set synth.place.macro.measure=true`
  to a full placement command with a Liberty file, LEFs, RC and SDC, and
  leave routing off. Read `W/synth/place/macro_handoff.json`, or
  `W/synth/place/macro/macro_handoff.json` in a two-stage run. Compare
  `die_area_um2` and `frequency_mhz`. The fast timer reports frequency
  only for a verified single full cycle and shows the critical endpoint.
  Provisional cells can overlap and a good estimate still needs GR.
* **synth.place.legroute.plan.learn=on** records the stopping point.
  The default `auto` uses a matching record and `off` ignores it.
  A matching record lets a repeated tile-based solve
  stop inflating cells at an accepted placement whose congestion pattern
  previously passed the real-capacity check. A workdir with incremental
  reuse enabled holds the fingerprint in `place_cache/plan_tile_fit`.
  The gate reroutes and checks real capacity afresh. The optional
  `history_hit` in `final/legroute_plan_selection.json` identifies a
  match. Changed coordinates or local demand require new feedback.
  To search utilization on a generated core, `synth.place.utilization=0`
  uses the existing area search and its workdir history.
* **pass.bsyn.ware_plan** sets recipes by hand, as `key=recipe,...`, with recipes
  `auto`, `smallest`, `fastest`, `logic` and the adder recipes below. The key is
  an instance name such as `_g_mult_5d1c03aa_0`, `@module` for an operation that is a
  whole module, `memory` for all register files, or `*` for the rest.
  `auto@200` prices an individual block against a 200 ps budget.
  `*=carry4` measures one recipe everywhere.
* **synth.wire_spread** defaults to `color`: the length of an unplaced net,
  generated or not, follows the area of its color. The prices of candidate
  recipes still pack the cells of a net together. See [wire length](measurements.md#wire-length-before-placement).
* **synth.memory** still determines which memories become flops. Use
  `--set synth.memory=flops` to request that realization for the comparison.
  An operation the generator accepts gets a module of its own when it sits in
  a larger region. A standalone operation is bound in place.

## Instance names

A generated cell is named `_g_<role>_r<row>_c<column>_<serial>`, for example
`_g_csa_r3_c17_42`. Roles are `pp` (partial product), `csa` (compression),
`cpa` (carry chain), `cla` (lookahead), `dec` (decoder), `hold` (storage
feedback) and `rd<port>` (read path). An operation inside a larger module is an
instance `_g_add_<module>_<n>` or `_g_mult_<module>_<n>`, where `<module>` is a
hash of the name of the module, so the path of a cell names its block.
Operations keep their name under every plan and when other modules change. Storage bits keep
`_mem[row][bit]`, which equivalence checking pairs by name. Names survive
Verilog and DEF, where attributes do not. [identity.hpp](identity.hpp) writes
and parses them. The cover search uses them to find the slack of each block.
The sizer does not read them yet.

## How to extend the generator

1. [Generator](generator.hpp) operates on the private synthesis copy.
   `extract` uses the existing ware specializer to share eligible arithmetic
   definitions and preserve the typed boundary.
   Memory lowering calls `claim` after specialization and pruning, before RTL
   expansion. Decline unsupported semantics here. An accepted memory must
   reach the mapper with its named interface intact.
2. [The builder](generator.cpp) populates a fresh region with ordinary named
   instances and explicit bit connections. Single-output matches use the same
   pin permutations as tmap. The [paired-cell scan](paired_cells.cpp) checks
   both functions over one physical input order, handles swapped lanes and
   inverted results, and excludes forbidden masters. Area is charged once
   per instance. Sizing, fanout handling, virtual trees and STA see the nets.
   New direct bodies have no generic cut evidence and are rebuilt on an
   actual mapping invocation. The mapped cache and BSYN recipe distinguish
   direct and generic runs. The placement record stores boundary times for
   the critical occurrence of a shared definition.
3. Each cell carries a logical row and column in `attrs::ware_slot`.
   [Layout](layout.hpp) packs co-located cells, aligns columns across rows
   using actual master dimensions, folds wide arrays by whole columns and
   orients each occurrence toward connected external pins. Its center follows
   the initial placement. All cells remain movable.
4. Add an end-to-end case to [generator_smoke.py](generator_smoke.py),
   [adder_smoke.py](adder_smoke.py), [product_smoke.py](product_smoke.py)
   or [memory_smoke.py](memory_smoke.py) and compare timing on the same RTL.
   The original Verilog models live in [tech/rtl](../../tech/rtl/).

### Supported circuits

* A single LGraph `Sum` can add and subtract any number of operands, each
  with its own width and signedness. The generator keeps only bits that
  reach the output. It combines known literals and the corrections for
  negative bit weights modulo the output width. Unknown literals stay
  with the mapper. A narrow operand contributes only its own columns.
  For `x + constant`, bits below the first set bit pass through. The
  first set bit inverts x and starts the carry. Higher fixed bits use
  AND or OR for the carry and XOR or XNOR for the sum.
  For a single variable plus a constant, `carry1` and `sklansky` try
  wide prefix gates. With a mux and prefix gates, `csla` starts four-bit
  groups at the first set bit. It computes carries between groups with
  a prefix tree. Within each group the first bit uses XOR or XNOR with
  the incoming carry. The other bits select between two local sums.
  Both variants match group functions in either phase, merge uniform
  runs with wide gates when available, and split unmatched functions.
  The reported names are `constant-add-prefix` and `constant-add-csla`.
  Multi-input sums share the product generator's carry-save reduction
  and finish with one carry-propagating adder. An unsigned one-bit
  third input can feed the carry-in directly.
  `ripple` (`rca`) uses a chain of paired stages. `carryN` gets a prefix
  carry every N bits. A sum of two variable operands counts these groups
  from the top. Its carries come from a small tree over the groups, which
  builds each node from the smallest cell for the phases that exist, and
  full adders ripple inside a group. Two gates replace a full adder in
  the lowest bit of a difference, or where nothing reads the carry, if
  they are smaller. The automatic search tries many group sizes, because a
  few large groups are often the smallest form that fits a window.
  The one-bit prefix schedules are `brent`,
  `han_carlson`, `ladner_fischer`, `sklansky` (also `carry1`) and
  `kogge_stone`. `cska` and `cska_variable` skip groups with a common
  propagate. `csla` computes later groups for both carry inputs.
  A grounded FA input supplies the HA function if no legal HA exists.
  With only legal HAs and an OR or NOR, two HAs and the union of their
  carries supply a full stage. An unsigned one-bit increment or decrement
  can use a chain of HAs propagating the carry or borrow.
  FAs alternate the polarity of the operands and the carry
  in a ripple chain when that saves inverters. Prefix trees can consume complemented HA lanes directly.
  The parallel prefix candidate computes parity separately from carry.
  Inverted operands give it generate and propagate using NOR and NAND.
  It consumes the available carry phase with XOR or XNOR.
  Without paired stages, an adder can use single-output XOR, AND and
  AND-OR gates or their complemented forms. The generator shares the
  propagate signal across sum and carry. A missing AOI21 or OAI21
  does not disable prefix generation. The binder can use a wider
  equivalent with a neutral input or compose the carry from simpler
  gates. It matches truth tables, including pin permutation and output
  phase. A two-input NAND or NOR can implement its dual by inverting
  both inputs.
* Two-input products accept signed or unsigned operands of at least
  two bits, including unequal widths and truncated low results. Only
  partial products that can affect the result are generated. A negative
  partial product uses the complemented gate and a Baugh-Wooley bias.
  Dadda compression reduces the columns to two rows with paired cells
  or separate gates. Inverting adders can pass complemented lanes to
  later compressors. A hybrid uses paired FA and HA compressors followed
  by an independent parallel prefix adder. The compressor cells retain
  both outputs even if the final carry tree uses only single-output
  gates. A parallel alternative computes majority and parity
  independently, leaving the latest term for the last XOR when a three-input
  XOR is unavailable. On a timed library the generator tries two drive
  choices for this compressor tree. One minimizes each gate's own delay.
  The other also charges its input capacitance to an upstream inverter.
  Pricing the resulting circuits under their actual fanouts lets the
  library decide whether extra drive helps. Automatic timing compares ripple, grouped and
  prefix final adders. The result keeps its sign for wider consumers.
  Constants, repeated operands and explicit multiplier selections stay
  with the generic mapper unless a source attribute takes precedence.
* A register file can have multiple rising-edge writes, masked lanes,
  synchronous and asynchronous reads and a non-power-of-two depth.
  Writes resolve per lane in program order. Pairwise bypass comparators
  implement forwarding before the read register. Old-data reads use
  committed state. A constant reset image can be implemented by synchronous
  selection or per-bit asynchronous clear and preset masters. A library
  with only asynchronously resettable flops can hold unused clear and
  preset pins inactive on storage and read registers. A repeated
  reset word is shared at the column inputs for one writer.
* Storage uses phase-matched muxes and flops. Eligible single-writer banks
  can also try row or lane clock gates with characterized enable checks
  when clock gating is requested. The gate of a stored word has the name the
  mapper gives it, so the timer compares the same check in both covers.
  Read choices include binary mux trees, one-hot product reductions,
  eight-word local groups with a mux above, and muxes on the low address
  bits in front of a one-hot reduction (`-low4` with a four-way mux cell,
  else `-low2`). A four-way mux can consume two address bits at once.
  Decoded reads can trade address fanout for a shallower tree using
  three-bit predecoders or a single four-bit decode.
  The write decoder can absorb the lane enable into a single product
  or into the last stage of the shared address decode.
  The generator declines independent clocks, bulk updates, runtime initial
  buses and unsupported reset images before RTL lowering.
* A bank holds its own buffers. A select, decode or data net gets the
  stages and strengths that make it fastest with the wire of every stage
  counted, as the mapper does for the logic it covers. Sizing and every cover
  comparison then see the bank as it will be built. The price of a bank adds
  the lateness of its reads and of its writes, so that a slow write network
  cannot hide the difference between two read networks.
* A register file of at least 256 bits with at most three ports is
  generated in every cover of the `auto` search, including the first one, and
  never competes with a mapped version. The search still measures its forms:
  after `fastest`, a late bank tries `fastest2` and `fastest3`, the best
  candidate of the second and third fastest read structure. The estimate
  separates structures only within about ten percent, and the design timer
  decides between them. The bank also gets these trials when the search
  otherwise stays inside a few critical regions. Smaller banks and banks with
  more ports compete with the mapper. `synth.ware.direct=false` turns the
  generator off for every size.
* The local price model isolates a boundary bit with multiple internal loads
  using a buffer or two inverters. With BSYN virtual data trees the generator
  leaves those loads connected directly to the bit. Whole-design timing
  plans the stages and realization builds them. Other flows keep the local
  isolators. Clocks remain with CTS. `-d ware-direct` reports the maximum
  input fanout in the isolation model, whether the inputs are virtual,
  emitted cell count and area, target, estimated delay, number of choices
  and recorded ports. `-d ware-decline` shows rejected memory pins.

## Checking RC estimates

Generate small Verilog designs with Python alone. Each design has a clock
constraint and two copies of the same block between registers. The suffix
selects the bit width. The `logic` block combines a shared select with XOR,
rotation and AND. The other cases exercise addition, multiplication and an
eight-word register file with two read ports.

```sh
python3 synth/ware/rcx.py W --blocks logic8 add8 mul4 rf4
```

Each subdirectory holds `m.v` (top `m`) and `m.sdc`. Add `--run` to generate
one nominal deck and run the four stages with the repository's synthetic
technology. The runner leaves utilization at the synthesis default.

```sh
bazel build -c opt //lhd:lhd //tech/lhdfake2n:base
python3 synth/ware/rcx.py W --blocks logic8 add8 mul4 rf4 --run
```

For another technology pass `--liberty cells.lib --lef tech.lef,cells.lef`
and optionally `--wire-rc setRC.tcl`. Give `--rcx-rules W/derived.rules` to
reuse a deck or `--rcx-rules ""` to disable it. Use a fresh workdir for
each new deck. Without `--blocks`, the runner uses `logic8` and `add8`.
Use `--mapper bsyn` to exercise backward synthesis.

Each case keeps `map.spef`, `place.spef`, `gr.spef`, `dr.spef`, the synthesis
reports and `lhd.log`. The [SPEF comparison](../bsyn/compare_spef.py)
writes per-net errors to `errors.csv` and histograms to `comparison.txt`.
It matches unique driver and sink sets so physical edits can reduce the
sample count. Capacitance includes incident coupling. Resistance is the
largest driver-to-sink path resistance. The sum ratio is prediction over
DR, while the histograms use DR over prediction. The workdir's `summary.csv`
splits the totals by block, stage and clock or signal using the routed DEF's
`USE CLOCK` attribute. A missing group has no matched nets.

## Fast comparison

```sh
bazel test -c opt --config=all //synth/ware:all
python3 synth/ware/compare.py "$LIB" --node 130 --blocks add --widths 4 8 --prove
python3 synth/ware/compare.py "$LIB" --node 130 --period 4 --search --recipes smallest fastest auto --prove
python3 synth/ware/compare.py "$LIB" --node 130 --mapper bsyn --blocks mul rf --prove
```

Supply the process node of the selected library. Use `--period` in the
Liberty time unit to sweep a timing objective with `--recipes auto`. The script prints paired
generic and direct results. Use `--search` to include normal synthesis
optimization, report the published choice and show the area delta. Without
it the script compares isolated generator recipes. A fallback has its own label. Positive period
change means slower. `--prove` requires a full, unbounded LEC verdict for
each direct arm. Tests use repository fixtures, including synthetic cells
with unfamiliar names, negative phases and a forbidden master.

See [measurements](measurements.md) and the [longer-term proposal](../ware.md).

## Inspect a routed placement

Use the DEF written by LiveHD at the end of the global router
(`--until global_router`). Pass the cell LEF and, for generated macros,
the SRAM LEF. Omit the SRAM argument on a design without macros.

```sh
python3 synth/ware/memory_map.py W/synth/place/out.def \
  --lef cells.lef W/synth/sram.lef --stage 'After global routing' \
  --title 'Register files' --out memories.html
```

Open the self-contained HTML in a browser with DecompressionStream support.
Choose **By function** or **By bank**. Selecting a bank isolates its
cells and fits their bounding box. **Fit die** restores the full design.
The companion CSV reports cell counts by role, summed LEF area and the
bounding box in microns for each bank.
Each row is a physical occurrence. A memory-specific decoder, hold gate
or read gate distinguishes generated banks from unrelated state or
arithmetic input buffers. Modeled SRAMs have their own color. The map
uses the component origins, orientations and dimensions, with a minimum
screen size for visibility. It does not display wires or certify legality.

For technology-independent calibration of internal generated nets against
SPEF, see [Local wires in generated blocks](../bsyn/rcpred.md#local-wires-in-generated-blocks).
