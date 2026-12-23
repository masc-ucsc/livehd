# Physical ware generators

This proposal sketches interfaces for physical register files and arithmetic
blocks. See the [implementation guide](ware/README.md) for supported circuits
and options, and the [measurements](ware/measurements.md) for results and
[remaining validation work](ware/measurements.md#remaining-acceptance-work).

## A generated block is a movable group of ordinary cells

Generate the logic, technology binding and relative cell order together.
Publish ordinary instances and nets so the existing timer, sizer, placer,
router and equivalence checker can see every pin. The relative layout is
an initial condition. It reserves no area, creates no fence and fixes no cell.
An explicit hard SRAM continues through the existing macro flow.

Separate three decisions that change at different rates.

| Decision | Example | Reuse |
|---|---|---|
| What must it compute? | 32 words × 32 bits, 2 asynchronous reads, 1 synchronous write | Same semantics across libraries and sites |
| Which circuit implements it? | Four groups of eight rows, local read selection, one final mux per bit and port | Same bound template across matching instances |
| How should this occurrence start? | Place decoder to the east, reverse bit order, strengthen one output | Private to this occurrence and its surroundings |

Two copies can share one circuit and face opposite directions. Changing
the pose never reruns synthesis. Changing a drive strength updates pin
loads and footprint. Changing the number of rows per group changes the
circuit and requires a new binding and timing check.

## Proposed C++ boundary

Put the common types and mapped-cell builder under `synth/core`, with
the generator registry and implementations under `synth/ware`. Keep
selection in the caller. ABC, USYN and BSYN can all use the same generators.
The generator has no dependency on a particular mapper or placer.

```cpp
struct Request {
  Semantics spec;        // variant<Add, Multiply, MultiplyAdd, Shift, RegisterFile, ...>
  PortMap ports;         // ordered bits, roles, state and clock relations
  ChoiceConstraints pins; // explicit source, region and user choices
};

struct Candidate {
  Recipe recipe;         // deterministic, serializable construction parameters
  Estimate estimate;     // area, footprint, input caps, path estimates by port
};

struct Implementation {
  MappedBody body;       // masters, named physical pins, nets and state
  PortMap boundary;      // logical bit -> physical pin or net
  Roles roles;           // stable local cell and pin identities
  Layout layout;         // relative rows, columns, groups and port access points
  Distribution branches; // virtual sink groups for control and data
  StateMap state;        // reference state correspondence for verification
};

struct Generator {
  void enumerate(const Request&, const Technology&, const Context&, Candidates&) const;
  BuildResult build(const Request&, const Technology&, const Recipe&, Builder&) const;
  void refine(const Recipe&, const Feedback&, Candidates&) const;
};
```

* **Enumerate** emits cheap descriptions. It can decline unsupported cases
  before graph construction. Estimate paths from each relevant input class
  to each output class, including rise/fall and sequential checks. Use
  actual Liberty arcs, pin capacitances and available geometry. Unknown
  timing or geometry stays unknown. A missing LEF can still allow logical
  binding, with site coordinates deferred until placement.
* **Build** is deterministic for the request, resolved recipe and technology.
  A recipe captures every choice that changes connectivity. The builder
  validates legal masters, pin directions, state behavior, polarity and
  library exclusions. It returns an immutable implementation or a reason
  why the recipe is unsupported. Do not silently substitute for a user pin.
* **Refine** proposes deltas from measured endpoint failures, including
  the local roles on the paths. Examples include splitting a read group,
  changing a carry stage or cloning a decoder. The caller owns the timing
  budget and can reject all proposals. Resizing and a new pose need no new
  generator recipe unless they change the logical structure.

`Context` and `Feedback` are per occurrence. Carry arrival, required time,
slew, load and clock relation per boundary bit and transition, plus any
known neighbor positions, geometry confidence, internal critical roles and
measured parasitics. Retain separate read-address, write-address, data and
enable paths. An aggregate macro delay cannot distinguish which one to fix.

## Binding and placement

Use one builder operation per **physical instance**. A full adder returns
two pin handles on one instance. Match the actual sum and carry functions
and phases with a common input permutation. Count area once and time both
outputs with their own loads. A multi-bit flop similarly needs a mapping
for every state bit. Keep a generic decomposition available when a binding
is absent or its extra inversions and wiring cost more.

The shared [Cell_netlist](../pass/synth/cell_netlist.hpp) currently gives
a combinational cell one output. A direct implementation should write
mapped LGraph instances through a pin-aware builder that shares the
[region writer](../pass/synth/region_writer.hpp) boundary conventions,
register handling and [paired-cell](../pass/tmap/paired_cells.hpp) matching.
Avoid splitting a full adder into fictitious independent cells. Dispatch
eligible ware before generic bit blasting. Feed an unsupported automatic
request down the existing path. Avoid building both bodies in production.

Give each generated instance a local role such as `store(word,bit)`,
`read(port,group,bit,stage)` or `compress(column,stage,index)`. Store
relative positions in placement rows and sites based on actual master
sizes, including multi-height cells. Keep logical bit and word identities
independent of physical order. An orientation changes positions only.

1. Let the ordinary initializer locate surrounding logic. Use the existing
   cells' centroid or a coarse group location as a starting center.
2. Fit a small set of permitted poses to the neighboring boundary pins.
   Score estimated external wire length by timing importance plus overlap,
   local density and blockage costs. Include the ordinary free seed.
3. Expand the selected pose into initial coordinates once per occurrence.
   Respect fixed cells, explicit user coordinates and restart positions.
   For an ECO, initialize only new or replaced cells. Keep every generated
   movable cell free for global placement and legalization.
4. Use an in-memory local overlay after normal initialization. In the
   current [placement flow](../pass/place/place.cpp) a global `seed_file`
   can suppress the normal quadratic seed for the rest of the design.
   Preserve both choices as independent experimental controls.

Place virtual branch roots near their sink groups. Charge delay, input
load and buffer area once using BSYN's virtual tree policy. Placement owns
tree realization and may repartition the sinks. Decode logic, functional
inversions and actual mux stages stay in the body. Keep clock distribution
under the clock flow. Never count a realized branch again as virtual.

## Two generators using the same interface

### Register file

Start with a single clock, one synchronous write, two asynchronous reads,
no reset or initialization, and an explicitly defined read/write collision
contract. Limit the first implementation to this exact contract. A fully
general request also needs address validity, read latency, enable behavior,
mask granularity, simultaneous write priority, clock edges and initialization.
Honor [memory selection](../pass/synth/memory_module.hpp) before choosing a
flop-based implementation. The register file is one storage array shared
by both read ports.

```text
             write data and mask by bit column
                         ↓
address → predecode → row selects | storage rows  0..7  | local read A,B
                    → row selects | storage rows  8..15 | local read A,B
                    → row selects | storage rows 16..23 | local read A,B
                    → row selects | storage rows 24..31 | local read A,B
                         ↓
                 final read A,B by bit
```

This is one candidate for a 32 × 32 example. A logical word row can
occupy multiple legal cell rows. Arrange select logic in word order and
place local read muxes beside their source bits. Compare a binary mux
tree with one-hot local selection. Organize the write enables by row
and mask group. Use a suitable enabled flop or an explicit feedback mux
with a flop. Use ordinary sized drivers at outputs. Group sinks by row
segment or column for the virtual trees.

If the high address bits arrive late, try selecting among precomputed
group results at the last stage. If another address bit is late, change
the partition and decoder consistently on all ports. If write enable is
late, try shorter local branches or duplicated decode. If data is late,
move the write ingress and try shorter column segments. Only a circuit
change requires rebuilding. A delayed write plus forwarding needs its own
sequential state relation and proof before becoming eligible.

### Addition and multiplication

Place adders in bit order with carry or prefix levels on neighboring rows.
For multiplication, use columns of equal binary weight and rows of
compression stages. Feed the final two rows directly into accumulation
when the arithmetic contract permits it. Bind HA/FA cells during construction
and preserve the bit weights of both output pins. Compare a dedicated
cell with decomposed logic under the actual arrival and load asymmetry.
Place the final carry network toward the result consumers. A late carry-in
can propose a carry-select segment, charged for both branches and the mux.

## Selection, repair and incremental reuse

1. Extract an operation before its structure disappears. Reuse
   [ware specialization](../pass/synth/ware_module.hpp) for arithmetic
   and intercept eligible memories before RTL expansion. Record the source
   operation, or set of operations for a fused expression, and its occurrence.
2. Filter by semantics and explicit policies. Rank cheap recipes with cached
   timing and the target library. Build one initial circuit. The mapped
   interior bypasses generic logic optimization. Let the shared sizer adjust
   output drivers first, then affected internal branches if timing warrants.
3. Trace failing endpoints to their responsible roles. Try a local size or
   buffer change, then a structural alternative when justified. A candidate
   that improves global timing but violates a floor can spend part of the
   same budget repairing the blocking paths. Retain the original reference
   throughout. Check WNS, TNS, the 5% band, passing endpoints, hold,
   coverage and any area ceiling again after repair. Charge changes to
   overall wire estimates as well as the new internal branches.
4. Remap only the changed body and affected boundary logic. Reprice every
   affected occurrence and consumer. If a shared definition needs a
   different circuit at one site, specialize that occurrence before writing.
   Retain the pre-cross-color body and record writes separately from reads.
   Invalidate stale edits and seeds only where their dependencies changed.
5. After placement, use measured feedback to revisit an alternative only
   when the limiting path, loads or geometry changed materially. Compare
   with the incumbent under matched conditions. Keep the best measured
   result so a new synthesis invocation can replay it without a fresh search.

Cache **templates** by canonical semantics, policy, generator version,
recipe and technology fingerprint. Keep **decisions** by stable source
operation and occurrence, with the selected template digest, per-site
pose, sizing deltas and timing context. Cache matching never relies on
a transient color number. Extend the [physical record](../pass/synth/physical_record.hpp)
with occurrence and role keys. Match feedback across different topologies
at their common ports. A change of load invalidates a score without
discarding a reusable circuit.

## First experiment

Implement one register-file generator and one adder using the same builder.
Include a repeated definition with different loads and opposite port
locations. Prove the register-file contract and arithmetic against the
original graph. Verify that changing one occurrence preserves the other.

| Arm | Implementation | Placement |
|---|---|---|
| A | Existing synthesis | Normal initialization |
| B | Directly generated cells | Normal initialization |
| C | Same netlist as B | Relative seed |
| D | C plus budgeted repair | Relative seed with measured feedback |

Hold library, constraints, clock policy, RC, placement seeds, utilization
and global routing settings constant. B versus A measures construction.
C versus B isolates placement. Count the complete cost of D including
failed trials and placement retries. Report cold and warm synthesis time,
placement time, timer calls, rebuilt colors, area, WNS, TNS, timing coverage,
wire length, congestion and equivalence. Preserve the free placement result
as a control. Make automatic adoption depend on measured benefits.
