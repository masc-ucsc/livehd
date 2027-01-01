# Synthesis coloring

`lhd pass color synth` (`color_synth.cpp`, the coloring `lhd synth` always
uses) decides which logic one mapper run sees. The partition has no options.
For incremental reuse, ordinary cones and merges target at most a tenth of
the graph's estimated cost, rounded up in 512-unit steps, between 4096 and
16384 units. An edit maps its whole color again, so a larger design gets more
colors and not larger ones. The synthesis joins colors where a slow path
crosses between them (`synth/bsyn/README.md`), so their size costs little
quality. Cost includes one unit per stored bit in addition to predicted AIG
size. This is a heuristic. An indivisible operation, a wall or a dedicated
clock or reset group may exceed the target. The same applies to the input cones
of connected SRAMs.

1. **Walls.** Each memory, stateful instance, adder over 12 bits, multiplier or
   divider from about 12 x 12 bits, and barrel shifter starts a color. A wall
   takes its wiring along: the slices of its output and the packing only it
   reads. Arithmetic that feeds only other arithmetic stays with it, also when it
   is too small to be a wall itself. A shift by
   `index * scale + bias` picks a word, so it is a mux and not a barrel.
   For an SRAM, first walk backwards through its address, data, write mask and
   enable logic. Include a launching register and stop there. A directly
   connected SRAM or shared input logic joins the two banks. This walk skips
   clock and reset pins and stops at small arrays lowered to logic, source
   groups and retained instance boundaries.
2. **Cones.** The rest splits into maximal fanout-free cones. A register goes
   with the cone of its data input. The output of a multi-bit mux ends a cone;
   its select and its arms stay together, so the mapper sees the whole
   selection.
3. **Overlap.** Behind each endpoint (what a wall, a register or a mux output
   observes) lies the logic one run could optimize for it. Two endpoints become
   one color when they share enough of the smaller one, the pair sharing most
   first. A cone within the size budget can also join an SRAM group when
   at least half of its cost is already in that group's input logic.
4. **Shared logic.** What several colors read is a color of its own, one per
   distinct set of readers. The set only shrinks downstream, so no path returns
   to a color it left.
5. **Clock and reset.** Logic that only clock or reset pins observe never joins
   or splits data cones: it is on no data path, and a reset can be pipelined.
   Logic that data or an output port reads too stays with the data, but cones do
   not join because they read the same reset. What is left of the reset logic is
   one color. A clock gate stays with its enable latch, so that the mapper can use one
   cell for both, and other clock logic stays with its registers when one color has
   them all. The rest of the clock logic is one color.

6. **Enable and small colors.** Trace register and clock gate enables before
   packing, including predicates shared with data. Join neighboring colors
   backwards from the sampled end while they fit. Colors below 512 units then
   prefer neighbors with the most connected bits, weighting combinational
   edges 16 times as heavily as register crossings. The remaining islands go
   together by instance, those of a small instance with the ones around it.
   These groups stay within 4096 units: with small colors that fill large ones
   up to their budget, one edit moves colors all over the design. Walls and
   clock and reset colors stay fixed.

Nodes that compute the same value under different names (two instances that
decode one bus) count as one node and get one color, because one mapper run
builds them once. Dead logic, typically a Hotmux that compile keeps for its
`unique if` obligation, shapes no color.

What would be lost at a boundary is handed over by `synth.boundary_bits`
(`pass/synth/color_boundary.cpp`), right before the graph is cut: a reader sees
the constant bits of a value as constants and reads a signal that is part of
two values once, a producer drops the bits nobody reads, and the index
arithmetic of a word select is copied into the color that uses it.
`pass.partition` copies constant wiring, and the one-bit inversion of a port or a
register, into every region that reads them: the enable of each register of a
SystemVerilog design is the same `rst == 0`, and a region that only saw it as a
free input would build a hold mux beside every synchronous reset.

Liberty RAMs are recognized by their `memory()` group. `lhd synth` supplies
the cell and macro Liberty files. Include both for a manual coloring pass
with instantiated RAMs. Inferred arrays use the mapper's effective memory
mode, size threshold and initialization policy.

A source group (`synth.color`) is one color as written.

A module instantiated more than once is mapped once and kept when it holds at
least `pass.color.reuse_min_ge` (64) gates. It is colored on its own, over the
flat view of its body: a smaller module inside it dissolves there, as it does in
the top, and one that is itself worth keeping stays. Below the top and below each
kept module a node has one color per instance path (`attrs::hier_color`).
The pass can dissolve cheap definitions within a budget of 10% of the
estimated design cost. It discounts up to 512 units per SRAM in each extra
copy so that a bank wrapper can expose its inputs to the caller while a
repeated compute block can still share its datapath. Setting
`pass.color.reuse_min_ge=0` keeps all reusable definitions.

