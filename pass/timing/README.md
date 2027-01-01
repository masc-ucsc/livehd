# Fast timing engine (`pass/timing`)

A small native timing engine for the loops of synthesis and placement, in single precision, that times
several Liberty corners in one walk.
OpenTimer stays for the report and for validation. Namespace `livehd::timing::fast`.

Placement passes numeric Steiner trees to the engine at GP checkpoints. OpenTimer and file exports
can request named parasitics from the same trees. BSYN and tmap consume timing feedback saved by synthesis.

## Layers

| File | What it is |
|---|---|
| `cell_types.{hpp,cpp}` | The cells of N Liberty corners as one table of types. Pins, arcs (delay, launch, setup, hold), pin capacitance and electrical limits per corner, NLDM tables pooled in `float` with shared axes. `lookup` is the interpolation of `liberty::timing::Table::lookup`. |
| `netlist.{hpp,cpp}` | A mapped netlist as numbers: cells with a type, pins as consecutive indices, nets with one driver and a list of sinks. Ports are cells of two built-in types. `finalize()` levelizes the pins using the characterized timing arcs. Levelization cuts a cycle at a pin and reports the cut. |
| `engine.{hpp,cpp}` | Late arrival and slew forward, required time backward, for every corner; early arrival on the hold corner; endpoint slack, per clock WNS/TNS and achievable period; criticality; electrical limits; the worst path. |
| `pi_response.{hpp,cpp}` | For `synth.timing.driver_load=effective`, the edge that a gate makes when its wire has resistance: the effective capacitance, the slew at the gate, and the delay and slew at a reader. |
| `bind_graph.{hpp,cpp}` | A mapped hhds graph to a `Netlist`: Liberty Sub instances, the bits of the ports, and the wiring nodes (`get_mask`, `set_mask`, `concat`, constant shifts) resolved bit by bit down to the driving pin. `bind_graph` binds one flat body; `bind_hier` binds the instance hierarchy in place (no flattened copy): every module instance is a context, a connection crosses an instance boundary only at the module IO (a declared port is a cast: unsigned reads 0 above its width, signed repeats its top bit), and cells carry the dotted instance names a flattened copy would have. `Bound_names` gives the constraint reader the instances and nets of the graph by name. |
| `report.{hpp,cpp}` | `lhd synth`'s timing.json: the synthesis path binds the mapped hierarchy with `bind_hier`, writes the wire estimate (a star per net, Elmore in closed form) straight into the engine and evaluates once; a placed design goes through the `Physical_ranker`, whose RC is named by pin labels. |
| `sdc_tcl.{hpp,cpp}` | The small Tcl that constraint files are run in: words, braces, quotes, `$var`, `[command]`, lists, `expr`, `if`, `foreach`, `for`, `while`, `proc`, `catch`, `error`, `format`, `string`, `regexp`, `lsearch`, `lsort` and the other list commands. |
| `sdc.{hpp,cpp}` | The SDC commands on top of it: a constraint file run against a design gives a typed `Sdc` (clocks, IO delays, loads, driving cells, exceptions, clock groups, limits) and the flat list of the commands it ran. |
| `sdc_resolve.cpp` | A typed `Sdc` to the engine's `Constraints` for a netlist: objects to pins, clocks to source pins and clock relations, exceptions to cut pins, excluded endpoints and launch groups. |
| `cell_types_probe.cpp`, `fast_timing_probe.cpp` | Manual tools, below. |

## What it times

