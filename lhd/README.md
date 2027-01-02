# lhd developer tools

`lhd` is the stateless driver for compile, simulation, equivalence, synthesis, and detailed routing.
Use `lhd help` or `lhd describe <command>` for the command's accepted arguments.

`lhd tool sta lg:net --top top` queries saved critical-path annotations, with
filters such as `clock=core`, `'slack<0'`, `color=3`, and `src=alu.prp`.
Generate the annotations with `lhd pass opentimer ... --set
pass.opentimer.critical=true` (also accepted by `lhd synth`). The default margin
is 5% of the target clock period; targets come from SDC or
`--set pass.opentimer.targets=core:1ns,bus:4ns`. See
[STA annotations and queries](../pass/opentimer/README.md#critical-path-annotations-and-queries).

## Memory inventory

`lhd tool memory` lists the memories of a design, one record per instance. It
reads one `lg:` library or compiles `.prp`, `.v` or `.sv` sources in memory with
the usual `--set` options. For the Yosys readers run `lhd compile --reader ...
--emit-dir lg:DIR` first. Without `--top` it starts at each module nobody
instantiates.

```sh
lhd tool memory cache.prp --top cache
lhd tool memory rtl.sv --top core 'reads>2' 'bits>=4096' --diag-fmt json
lhd tool memory lg:net --set synth.liberty=cells.lib realization=bound-macro
```

The filters use the `lhd tool cat` syntax over the fields of the record
(`lhd help tool memory` lists them). `--hier N` keeps the memories below at most
N named instances and `--max N` caps the records (200 by default, 0 = all). `--diag-fmt json` prints one
object per line with `"t":"memory"` and `"schema_version":1`. Warnings and the
truncation note go to stderr.

`null` in the JSON and `?` in the table mean that the design does not establish
the property.

| Field | Meaning |
|-------|---------|
| `path`, `physical_path` | instance path. The physical one appears when synthesis wrapped the logic in modules the source does not have |
| `module`, `name` | module that holds the memory and its name in it. In a mapped netlist it is the mapped module |
| `array`, `group`, `banks` | declaration behind the memory, and the memories that a loop (also a Verilog generate loop) or a struct makes of it in one parent |
| `replica_group`, `replicas` | arrays of one instance with the same shape, initial value and writes. Only proven copies count |
| `src`, `spec` | source of the declaration and its `ports`, `wensize` and `lat` attributes |
| `realization` | `inferred-ram`, `combinational-array` (no state), `file-preloaded`, `registers`, `bound-macro` or `unknown` (a cell or an empty module with buses, a `(* blackbox *)` stub for example) |
| `cell` | the macro or the unknown cell |
| `depth`, `width`, `bits`, `lanes` | shape and write-enable lanes of a row |
| `clocks`, `reset`, `reset_net`, `initial`, `preload` | clock nets and edge, reset (`none`, `sync`, `async`, `entry-writes`) and power-on contents |
| `ordering` | what a read returns when a write hits its address: `old`, `fwd`, `program`, `none` (undefined) or `mixed` |
| `latency` | clock edges inside the memory cell |
| `reads`, `writes`, `reset_writes` | ports. The writes that only set an entry while the reset is active are counted apart |
| `read_addresses`, `write_addresses`, `addresses` | distinct address nets |
| `whole_array_read`, `whole_array_write` | an access takes or replaces every row, with its sources |
| `write_groups` | the writes at one address: ports, lanes, number of source accesses and whether they are `one_masked_port` |
| `ports` | per port: address, lanes a write may touch, latency, ordering, clock and sources |

Two ports have the same address `id` when they read the same net, also through
instance ports, or compute the same value from the same nets. Different ids do
not prove different addresses. In a mapped netlist a buffered copy of a net has
its own id. `address.registered` and `data_registered` report flops next to the
cell. They are not part of `latency`. `rw_capable` marks a read at the address
net of a write, so one physical port can serve both.

`src_kind` tells where a port location comes from. `access` is the array access
that asked for the port, and a port that serves several accesses lists them all.
`derived` is the closest logic behind the port (`near` in the table), used when
no access was recorded.

Limits:

- A register array that compilation splits into scalar flops is not a memory
  any more and is not listed.
- `synth.memory=sram` keeps the native memory in its `lg:` netlist. Pass the
  `--workdir` of that synthesis to have those memories reported as the macros
  of `synth/sram.txt`.
- A netlist needs `synth.liberty` or `synth.macro_liberty` to tell a memory
  macro from another cell. Its depth is the reach of the address bus.
- A region reused from the synthesis cache keeps the source lines of the run
  that mapped it.
- Synthesis can flatten the instances of a Verilog generate loop into names
  like `bk_0_u`, which separate instances can have too. Their memories are then
  not grouped as banks.
- An instance of a module that is not in the sources is an error. Add
  `-- --ignore-unknown-modules` to list it as `unknown`.
- A design that violates its declared ports does not compile. Add
  `--set compile.memory_ports=warn` to list its memories.

## Register inventory

`lhd tool register` lists the flops, latches and fluid flops of a design, with
the inputs, filters and flags of `lhd tool memory`. The JSON records have
`"t":"register"` and `"schema_version":1`.

```sh
lhd tool register cpu.prp --top cpu reset=none 'width>=32'
lhd tool register lg:net --lib lg:models clock_gate=nil --diag-fmt json
```

The registers of a mapped netlist are library cells. `--lib` gives their models,
from `lhd pass liberty gensim cells.lib --emit-dir lg:models`. The bits `x[0]`,
`x[1]`, ... of one register are one record.

| Field | Meaning |
|-------|---------|
| `path`, `physical_path`, `module`, `name`, `src` | as in the memory inventory |
| `kind` | `flop`, `latch`, `fflop` or `clock-gate` (a clock gating cell) |
| `cell`, `cells` | library cell, and how many of them hold the register |
| `width`, `stages` | bits, and clock edges from data to output |
| `clock`, `edge` | clock net and its edge. For a latch, the net and level that open it |
| `clock_gate` | clock gate between the clock net and the register |
| `reset`, `reset_net`, `reset_active` | `none`, `sync`, `async` or `logic`. `logic` means that there is no reset pin, but the data or enable logic reads a reset, as a folded synchronous reset does |
| `initial` | reset or power-on value |
| `enable` | whether the register can hold its value |

A mapped cell hides what the logic around it does, so `reset`, `initial` and
`enable` are often `null` in a netlist. The storage of a memory lowered to
registers belongs to the memory inventory and is not listed here.

## Pipeline connectivity

`lhd tools pipe` writes a Graphviz DOT graph of registers and memories.
An arrow `A -> B` means that B reads a value from A, directly or through
combinational logic. The walk crosses instance ports and stops at the next
register or memory. It keeps feedback loops and draws one arrow per pair,
even when several paths connect them.

```sh
lhd compile core.sv --top core --emit-dir lg:graphs --emit-dir ln:units
lhd tools pipe lg:graphs --top core > core.dot
lhd tools pipe ln:units --top core --target fetch.pc --depth 2 --emit graphviz:pc.dot
dot -Tsvg pc.dot -o pc.svg
```

Use either a compiled `lg:` library or a saved `ln:` forest. The tool lowers
the forest in memory. Without `--top`, the graph includes every module that
no other module instantiates and the state below each one.

For multi-file Pyrope designs, save the whole forest and select the top
when drawing. A compile-time `--top` can leave imported definitions out
of the forest. Requesting both outputs also saves the specializations of
a generic top with default parameters.

```sh
lhd compile Core.prp --emit-dir lg:graphs --emit-dir ln:units
lhd tools pipe ln:units --top Core.Core --target pc > pc.dot
```

- `--target` accepts a full path or a unique suffix such as `fetch.pc` or `pc`.
  An ambiguous name produces an error with example paths.
- The default target view shows its immediate readers and suppliers. Each
  additional hop expands both directions by one state element. `--depth 0`
  shows only the target. Hops count state boundaries, not clock cycles.
- Boxes represent flops, fluid flops and latches. Cylinders represent memories.
  A combinational array holds no state, so it has no node and paths cross it.
  A register bus is one box. Split one-bit registers such as `data[0]` and
  `data[1]` in the same instance share a `data` box and all its connections,
  unless that name already belongs to a separate register. Selecting a split
  bit also selects the entire bus.
  The DOT node ID is the full path. With one root, labels omit the root.
  Hover over a node in the SVG to see the path and declaration location.
  DOT also records `kind` and `src` (`file:line[:column]`, empty if unavailable).

The graph shows structural dependencies, including addresses, enables and
mux selects. It skips dedicated clock and reset pins. A reset used in data
or enable logic can still contribute an edge. Use the compiled design before
technology mapping, since a cell without a body hides its internal state and
dependencies.

## State comparison

`lhd tool diff A B --memory` and `--register` compare the state of two designs.
For large designs with different partitions, add `--keep-hierarchy` to
compare corresponding definitions without inlining unmatched children.
The inventories still include all descendants. Cross-boundary state
may remain unpaired or appear as candidates. Use the default comparison
to follow state through a removed wrapper or to expand `--lib` cell models.
A is the reference and B the implementation. Each is an `lg:` library or one
`.prp`, `.v` or `.sv` source, so a Pyrope translation can be compared with its
SystemVerilog. The two flags combine. They do not combine with `--structural`
or `--match`.

```sh
lhd tool diff core.sv core.prp --memory --register --top core
lhd tool diff lg:rtl lg:net --register --lib lg:models --ref-top core --impl-top core
```

Modules pair by name. The variants of a parameterized module (`ff`, `ff_p1`,
`ff__U8`) pair by the instance paths they have in common, not by their number.
A top that only wraps the other design has no partner.

The pairs are those of `lhd pass semdiff --stats`. The tool explains them and
what was left unpaired. `pass semdiff` and `lhd lec` print the command to run
when they leave a register or a memory unpaired (`-q` hides it).

Pairs whose names and fields agree are only counted. The rest is listed:

| `status` | Meaning |
|----------|---------|
| `paired` | paired by semdiff, with another name (`how` is `structure`) or with different fields. `storage` is a memory whose bits are registers on the other side |
| `candidate` | not paired. The tool guesses this one from its path (`path`, `hierarchy`), name (`similar-name`), fields (`shape`) or as the only one left (`only-left`) |
| `group` | several equally good candidates, with the count of each side |
| `only_a`, `only_b` | nothing to compare it with |
| `unlisted` | semdiff and the inventory do not agree that it is state. Not a difference of the designs |

`reason` tells why semdiff did not pair it. `fields` has the fields that differ
or that one side does not establish (`null`, not a difference). `ports` has the
memory ports that only one side has, with their sources. Nets, value ids and
source lines are not compared. A memory paired with a register is one record in
each requested kind. `kind` and `shape` tell what each side is, and only `bits`
can differ. When some instances of a module agree, `instances_compared` and
`instances_different` have the counts, and `paths` has only the instances that
differ. A module whose instance moved is one record
(`"record":"instances"`), not one per register below it.

The JSON records have `"t":"memory_diff"` or `"t":"register_diff"` and
`"schema_version":1`. The last one of each kind has `"record":"summary"`, the
counts and `identical`. As with the other modes of `lhd tool diff`, the exit
code is 0 with differences too.

Limits:

- A design of several source files goes through `lhd compile ... --emit-dir
  lg:DIR` first.
- The comparison lists correspondence, not equivalence. Two memories that pair
  can still be written with different data. Use `lhd lec` for that.
- When a module and its instance have other names on the other side, registers
  of one common shape have no candidate and are listed one by one.

## Driver startup

If you set `LHD_SOURCE_ROOT`, point it at a LiveHD checkout containing
`tech/rtl/add_csa.v`. The main process checks this file once at startup.
Leave the variable unset to use automatic discovery.

Internal launchers put `--set lhd.role=ROLE` immediately after the executable,
before the worker arguments. The default is `main`. The placement GUI uses
`place_controller` for the session, `place_worker` for trials and replay,
`place_snapshot` to hold a checkpoint and `place_validation` to supervise
downstream scoring. The chunk scheduler uses `place_chunk` for one placement
job. Routing coordinators use `route_worker` to route or verify a DEF.
The driver consumes this prefix before option-file expansion. Keep it out
of configuration files and saved synthesis commands.

## Synthesis lint

`lhd compile --workdir W` and `lhd synth --workdir W` write `W/lint.json`
after graph compilation, including when synthesis stops at `--until compile`.
Each finding includes a message, a suggested fix, and a `file:line` location
when the graph carries source provenance. Frontend failures can report their
combinational loops with `graph_checks_complete: false`. Compile modes that
stop before building a graph also report incomplete graph checks.
When the report has issues, the run ends with a `warning:` line on stderr that
names the file (`-q` hides it).

The companion `W/hints.json` starts with the same graph findings. After STA
it lists timing issues first, followed by the graph findings in their original
order. A replay reconstructs the hints from the saved report and graph lint.
A new compile clears any previous timing findings.

* `incomplete-timing` includes available mapping counts and unsupported
  checks. Resolve coverage before comparing frequencies. Fast STA retains
  the worst measured path but reports a null frequency for incomplete
  mapping (`incomplete_mapping`), missing capture clocks (`unbound_capture_clock`)
  or unsupported timing checks (`incomplete_timing`) when a path exists.
  When `timing_cells_complete` is false, the synthesis result omits
  `timing_target` because the measured delay covers only part of the design.
* `setup-violation` identifies the worst failing setup endpoint and
  `slack_ps`. A traced fast STA path also provides its startpoint and, when
  available, `peak_fanout_pin` and `peak_fanout`, and an unplaced design
  gives `shortest_periods_ps`: for each clock, the shortest period this
  netlist passes setup with. Use it to compare netlists when the requested
  clock is out of reach. The slack does not tell with latches, since the time
  they borrow adds up over the cycles. The fanout counts mapped sinks
  on one driver along that path. Graph fanout below counts word-level
  destination edges before mapping. A high count alone does not establish
  the cause of a delay.

The report flags memories over 1,024 bits with more than one port, with more
than three classified as heavily multiported; a smaller array is cheap as
flops. The `read_ports` and `write_ports` counts exclude
per-entry reset writes of a register array. The subsets
`fixed_address_reads` and `fixed_address_writes` count known constant
addresses. Multiple accesses to one entry in a generated register array
need not mean separate physical ports. The report suggests
banking above 512 entries for widths of at least 64 bits and above 2,048
entries for narrower memories. A memory with a reset
value, more than 8,192 bits, entries wider than one bit and one or two ports is
reported as `large-memory-reset`: the reset forces flops or latches instead of
an SRAM. Data signals with more than 32 destination edges are high fanout, and
those with more than 128 are very high fanout. Clock and reset nets are
excluded.

The `missing-clock-gate` check flags registers **wider than**
`synth.clock.gate_min_bits` (default 4) with neither a write condition that
inference can move onto the clock nor a clock gate with a nonconstant
required or optional enable. It follows clock connections across module
ports and reports each register once per definition. A Liberty clock gate
instantiated by name counts through the pins `synth.liberty` declares for it.
A tied-high enable alone provides no gating. The finding gives the register name, width,
threshold and reason, including `unsupported-edge` when automatic gating
cannot use the register's clock edge. This checks the compiled graph before
mapping. It does not predict whether a gate meets timing or how often it closes.
The mapper can still group narrower registers sharing an enable once their
combined width reaches the threshold.

Each check has a `synth.lint.<check>.enable` switch (default `true`) and its
own thresholds are `synth.lint.<check>.<knob>` options, accepted by both
`lhd compile` and `lhd synth`. The checks are `clock_gate` (uses the shared
threshold above), `combloop`, `fanout`
(`edges`, `very_high_edges`), `multiport` (`ports`, `heavy_ports`, `bits`),
`memsize` (`entries`, `wide_bits`, `wide_entries`) and `memreset`
(`bits`, `width`, `max_ports`). `lhd list options synth.lint` lists them
with their defaults.

## Timing, spacing and area units

Slack and delay options ending in `_percent` accept `1` and `1%` as one percent.
The reference delay is the achieved critical path, the capture period minus
setup slack. Both positive and negative slack count. When placement timing
is unavailable, initial clock planning uses the shortest constrained period.
A zero clock slew target uses the Liberty transition limit. Before mapping,
`synth.reg_margin_percent=auto` uses the register's Liberty clock-to-Q and
setup delays. A numeric override reserves a percentage of the requested
region delay budget, since that region has no measured path yet.

Hold repair starts with a 1% hold target and a 1% setup margin.
`synth.dr.hold_setup_tolerance_percent` limits cumulative setup loss to
1% of the path measured before repair. There is no fixed minimum loss.
Clock fallback checks each routed candidate against its own path delay.

Spacing options ending in `_tracks` use the pitch perpendicular to the
first signal routing layer in the LEF. Fractional counts are allowed.
The placer rounds to each operation's legal grid. Automatic core clearance
is six placement rows. Explicit die and core rectangles, fixed locations
and measured geometry use physical coordinates. The default flow derives
the frame from the design.

Area limits ending in `_inverters` and pin densities ending in
`_per_inverter` use the LEF footprint of the smallest Liberty inverter.
The generated SRAM model uses Liberty inverter areas per bit and fanout-of-four
inverter delays for access time. Reports retain physical units.

## Routing options and parasitic files

Use `--set synth.route=true` to run routing. Shared options under
`synth.route.` control the signal layer range (`layers`), coupling input
(`timing_coupling`) and crosstalk iterations (`timing_si`). Global routing
uses `synth.gr.layer_adjustment` and `synth.gr.fastroute`. Detailed routing
uses `synth.dr.*`, including `seed`, `work_limit`, `post_size` and `hold_repair`.

The four SPEF outputs are `synth.map.spef`, `synth.place.spef`,
`synth.gr.spef` and `synth.dr.spef`. The input is `synth.spef`.
See [extraction](../pass/place/README.md#parasitic-extraction) for a full
command and [technology inputs](../tech/README.md) for LEF policy and RC files.

## Comparing clock controls for a register bank

Use `lhd synth clock-fallback` for a self-contained Pyrope, Verilog or SystemVerilog
top with a single rising-edge clock and one or more register banks. The command runs the BSYN mapper
and PCRS clock construction through detailed routing. By default it
places each candidate independently. Ordinary `lhd synth` has no extra search.

The default minimum is 4 register bits sharing an enable. To compare
clock controls under fixed fanout limits, pass `synth.fanout.max`,
`synth.fanout.reset_max` and `synth.fanout.clock_max` with `--set`.
The search uses the same limits for every candidate.

```sh
lhd synth clock-fallback bank.prp --top top --workdir W \
  --set synth.liberty=cells.lib --set synth.rcx_rules="" --set synth.lef=tech.lef,cells.lef \
  --set synth.sdc=bank.sdc --set synth.clock.gate_min_bits=8
```

The reference preserves the source's unspecified values. If compilation
produces optional gates, LEC must first prove that bypassing them on arbitrary
cycles is safe. Every mapped candidate needs a full, unbounded sequential proof
against that reference with models generated from the same Liberty.

For a single `.v` or `.sv` file the command uses Slang for every
reference graph and synthesis trial. Include files outside the snapshot
are rejected. By default these files use only required enables. Add
`--set synth.clock.fallback.optional_gates=true` to compare keeping and bypassing optional gates
from full-width unknown arms such as `payload <= valid_in ? d : 'x;`.
An enclosing `if (advance)` still controls every load. Pyrope already
tries this comparison for `0b?` fills.

`--set synth.clock.fallback.split_optional=true` and `--set synth.clock.fallback.split_bits=true` each enable that comparison and
request independent word or bit choices respectively. Each grouping
needs its own free-bypass proof against the original source. In
`selection.json`, `try_optional` records the requested search and
`optional` indicates whether it found and proved optional gates.

```sh
lhd synth clock-fallback bank.sv --top bank --workdir W \
  --set synth.clock.fallback.split_optional=true --set synth.clock.fallback.split_bits=true --set synth.dr.spef=winner.spef \
  --set synth.liberty=cells.lib --set synth.rcx_rules="" --set synth.lef=tech.lef,cells.lef \
  --set synth.sdc=bank.sdc
```

If an enable limits both setup and hold, preserving all setup slack
can prevent hold repair. For a design with positive setup slack, try
`--set synth.dr.hold_keep_wns=false`. Apply the same policy to every
candidate in the comparison. `synth.dr.hold_setup_margin_percent` sets the
setup floor for delayed pins and `synth.dr.hold_target_percent` sets the
repair target. Both default to 1% of the achieved critical path delay. The separate `--set synth.clock.fallback.hold_percent=N` reserve
still applies to final extracted timing. Use fresh workdirs to compare
policies and check which endpoints limit the final result.

For example, this comparison permits hold repair to use setup slack
while keeping the default final reserve.

```sh
lhd synth clock-fallback bank.sv --top bank --workdir W \
  --set synth.liberty=cells.lib --set synth.rcx_rules="" --set synth.lef=tech.lef,cells.lef \
  --set synth.sdc=bank.sdc --set synth.backsynth.clock_balance=true \
  --set synth.dr.hold_keep_wns=false --set synth.dr.hold_target_percent=2.5
```

An output register can acquire different physical names across regions
or when its instance and port have the same name. `physical_aliases`
records the mapped-to-placed names. `state_replacements` records the
reference-to-trial names. A rename requires an unambiguous direct flop
connection to the same output port, with the same output pin, in both
the mapped census and the physical netlist. The clock arrival, D hold
floor and restored gate checks follow that correspondence.

For separate setup and hold views, pass a comma-separated list with
`--set synth.liberty=fast.lib,logic.lib,gate.lib`. The normal synthesis
resolver combines files for one operating condition and chooses the
mapping library for the proof models. The other timing libraries must
describe the same logic on every cell used by BSYN or the physical
design. A disagreement in an output function, storage equation, state
table or gate pin role produces a `model_conflict` naming the cell and
libraries. Fallback rejects the trial even if the conflicting cell
disappears during placement. Unused cells do not affect qualification.

In the PCRS preview and routed
audit, setup needs rise and fall slacks at every active corner. Hold
needs both transitions at the fastest corner. Both checks use the same
rising capture edge for this bank. Missing transitions, active arcs
borrowed from another library view and changes in the ordered corners
disqualify the comparison. Fallback checks each pulse against the
source high time and propagated insertion, and compares every early and
late arrival, slew and source edge with the final timing report.
The search checks each output, register and gate against the final
endpoint slacks and reconstructs WNS, TNS and violation counts. Each
trial records the limiting `setup_corner` and `setup_edge`. A late
external input can make the faster library limit setup because the
capture clock also arrives earlier.
In `selection.json`, `timing_corners` lists
the active views in timer order, with the mapping view first and hold
last. The same file serves both roles for a single corner. The trial's
`corner_files` records the paths. Merged and slimmed files are compared
by SHA-256 across workdirs.

Each preview and routed trial also reports `timing_views`. A row
identifies the check, corner and data transition. It lists each pin's
slack, the limiting pin, WNS, TNS and violating pin count for that
transition. The overall TNS uses the worst check per pin, so summing
the rows can double count an endpoint. `comparisons` counts matched
reference and trial pins, including each copy and restored data input.
`shortfalls` counts comparisons below the reference floor. The floor
is the smaller of zero and the reference slack unless the explicit
hold protection below applies. A new copy must meet zero or the full
requested hold margin. A failing absolute timing check still rejects
a routed trial even if its shortfall count is zero.

The first design keeps all enables. When a BSYN gate control ends the worst
routed setup path, the search tries bypassing the optional condition if present.
It also tries recovery when a gated data pin fails setup or hold, or a
gate fails hold. The search follows the limiting pin to its physical
capture gate and then to the original BSYN control, including through
PCRS copies. The trial's `recovery` record identifies the check, pin
and gate. For instance, a hold failure at one bank can trigger a local
bypass even when the worst setup path ends at another bank's D pin.
An explicit PCRS endpoint margin can trigger the same comparison.
With independent controls, the `local` trial first tries bypassing only the
optional predicate of the critical gate. All its physical copies follow the
same decision. The `bypass` trial removes all optional predicates. If the
worst setup path still ends at a gate and starts at a scalar input, the `short` trial
leaves each conjunct driven by that input on the data enable, including
inverted and compound conditions. A final trial disables new gate
inference. This gives up to four candidates for one control or five for
multiple controls before adding leaf trials.

Add `--set synth.clock.fallback.split_optional=true` to try bypassing one register in a shared group.
The search ranks complete words by their farthest flop's Manhattan
distance from the critical gate in the DEF. Before trying the `word`
alternative, it recompiles the source with `compile.clock.optional_gates=split`
and proves that per-word choices may vary independently on every edge.
A missing or inconclusive proof disqualifies that alternative. Inspect
`far_word`, `split_choices.json`, `bypass_bits` and the final mapped proof.
An existing gate without a separate optional pin cannot be split this way.

Add `--set synth.clock.fallback.split_bits=true` to try the most distant half of an eligible word.
Both halves must meet `synth.clock.gate_min_bits`. The search measures
distance from the limiting gate in the placement, recompiles with
`compile.clock.optional_gates=bits`, and proves independent choices before
synthesizing the subset. Inspect `far_bits`, `bits_choices.json` and the
`bits` trial. This can run alongside `--set synth.clock.fallback.split_optional=true` under the same
pass limit. Both edits still need full proof of the routed implementation
and must meet the timing, arrival, placement and routing checks.

Add `--set synth.clock.fallback.feedback=true` to compare one more implementation with all enables kept.
It sets `synth.backsynth.clock_feedback=true` for that trial. The trial uses
one extra BSYN and placement pass per core size. It stops at the final PCRS
tree before routing the clocks, either early or after global planning.
The plan under `W/clock_fallback/work/feedback/synth/clock_plan` is provisional.
To keep the forecast reproducible it uses a fresh placement and skips
adaptive BSYN journal replay. The trial starts from the input again,
uses the requested replay policy and reapplies BSYN with the projected
timing, builds a fresh tree and runs the same proof and routed checks as
the other candidates. A failed or slower trial cannot replace a viable
faster candidate. A timing tie keeps the earlier candidate.

For a standalone `lhd synth` run the setting requires a named workdir, BSYN
search, fast timing, SDC, full placement and PCRS. The `clock_feedback`
object in QoR gives the planned load, arrival and slew per sink and corner.
The `clock_pilot_bsyn` report gives the BSYN calls and work spent producing
that plan. Add these to the second pass in `bsyn` when comparing searches.
The edge arrays contain early rise, early fall, late rise and late fall in ps.
A copied gate contributes its extra control pin capacitance and a share
of wire load to the original control, with the earliest clock for setup
and latest for hold. These estimates replace the ideal-clock insertion
reserve during BSYN. Final timing uses the rebuilt physical clock network.
The standalone setting runs a single candidate. Use `clock-fallback` to
compare it with other implementations and require proof before selection.

Use `--set synth.dr.spef=winner.spef` on `lhd synth clock-fallback` to estimate signal loads from
placement track demand in PCRS and BSYN, then extract coupling from the
delivered metal for every routed candidate. The trial directory includes
`routed.spef` and the selection report records the routed RC identity.
Only the verified winner is copied to the requested file. Keep that path
outside the search directory and separate from the inputs. To use calibrated
rules, replace the empty value with `--set synth.rcx_rules=extraction.rules`. The search snapshots
the rules alongside the Liberty, LEF and SDC inputs.
The search requires complete extraction, full sequential proof and a
verified route with the same setup, hold and pulse checks as usual.
Each run rebuilds placement and routing to regenerate the SPEF. Earlier
compilation and proof results remain eligible for reuse.

To compare planning alone with the usual routed timer, use
`--set synth.clock.tree.rcx=true`. This keeps physical result reuse
available. See the [PCRS timing model](../pass/place/pcrs/README.md#clock-trial-timing).

Without timed RCX, clock audits and PCRS gate trials can reuse an
unchanged physical result. After a source edit, `pass.place.seed` marks
a verified DEF used as a movable starting point. A change to the timing
libraries or constraints invalidates both forms of reuse. These trials
ignore the standalone placement cache so it cannot skip global placement
after the timing inputs change.

Use `lhd synth clock-fallback ... --set synth.clock.fallback.plan_first=true` to rank alternatives on
provisional PCRS trees. This mode sets `synth.backsynth.replay=off` and
rejects other replay policies. It considers optional bypass even when a
different path limits setup. With `--set synth.clock.fallback.feedback=true`, it also tries BSYN feedback
on each changed gated control while retaining the original attempts.
A higher copy limit can be redundant. The search skips its route only
when the same control and feedback policy have identical provisional DEF
and clock audit hashes.

The selection report records `previews`, `route_order` and actual `trials`.
For routed trials, `physical_hit` indicates reuse of the completed
physical result. On a miss, `placement_seed_reused` tells whether the
placer started from positions saved by an earlier design. After an
edit and its reversal, those positions can change the winner. Use a
fresh workdir for a cold comparison.
The reference runs first through routing and proof. Alternatives with no
predicted timing or displacement issues come first, then the rest, with
higher projected setup slack first in each group. The search stops at the
first qualifying improvement or, if the reference fails timing, the first
qualifying replacement.

If the routed `keep` reference fails only timing, the failing capture
pin can identify a gate that the previews missed. For a design with
multiple independent controls, `route_order` may then include one
`routed_local` trial without a preview. It bypasses the optional predicate
for that control, including its physical copies. The search skips it if
a preview already covered the same bits. It follows the clean forecasts
and precedes those with predicted violations, so it can use the last
available pass. It costs one pass and must pass the usual proof, routing
and timing checks. A `buffered` reference disables gated leaves, so its
timing does not change the order of trials for trees with gated leaves.

A winning `--set synth.clock.fallback.split_optional=true` word trial gets
one further comparison when a faster forecast failed only the hold check.
The report names this alternative in `hold_challenger`. The same pass limit
applies. If the budget is exhausted the attempt appears under
`pass_budget.skipped` and the verified word stays eligible.
A preview cannot qualify a design. The search can
miss a better alternative and repeated placement can cost more than a
warm routed comparison. Omit `--set synth.clock.fallback.plan_first=true` for the usual search.

Use `--set synth.clock.fallback.pass_limit=N` to share one limit across the entire search. Each
preview or routed trial uses one BSYN and placement pass, plus one more
if it needs a feedback pilot. Charge those passes before launching the
trial, even on a cache hit or failure. This mode disables area restarts
and adaptive BSYN replay. A trial that needs a larger core fails. The
`pass_budget` entry in `selection.json` records the limit, charged passes
and skipped choices. A skipped two-pass trial can leave room for a
one-pass trial. With `--set synth.clock.fallback.plan_first=true`, allow at least four passes. The
preview stage reserves two passes for routing the reference and an
ordinary alternative. The usual search needs at least one pass.

For example, four passes at 80 timer calls and 4,000,000 work credits
per pass allow the same total as eight passes at 40 calls and 2,000,000
credits. Set `synth.place.iterations` explicitly on each side to compare
placement budgets too. Actual work can differ. The limit counts search
passes and does not bound solver time, detailed routing or process memory.

For one prediction add `--set synth.clock.preview=true --result-json plan.json`
to a timed BSYN synthesis with a PCRS clock tree and named workdir `W`.
The flow stops before clock routing, writes `W/clock_preview/synth/place/preview.def`
and returns `qor.kind=clock_preview` with the projected clock audit, copy
map, setup path and BSYN statistics. The preview has its own workdir and
does not replace the routed implementation in `W/synth`. Implementation
emits and synthesis step recording or resume are unavailable in this mode.

The selection report lists mapped BSYN `controls` and the limiting donor
in `control` when a gate is critical. For a single donor, `control` always
names it. The audit matches each mapped clock pin through the routed timing
graph and DEF. The arrival limit covers the clock at the gate as well as
at the flops, even for a single gate. If controls merge, the new clock must
satisfy the arrival bounds of every original bank it drives. For each original enable check,
`replacement_controls` names the new physical checks and `restored_checks`
lists the D pins for parent-clock bits or a restored data term. For a
shortened predicate, `late_loads` traces the input through combinational
cells to the D pins. A late input still reaching a gate disqualifies that trial.

Add `--set synth.clock.fallback.far_leaf=true` to try one more design when the required control is still
critical. The search groups the critical donor's flops by their final clock driver and chooses
the leaf buffer or local gate copy farthest from the original gate by
Manhattan distance between DEF component origins. It skips a leaf if moving it would leave fewer than
`synth.clock.gate_min_bits` gated flops. Direct loads of the original
gate stay on it. The `parent` trial restores the selected bits to the parent clock
with their original full enable, then remaps and routes the whole bank.
The audit follows every clock pin back to its input port and checks which
paths still cross the gate. Inspect `far_leaf`, `parent_bits`, `clock_drivers`
and `restored_checks` in the selection report.

The search verifies PCRS gate splits even at the default copy budget of
one group per original gate. Each copied enable must have its own timing
checks. The search checks the recorded donor, shared control nets and
direct clock connections against the routed design. A copied pin can
trigger a new trial. The report maps physical enable pins back to the
BSYN control in `control_origin` and lists their flops in `gate_members`.
The candidate directory also includes `pcrs_clock.json`.

For a preview or route, look up a flop in the trial's `mapped_state`
by the same name as in `clock_drivers`. Its `clock_pin` and D pin
index `inputs`, which records the driver and any `region_outputs`
crossed from that sink back to the driver. Each crossing identifies a
mapped module, occurrence, output port and bit. Use `mapped_control`
to find the original gate and its enable input even if PCRS moved the
flop to a copy. A restored flop has a null control and retains its D
record. The same flop key joins to `source_bits` on occurrence trials.
Treat a region occurrence as local to that mapping. An edit can change
the module, the boundary or both.

For a copy budget greater than one, the search keeps the one-copy
comparison intact. For each gated candidate with at least three leaf
groups, it also routes and proves a separate `_copies` candidate using
the requested budget. The highest qualifying setup slack across both
sets wins. An optional input, a far leaf and multiple copies together
can lead to at most nine candidates for a single control or eleven for
multiple controls. A change in
top-level port names or widths prevents using an older placement as
a seed when gated leaf planning is enabled.

### Comparing topologies at fixed locations

Pass `--set synth.clock.fallback.fixed_flops=DIR` to `lhd synth clock-fallback` to hold every flop
and I/O port at its legal position from a previous routed trial. For
example, run the command above with `--set synth.backsynth.replay=off`
and then repeat it in a new workdir with
`--set synth.clock.fallback.fixed_flops=W/clock_fallback/selected`. A specific trial directory
such as `W/clock_fallback/run-XYZ/keep` works too. Use the same input,
clock constraints, technology and budgets in both runs.

The command snapshots `route/clock_audit.json` and `route/routed.def`
from the specified directory. It builds `fixed.def` from the die, rows,
flop masters, positions and orientations, and port geometry. This reads
LiveHD's single-line DEF records for register banks. Other cells, nets
and routes are built afresh. Remapping may renumber the nets at the ports.
For a routed seed the driver checks the audit against the DEF connections
and passes a JSON map of output ports to flop pins in
`synth.clock.fixed_outputs`. Placement restores a changed instance name
on its private graph only when the port and direct output pin agree.
A seed with coordinates alone requires exact instance names.
Each trial must match the fixed frame in both `placed.def` and
`route/routed.def` and have the same set of timed flops. Check
`fixed_flops` and each trial's `fixed_frame_sha256` in the selection report.
Fixed comparisons disable BSYN journal replay to prevent a failed route
from gaining an extra optimization round on each retry. Physical results
and proof verdicts are still reusable.
For a cold comparison after editing the source, use a fresh workdir.
The same interface can reuse placement information for movable cells
across edits even when the full physical cache misses.

With a positive gated leaf budget, this mode adds one `buffered` trial.
It keeps the source enables and sets `synth.clock.tree.gated_leaves=0`.
This routed tree supplies the clock-arrival reference for every candidate,
including the first `keep` trial. Each gate copy is compared to the clock
of its original gate. A copy that passes pre-route checks can still miss
the displacement limit after extraction. The buffered implementation is
eligible to win and wins exact setup ties.

### Restoring source enables

To bypass a specific group directly, use `lhd synth` with
`--set compile.clock.optional_gates=keep --set synth.clock.bypass_regs=payload1`.
The comma-separated register names must identify every sink of exactly
one optional gate in the unmapped top. Named flop banks in a hierarchy
use the full occurrence name, for example `left.payload`. This trial
flattens a private copy. The original required enable stays in force.
A partial group, unrelated sink or missing register is an error. To give
each word its own decision, compile the source with
`compile.clock.optional_gates=split` and select one complete word.
For a subset, use `--set compile.clock.optional_gates=bits` with
`--set 'synth.clock.bypass_bits=payload[1],payload[5]'`. This also accepts
qualified names such as `left.payload[1]`. Each named lane must have a
private optional gate. Repeated names and shared gates are errors. Remaining
lanes of the same word with identical root clock, E and P may share a gate.
Use the fallback search for the independent-choice and mapped proofs.

For a separate parent-clock trial, pass
`--set 'synth.clock.parent_bits=payload[0],payload[3]'` to `lhd synth`.
Select distinct physical bits from positive-edge registers served
by one inferred gate. Leave at least `synth.clock.gate_min_bits` sinks
on that gate. Selecting the same sink through two aliases is an error.
Use an unmapped design with input clocks, a library ICG and one level of inference. In a
hierarchy of named flop banks use the full occurrence name, for example
`--set 'synth.clock.parent_bits=left.payload[0],left.payload[3]'`.
The trial flattens a private copy before factoring, so repeated instances
can take different choices. Flattening can also expose common enables
across modules and change the clock activity of both banks. Replicated
loop instances, opaque cells, memories, latches and authored gates are
outside this hierarchical trial.

On the same supported hierarchies, `--set synth.clock.data_input=valid0`
can move a late term to D without selecting parent bits. For two calls
binding `valid_in` to different inputs, the trial follows the call bound
to `valid0`. The banks can share an earlier clock predicate and keep both
required holds on D. The fallback report lists the routed loads in
`late_loads` and rejects a move if the input still reaches a gate.

For a bus, name a single bit, for example
`--set 'synth.clock.data_input=valid[1]'`. Quote the argument so
the shell passes the brackets through. The index is zero-based.
The option accepts an exact scalar port or one in-range bus bit.
It rejects an entire bus, a range, or a padded index like `valid[01]`.
Inference follows the selected bit through fixed slices and equal-width
bitwise logic. When a cell mixes lanes, inference conservatively keeps
the dependent term on D. In `clock-fallback`, a gate path starting at
an indexed input can trigger the same trial. Both the forecast and the
routed result record the affected D pins in `late_loads`.

For `parent_bits`, other registers may have independent enables. The split supports up
to 1024 bits and requires a known constant initialization when present.
The direct option builds the candidate. The `clock_sources` array in the
preview or synthesis QoR identifies each factored bit by its original
definition, scope (including a trailing dot for a child), node, stage and
bit. Node numbers are local to that compilation. Use the search for proof
and timing qualification. In a partial restoration its `source_bits` table
joins these records to the mapped control and physical gate for each sink.
Restored bits have null controls. The search rejects missing, duplicated
or inconsistent assignments.

With `synth.merge_registers=true`, identical source words can share one
physical bank. Either source name selects the same bits of that bank.
Each such `clock_sources` row gives the surviving register, the word
width and the other source identities in `aliases`. Each alias shares
the row's stage, bit and clock choice. The fallback checks that the
same group covers every lane and counts the physical sink once.
Use `synth.merge_registers=false` for a direct trial with separate words.

For an unnamed register the trial uses the original definition’s
generated name, for example `left.flop_16[0]`. Its source row carries
`anonymous=true`. The number identifies a node in that source graph
only. Resolve it again after recompiling. The call path distinguishes
two occurrences with the same local node number.

For a direct control comparison use `--set synth.clock.source_names=true`
on the gated and ungated designs. For mapped LEC use the original and
mapped `lg:` inputs, `--lib lg:models`, `--set formal.effort=proof` and
`--set formal.lec.synth_flop_names=true`. The latter preserves generated
names of reference registers with a reset and known initialization
before inlining. The solver still has to prove the state correspondence.
Both options default off. The clock fallback search sets them for its
mapped comparisons and rejects bounded results.

The search requires one D pin per clocked flop, at most one non-inverting
gate on each clock path, one variable enable per gate and matched register
names and timing corners. A cut RC loop disqualifies a candidate. A loop in the reference
prevents certification of any arrival comparison. Designs with missing
checks, estimated RC, routing violations,
negative setup or insufficient hold slack are ineligible. The default hold
reserve is 1% of the candidate's critical path delay (controlled by `synth.clock.fallback.hold_percent`). The maximum displacement of each early
and late clock arrival on each edge is 5% of the period by default
(`--set synth.clock.tree.skew_period_fraction=0.05`). Among qualifying
designs the highest routed setup slack wins. An exact tie keeps the earlier
candidate. The ranking does not estimate power.

To protect each endpoint across fallback alternatives, add
`--set synth.clock.tree.skew_hold_margin_percent=auto` or specify a
nonnegative percentage of the critical path delay. PCRS already uses this setting within its own
tree search. Passing it explicitly extends that check to the comparison
between implementations, alongside the independent `--set synth.clock.fallback.hold_percent=N` requirement.
With `auto`, the comparison reads the delay of the fastest legal buffer
stage from the PCRS report. Every trial must use the same margin.

Each rising and falling data transition with less slack than the
margin must retain its reference slack or improve. The other
transitions must stay at or above the margin. The
comparison tracks each D pin and output and follows each gate's sinks
to the surviving enables and restored D checks. A new gate copy must
meet the full margin. A merged control inherits every donor's checks.
For example, a repair can improve worst hold slack from 4 ps to 8 ps
and still fail because a different pin dropped from 11 ps to 9 ps
with a 10 ps margin.

Inspect `pcrs_hold` on each preview and routed trial in `selection.json`
for the pin minima and the largest shortfall with its corner and edge.
This summary counts each reference and trial pin pair once even if
both transitions fail. A preview with `endpoint_hold_margin` is a forecast risk.
The final decision uses the routed reference and routed checks. A failed
search leaves the previous selection in place, even after a source edit.
Check the exit status before using the link.

When sizing or hold repair replaces the routed design, `synth.clock.audit`
extracts RC again from the delivered metal and pin landings before the final
timing check. The search compares `rc_extracted_nets` with the final timing
report's parasitic net count. An unused input left without a wire, such as
a bypassed permit, has no timed net. A via pad touching a nearby jog adds
no extra resistor where a straight wire already covers the connection.
If a DEF terminal spans several tracks, extraction splits crossing wires
at their interior landings. Two separate branches contacting the same
terminal rectangle share an ideal pin connection. Separate shapes or
layers cannot establish that connection by name alone.

Before selecting a route, the search compares the DEF instances, cell
types, connected terminal directions and signal pin groups against the
final timing graph. It runs `lhd route verify` on the exported DEF with
the saved LEFs, including on physical cache hits. Inspect `route_verify`
in each trial or open `verify.json` for the independent result. Selection
requires a complete route, zero unrouted nets and no violations. The
search also rechecks the mapped netlist, proof and DEF hashes, then
rechecks the winning directory after the remaining trials have finished.

Clock fallback requires an unbounded proof with empty
`lec.trusted_definitions` and `lec.ignored_memories` arrays. Missing
arrays also disqualify a proof. Before publication the search rechecks
the shared reference graphs and Liberty models, plus the results of the
free-bypass checks. In `selection.json`, `proof_graphs` records SHA-256
hashes by graph directory and file. `choice_proofs` records hashes of
the result files, including the diagnostic when there is no optional
gate. Both sets of paths start at the directory containing `selection.json`.

The command prints the path of the attempt's `selection.json`. Inspect
`trials` for rejection reasons, worst paths, arrival shifts and file hashes.
A successful run atomically replaces `W/clock_fallback/selected` with a link
to a single generation. Resolve the link once before reading `net/`,
`route/routed.def`, `route/clock_audit.json`, `timing.json` and `proof.json`
together. A failed search exits nonzero and leaves the link alone. That link
can still refer to an earlier source, library or SDC. Use the current attempt's
exit status and input hashes. Search directories retain rejected candidates,
separate per-mode caches and snapshots of the input files.

In routed synthesis, `synth.clock.tree.after_gr=auto` builds clocks on the
selected global route when late data buffers and the clock tree are enabled.
An explicit initial tree keeps the earlier schedule. Set the option to
`false` to build clocks before the final global route.
With late clocks, `--set synth.place.legroute.plan.headroom=0.05` requests
up to 5% local space for pin access and cells. A single placement pass
starts from the accepted logic edits and timing before clock siting. It
uses GR detours, track and pin demand and the density of each logic color.
`synth/place/gr_spread.json` reports the proposed targets, detoured nets,
excess wire length and whether the update was kept. The default of zero
skips this pass.

The separate `clock-fallback` command compares clock alternatives on
a common placement with a required hold floor. It defaults to the early
clock schedule, three hold repair rounds and a 5% area allowance. Its
`--set` options can override each of these choices.
To try balancing mapped priority chains on failing controls in every
candidate, add `--set synth.backsynth.clock_balance=true`. See the
[BSYN search](../synth/bsyn/README.md#clock-control-balancing).
Per-pass BSYN limits can be set with `synth.backsynth.calls`,
`synth.backsynth.work` and `synth.backsynth.max_area`.
Other accepted settings are `synth.clock.tree.gated_leaves` (four here),
`synth.clock.tree.leaf_pull`, `synth.covers`, `synth.place.iterations`,
`synth.place.grid.density`, `synth.place.cell_repulsion.start`,
`synth.place.cell_repulsion.weight`, `synth.place.pcrs.reset_pipeline`,
`synth.dr.hold_max_area_frac`, `synth.dr.hold_repair_rounds`, `lhd.jobs`, `lhd.ram_max_gb` and
`lhd.incremental`. The last three apply to every child command.
`synth.clock.tree.bypass_buffers`, `synth.clock.tree.cells` and
`synth.clock.tree.fast_trunk` change the clock trees of all candidates,
and `synth.place.meet_limits`, `synth.place.path_size` and
`synth.place.recover_area` the sizing before their detailed routes.

## Detailed routing

The default hold repair budget is one shared round and, when needed, one
round for endpoints that require individual chains. With an explicit
`synth.dr.hold_target_percent`, automatic effort allows up to three rounds
of each kind. Set `synth.dr.hold_repair_rounds` to choose the limit.
The area allowance is
2.5% (`synth.dr.hold_max_area_frac`). Review the routed hold report even
when setup meets its target. A single library corner only estimates hold.

Build `//lhd` and use the DEF bundle exported by `lhd synth --emit-dir def:placed` as the routing input. The bundle records the order of the technology, cell and macro LEFs in `lefs.json`. An explicit frame can also be passed as `def:design.def lef:tech.lef lef:cells.lef`.

```sh
lhd route def:placed --workdir flat
lhd route chunk def:placed plan:fp_chunks.json --set lhd.jobs=4 --workdir W
lhd route repair def:placed route:W/route --set route.pin_neighbors=true --workdir W --emit-dir def:routed
lhd route verify def:routed
```

To export mapped macro frames, run synthesis with `--workdir W`,
`--set synth.place=true --set synth.place.fp=chunks --set synth.place.final=false`
and `--set synth.place.chunk.run=frames --until fp_plan.frame`.
Then run `lhd synth chunk route --workdir W`. The worker and chip timers
reuse the generated SRAM Liberty files and placement reads the corresponding
LEF from `W/synth`. Keep these views with the frame. This flow runs local signal GR,
one connected chip clock search, and one worker at a time through
detailed routing. For split designs the final `chunk_route/summary.json`
also checks crossing nets, boundary geometry and connections between
the workers' power grids. The [placement guide](../pass/place/README.md)
describes the frame options, checkpoint stops and crossing checks.

For a rectangular grid, use `--set route.grid=2x2` in place of the placement plan. The chunk coordinator schedules independent workers using the same `lhd` executable. With `--gui`, the resident router accepts placement-style agent requests at `W/route.sock` until the agent sends `finish`. In a second terminal, use `tools/lhd_gui.py --socket W/route.sock status`.

Every completed invocation returns the standard result envelope. The `qor.complete` flag requires zero open nets and zero native geometry findings. `qor.open_nets` counts both nets without wires and nets with disconnected wires. Inspect `qor.unrouted` and `qor.violations` for the breakdown. `lhd route verify` checks the existing wires. A named workdir keeps its findings under `W/route-verify`. `--result-json FILE` saves the envelope. `W/route` points to the latest completed checkpoint. Earlier trials remain in `W/route-runs`. Repeating a chunk operation in the same workspace reuses compatible worker packets. Use `reuse:CHECKPOINT` to choose a specific source or `--set lhd.incremental=false` for fresh workers. `lhd route --help` and `lhd list options route` describe the routing settings.

## Tuning options and learning from a design

Use `tune` for values of existing options. For example, a search can
choose a density that you then set explicitly in another project.
Use `learn` for hints tied to a design. A named `--workdir` preserves them. Keep the
same workdir on subsequent runs. A hint guides the next solve. The
current design still has to pass its routing or proof checks.

These modes default to `auto`. Use `on` to request measurement and
`off` to ignore that source of results. The budgets, paths and explicit
choices under each option keep their own types and defaults.

| Option | What `on` does | What `auto` does |
|---|---|---|
| `synth.tune` | ABC tries unpinned arithmetic options. `synth.tune.export` writes the selections as JSON. | Apply compatible options from metadata or the workdir. |
| `synth.place.tune` | Repeat the automatic utilization or density search from the configured start. | Check the previous values in `place_search.txt` first and keep them if feasible. |
| `synth.place.learn` | Remeasure placement choices and calibrate setup, area and routing pressure. `synth.place.learn.extra` adds nearby area targets. | Look for a start with room for the wires on a fresh run. Reuse compatible `place_lessons.json` and `place_calibration.json` observations. Follow the adjustments in `place_difficulties.json`. |
| `synth.place.legroute.plan.learn` | Record the successful tile inflation stopping point. | Reuse a matching point and recheck capacity. |
| `synth.place.virtual_buffers.learn` | Record buffer counts, flop positions and routing shortages after routing. | Use matching `realization.tsv` data for placement. |
| `sim.learn` | Collect missing kernel counts. | Use existing counts for branch weights and JIT layout. |
| `formal.lec.learn` | Derive fresh strategy and state-pair hints when a proof is needed. | Reuse eligible hints and remember successful decisions. |

[Placement learning](../pass/place/README.md#placement-learning) looks for
a start from which the placement can be routed, including on a scratch
run. A trial places the cells in at most `synth.place.learn.iterations=500`
iterations without timing, then a short global route tells whether the
wires and their repeaters have room. The full placement starts from the
trial with the most room. Most designs need one trial. With movable
macros the learner also compares different arrangements.
`synth.place.learn.work_percent=75` budgets these comparisons against
estimated synthesis and placement work. Global routing adds no credit.
Values above 100 allow a longer search. Setting `synth.place.learn.trials`
explicitly overrides the estimate with a trial count from one to four.
Zero on either setting disables placement trials. Elapsed time is reported for diagnostics. The
placement watchdog (`synth.place.watchdog_s`) fails a stalled run. No
learning trial goes beyond global routing.

With automatic floorplanning, `synth.place.learn.color_density=auto`
can spend trial slots on other area allocations. A design without macros
to arrange does so only when there is no room. Each measurement covers
at least 2,000 standard cells, grouping connected smaller colors in the
same chunk. Use `local` to always compare one that holds each chunk's
area, `replan` to allow a different split across chunks, or `off` to
skip these trials. The full footprint of each cell
and macro must fit its assigned chunk.

With several movable macros, the trials compare arrangements of them. The
winner supplies macro and flop seeds and fixed boundary pins, and a full
macro solve follows before cell placement. In every other design the full
placement starts from the cells of the selected trial.

Macro trials skip chunks with fewer than three movable hard macros. Large,
densely connected macro banks get up to 1,500 iterations per solve unless
`synth.place.learn.iterations` is set explicitly. Independent macro trials
can run together under `lhd.jobs`. Check `peak_batch` in
`place_lessons.json` for concurrency and `extension_candidate` for a short
comparison that improved timing and wirelength without increasing
estimated routing overflow. This signal is advisory and never starts
another run.

`synth.place.gui.explore.*` controls the separate interactive GUI workers.

To refresh the placement journal and the area profile, add
`--set synth.place.learn=on --until global_router` to a placed and routed
synthesis command. Drop both options on the next run to use the measurements
through detailed routing. The default `synth.place.macro.seed_method=auto`
also accepts the selection from `scripts/macro_seed.py`. Set
`synth.place.tune=off` and `synth.place.learn=off` to ignore the saved
size, routing profile and learned macro poses. Explicit macro seeds,
solver choices and exact verdict caching have independent controls.

## Synthesis defaults

`lhd synth design.v --top top --set synth.liberty=cells.lib --workdir W`
uses BSYN with a balanced XAG seed and native technology mapping. Add
`--set synth.sdc=design.sdc` to run backward search with the fast timer.
Without constraints or with timing disabled, BSYN maps the seed without
backward search. Logical output, ABC-only covering and already mapped
inputs bypass the native seed when no mapper was specified.

| Flow | Options |
| --- | --- |
| BSYN: balanced AND/XOR seed, native mapper, backward timing search | default, `synth.mapper=bsyn` |
| ABC: ABC optimization and mapping | `synth.mapper=abc` |

`qor.abc.mapper` names the flow that produced the netlist and `qor.bsyn.selected`
reports the solution of a timed backward search. `pass.abc.*` options apply to the
ABC flow and `pass.bsyn.*` to BSYN. `synth.fanout.replicate`, `synth.tune` and `synth.tune.*` are read
by the ABC flow only.

### Maximum frequency per clock

With the default fast timer, `lhd synth --stats` prints one row per capture
clock. For example, a clock constrained to 500 MHz with 400 ps of setup
slack on a full-cycle path might show

```text
synth[stats]: clock='core' setup fmax=625.00 MHz min_period=1600.000 ps target=500.00 MHz WNS=400.000 ps TNS=0.000 ps
```

`fmax` estimates the highest frequency allowed by the clock's setup checks
using the final timing model of this run. Before placement, it uses the
synthesis wire estimate. Without an SDC, `default` labels the frequency
used to compute slack. Rising and falling edges share one limit. Related
clocks retain their configured edge relationships. Changing their ratios
requires another timing run. Check hold and fixed delay constraints separately.

`--stats` also shows the setup limit of each clock's `reg_to_reg` and
`port` paths. The port group includes paths starting at a primary input
or ending at a primary output, including feedthroughs. The slower group
limits the clock. Each clock row contains these two entries in `path_groups`.
If timing is incomplete, `--stats` shows `timed_subset_period` in ps
(`timed_subset_period_ps` in JSON) for the checks the timer could measure.
The frequency remains unavailable.

`W/synth/timing.json` stores the same rows by clock name under
`designs[0].setup_summary.clock_frequencies`. The result JSON puts them
under `qor.sta` at the same path. Incomplete timing or a clock with no
period-dependent checks yields `fmax=n/a`, with a null `frequency_mhz` and
a reason in `frequency_status`. The design-wide frequency stays null for
multiple clocks. Run `lhd synth --stats` in `W/synth` to display saved rows.

## ABC-free build

The normal build retains ABC for alternative synthesis and optional services.
Build the same CLI without those dependencies with:

```
bazel build -c opt --define=livehd_abc=false //lhd
./bazel-bin/lhd/lhd synth design.v --top top --set synth.liberty=cells.lib --workdir W
./bazel-bin/lhd/lhd pass liberty gensim cells.lib --emit-dir lg:cells
./bazel-bin/lhd/lhd lec --impl lg:W/synth/net --ref verilog:design.v --top top --lib lg:cells
```

This configuration supports the default flow. It omits ABC synthesis and the
Yosys integration (whose kernel links ABC). Native Slang/Pyrope compilation, BSYN, the native technology mapper ([pass/tmap](../pass/tmap/README.md)),
Liberty model generation (`pass liberty gensim` reads Liberty with LiveHD's own
reader) and CVC5 remain available. The optional ABC
cone accelerator returns `Unsupported` for every obligation, leaving those
obligations with CVC5. No missing accelerator can produce a proven cut.
`pass.satopt` stays off unless explicitly enabled, except that `lhd synth` with it unset runs the `memory` stage
alone ahead of the mapper on a design with a memory (`pass.satopt=false` turns that off).

`python3 scripts/check_bsyn_noabc.py --mode opt` runs the dependency removal audit:
it copies current sources to a disposable directory, removes `pass/abc`, its
package files and the ABC repository declaration, audits the configured `lhd`
dependency closure, and builds the CLI there. The checkout stays
unchanged; the fixture and build evidence are retained. This explicit build gate
is outside the default test suite.

## Formal regression policy

Ordinary regressions use `lhd lec` with the default solver and native Slang
reader. `formal.strict`, `formal.allow_oversize`, `pass.abc.allow_oversize`,
`formal.lec.gold_reader`, and `formal.lec.gate_reader` are removed options
(setting one is a usage error). `lhd lec` and `lhd formal verify` print the
same verdict words and exit with the same codes; every verdict carries a
modifier and "unknown" is never printed:

| verdict | meaning | exit |
| --- | --- | --- |
| `PROVEN-full` | unbounded (inductive) proof | 0 |
| `PROVEN-bounded(n)` | no difference / violation for n design cycles from reset | 0 |
| `TESTED-sampled(N)` | a sampled `formal.effort` preset: N vectors agreed | 0 |
| `TIMEOUT-budget` | a clock limit (formal.work_budget, wall deadline, solver budget) | 0 + warning |
| `TIMEOUT-memory` | out of memory, caught instead of a crash | 0 + warning |
| `REFUTED-cex` | a real counterexample (a boxed model is the contract) | 10 |
| `REFUTED-interface` | a top port name exists on one side only (lec) | 7 |
| `REFUTED-unsupported` | no engine can model or check it | 7 |
| `REFUTED-unchecked` | the options pinned an engine or disabled the deciding step | 7 |
| `REFUTED-vacuous` | the check proved nothing: nothing to compare (no output/state), no assert, a dead `if`/`match` guard, or a contradictory assume set (it can hide a real counterexample) | 7 |
| `REFUTED-unexplained` | no recognized cause: a LiveHD bug to report | 7 |

The machine-readable forms are lowercase (`lec.verdict` / `formal.verdict` in
`--result-json`, `run.verdict` / `obligations[].verdict` in `formal_report.json`). There is no
design-size gate: a run that outgrows memory reports `TIMEOUT-memory`. Bounded
proofs disclose their depth; cache hits preserve it and reject legacy records
without it, and only `TIMEOUT-budget` results enter the known-timeout ledger.
The explicit debug setting `formal.solver=lgyosys` also runs default native
LEC and requires agreement with lgcheck: a native `TIMEOUT-*` adopts lgcheck's
decision when it has one, a native `REFUTED-cex` stands (with a warning) when
lgcheck cannot decide, opposite decisions are an internal DISAGREE error, and a
native proof that lgcheck cannot confirm is `REFUTED-unchecked`.
One regression tier additionally calls `inou/yosys/lgcheck` DIRECTLY as a second
opinion: `//inou/prp:prp-equiv-*` (Pyrope-generated Verilog vs its hand-written
golden), so a native LEC that ever proved nothing cannot go unnoticed across
that corpus. There a yosys refutation fails the test while an undecided or
timed-out yosys is tolerated — see `inou/prp/tests/equiv/README.md`. Every other
LEC in the repository stays on the default cvc5 solver.

The Yosys importer regressions explicitly compile through Yosys and require
both `lgcheck` and native `lhd lec` on each checked round trip. The `nocheck_`
fixtures retain their existing compilation-only scope.

Memory entry and bulk writes preserve their process clocks, including uniform
negative edges. Mixed-edge memories retain an explicit marker in LGraph;
formal checking and Verilog emission reject that unsupported schedule. Bulk
updates combined with entry writes require one shared clock and edge.
Native formal also rejects uniform falling-edge memory schedules, although
their Verilog emission is supported and covered by RTL simulation.

## Formal verify: one model for proofs and simulation

Three programs give a unit its meaning in `lhd formal verify`:

| program | what it is | what uses it |
| --- | --- | --- |
| the solver's encoding | `livehd::lec` (pass/lec) turns the graph into SMT terms, one copy per cycle | every verdict of the solver |
| the exported model | `<Unit>_Lgraph.lean` from `pass.lean` (`legacy` mode): `<Unit>_comb` and `<Unit>_next` | the statements of `<Unit>_Goals.lean` and the proofs of `formal.proofs` |
| the simulators | the certificate `<Unit>.dcert` of the same graph (`verified_compiler` mode), run by LiveHD's Lean simulators (`cert_run` routes `ir`, `vc` and `fp`, each proved to follow the certificate's semantics), and `lhd sim`'s kernels | simulation |

The model and the certificate come from one scan of one graph (pass/lean/README.md), and
`pass/lean/tools/tests/sim_compare_test.sh` compares `lhd sim` with the Lean simulators.
The replay ties the solver to the others: the trace of every refuted goal runs again on the
unit as exported for Lean (`lower_lean_goals`: the hierarchy flattened, each goal an output
`goal<k>`, each `assume_nocheck` an output `given<k>`), on each route
(lhd/lhd_formal_replay.hpp), from the state the solver started the trace at. The solver
reports that state with the trace (`start` in `simfail_*.json`): every register by its flop
key, and every array by its cut key and its name, a child instance's too. ABC's engine
reports it as well (the free start values of its registers). The replay's copy of the unit
reads each register, in cycle 0, through an input `lhd_replay_s<k>` that an input
`lhd_replay_start` selects, so every route starts there with no state format of its own; with
`lhd_replay_start` low the copy is the unit. Each array that no reset sets reads its power-on
contents from a file (`std.readmemh`), written for each trace: `lhd sim` reads it at power-on,
`cert_run` gets it as `load:<file>:mem<k>`, and the model route writes the same contents into
the state before cycle 0. An array that a reset sets starts from its reset on every route.

- `model`: `<Unit>_comb` and `<Unit>_next` stepped by `lean --run`, the cycles of `out` in the goals;
- `ir`, `vc`, `fp`: `cert_run` on the certificate, its `STEP` lines;
- `sim`: `lhd sim` on the same graph saved as an lg: library, its outputs read by `--probe`.

Each route reads the outputs before the edge (sim/formats/trace.md). It must give the goal 0
at the refuted cycle and 1 at every cycle after reset before it, every `given` 1 up to it, and
the same outputs as the first route that ran, from the end of reset on:

```
    replay: agree (model, ir, vc, fp, sim reproduce the failure at cycle 4)
    replay: DISAGREE (the encodings differ: ir: the goal holds at cycle 4)
    replay: inconclusive (sim: ...; the trace does not give the start of x1)
```

A disagreement means that two programs give the unit different meanings: a LiveHD bug. The
replay is inconclusive when the trace leaves a value open and a route does not reproduce the
failure: an array with an initializer of its own that the solver started elsewhere, a start
the trace does not give (an array in an ABC trace), or an input of the unit the trace does
not give (the output of a closed child). A register of several stages (`pipe`) and no reset
starts at 0 on every route: the solver checks goals after `reset_hold` cycles, which a
pipeline makes as long as its depth, so the start has left it by then. `formal_report.json`
carries each replay in the obligation's `replay` field.

All the refuted goals of a run replay together: the model route steps every trace in one
`lean --run`, and the `ir`, `vc` and `fp` routes run in one process of `cert_run.lean`, whose
`main` the replay calls once for each route and trace. `lhd sim` runs once for each trace.

The goals are stated over the runs the solver checked: a reset of `reset_hold` cycles (the
report's field), which a pipeline makes longer than `formal.reset_cycles`.

Options (`--set formal.<name>=...`):

| option | default | meaning |
| --- | --- | --- |
| `replay` | `auto` | `auto` replays when the unit is exported for Lean (`--emit-dir lean:`, `formal.proofs`); `true`; `false` |
| `replay_routes` | `model,ir,vc,fp,sim` | the routes to run |
| `replay_cert_run` | beside `LEAN_PATH` | `cert_run`: a native program, or `cert_run.lean` run by `lean --run` |
| `replay_lean` | `lean` | the `lean` the Lean routes run, such as the toolchain's own `bin/lean` |
| `consistency` | `0` | with `formal.signoff`: this many random input sequences on every route; a difference leaves the sign-off open and `signoff.json` lists it |
| `consistency_cycles` | `16` | the cycles of each sequence, after reset |
| `replay_break` | | a test of the check: invert the goals of one copy of the unit (`model`, `cert` or `sim`) |

The Lean routes need `lean` and `LEAN_PATH` naming the build of formal/lean, as
`formal.proofs` does (`bash formal/lean/.build-proj.sh` writes `formal/lean/.olean-dev`).
`lean` runs from that folder, so its toolchain is the one that built it. That build has no
root module `LeanSemanticPrimitives`, so the model route's copy of the model imports the
root's Mathlib-free modules instead.

What this does not do: it does not prove that the solver's encoding and the model agree on
every run. A replay checks one trace, the consistency check a few random ones, and
`lhd/tests/lhd_formal_replay_fuzz_test.sh` some hundreds of counterexamples of generated
units; the solver's verdict stays trusted.

The replay tests run the Lean routes when `LEAN_PATH` names the build of formal/lean and
`LEAN` its `lean`; bazel passes both through (`env_inherit`), and without them only `lhd sim`
runs and the test prints SKIP for the others:

```
LEAN_PATH=$PWD/formal/lean/.olean-dev LEAN=~/.elan/toolchains/<the pin of formal/lean>/bin/lean \
  bazel test --config=all //lhd/tests:lhd_formal_replay_test //lhd/tests:lhd_formal_replay_fuzz_test
```

## Formal verify: refinement between two versions of a unit

`lhd formal verify new.prp --top U --set formal.refines=old.prp` checks a change of `U`
instead of its contract (lhd/lhd_formal_refines.hpp). The old version is a .prp file that
declares a lambda of the same name, or another lambda of the design file with the same ports.
The relation is on the tokens `U` declares. Tokens come in at the first point when its
`valid` is one input port and its `data` and `tag` are inputs. Every other point that reads a
port is compared, each version's view of it: its expressions read that version's outputs and
the inputs as that version sees them, so a point may mix inputs and outputs (`valid=ov and
ordy`). A point that reads no port is inside the unit, and a token whose first point is not
where tokens come in starts inside the unit. `U` may be a `fluid`, whose tokens name its fluid
ports as points (`token op(req, resp)`): the product gives each version every fluid input `P`
as a fluid argument, valid while a token is offered, takes the token when the version's
`P.[retry]` is low, and drives each fluid output's `Q.[retry]` from its input `Q_retry`. A
fluid port that no token names is a channel of its own, with its own goals: an input `P`'s
tokens come in on it (a queue of 4), and an output `Q`'s stream is compared
(`refines.Q`, `refines.Q.lag`). A `fluid` with no token is compared channel by channel.

- **Input coupling.** A token arrives when the first point's `valid` input is 1, with its
  `data` and `tag` inputs, and stays offered to each version until that version takes it
  (`valid` and not `retry`). At most `max` arrived tokens stay untaken by a version: an
  `assume_nocheck`, `refines.<t>.arrive`. Every other input, the `retry` of a point where
  tokens leave included, is the same for both versions in every cycle.
- **Relation.** At each point where tokens leave, the new version delivers the tokens the old
  one delivers, in the same order, each in the same cycle or later (`refines.<t>`, with
  `.<point>` for a point that is not the last), and is never more than `max` tokens behind
  (`.lag`). `max` is the token's `::[max=N]`, 8 by default.
  - A token that leaves by tag (`pair=tag`) is compared per tag: one arbitrary tag, a register
    that is never written, is followed in both versions; its tokens come in the same order,
    either version first, and the order across tags is free.
  - A `drop` where tokens leave is an event like a delivery: the versions drop the same tokens.
    A `drop` where tokens come in is refused: the environment offers a token until each
    version takes it, so a token withdrawn in one cycle would be taken by one version only.
  - A burst (`beats`) is one token: its beats in order, its last beat marked.
  - A `when` sends a token on to one point or lets it finish at the one before; each point
    where tokens leave is compared, so both outcomes are.
- **Bounded response.** `--set formal.refines_within=N` also proves (`.within`) that each
  token the old version delivers at a point, the new one delivers within N cycles in which
  that point's `retry` is low. Cycles in which the receiver holds `retry` high do not count:
  this is the fairness the bound needs. With `retry` low at least once every K cycles it is a
  bound of N·K cycles; with `retry` high forever it says nothing. N=0 is lockstep.
- **Context.** `--set formal.refines_context=Caller` compares a caller instead: the run writes
  the caller as it is with the old `U` (`refines/ctx_Caller_old.prp`, the caller's text with
  `U` bound to the old version and every other lambda it calls to the design file's) and
  checks the caller with the new `U` against it, on the caller's tokens.

The run writes a product of the two versions, `refines/refines_U.prp` in the workdir, sets the
contracts of both aside, and proves it as any other unit, with `formal.pdr` on unless the run
sets it: a proof, or a counterexample with its test bench. The product of two versions is the
check because it needs nothing written for the pair; LiveHD's refinement checker
(`sym_refmap`) needs a refinement map and an invariant for each pair.

A caller that only passes tokens sees no difference between the versions. A caller that looks
at when `U` takes a token, such as an arbiter that grants by `retry`, may: check it with
`formal.refines_context`. Not covered: liveness without the bounded response.

## Inspecting simulator code

`lhd sim` uses `sim/dut` to build native DUT kernels from the compiled graph.
`sim/tb_llvm` emits the testbench from the selected post-uPass LNAST and the
typed DUT descriptors. The standalone `lhd_simrt` loads the resulting object,
descriptors and kernels. See [the simulator package map](../sim/README.md).

Run `lhd sim <inputs> --setup-only --workdir W --set sim.dump_bitcode=true`
to save the pre-optimization LLVM bitcode beside each object in `W/sim/`.
For example, `llvm-dis W/sim/drv.tb.bc -o -` prints the testbench IR.
The DUT manifest lists the emitted objects. Each has a matching `.llvm.bc`.
When several scheduled kernels use the same computation, the object contains
one shared function and an entry point for each occurrence. Each entry binds
the addresses for that occurrence's state. Registers and memories of repeated
module definitions have consistent offsets within their instance and keep
independent values. A trace-enabled setup also writes `drv.tb.trace.bc`.
Use the LLVM major version pinned in `MODULE.bazel`.

## Simulator checkpoints and observation

The LLVM testbench runner saves the DUT state and testbench locals during
top-level `tick` loops. Set `sim.checkpoint_every=N` for a fixed cadence, or
use the default time-based policy. `sim.checkpoint_max=0` retains every
snapshot. `--restart-cycle N` loads the nearest compatible snapshot at or
before N. The testbench's `clock` variable still starts at zero in each
`tick`, while replay uses an absolute cycle number across the test.

A test with a failure (an assert of the test or of the design, an invalid read,
or a read of an `ordering="none"` memory at an address written in the same
cycle) runs
`sim.stop_after_fail` more cycles and stops. The default is 4; `none` runs it
to the end.

`--list-signals` enumerates the DUT fields of a selected test. Use
`--probe SIG,...` for a per-cycle window, `--break-when 'SIG OP VALUE'` for the
first matching cycle, and `--query FILE|-|JSON` for a version 1 query batch.
Queries support `signals`, `value`, `values`, `snapshot`, `diff`, `changes`,
`next_change`, and `find`. A query can address a memory word by index or use
the first failing assertion as a cycle anchor. Query outputs describe
combinational outputs during the period and state after the step.

VCD and value observations replay only the required checkpoint intervals.
`--set lhd.jobs=N` bounds concurrent interval replay. If a requested range
precedes the first usable checkpoint, replay begins from power-on.
`--vcd-from` and `--vcd-to` select an inclusive cycle window. VCD timestamps
follow the absolute step timeline, with 10 time units per step.

`--setup-only` emits `drv.tb.trace.o` when given a VCD, probe, breakpoint or
query option. Keep that artifact for later observation with `--run-only`.
The ordinary simulation object runs the test and determines its verdict.
A tick drives unbound root clock ports together. Setup names those ports when a
DUT has several clocks. An explicit waveform on one of several root clocks
requires independent clock scheduling and produces an unsupported diagnostic.

Incremental setup verifies native objects against their inputs and on-disk
contents before reuse. The generated-driver profiler, fake VCD delay and
`end_digest` / `out_digest` result fields were retired with the C++ driver.
The CLI still recognizes the legacy tuning vocabulary for existing configurations.

## Pyrope formatter

```sh
./bazel-bin/lhd/lhd pyrope fmt file.prp                          # AI layout to stdout
./bazel-bin/lhd/lhd pyrope fmt -i file.prp                       # rewrite in place
./bazel-bin/lhd/lhd pyrope fmt file.prp --mode human --width 100 # wrapped, aligned
```

`pyrope fmt` embeds prpfmt (`prpfmt_format_string_mode`). The default
`--mode ai` has no width limit and no vertical alignment, so an edit changes
only the lines it touches -- except that an `if`/`elif`/`else` expression chain
longer than the default 132 columns wraps between its branches (the Human
layout); `const comptime` prints as `comptime const`; `--mode human` wraps at `--width` (default 132) and
aligns consecutive same-kind assignments. `--indent` applies to both modes;
`--width` in AI mode has no effect and warns (`width-ignored`). `--verify`
re-parses the output.

## Inspect imports and port groups

```sh
lhd pyrope inspect Top.prp > closure.json
```

This walks the same source files and import bindings as compilation, before
elaboration. Pass multiple seed files to include separately supplied units.
`sources` maps unit names to paths. Each `imports` edge has `from`, the
original `import` spelling and `to`. A null target denotes an external or
unresolved import. The parser handles wrapped imports and ignores comments.

`calls` records named arguments containing underscores, with the caller's
declared type, direction and default when the actual is a direct port.
`records` groups flattened names by underscore prefix. Each field's
`variants` array follows `interfaces` order. Null means a missing field.
Inspect type, direction and default conflicts before introducing a shared
record. Types are source expressions. A match does not establish equal
elaborated widths under different generic bindings.

## Adapt a specialization for equivalence checking

```sh
lhd pyrope adapt Ref.prp Impl.prp mapping.json -o Adapter.prp > mapping-report.json
lhd lec --ref Ref.prp --impl Adapter.prp --top Ref --set formal.effort=proof \
  --set formal.phase=after_reset --set formal.reset_cycles=2
```

For a concrete reference with two eight-bit inputs and an output, this map
calls `calc<W=8>` with a record input and selects its `out` result.

```json
{
  "implementation": "calc",
  "generics": {"W": 8},
  "records": {"item": "adapted.Pair<8>"},
  "ports": {"io_req_a": "item.a", "io_req_b": "item.b", "io_ans": "out"}
}
```

`reference` and `implementation` default to the file stems. The generated
adapter imports the implementation as `adapted`. Use this alias for exported
record types. Names omitted from `ports` pair by identity. Dotted paths can
select input and output fields. Use a self-contained concrete reference
signature and trusted mapping files, since generic and type expressions
become source code. The report lists the pairs, clock and reset ports and
the `lec_args` for the follow-up check. Inspect the resulting LEC verdict.
Generating the adapter alone establishes no equivalence.

## Pyrope style suggestions

```sh
./bazel-bin/lhd/lhd pyrope style file.prp --diag-fmt pretty
./bazel-bin/lhd/lhd pyrope style file.prp --emit diagnostics:style.jsonl
```

`pyrope style` parses the source with Tree-sitter, without compiling or resolving
imports. It reports repetition and five structural cleanup opportunities. All
findings are advisory; they do not establish that a replacement is equivalent.

The repetition detector finds **contiguous repeated sequences of statements within a scope**.
One copy can include several declarations, assignments, and nested `if` bodies;
physical line breaks do not determine the block boundaries. Comments and
whitespace do not affect matching.

For example, a repeated sequence of `const t0 = data[0]`, `const t1 = t0 + 1`,
and `out[0] = t1` can match the next copy using `t2`, `t3`, and `out[1]`.
The whole three-statement sequence is reported together. Numeric literals and
digit runs in identifiers must each remain fixed or advance by a consistent
stride across copies. Decimal, hexadecimal, and octal integer spellings compare
by value. Operators, types, string contents, and the remaining identifier text
stay exact. Signed bit patterns, unknown bits, scaled literals, and integers
outside the detector's bounded arithmetic range stay exact as well.

Findings include the full source range, the first-copy range, statements per
copy, repetition count, an illustrative template, and the observed progressions.
`{p0}`, `{p1}`, etc. in a template are descriptive placeholders, not Pyrope
syntax. A progression such as `p0 = 4 + (2 * i)` uses a zero-based copy index.
Templates are limited to 1200 bytes and explanations to eight progressions;
the first-copy location always points to the full source.

Suggestions are ranked by estimated removable syntax tokens. Overlapping
suggestions from the same detector are suppressed; different rules may report
the same region. Ties use block size and stable source ordering. Numeric progression earns
the `likely-unrolled-loop` rule ID; exact repetition uses `repeated-code`.
These are heuristic suggestions, not proof of the original Verilog's structure
or of a replacement loop's equivalence. Numbered scalar names may need to become
an indexed collection before refactoring. The command never rewrites source.

| Option | Default | Meaning |
| --- | --- | --- |
| `--min-repeats N` | 7 | Repetition only: minimum complete copies; at least three are needed to check a stride |
| `--max-block-statements N` | 128 | Largest number of sibling statements in one copy; maximum 4096 |
| `--max-findings N` | 20 | Highest-ranked findings across all rules shown per file |

The additional rules are enabled by default and do not use `--min-repeats`:

- **`whole-tuple-copy`** finds at least two consecutive plain assignments with
  matching field paths, such as `dst.valid = src.valid; dst.data = src.data`.
  Nested fields identify the deepest shared bundle prefixes. The suggestion is
  to consider `dst = src` after checking complete field coverage, compatible
  types, and assignment semantics, then LEC it against the expanded copy.
  Indexed accesses, same-root copies, duplicate/overlapping fields, conversions,
  declarations, and modified assignments are excluded. Intervening statements
  break the sequence; comments do not.
- **`flattened-bundle-arguments`** groups escaped dotted call arguments such as
  ``child(`io_in.control.enable`=enabled, `io_in.data`=data)`` by their first
  path component. Even one such argument can suggest a structured bundle.
  Update the callee interface and its callers together; the analyzer does not
  resolve that interface. Ordinary dotted arguments, underscore-only names,
  and already structured tuples are not flagged. Each group is anchored on its
  first argument, with related locations identifying its contributing arguments.
- **`single-destination-conditional`** finds standalone exhaustive
  `if`/`elif`/`else` statements whose branches each contain one plain assignment
  to the same identifier or static field path. It suggests an `if` expression
  preserving branch order. Missing `else`, `unique if`, initializer clauses,
  declarations, branch-local calculations, calls in branch values, indexed
  destinations, compound assignments, and `wrap`/`sat` are excluded.
  A standalone `match` whose arms (and optional `else`) each contain one such
  assignment is flagged the same way, suggesting `dst = match ... { == V { value } ... }`.
  A `match` is always exhaustive, so it needs no `else`; unlike `if`, its arms may
  carry a `wrap`/`sat` modifier as long as every arm uses the same one
  (`wrap r = match ...`).

- **`hardcoded-reset`** finds an `if PORT { reg = CONST }` clear (the clearing arm
  may also be the `else`; `PORT`, `!PORT`, `not PORT`, `~PORT`, `PORT == 0|1` and
  `PORT != 0|1` are recognized) where `PORT` is a `U1`/`Bool`/`Reset` module input
  that is used **only** as a reset: every use is such a condition or a
  `reset_pin=PORT`. The test is functional, not by name. The suggestion is to
  declare the register `reg r:T:[reset_pin=PORT] = CONST` (adding `negreset=true`
  for an active-low condition) and delete the clearing arm. Excluded: a port also
  used as data, a later write to the register (the clear is then not a priority
  reset), both arms constant (a data mux), clears mixed with non-register
  assignments, `elif` chains that reuse the port, arrays/memories and latches.
- **`reset-port-type`** (a **warning**) finds a `U1`/`Bool` input (also the legacy
  lower-case `u1`/`bool` of translated sources) that only acts as a reset (same
  functional test, counting `reset_pin=PORT` uses too) and suggests declaring it
  `Reset`, since clocks and resets bind by type, not by name. In a `mod`, a port
  *named* like a reset (a `_`-separated word `reset`, `rst`, `rstn`, `nreset`,
  `arst`, ... as its last `_`-separated word, before an optional `_n`/`_ni`/`_i`/digit
  suffix; not `reset_vector`, `rst_cnt`, `preset`) is also flagged when it is only
  forwarded unchanged to calls (`child(reset=reset)`) or never read. It is a
  warning when the port is reset-named or a `reset_pin`; a hand-cleared control
  with another name (`clear`, `flush`) stays an info suggestion. It is the
  follow-up to `hardcoded-reset`: `struct_top_port.prp` (hand-written clear)
  triggers both, `struct_top_port_1.prp` (`reset_pin`, `U1`) only this one, and
  `struct_top_port_2.prp` (`Reset`) neither.
- **`clock-port-type`** (a **warning**) is the clock twin: a 1-bit input used only
  as `clock_pin=PORT`, or, in a `mod`, one named like a clock (last word `clk`,
  `clock`, `gclk`, ...: `clk_i`, `core_clock`; not `clk_en`,
  `tl_slave_clock_xing_out_a_ready`) that is
  only forwarded to calls or never read. A `U1` "clock" is a data bit: the
  registers silently bind the implicit clock instead. Suggests `NAME:Clock`.

- **`unneeded-backtick`** (a **warning**) flags ``clock`` / ``reset`` written with
  backticks: old style from before the upper-case type rule, when they were
  reserved. The types are now `Clock`/`Reset` and `clock`/`reset` are ordinary
  names. One finding per word per file, anchored at its first use (notes list
  more uses; the `uses` attribute counts them all).

  These findings are warnings rather than info suggestions because an untyped
  clock/reset is likely wrong hardware (and the backticks are obsolete syntax);
  they are expected to become compile errors. Warnings rank ahead of every info
  suggestion, so `--max-findings` never hides one. Like every rule they are
  silenced with `// prp-style-allow`.

- **`redundant-alias`** suggests reading a source name or dotted field directly
  when a local alias has one or two reads, or when its name is longer than the
  source path. The diagnostic includes the path, read count, and use sites.
  Explicitly typed copies and snapshots of modified values are preserved.
- **`narrow-scoped-mut`** finds a local `mut` initialized with a literal, assigned
  once in a narrower scope, and read only after that assignment within the same
  scope and lambda. It suggests deleting the outer declaration and declaring a
  `const` at the assignment, retaining an explicit unsigned type. Early/outside
  reads, additional or partial writes, ref escapes, captures, modifiers, custom
  types, and attributes are excluded.
- **`compact-bit-packing`** finds a local `mut` followed by consecutive bit writes
  covering its entire value from bit zero, with each source's known unsigned
  width matching its destination window. It suggests `const dst:U<N> = array#[..]`
  for all lanes of one fixed-size array in order, otherwise
  `const dst:U<N> = (low_lane, ..., high_lane)#[..]`. Explicit destination types are
  retained; untyped destinations get the total packed width (`U<N>`), as required
  by the compiler. Gaps, overlaps, retained high bits, unknown/signed widths, dynamic
  slices, side effects, intermediate reads and later writes/ref escapes are
  excluded. Both new rules skip files with parse errors and ambiguous bindings;
  missed suggestions are preferred to uncertain rewrites.

New findings include `score` plus `destination`/`source`/`field_count`,
`bundle`/`argument_count`, `destination`/`branch_count`, `reset`/`registers`/`polarity`/`value`/`port_type`, or `port`/`declared_type`/`reset_uses`, respectively.
The new rules additionally expose `variable`/`assignment_line` or
`destination`/`lane_count`/`bits`/`packing`.
Related locations are capped at eight per finding; counts include all matches.
Existing repetition findings retain their template/count/progression attributes.

### Silencing a suggestion on purpose

Some code is deliberately "not so nice" (tests, generated fixtures). A comment
`// prp-style-allow code-a, code-b` (or the `/* ... */` form) silences those
rule codes from the comment to the end of the **enclosing scope**; when the tree
traversal leaves that scope the allow ends. Placed first in a function body it
covers the whole function; inside an `if` arm only that arm; at file level the
rest of the file. Only findings that start after the comment are silenced.
Codes are the `code` of the diagnostic (`single-destination-conditional`,
`repeated-code`, ...); unknown codes are ignored. The summary `suppressed`
attribute counts the silenced findings.

```pyrope
pub comb fun3(a:U3, b:U7, cond:Bool) -> (res:U4) {
  // prp-style-allow single-destination-conditional
  if cond { res = a + 1 } else { res = b#[0..<4] }
}
```

Findings and, when a file has any, a per-file summary use the normal diagnostic stream: human text on
stderr with `--diag-fmt pretty`, JSONL with `--diag-fmt json`, and a structured
file with `--emit diagnostics:PATH`. JSON records include spans, related notes,
and rule-specific `attrs`. `-q` suppresses stderr while
preserving the declared diagnostics file. There is no stdout result envelope.

Syntax errors produce a `partial-analysis` warning; intact sequences are still
checked, and error-containing statements break candidate sequences. Exit status:
0 when no file reports a suggestion (a partial parse alone stays 0), 2 when any
suggestion is reported, and 1 for input or parser infrastructure failures (1 wins
over 2); later files are still checked. An invalid invocation is a usage error,
which also exits 2. A script can test `$? -ne 0`.

The repetition detector does not match reordered or scattered statements, arbitrary
identifier renamings, or irregular iteration progressions. It does not merge
sequences across scope boundaries. The source-only analyzer in
`inou/prp/pyrope_style.hpp` returns a report independently of CLI presentation, so future
rules and editor integration can share it.

The analyzer lives in `inou/prp/pyrope_style.{hpp,cpp}`; one small fixture per rule
(plus negatives and the allow-scope cases) is in `inou/prp/tests/style/` and runs as
`bazel test //inou/prp:prp-style-<name>` (see its README).

Run the focused regressions with:

```sh
bazel test -c opt //lhd/tests:lhd_style_test //lhd/tests:lhd_fmt_test //lhd/tests:lhd_help_test
```