## Placement colors after synthesis

`synth.place.fp.colors=true` with `synth.place.fp.color_source=placement`
selects the read-only analysis in `floorplan_color.cpp`, immediately before
floorplan placement. It uses the mapped physical graph and Liberty pin roles;
it never overwrites synthesis colors or changes connectivity. The default
source remains `synthesis`.

Each SRAM/non-standard-cell macro seeds both its input and output combinational
cones. Shared logic merges seeds transitively. Registers, latches, macros and
IOs are boundaries; clocks, reset closures and constants are excluded. The
constant exclusion includes buffered combinational chains whose inputs are all
known constant; the exclusion stops at registers and macros. For
Liberty memories, only metadata-declared address and write-data inputs start
backward walks. Functional enable/write-mask inputs are excluded in this first
version. Unknown block macros use their non-clock signal ports. Unsupported
sequential interfaces remain barriers rather than being traversed as logic.

Beyond each colored cone, the first boundary register and one additional
combinational stage reserve space. Traversal stops before the next register or
another colored node/macro. Each uncolored cell's area is divided equally among
the distinct eligible recipients. Duplicate paths never multiply its area.
Below-threshold colors remain traversal barriers but receive no reservation.
Reservation changes only a centroid's repulsion budget, not its attraction
members, measured center, cell geometry or density charge.

After graph coloring, membership is split into portions belonging to the
deepest selected hierarchy candidate (or the root scope). Shared external
logic keeps its own portion instead of promoting a local SRAM group to the
root. Only portions with a movable macro and sufficient local physical area
become centroid leaves. One-stage reservation reachability is recomputed from
the local portions; it is not copied to all portions of the original color.
This changes centroid membership, not netlist connectivity or physical fences.

The analysis returns pass-local membership; no graph attribute is registered.
During FP timing repair, existing owners and macro-group identities are frozen.
Inserted buffers inherit their recorded physical origin's owner. Removed cells
are dropped, and physical areas plus one-stage reservations are recomputed on
the edited graph. A fresh placement starts a fresh color analysis.

### Memory-first placement colors

`synth.place.fp.color_source=memory_first` selects a bounded alternative, still
only immediately before FP and only when `synth.place.fp.colors=true`. It never
runs synthesis coloring or changes synthesis attributes. The algorithm borrows
the synthesis memory-first scheduling policy, adapted to the mapped physical
DATA graph:

1. Visit macros in stable instance-name order. Identical nonempty address/data
   driver-pin bundles share a seed; separate output pins remain distinct.
2. Walk input cones backward, stopping at state, macros, excluded control logic
   and the growth budget. First ownership partitions physical logic; overlaps
   record shared logic area without duplicating ownership.
3. Walk ordinary state/output input cones to supply possible growth regions.
   These do not independently become floorplan colors.
4. In each round, give each surviving memory group at most one best eligible
   merge. Rank by shared-area evidence, then smaller combined owned logic area,
   then stable region order. Neither participating group can merge again that
   round. Stop at a zero-merge round.
5. Keep only groups containing macros. Unclaimed ordinary regions remain
   uncolored and use the same one-stage reservation rule as the other physical
   color source. Split these graph colors into hierarchy-local portions before
   centroid construction, as for the other physical color source.

`synth.place.fp.color_maximum` (30000) bounds walked/merged logic area in units
of the design's average physical standard-cell area, the same unit used by FP
candidate eligibility. This is not the synthesis predicted-AIG unit. Macros do
not consume this logic-growth budget, matching their role as boundaries, but
all macro physical area contributes to centroid eligibility and repulsion.
SRAM output cones are not added unconditionally in this variant; an ordinary
cone joins only through positive shared logic that fits the budget.

The mapped graph no longer carries the original high-level arithmetic/operator
cuts. This variant reuses memory-first scheduling and bounded overlap growth,
with Liberty-derived state/control boundaries; it does not promise the same
partitions as pre-synthesis coloring.

The report records initial memory groups, merges per round and truncated
cones. FP repair keeps the initial identities and ownership, even if resizing
later takes a group beyond its original growth cap; areas/reservations refresh.
The source and budget are included in placement cache identity. Existing
`synthesis` and unbounded two-sided `placement` sources retain their behavior.