Combinational delay arcs; rising- and falling-edge flip-flops with ideal or propagated clocks (clock to output, setup and hold); primary
inputs (delay, transition, a driving cell) and outputs (delay, load). Cell delay and output slew are looked up
at the input slew and the **total** load of the net (pin capacitances, plus a wire model when one is given), or at the
[effective part](#the-driver-of-a-long-wire) of it on request;
rise and fall are kept apart; the worst arrival and the worst slew win at a merge. Hold is the fastest corner
with minimum arrivals. An ideal clock has zero insertion delay. A propagated clock uses the clock-network cell and wire delays. A clock source is a port or a pin of a cell (the output of a macro, a divider), and the network of
a clock ends where another clock is made (a generated clock). An output port inside a clock network forwards
the clock and is not a data endpoint. The electrical checks are the Liberty slew and capacitance limits and
the fanout limit of the design (`set_max_fanout`).

A transparent data latch needs Liberty data-to-Q and opening gate-to-Q arcs and a setup check on the
closing edge. Its output can follow data during the open phase. The engine carries borrowed time across
opposite-phase latches using the declared clock waveform. A constant gate selects transparency or storage.
An odd number of inverting cells between the clock source and a gate or clock pin swaps its edges: an
active-high latch behind a clock inverter opens on the source fall, and a rising-edge register there
launches and captures on the source fall (a half-cycle path to and from the registers on the true clock).
This needs the falling-edge phase tables. The timer builds them for falling-edge
arcs, characterized data latches and recognized edge-sampled clock gates,
including gates built entirely with rising-edge flops and inverters.
Without phase tables an inverted register clock is reported as unsupported.

`Report::unsupported` lists missing device models, unresolved clocks, unsupported clock phases and
combinational-loop cuts. Timing downstream of a cut is approximate. Only a pin of a loop is ever cut, never one behind
it, so a register that reads a loop keeps its setup check. Where the paths enter the loop through another input of a
cell, the cut is at the output of that cell: it takes the feedback alone and leaves those paths timed. A loop that
branches takes several cuts, and how many depends on its cells. `Netlist::loops` counts the loops themselves, so that two
netlists of one design can be compared.

Many cells have several arcs between two pins, each with a condition on the other inputs (`when`), and one more without a
condition. That one is the default for the states that the conditions leave. The timer does not use it where they cover every
state: it could only make a path longer than any state of the cell can. Sign-off timers count it all the same unless told
otherwise, so the paths through many XORs come out longer there. `synth.timing.default_arcs=true` (default false) does what
they do, for a design that such a timer judges. Late arrivals take the maximum and early ones the minimum over the same arcs.

Characterized asynchronous memory reads follow their Liberty address-to-output arcs. Clocked macro writes retain their sampled setup/hold checks. Uncharacterized native memory inputs carry zero assumed capacitance. A characterized pin supplies its library value. A memory module that still has its body binds as the Liberty cell of the same name when the libraries have one (`has_memory_view`): synthesis times its netlists with the macros that replace the bodies at the end.

The pins of a native memory are no ports of the design. `[all_inputs]`, `[all_outputs]` and `[get_ports ..]` select ports of the
top only, so an input or output delay on all of them leaves the memories alone. The word that a memory reads starts at its
clock edge, without an access time. Each pin that it samples has until the next rising edge of the clock of its memory
port, whichever clock the constraints name first. A port without a clock (an asynchronous read) uses the clock of another
port. A memory that samples on the falling edge is timed as if it did on the rising one.

### The shortest clock

`Synth_timing::clock_reach` gives the shortest period of each clock that a netlist passes setup with. The edges a clock
captures on move with its period (`set_setup_periods`), half cycles and multicycle paths included. Hold, IO delays,
`set_max_delay`, latencies and uncertainties keep their values. Between flip-flops no arrival depends on the clock, so
one look at the endpoints gives the answer. An open latch passes on time that does depend on it. Then the design is timed
again at the period the paths ask for until both agree, 12 times at most.

The final fast STA report records `setup_summary.clock_frequencies` for passing and failing clocks.
The limiting check determines `min_period_ps` and `frequency_mhz` is one million divided by that period.
Both clock edges contribute to the same row. Each row also reports separate setup limits under
`path_groups.reg_to_reg` and `path_groups.port`. A path touching a primary data port belongs to the
port group. The internal pins used to time memories count as state. When latch borrowing can affect the
faster group, the timer also solves for its period independently of the limiting group.
WNS and TNS use the original deadlines, including fixed
`set_max_delay` checks. Those fixed checks cannot determine a clock period. Placed latch trials reuse
the settled wire model. See [the synthesis report](../../lhd/README.md#maximum-frequency-per-clock).

At a clock far out of reach the borrowed time adds up over the cycles, and the worst slack says little about the clock
the design can run at. The unplaced report also lists `setup_summary.shortest_periods_ps` when setup fails.
A search can time a design against other clocks with `Report_inputs::setup_periods`.

### Gate control deadlines

`Engine::gate_checks` checks the enabled Liberty arcs for a single common
closing edge and capture pin. A finite minimum slack by itself can hide a
missing transition or a hold check on a different edge. `hold_check` reads
the evaluated minimum check without rebuilding launch origins.

For a discrete gate, the timing check belongs to the data pin of each
enable latch or sampling flop. The local edge must match the Liberty
storage function. Clock inversion selects the corresponding source
phase. Insertion prediction follows that phase through the gate and
downstream clock logic and uses the maximum delay over all branches
served by the same enable. Propagated clocks use actual insertion.
When two branches use separate copies of a gated clock, the timer and
PCRS match the enabling inputs and their polarities through the copies.
Complementary outputs qualify only when the downstream gate and the
storage element require opposite phases. A different enable prevents
the match, even if both branches have the same primary clock.
The routed audit marks the D input of an enable flop with
`sampled_enable` and retains its physical flop identity.

For a routed fast-timer run with `synth.clock.tree=true`, add
`--set synth.clock.audit=true`. The default is off. The driver rebinds
the delivered design after sizing and hold repair. The audit in
`synth/route/clock_audit.json` lists each Liberty input of a sequential
cell, memory, latch or ICG, including missing checks. The physical cache
keeps the audit and repair reports with the routed DEF. A bare
`lhd synth` in the synthesis directory checks the audit content hash
before reusing the previous result.

For this audit, the final placed report uses the same setup views as
the route ranker. Hold uses the last view. The engine keeps one set
of path predecessors. If a different corner determines worst setup,
the preview and final timing passes retrace that corner on the settled
wire model after the SI iterations. The path in `setup_summary.worst_setup`
names its `corner`, which must agree with `path_corner` in the audit.
The audit includes nonconstant output ports in `outputs` with the same
per-transition slacks as data and control pins.

The audit also records `instances` as pairs of instance name and cell
type. Each `signal_nets` row lists the driver followed by all its sinks
in the bound timing graph. It includes nets with at least one sink.
Top ports use `PIN:name` and cell pins use `instance:pin`. These rows
let clock fallback check the routed DEF even when export renumbers nets.

If a nonreference Liberty corner lacks a cell or a matching usable arc,
the fast timer can still estimate delay and slack with reference tables.
The clock audit lists the affected corner, instance pins and check or
delay in `borrowed_arcs`. It visits instantiated cells and enabled arcs,
checking setup only in setup views and hold only in the hold view.
Clock fallback rejects these estimates. A positive slack from a borrowed
table cannot certify a change to the clock tree.

The clock audit's `model_conflict` is null when the active cell models
agree. Otherwise it names the first conflicting master, property and
library pair. The cell table compares pin roles, output equations,
integrated gate style and storage groups with the mapping library.
For expressions over up to six primary cell inputs, matching truth
tables also establish equality. Larger or unsupported equations and
state tables must match as parsed. Different characterization data
such as delays, capacitances and pulse limits are expected. Only
instantiated masters can disqualify the current implementation.

Data and control rows give setup and hold slack in ps by active corner
and data transition. Each transition takes the worst slack over launch
groups, pairing arrival and requirement in the same group. A null slack
means no timed path. The setup and hold edge masks use bit 0 for rising
capture and bit 1 for falling capture. Fixed inputs are identified separately.
A missing complementary check, an untimed cell or an unsupported constraint
requires investigation before accepting a change.

Clock rows give early and late arrivals and slew, plus the width of each
open phase at the sink. The audit includes the source high time in ps
and the source edge that opens each phase. For a propagated primary clock, each width uses
the source duty cycle and the earliest closing insertion minus the latest
opening insertion. An inverter swaps the source phases. A nonpositive
width fails. The minimum is the largest applicable Liberty scalar or
table value at that corner. A single declared phase counts as one check.
An unspecified opposite phase contributes no characterized limit. An
ideal clock, a generated clock or an unsupported or missing pulse model
cannot establish coverage. This analysis assumes a fully open gate.
Verify functional gating separately.

BSYN can request `Options::predict_gate_insertion` on ideal clocks. Taking
balanced leaf arrival as zero, the gate must close early by the largest
delay from its clock input to a receiving clock pin. The estimate uses the
existing marked clock branches, characterized delays, loads, output slew
and wire delay for each transition and corner. A recognized noninverting
discrete fork applies its branch estimate to the latch check. Propagated
clocks and scheduled pin latencies take precedence. An ambiguous traversal
or missing delay table gives zero reserve. A net with more loads than
`Options::clock_fanout` is timed as the tree that the clock step will build.
The gate then drives the branches alone, and every level of the tree adds the
delay of one full leaf. With zero every net is timed as it is.
Only the setup requirement moves. Hold gets no credit for the prediction.
See [BSYN gate controls](../../synth/bsyn/README.md#gate-controls).

## Setup targets

`synth.timing.targets=true` attaches occurrence-specific optimization targets to
native timing feedback. `synth.timing.window_percent` sets the setup window
per timing relation and corner. `synth.timing.max_cell_percent` limits the
ranked set to a percentage of the timed editable mapped cells. Both settings
default to 15%. Sinks receive individual branch scores, so different sinks on
one net can get different priority. The legacy OpenTimer annotation continues
to serve the reporting interface.

## Launch groups

Every start point launches in one **group**: the flip-flops of a clock in the group of that clock, an input
port in the group of the clock its delay names. The arrivals, slews and required times of the groups are kept
apart (the state of a pin is per group, per corner and per transition), and an endpoint checks each group
against the relation between that group and its capture clock:

- the setup relation is the time from a launch edge to the next capture edge (the period, for one clock;
  the smallest distance over the common period for two clocks of different periods), the hold relation the
  capture edge that must not catch the data;
- a false path or an asynchronous group between two clocks makes the relation infinite: no check;
- a false path from some start points to some endpoints removes those endpoints for that group only;
- `set_max_delay` is a relation too: between two clocks, or of some endpoints (for every group, or for the
  group of the ports it starts from).

Two clocks can share a group when they relate to every capture clock in the same way. With G groups the
per-pin state and the walks are G times larger. A group that does not reach a pin costs no table lookup
there. Primary inputs therefore share the group of the registers, unless synthesis gives the paths of ports
a period of their own. A shared group still tells both limits of a clock. `Engine::needed_periods` takes the
two kinds of paths apart in one more forward pass over the stored delays, and the slower kind agrees with the
slacks of the report. `Engine::arrival(pin, corner, transition)` is the latest over the groups and
`required` the earliest; `slack` pairs each group's arrival with its own requirement.

## Timing during sizing trials

The forward walk takes the maximum arrival and slew over the incoming arcs for each output slot.
It records only the final values and the winning predecessor in the undo log. During serial edits,
each engine also keeps up to 16,384 delay and slew results. A hit requires both table IDs, the
input slew and the load, with its resistance, to match exactly. The tables are immutable, so rollback can keep
these results. Parallel timing sweeps bypass the cache.

For propagated clocks, two competing launches may share different amounts
of the capture clock path. The setup check follows the latest arrival back
to its launch first. Its clock credit bounds how far behind that arrival
another path can be and still win. The check queues only the remaining
contenders, following wires and tied predecessors directly. Path reports
retain the pin and transition ordering for ties.

A reader sees the ramp of its driver through one pole, the Elmore delay of its wire. Relative to the ramp, the delay and
the slew behind that pole depend only on the ratio of the two. The engine solves them once per set of thresholds, on a grid
of that ratio, and interpolates to within a millionth of the ramp.

## Criticality

Per clock, the achievable period is the period minus the worst setup slack over the setup corners. When the
target is not met (slack negative) slack is rebased so the worst path has zero, per clock and per corner;
when it is met the SDC period is the reference. Criticality is `clamp(1 - slack / window, 0, 1)` with
`window = window_fraction * achievable period` (10% by default), and the largest over the corners. `rank()`
leaves the required times rebased; `evaluate()` ends with the true ones.

## Measurements

sky130 hd and asap7 RVT (OpenROAD's test copy), 2026-11-11, one thread.

**Cell tables** (`cell_types_probe`, parity against `liberty::timing::Table::lookup` on random queries
including extrapolation):

| Corners | Liberty text | Load | Tables | Axes | Pool | Worst error |
|---|---|---|---|---|---|---|
| sky130 ss, tt, ff | 38.6 MB | 0.63 s | 17,274 | 798 | 5.3 MB | 0.005 ps (3.5e-6 relative) |
| asap7 RVT ss, ff (5 files each) | 92.4 MB | 1.43 s | 41,772 | 8 | 10.2 MB | 0.002 ps (2.7e-6) |

**Designs** (`fast_timing_probe`, mapped by `lhd synth synth.place=false`, tt corner, zero wire, primary inputs
launched at 0, clock 10 ns). OpenTimer is `lhd pass opentimer` on the same netlist and library.

| Design | Cells | Evaluate (1 corner) | Evaluate (3 corners) | Engine B/cell (1 / 3 corners) | Longest arrival vs OpenTimer |
|---|---|---|---|---|---|
| picorv32 | 9,463 | 7 ms | | 312 | +1.1% (top ten endpoints +1.0..+2.0%, same order) |
| dino | 30,375 | 36 ms | 61 ms | 315 / 584 | +1.3% (top ten +1.0..+1.3%, same order) |
| minion | 648,980 | 0.73 s | 1.35 s | 307 / 568 | +0.4% (top ten +0.40..+0.41%, same order) |

OpenTimer on minion: 45 s and 6.4 GB for the pass (about 6 KB per cell is its timer model). The engine's state
is 199 MB for one corner, plus 64 MB for the netlist (27 B per pin); the process was at 1.1 GB, almost all of it
the flat hhds graph and the library that the binder reads (`bind` is 3.3 s, flatten 2.2 s: graph access, not
timing). The engine is consistently 0.4 to 2% above OpenTimer, which is the cost of taking the larger of the
rise and fall pin capacitance and the worst slew at a merge.

Minion has 4,004 combinational loops (mostly state built from gates); OpenTimer cuts them silently and its ten
longest endpoints are all behind them. Without the cut those pins were untimed and the comparison was empty.

## Wire, SDC and placement ranking

Before placement, a net has one estimated length. The driver sees the capacitance of all of it plus the Liberty pin
loads. The pin loads are not part of the estimate: they follow the size of the cells. A placed net uses its pin-based
Steiner tree and directional routing-layer RC.

**The readers of a net share its wire.** They hang on a common trunk, so the resistance on the way to one reader also
charges the others. `Wire_sharing` in `core/wire_estimate.hpp` has the equation, with the constants of
[the BSYN wire model](../../synth/bsyn/rcpred.md):

```
delay  = R × (metal + pins)
R      = the resistance of the way to a reader: length / ways(n) of wire, and the vias on it
metal  = the capacitance of one way × (0.5 + 0.083 (n - 1))
pins   = 0.83 × all pins of the net + 0.17 × the reader's own pin
```

`ways(n)` is the square root of the number of readers, or more for a net so wide that the metal at its leaves needs it. A
net with 64 readers has nearly all of its pins behind the resistance of each way. With a private branch for every reader
such a net would look many times faster than it is. The timer, the sizers, the backward search, the generated blocks, the
fanout trees, the cells of a placement that have no place yet and `synth.map.spef` all use this equation. In the SPEF a net
is a trunk with one branch per reader (`Wire_trunk`) that has the same Elmore delays, so an external timer agrees.

An edit session keeps the estimated metal of the nets it does not change. A resized cell changes the pin load of its input
nets, and so the delay to every reader of them. Whoever gives a net other loads estimates it again with `Star_estimate`, as
the next full evaluation will.

A placed net brings solved delays and no resistance (`Wire_model::from_delay`). The timer divides each delay by what the way
to that reader charges at the loads of that moment, so the delay follows an edit in the same way. For a single reader on one
kind of wire that is exact.

### The driver of a long wire

The tables of a cell are measured with a capacitor at its output. The resistance of a long wire hides the far part of the load:
little charge gets there while the cell switches. The cell is then faster than its tables say at the total load, and its edge
ends later. For the stages of a clock trunk that is a good part of the delay.

By default the timer does not count this: every driver sees the whole load. `synth.timing.driver_load=effective`
(`Timing_model::effective_load`) does, for all steps that time with this engine. It is closer to a sign-off timer and costs
some runtime. A solved net then also has a pi (`Net_solver`): the near capacitance, and the far one behind a resistance, with
the first three moments of the load of the tree. `Pi_response` does the rest:

- The *effective capacitance* takes the same charge as the pi until the end of the ramp that the cell makes. The delay is the
  table at that load. The resistance of the cell is the slope of its delay table.
- The slew at the output is the table at that load, stretched as the pi stretches the edge.
- A reader sees that edge through one pole, the Elmore delay of its way. Its delay and slew come from the output slew, the pi
  and that delay. The cell itself hardly matters there, so one typical cell stands for all.

All of it depends on ratios of times only. It is solved once per set of thresholds on two grids, so a stage costs a few table
lookups more. A result depends on its inputs alone, and a trial that is rolled back gives the same numbers again. Edits keep the
resistance and the near part of a solved net and move the rest of its load. `wire_delay` stays the Elmore delay.

An estimated net, a virtual tree and the predicted insertion of a clock gate have no pi: their drivers see the whole load.

Pins with a range of capacitances (`rise_capacitance_range`) load the early edges with the low end and the late ones with the
high end. The cell tables always count that, and with this option also the delay of the wire (`Wire_model::sink_spread_ps`).

**Against a sign-off timer** that reads the SPEF of the same wires (`synth.gr.spef`), three conventions remain with these
options. It takes the
slew of a driver from the waveform that it fits through the delay thresholds, for a short wire too; this timer starts from the
slew of the table, which was measured. It merges the slew of inputs without an arrival; here they count only when they arrive.
And it times a latch input against the opening edge; here the check is the closing edge and the output follows the data.

**Length.** `synth.wire_spread=color` (the default) follows what a placement does: it keeps connected cells together, so a
reader is a few cells away from its driver, however large the color is. Only the readers of a wide net, those in other
colors and the ports of the design are further away:

```
length = min(2.6 n w + spread, 0.75 sqrt(n) S)      w = sqrt(mean cell area / utilization), S = sqrt(area / utilization)
```

| The net | `spread` | `area` |
|---|---|---|
| stays in one color | `0.045 n min(1, (n - 1) / 12) S` | the cells of the color |
| reaches other colors | `0.045 n S` | the cells of all its colors |
| reaches a port of the design | `0.25 S` | the whole design with its macros |

Macros count only for the ports: they do not come between the cells of a color. BSYN can map several colors as one region,
which then counts with all of its cells. The constants are means over placed netlists of 10,000 to 65,000 cells. They
leave about a factor of two on a single net.

`synth.wire_spread=none` packs the cells of the net together: `(2/3) × sqrt(fanout × endpoint_area / utilization)`,
where each distinct connected cell contributes its LEF footprint once. Placement is longer. It is also
the floor of the color estimate, for a net that takes most of a small color, and so is a Liberty wire-load curve.
Without cell LEF, the color estimate reads Liberty cell areas as square microns when the reference inverter has a
positive area. The report calls this `liberty_footprints` when there is no wire-load curve.

Without cell LEF, synthesis warns and uses the Liberty default wire-load curve if present. Otherwise it estimates a
reference inverter side of 16 process-node lengths, then scales its area by Liberty cell-to-inverter area ratios.
When the library omits area ratios, it estimates relative cell size from the input count and sequential structure.
The node comes from `synth.tech_node_nm` when set, else `technology_node_nm` or `process_node_nm` in the library
header, else a library name containing an explicit nm value. Without any length scale or characterized curve it reports pin loads only.

**Planned trees.** A net can be timed through buffers that are not in the netlist yet (`Wire_model::net_virtual`). The engine
picks their strength, the loads per stage, the number of levels and the loads that stay on the driver, and it decides whether
a stage isolates a weak driver. The builder (`pass/tmap/design_fanout.cpp`) reads this plan through `Engine::planned_tree` and
`virtual_root_sink` and puts the same cells into the netlist. Before placement every stage has the wire of a net with as many
readers as the stage has loads, over the region of the whole net: the equations above at that `n`. A plain share of the wire
of the wide net would be too short, because a net with few readers has more metal per reader. Between places the stages
divide the way to a load among them.

With `Tree_order::shield` the engine first times balanced trees. It then goes over the trees with late loads and keeps the
number of urgent loads on the driver that gives the best worst slack, then the best total. Other nets become critical in
those faster trees. The engine therefore looks at the critical nets again, up to six times. A tree changes its order only
for a gain of at least a thousandth of the longest path, so a small edit of the netlist does not turn over the trees around
it. Each round is one more full pass of late timing, and the rounds end when no tree changes.

**Repeaters.** The buffers of `synth.fanout.repeaters` cut a wire, but they do not make it shorter. `attrs::wire_span` on such a
buffer has the metal in front of its input and behind its output. A net has the spans of its cells, and a tree of the length
above over the readers without one. So a chain has as much metal as the wire it replaces, and the SPEF of `synth.map.spef`
has it too. A placement ignores the spans.

Per-length RC comes from an explicit `synth.wire_rc`, routing-layer characterization, or the Liberty wire-load model. With
cell and routing LEF the estimate also has the vias of a way. An extraction deck (`synth.rcx_rules`) or the metal of
`synth.wire_fit` is better than all of these: its resistance and capacitance per track then replace them, with the metal at
the pins and the extra vias of each branching level. Every step of the synthesis sees the same wires as the final report.
With only a node, synthesis approximates a copper local wire of width and spacing two node lengths, thickness two
wire widths, with oxide dielectric. The timing report records the length and RC sources separately.

`wire.hpp`: the Elmore delay and impulse variance of one RC tree (Ω, fF, ps), the same moments as OpenTimer's
`Rct`. `sdc.hpp`: the constraint reader, below. `physical_rank.hpp`: the engine
behind the placement ranking callback, selectable with `--set synth.timing.engine=opentimer|fast|compare` (compare runs
both and logs the agreement per call in the placement's `timing.incremental` log). `--set synth.timing.engine=fast`
also runs the detailed evaluations and the what-if edits of repair on the engine (`Physical_ranker::whatif()`: resize,
add_cell, set_net with rollback, settled incrementally; OpenTimer stays for the final report). A new cell takes its
place in the evaluation order when its first input is connected; while it drives nothing it moves behind a later
driver, so its inputs connect in any order and its output last (the cone restructuring of
`pass/place/resynthesize.cpp` adds multi-input cells this way). When the room between a driver and its nearest reader
is used up, the new cell takes the next room among the later readers of that driver.

The clock search times one whole layout after the other. It solves the wires itself, because it knows which nets did not
change, and gives them to the engine (`Physical_ranker::evaluate_wires`). `Physical_ranker::twin()` is a second session
for a search on another thread. The two share only what neither of them changes, such as the parsed libraries.

A sky130hd ALU comparison using the same placement RC and a 1.5 ns clock with explicit zero output
delay covered all 1,172 final pin labels. The final detailed OpenTimer and native setup WNS were
−1334.5 ps and −1377.3 ps. Both reported +278.0 ps hold WNS. Median absolute arrival and slack
differences were 9.26 ps and 26.23 ps. With no explicit output delays the default output requirements
differ by one period. OpenTimer seeds zero required time and the native placement timer uses the first
clock with zero output delay. Supply explicit IO delays when comparing setup slack between engines.

## Crosstalk (switching windows)

`si.hpp`, `Physical_ranker::set_si`, `--set synth.route.timing_si=N` (1 by default since 2026-12-11, owner: worse but
more realistic; 0 turns it off; needs the fast engine). Without `synth.route.timing_coupling` the pairs come from an
estimated profile: a quarter of each layer's C per adjacent track (the ratio of the picorv32 estimate below), used only
for the crosstalk, the extraction keeps the layer C. The routed extraction counts the coupling to the nets on the two
adjacent tracks as ground capacitance, a Miller factor of 1 for setup and hold alike.
`pass/place/routed_rc.hpp` `route_couplings` lists the coupled pairs (layer coupling_ff_um times the parallel overlap);
each net then gets a switching window per driver transition (earliest hold-walk arrival to latest setup arrival, widened
by half the late slew) and per pair `k = overlap share of the victim window * min(1, victim slew / aggressor slew)`, the
late k against the opposite aggressor transition and the early k against the same one (the window-aware Miller model of
RustSTA's crosstalk.rs). The engine adds `k_late * C` to the late load of the net and takes `k_early * C` off its early
load (`Wire_model::si_late_cap_ff`, `si_early_cap_ff`; one load per net, so the worst transition). The windows come from
the timing they change: evaluate() runs at most N more evaluations and keeps the factors for the next call (warm start).
The correction affects loads only. Post-route sizing and hold repair reuse the window factors.
An opt-in `synth.clock.audit=true` run starts the final evaluation with fresh factors, as signoff does.
When a repair changed the wires, the audit rebuilds the coupling pairs from the delivered frame.
The route's worst path and `qor.route.si` then describe that final evaluation. Without the audit,
`qor.route.si` describes the first extraction. In both cases `base_*` is the timing at factor 1.

Both `--from signoff.timing` and completed physical cache hits restore the recorded pairs.
The physical cache keeps `route/si.json` with the routed DEF and verifies its digest.
The fast timing cache keys on both driver labels and the capacitance of every pair, plus the round count.

picorv32, full sky130hd, 5 ns, an estimated coupling profile (met1 ground 0.09 + coupling 0.045 fF/um per track,
met2 0.07 + 0.04, met3 0.12 + 0.06), 8 gp_seeds, N=2: setup WNS 99 to 249 ps worse (mean 172 ps, 1.8% to 3.8% of the
path), TNS 27% to 110% worse, about 1,300 of 8,800 coupled nets corrected by at least 1 fF (largest 19 to 23 fF); hold
WNS 0 to 1.7 ps worse and hold TNS 0.6% to 6% worse (both slacks drop: a same-direction neighbour speeds the short paths
up). One
round gives 99% of it (seed 0: -1471.6 ps against -1474.2 ps with 2 and 4). About 0.1 s per routed evaluation.

The default (estimated profile, N=1), picorv32 5 ns routed, seeds 0 and 1: setup WNS -1388 to -1638 ps and -1523
to -1757 ps (234 to 250 ps worse), TNS 37% worse, hold WNS 2 ps worse; about 48,600 coupled pairs found in 0.03 s,
run time 1% to 3% longer.

## The constraint reader (SDC)

An SDC file is a Tcl script and the benchmark files use it as one, so `read_sdc` runs the text in a small Tcl
interpreter against the design and returns typed data. It is the one reader of the flow: the fast engine takes
the typed `Sdc` through `resolve`, and `pass.opentimer` takes `Sdc::commands` (the script as the flat list of
the SDC commands it ran: no variables, expressions or control flow; object lists as `[get_ports {a b[3]}]`)
into its own command handlers, so both timers accept the same files. Numbers are in the Liberty units.

Nothing is dropped silently. A command or option that is not modelled, a Tcl error (also the file's own
`error`) and an object that names nothing are listed in `Sdc::unsupported` (`Report::unsupported`, the
`fast unsupported:` lines of the timing log). A failed command is skipped and the script goes on with the
next top-level command. A constraint that holds for all its paths, but in a simpler form than the file asks
for, is listed in `Constraints::approximated` (`approximated` in timing.json, the `fast approximated:` lines
of the timing log). No step stops for it.

| Command | What the fast engine does with it |
|---|---|
| `create_clock -name -period [-waveform {r f}] [-add] [ports or pins]` | A clock on ports or on pins of cells; without a source, a virtual clock for IO delays. |
| `create_generated_clock -source [-master_clock] [-divide_by] [-multiply_by] [-edges] [-invert] target` | A clock of its own period on the target pin or port; the master is the clock on the source (or the only clock). On an output port: a forwarded clock, the port is not a data endpoint. |
| `set_clock_groups -asynchronous / -logically_exclusive / -physically_exclusive -group ..` | No check between clocks of different groups (one group: against every other clock). |
| `set_false_path -from / -to` clocks | No check from the launch clock to the capture clock. |
| `set_case_analysis 0/1` on ports or pins | Propagates constants through combinational Liberty functions and selects compatible conditional delay arcs and transition polarities. Unknown inputs retain every possible condition. |
| `set_false_path -from` ports, pins, cells | The start points are removed (the nets stay wired and loaded). |
| `set_false_path -to` ports, pins, cells | The endpoints are not checked. |
| `set_false_path -through` nets, pins, cells | No path through those pins. |
| `set_false_path -from` points `-to` points | An endpoint exclusion when nothing else reaches those endpoints, a cut when the start points reach nothing else, otherwise a separate group for the selected port or register launches. |
| `set_max_delay D [-from ..] [-to ..] [-ignore_clock_latency]` | The paths may take `D` from their launch edge, in place of the time to the capture edge; the setup time or the output delay and the uncertainty still come off, an input delay is part of the arrival, hold is unchanged. The latencies of the launch and of the capture clock count, except at a port without an I/O delay. `-ignore_clock_latency` takes the latency of ideal clocks out. It is listed as approximated, and the latency counts, when a clock of the paths is propagated (also by the flow, once its tree is built or planned) or has a latency on single pins, or when a register endpoint is named by its pin and the two edges of its clock have different latencies. Between clocks it is their relation; to ports, pins or cells it is the relation of those endpoints; a selected port or register gets a launch group with its own exceptions. An output port without an output delay becomes an endpoint of such a path. A false path or clock groups win over it; of two delays the smaller. A block with no clock at all is reported under a virtual clock named `set_max_delay`. |
| `set_disable_timing` ports, pins | No path through them. |
| `set_input_delay [-clock] [-clock_fall] [-min] [-max] [-rise] [-fall] [-add_delay]` | Each data transition keeps its last matching early and late delay. With neither edge specified the command updates both. An edge without a matching delay on a constrained input does not launch in that analysis. `-clock_fall` selects the reference clock edge independently. |
| `set_output_delay [-clock] [-clock_fall] [-min] [-max] [-add_delay]` | Separate setup and hold requirements at an output. A negative minimum output delay reserves external hold time. |
| `set_input_transition`, `set_driving_cell -lib_cell -pin [-input_transition_rise/fall]` | The slew of an input, or the driving cell: its delay at the load of the port's net less its delay without load, and its output slew. |
| `set_load` on output ports | The load of the port. |
| `set_clock_transition`, `set_clock_uncertainty [-setup]` | The slew at clock pins; the setup uncertainty. |
| `set_clock_latency [-source] [-min/-max] [-rise/-fall]` on clocks | Adds source or network latency to an ideal clock edge, including virtual clocks. `-rise` and `-fall` are the edges of the clock, also for a register behind an inverter. A propagated tree replaces the ideal network latency, and a network latency given after `set_propagated_clock` makes the clock ideal again. A propagated generated clock starts at its own source latency. Without one it starts where the path from its master arrives, and the I/O delays on it have the source latency of the master. Ports keep their SDC edge. Each I/O delay can suppress the corresponding term with `-source_latency_included` or `-network_latency_included`. A port without an I/O delay has the latency of the first clock, and a pin of a native memory that of the clock of the memory: only the source latency once that clock is propagated. |
| `set_clock_latency [-min/-max] [-rise/-fall]` on sequential clock sink pins | Sets the selected sink insertion delays. |
| `set_timing_derate -clock -early/-late [ -cell_delay / -net_delay ] factor` | Multiplies propagated clock cell or wire delay. Omitting the delay type selects both. The default factor is 1. Data, check, transition-specific and object-scoped derates are reported as unsupported. |
| `set_propagated_clock [get_clocks ...]` | Propagates clock insertion delay and transition for setup and hold. Setup credit follows the shared clock path for each competing launch. At a shared pin the two edges may have opposite directions, as from a latch to the gate behind it. They get no credit by default, and with `synth.timing.clock_credit=same_pin` the smaller of the two spreads. A launch from an external input gets zero common-path credit. |
| `set_max_fanout N [current_design]` | The fanout limit, counted with the electrical violations. |
| `get_ports`, `get_pins`, `get_nets`, `get_cells`, `get_clocks` (`-quiet`, `-regexp`, `-nocase`, `-hierarchical`), `all_inputs [-no_clocks]`, `all_outputs`, `all_clocks`, `current_design` | Object queries (ports are those of the top, never the pins of a memory); an object in a Tcl value compares by its name. |
| `current_design`, `set_ideal_network`, `set_ideal_latency`, `set_ideal_transition`, `set_wire_load_*`, `set_units`, `set_operating_conditions`, `group_path`, `set_dont_touch`, `set_dont_use` | Accepted without effect. |
| `set_multicycle_path [-setup|-hold] [-start|-end]`, `set_min_delay` | Clock collections select launch/capture pairs. Setup and hold shifts use the selected period. False paths and asynchronous groups take precedence. |
| Pin-scoped multicycle or minimum-delay exceptions, `set_max_delay` with `-through`, without `-from` and `-to`, `set_max_transition`, `set_max_capacitance`, transition-specific exceptions and output delays, `-through` together with `-from`/`-to`, `set_load` on a net | Listed as unsupported. |

Names. A port is a bit (`d[3]`); a bus name or a pattern selects its bits. A pin is `instance/PIN`, with the
flattened instance name of the graph (`u_core.u_fifo.count[2]`). A file written against a Yosys netlist names
a register by its fine-grain cell (`path.reg[3]$_DFF_PP0_/D`) and a register net by the register (`path.q`):
both resolve to the flip-flop instance `path.reg[3]` (`path.q`) of the mapped graph. All 76 `constraint.sdc`
files of the HighTide designs (asap7, gt2n, nangate45, sky130hd) read without an unsupported item
(`sdc_survey`, each file alone).

## Tools

```
bazel build //pass/timing:cell_types_probe //pass/timing:fast_timing_probe
cell_types_probe ss=ss.lib tt=tt.lib ff=ff.lib                         # a corner may list several plain or gzipped files
fast_timing_probe --lg lg_dir --top top --corner tt=tt.lib --clock-port clk --period-ps 10000 \
                  [--corner ss=ss.lib ...] [--no-input-launch] [--opentimer-json timing.json]
fast_timing_probe --lg lg_dir --top top --corner tt=tt.lib --sdc design.sdc    # the constraints of an SDC file
bazel run //pass/timing:sdc_survey -- a.sdc b.sdc ...   # what the reader holds and could not honor, per file
```

`lg_dir` is `lhd synth ... --emit-dir lg:lg_dir` with `--set synth.place=false`; `timing.json` comes from
`lhd pass opentimer lg:lg_dir tt.lib design.sdc --top top --workdir W`.

## Tests

`bazel test --config=all //pass/timing/...`: `fast_timing_test` (the tables against the model, arc kinds and
senses, a missing cell or arc in a corner; propagation against hand-computed values in a reference model,
two corners, setup, hold, worst path, criticality and its window, rebasing, false paths, loops, electrical
limits, wire model, effective load, default arcs, depth margin, ideal clock through buffers, the Elmore solver; the Tcl interpreter, the
SDC reader on the forms of the benchmark files, two clocks of different periods, false paths and asynchronous
groups between clocks, generated and forwarded clocks, a clock on the pin of a cell, false paths through a net
and from a port to a pin, maximum delays (a block without a clock, port to port, between clocks, to a pin),
driving cells, the fanout limit, two launch groups under what-if edits),
`bind_graph_test` (wiring resolution on a small graph) and `physical_rank_test` (wire delay in the ranking, rebind on a
structural change or a cell swap, cuts). End to end: `//lhd/tests:lhd_fast_timing_sdc_smoke` runs a two-clock design
constrained like the benchmark files through `lhd synth` with placement on both timers (`synth.timing.engine=compare`,
then `fast`), `//lhd/tests:lhd_timing_model_smoke` runs the options that bring the timer closer to a sign-off timer through the flow,
and `//pass/opentimer:pass_opentimer_test` reads the same forms into OpenTimer.


### Timing a saved clock tree

Run the native timer directly on a post-CTS DEF, its LEFs, Liberty corner, SDC and extracted SPEF.

```sh
bazel run //tools:clock_timing_report -- --def "$PWD/final.def" \
  --lef "$PWD/tech.lef" --lef "$PWD/cells.lef" --liberty "$PWD/cells.lib" \
  --sdc "$PWD/final.sdc" --spef "$PWD/final.spef" > clock-timing.json
```

Repeat `--liberty` for macro views in the same corner. Omitting `--spef` gives a comparison with Liberty pin loads and zero wire RC. A LiveHD placement RC file can be supplied with `--parasitics`. The report uses picoseconds. Each entry in `propagated_clock_sinks` gives the insertion delay, slew and `source_edge` for rising and falling transitions at both early and late arrival. For a generated clock, the source edge is relative to its declared waveform. Its insertion delay includes the propagated master path, unless the clock has a source latency of its own. `endpoint_slacks` lists the setup and hold checks the engine could time.

The SPEF input uses extracted resistor trees with wire-only capacitances. Coupling capacitance is grounded at each local plate with a factor of one. The reader checks pin membership against the DEF and checks connectivity before timing.

For propagated hold checks, the timer removes the early/late arrival difference along the shared clock path. It checks the two earliest competing launch clocks and conservatively bounds any additional launches.

For an unrouted checkpoint, supply `--wire-rc <platform setRC.tcl>` to estimate net parasitics from DEF positions and LEF pins with the same directional RC and Steiner-tree model as placement. The report applies the platform clock RC to DEF nets marked `USE CLOCK` and signal RC to data nets. It identifies this model as `placement_steiner`. Use exactly one of `--wire-rc`, `--spef` and `--parasitics` when supplying wire delay.

A propagated clock on an input port starts with its SDC input transition or the loaded Liberty waveform of its SDC driving cell. External drive adds the cell delay at the clock net load relative to zero load. Input data delays and ideal clock transitions apply to their respective data and ideal-network analyses.

`//tools:timing_pins` takes the same `--def`, `--lef`, `--liberty`, `--sdc` and `--spef` files and prints the times of every pin and the slacks of every endpoint, one tab-separated line each, for a comparison pin by pin with another timer. The columns are described at the top of `tools/timing_pins.cpp`. `--driver-load`, `--default-arcs` and `--clock-credit` take the values of the `synth.timing` options with these names.
