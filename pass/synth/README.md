# pass/synth — the shared synthesis pipeline

`pass/synth` is the backend-neutral part of LiveHD synthesis: everything
between a colored design and a mapped region, shared by every mapper. It
includes and links no ABC; ABC lives in
[`pass/abc`](../abc/README.md), which binds this pipeline to its backend as
`pass.abc`. [BSYN](../../synth/bsyn/README.md) binds it to the
[native mapper](../tmap/README.md).

The shared library's dependency closure is ABC-free: its single-design formal
helpers use `//pass/lec:lec_encode`, which is separate from the relational query
engine and ABC cone services. BSYN is also independent of ABC. The full CLI has an [ABC-free build configuration](../../lhd/README.md#abc-free-build).

## Rebuilding a clock choice

[Clock_source](clock_trial.hpp) captures a root occurrence and its callees
before factoring. It owns the graph bodies needed to reconstruct the
transition. Its source state table records the parent clock, data, full
enable, edge, reset, initial value and width. Each call to `build` starts
from a fresh copy. It factors eligible rising-edge registers on input
clocks and lets the caller restore selected bits. A whole word stays
intact when all its bits make the same choice. A mixed word uses the
state sweep's register splitter, retains every lane and reconnects all
readers to the assembled word. This path supports plain signed and unsigned words
up to 1024 bits with known constant initial values or no initialization.
Unsupported splits and budget refusals discard the private trial.
Restoration reconnects the complete enable before returning each
selected register to the parent.
The last restored sink removes the now-unused inferred gate. Authored
gates and registers behind them are left alone.

Each trial keeps the original alive and records the common and residual
terms, selected clock and enable, and a link from each bit to its source
row and stage and its new Q node and bit. These indices are local to the source and its fresh copy.
For `synth.clock.parent_bits` or a one-level `synth.clock.data_input` trial
on hierarchical designs, `capture_hierarchy`
builds a private flat transition and records the originating definition,
scope and node from the partitioner's clone map. The trial retains no
handles into the caller's graph. It requires unique named flop occurrences.
The source identity survives splitting a register and sharing an inferred gate
across occurrences. The fallback driver joins the bit names to independently
checked gate sinks and PCRS copies, rejecting ambiguous assignments.
When `synth.merge_registers` is enabled, these trials merge equivalent
registers on the private copy before clock factoring. A split would
otherwise hide equal words from the mapper. The merge observer records
each move before the duplicate is deleted. The trial follows the moves
through successive rounds, including a downstream register whose data
driver merged. Each surviving word keeps all corresponding source rows
in `Factored_enable::aliases` alongside its own source. A bit decision
applies to the common storage and its readers.
Ordinary synthesis and the simulator's clock inference stay unchanged. See
[`clock_gate_smoke`](clock_gate_smoke.cpp) for the two-word bank and the
lost-hold counterexample.

## Pipeline

**Shared nets** (`unknown_choice.cpp`). A net with several writers is `value ^ (u & ?)`, where u marks the bits that no
writer drives or that two drive apart. `lhd synth` picks the value of the ? once per net, before satopt and coloring and
for both mappers, so all readers of the net see the same bits: 0, the data of one writer, a priority mux of up to four
writers, or the complement of the side that is high where a writer drives a 0. Each candidate other than 0 is proven
first: every bit is evaluated for all values of the enables and data it reads (at most 16). The price of a candidate is
the area times the delay of the net alone, mapped by the native mapper with the given Liberty, because which form is
cheap depends on the cells: with two writers one library favors the mux and another one the And-Or. The saved `lg:` of the
source keeps the ?, so a later `lhd lec` accepts every choice. Every other ? stays for the mapper. `-d unknown-choice`
tells the counts.

**Writes to arrays** (`array_writes.cpp`). A front end lowers `a[i].f = x` at a run-time index to a read-modify-write of
the whole array: the data and a mask shifted to the position, and a multiplexer as wide as the array for each `if` around
it. `lhd synth` rebuilds such arrays entry by entry, before satopt and coloring and for both mappers. Where the position is
a sum of a constant and of indexes times constants (`affine_sum`, `affine_amount.hpp`), and the windows of two positions do
not overlap, each entry becomes `i == e ? x : old` on its own bits and all other bits are wires. Bitwise cells, multiplexers
and constant slices around the write are rebuilt window by window, so the arms of an `if` or `case` merge under one
condition for each window; an arm that other logic reads as well keeps its cells. A field that is read and written back
unchanged stays as it was, and an index past the last entry writes nothing. The shift stays for windows that overlap
(`a[i +: 8]`), for windows whose size depends on the index and for more than 4096 positions inside the array. The saved
`lg:` of the source, the Verilog of `lhd compile` and the simulator keep all shifts, so a later `lhd lec` checks the rewrite.
`-d array-writes` tells the counts.

**Outputs that release.** A top output with a drive mask (port attribute `drive`) has no cell: the netlist keeps
`mask ? value : 1'bz` and `output-can-release` warns. A mask that is constant 1 through the hierarchy is dropped without a
warning. `synth.released_outputs=drive` drops every mask and builds an output
that always drives, for a bus that becomes a multiplexer outside. `synth.place` refuses a port that releases, or an input
compared with z, until physical tri-state cells are supported (`todo/livehd/2z-bus.html`, subtask F).

1. **Private copy.** `design_prepare` copies the full definition closure and
   opaque callee interfaces into an owned private library, preserves root order,
   and prepares compact loops. Optional `Preparation_budget` admission counts
   each copied definition's source nodes once, charges ports/pins/edges and
   traversal work, and brackets bulk copies and loop operations with process/time
   checkpoints. Refusal is sticky and discards the private result. Callers may
   omit the budget. This does not predict
   allocation bytes or interrupt an individual HHDS copy/helper operation.
   The native design driver also supplies optional partition admission for
   collection, naming and reconstruction, with forced checks around builders,
   commits and flatten/signature entry/completion. Flattening also admits each
   instance's context and connectivity walks; boundary signatures admit their
   internal node/pin/edge walks. A refused decomposition can
   leave partial bodies in its output library; the driver owns and discards that
   private library. Individual bulk helpers remain uninterruptible.
   Dead logic is dropped. Proof-backed simplification
   ([`pass/satopt`](../satopt/README.md)) already ran in the compile step when
   explicitly enabled (`pass.satopt` defaults off for every command); the mapper maps what
   compile produced.
   **Flat constant-state sweep** (`synth.flat_sweep`, default false everywhere: the flattened private top loses its region colors, so the whole inlined hierarchy maps as one region and incremental reuse collapses). ABC and
   BSYN can flatten the mapper's private top, refine undriven bits to zero, and
   alternate constant folding with constant-register proofs for up to 16 rounds.
   This lets constants cross instance boundaries while the compiled graphs and
   compile cache remain hierarchical. It includes unknown-bit
   refinement. Separately, `compile.sweep=true` enables per-definition constant-state
   proofs during specialization without requiring flattening. The hierarchical
   register-chain regression is `//lhd/tests:lhd_sweep_hier_const_test`.
   **State sweep** (`synth.state_sweep`, default true under `lhd synth`, off in `State_options`; `state_sweep.cpp`). On the
   private copy, after `pass.specialize` and before the loops are prepared, a
   register that no top output, no instance of a body-less cell (a Liberty cell,
   a macro), no memory and no attribute cell can observe is deleted with the cells
   behind it, and a register is kept only as far as its observed bits reach: the
   demand is a per-bit set per driver pin, pushed backwards through the bitwise
   cells, muxes, slices (`Get_mask`/`Set_mask`), concatenations, adds/multiplies
   (low prefix) and constant left shifts -- every other cell demands all its operand
   bits -- and across the instance hierarchy (a child output bit no instance reads
   demands nothing inside the child; a child input bit the body never reads demands
   nothing of its driver), to a fixpoint. A register whose highest observed bit is
   below its width is narrowed to that bit (its Q pin restamped unsigned); one with
   at least 8 unobserved bits below that bit becomes one single-bit register per
   observed bit, named `reg[i]` as the bus-expansion standard names the bit of a bus
   (so the mapped names, the LEC state pairing and the placement names stay those of
   the source), and a Concat rebuilds the narrow value its readers saw. Definitions
   instantiated by a compact loop are never touched; when loops are expanded the
   sweep runs once more after it, where each bit a loop indexed has its own readers
   and the bits no iteration touches go (an 8-way LRU matrix in a 64-bit register
   keeps its 28 live bits). This is what Yosys gets from
   flattening and `opt_clean` bit-wise; without it LiveHD maps and places dead
   counters, unread CSR words and the unused upper half of wide primitive outputs
   (on liteeth a sizable share of the mapped cells). `lhd synth --stats`/the step log report what
   went (`state-swept`), `LHD_STATE_SWEEP_DEBUG=1` dumps the per-definition
   output demand and `LHD_STATE_SWEEP_TRACE=<register name part>` prints why a
   register stays observed. Covered by `//pass/synth:state_sweep_test` and, with an
   unbounded LEC proof of the mapped result, `//lhd/tests:lhd_state_sweep_test`.
   **Relation to `compile.sweep`** (`pass/sweep`, which also deletes unobserved flop bits and
   folds constant ones). The two do not replace each other and compose. `compile.sweep`
   rewrites the *compile* graphs (what `lhd lec`, simulation and every later step read) of a
   flattened top (`compile.flatten`), and its constant-bit induction proves bits constant that
   `synth.state_sweep` (D is itself a constant) never sees. `synth.state_sweep` never touches
   the compile output: it works on the mapper's private copy, follows the per-bit demand across
   instance boundaries *without* flattening (a child output bit no instance reads), and both
   mappers take it. It runs once more on the memories `synth` lowers to flops
   (`sweep_lowered_memories`: a column no reader looks at, and the registers in front of it;
   they exist only after the first sweep). Run together, the second finds only
   what the first could not (`//lhd/tests:lhd_state_sweep_test` runs both and proves the
   result against the source).
   **Constant bits across instances** are the shared global pass, not synthesis code: `pass.specialize` (the per-bit
   join every flow runs on its private copy once its partition is chosen; `bit_facts::known_bits`, zeros and ones,
   constants, And/Or, Mux and Hotmux arms, Concat lanes, constant windows and shifts, an indexed word select `v[idx]`
   whose lanes all agree, and through an instance into its definition and back out at what that instance drives). The
   bits of a definition input that every instance drives with one value are read as constants inside it, and the known
   bits of an instance's output by the parent's readers; each body touched is folded again, to a fixpoint. prepare_design
   runs it three times: after pass.color, after the whole-design state proof, and after the demand split (instances that
   read a definition differently have their own copies by then). Here a definition that holds state is refined in place
   (`stateful_in_place`: the mapper's copy is private and every instance is in it), so it keeps its name and registers.
   `LHD_NO_CONST_BITS` skips the two later runs.
   **Whole-design state proof** (`flat_state.cpp`). A flat analysis copy finds the state bits that only the whole design
   shows to be constant or unobserved, and the facts go back to per-instance copies of the definitions. A column of a memory
   to which every write brings the same constant is such a fact too (the instruction field of a queue that nobody fills, the
   tag of a table entry that is always aligned), as long as the source does not say that the column starts with something
   else. The proof also covers a design of one module: the sweep above only knows a register whose whole D is a constant.
   The copy is swept
   with its ? open first. Then every ? reads 0, which proves more constants; what nothing observes then is no fact, because
   the mapper may read the ? as 1.
   **Color boundaries** (`synth.boundary_bits`, default true; `color_boundary.cpp`). On each graph right before it is cut
   (`Pass_partition`'s `prepare_src` seam, both mappers), nothing constant, nothing twice and nothing unread crosses a
   color. A color reads a value of another one as lanes, made of its own cells: a constant for each bit that is known
   (`bit_facts`), and a window of the value that the bit comes from (`bit_sources.hpp`: lanes, slices, constant shifts, sign
   extensions, masks, equal arms of a mux) when that signal reaches the color in another place too. The next state of a wide
   record is the usual case: it is the old state but for one field, and a color that reads both as unrelated words builds a
   mux per bit to choose between a signal and itself. A value of which only some bits are read (the per-bit demand of the
   state sweep, `mask_unread_color_outputs`) crosses as `value & read`, the And in the producer's color, so the producing
   region exports constant 0 for the unread bits and the mapper drops their logic. Only bits that some reader asks for get a
   cell, and a second run finds nothing left to do. No proof search: satopt's `boundary` stage is the SAT-backed version for
   what the structural facts cannot see. `//pass/synth:bit_sources_test` compares both with brute force.
   **Products** (`narrow_products.cpp`). The source often writes a product with more bits than it has: the upper half of a
   signed 64 x 64 product is `(a * b)[64..128]` with both factors extended to 128 bits, so its result has 256. A generated
   multiplier and the shared lowering size themselves by the factors and the result, and the reader's slice may sit behind a
   sign extension or a mux where neither sees it. Here a factor becomes the shorter signed or unsigned value it is as far as
   the read bits go, and all readers take the product through one slice that ends at the last bit any of them reads. It runs
   on every definition before the operators are taken out of it.
   Duplicate cells need no step here: the e-graph fold shares them (hash-consing, its `cse` count: 661,958 cells in
   XiangShan Mini16's first compile fold). A mapper-side structural-hash pass for the twins that only appear once a color
   inlines several modules was tried and removed: 1,562 cells on Mini16, none on floonoc, no area change.
   **Register merge** (`synth.merge_registers`, default true under `lhd synth`, off in `State_options`; `register_merge.cpp`), just
   before the sweep: a Flop with the same clock, enable, reset, polarities, reset value,
   width, sign and D driver as another in its definition holds the same value every cycle,
   so its readers move to the survivor and it goes, repeated until nothing merges (a
   register fed by merged twins becomes a twin itself). Yosys's `opt_merge` on flops; the
   twin read-data registers of NVDLA's SRAM wrappers are 528 of partition_a's flops. The
   survivor keeps its own name; the LEC proof of the merged netlist is a bounded one (the
   twin has no counterpart left to pair), see `//lhd/tests:lhd_state_sweep_test`.
   **Clock gating.** `lhd synth` enables `synth.clock.gate` by default when the Liberty has an integrated clock gate (ICG).
   Without an ICG it disables inference because gated flops would stay native and uncounted.
   `synth.clock.gate_min_bits` defaults to 4 bits across the group, so two 2-bit registers can share a gate.
   `synth.clock.gate_depth` defaults to 1. The minimum is a size threshold. Check timing and area on the mapped design.
   A shared wider read of Q can still be a hold when the assignment keeps exactly the original low bits.
   Synthesis follows slices and concatenations through the D muxes and splits a word when its lanes have
   different holds. Only feedback from the same bit qualifies. The split keeps reset and outer write conditions,
   and the gate minimum applies to the combined bits of matching registers and slices. For one-dimensional
   packed registers with nonnegative bounds, the Slang and Yosys readers preserve source indices in mapped flop names.
   For example, the low bit of `reg [8:6] myreg` maps to `myreg[6]`, and the low bit of `reg [6:8] rev` maps to `rev[8]`.
   Within each clock and synchronous reset domain, single-level inference first groups registers with the same complete
   write condition. Smaller groups can join a gate for one of their terms or share a common factor with each other.
   With multiple levels, inference starts with the term covering the most bits and repeats inside each group.
   The mappers implement the shared `Clock_cell` as `clk & latch(en)` and map it onto the Liberty ICG.
   For an early clock tree, a large bank shares one gate and branches on its output.
   BSYN and ABC prefer dedicated clock buffers over data buffers on clock nets.
   A candidate must implement a single-input identity function. Liberty can mark
   it with `is_clock_cell : true` or a pin's `clock : true`, and a unary LEF
   master can mark a pin `USE CLOCK`. When libraries encode the role in
   `cell_footprint` or the cell name, the mapper recognizes clock buffer
   families such as `CLKBUF`, `CKBUF`, and `CLOCK_BUF` in either word order.
   Sizing keeps clock and data drive strengths separate. A library with only
   one family uses that family for both roles.
   The mapper divides each level evenly among the minimum number of buffers under
   `synth.clock.icg_fanout`. For example, a 40-bit bank at a cap of 12 uses four
   buffers driving ten clock pins each. The placement of the gate in another
   region is recorded in the receiving region's cache key. For gates mapped with
   their loads, the drive ladder counts the root buffers in place of the DFFs
   behind them. With buffering deferred, the full load still counts.
   Each register keeps any remaining enable terms on the data path. A register with a synchronous reset sits behind
   `common | reset`, because the reset wins over the enable. Inference ignores the inactive reset term even through
   one-bit width adapters, so a reset qualifier cannot make that gate permanently open.
   ABC and BSYN repeat inference on the new flop banks created by memory lowering, before partitioning.
   This step leaves native memories and directly generated implementations alone. It skips trials with
   `synth.clock.data_input` because the lowered module ports no longer identify the selected top input.
   Use `-d clock-gated-memory` for the additional inferred gates and register bits.

   **Generated SRAM clocks.** After mapping, `lhd synth` also tries an ICG at each eligible generated SRAM,
   including register files. Its request is the OR of all write-mask lanes and all synchronous read enables.
   Each port retains its own enable. Asynchronous reads remain live even while the array clock is stopped.
   A missing or asserted constant enable on a clocked port requires every edge. An unchanged read address
   alone cannot justify suppressing a synchronous read after a write to that row.

   The trial uses the fast timer with the design SDC, generated macro Liberty and pre-placement wire estimate.
   With `synth.wire_spread=color`, the trial and the final unplaced report use the region areas measured before
   gating. This keeps unrelated wire lengths fixed while the timer accounts for new pin loads and enable logic.
   It considers arrays with negative setup slack when their slack is better than the design's worst slack.
   A path through an array that ties for worst slack rules it out. The trial times the mapped gates and their
   enable logic again, rolling back edits that make the array or ICG critical, worsen setup WNS or TNS,
   introduce or deepen a setup violation at any endpoint, fail an ICG hold check or exceed the data fanout cap.
   When the timer identifies an offending bank, the trial removes its gate and rechecks the remaining banks together.
   A shared definition must pass in all its occurrences. Placement and routing still need their own timing checks.
   The trial skips existing gated clocks, mixed or falling edges, protected clock trials and runs without
   constrained fast timing. `synth.clock.gate=false` disables it. `synth.clock.gate_min_bits` counts storage bits.
   Use `-d sram-clock` for each instance's slack and the trial's WNS and TNS. When a trial runs, `qor.sram_clock` records the number of
   candidate and gated instances and the added cell area. The STA area includes the accepted gates.

   The user's own Clock_cells in a row collapse: a gate whose enable the gates
   above already check is that gate, and one with something new becomes a single gate from the root clock (pass.lec proves the single
   level and not a cascade of inline gates). `lhd_clock_gate_test.sh` checks the mapped gate controls and proves
   the mapped register and memory fixtures against their sources.
   The simulator runs inference on its private copy of each module (default on, `LHD_SIM_NOCLOCKGATE=1` opts out; `LHD_SIM_CLOCKGATE_MIN_BITS`/`_MIN_CONE`, both 16, tune it): `min_cone` withholds a gate whose registers' exclusive next-state cone is smaller, since a register fed from a port has nothing to skip. Work that feeds only flops of one plain `Clock_cell` is owned by it (`Color_plan::Version_site::gate_owner`; the cell's version is ordered first and coarsening never mixes owners), so the color scheduler wraps such a color in `if (<cell activation slot>)` and keeps its dirty bit while the gate is closed.

   Use `--set synth.clock.data_input=valid_in` to keep a late scalar input on the
   data path during shared enable inference. For `advance and valid_in` the gate
   uses `advance` (including the synchronous reset override), and the data mux
   holds when `valid_in` is low. At every gate depth, inference keeps each
   conjunct driven combinationally by this input on D. For example, in
   `advance and (force_in or !valid_in)`, the entire parenthesized term
   stays on D. Only `advance` and the reset override control the clock.
   With one inference level and a library ICG, a hierarchy of named flop
   banks can use the private occurrence copy described above. The search
   follows the selected top pin through its actual port bindings and stops
   at state. Other shapes use the ordinary per-definition traversal, which
   stops at instance boundaries and charges each edge to the preparation
   budget. With no independent factor the register stays on its parent clock.
   The default is empty. Inspect `clock_sources` for factored bits on the
   private copy or use `-d clock-data-input` for the per-definition bit count. This option does not bypass an explicit gate or infer that
   any required update is optional.

2. **Modules.** `ware_module.cpp` extracts width-specialized arithmetic
   modules (not from the amount of a word select, `index*scale + bias`: only with the index in
   sight are a decoder and the bits it never touches found), `memory_module.cpp` lowers small or many-ported memories, and
   `loop_cleanup.cpp` prepares compact loops. An expanded iteration takes its
   instance's color and the cells the refold then creates (the constant-position
   slices and splices a loop's per-index bit writes fold to, an accumulation
   guard moved onto its term) take a colored neighbor's
   (`graph/inherit_colors.hpp`), so no stray color-0 region cuts a per-bit
   state update off its register (ABC would see each unwritten bit as a fresh
   input to mux). In a module that dissolves into its parents a node has one color
   per instance path, which none of these steps knows about. From the private copy
   until the end of the preparation each such node holds one number for all of its
   colors instead (`path_colors.hpp`), and whatever a step makes, copies or points
   at another definition gets its colors back from it. A carried loop expanded for
   synthesis leaves one two-input cell per iteration (`acc |= term` is a
   left-deep Or chain) in colored cells, which cprop's associative flattening
   treats as boundaries. For `pass.abc`, `reassoc.cpp` then merges every
   single-consumer And/Or/Xor tree the expansion minted (never the source's
   own trees, never a mapped netlist re-prepared for `tmap`) that stays inside
   one region (same color, on every instance path of the cell, same control-cone
   membership, no per-cell synth policy, no latch operand --
   an ICG keeps its `clk & latch`) into one n-ary cell, width-exact under the
   blaster's truncate/extend semantics, after first moving an expanded
   `if c { acc |= x }` guard onto its term (cprop's rule, for links that share
   a region); one O(V + E) pass. The blaster lowers an n-ary And/Or/Xor as a
   balanced pairwise tree. BSYN merges only the guarded-accumulation
   chains (`Reassoc_trees::guarded`: every link ORs/XORs/ANDs in a guard
   `Mux(c, x, identity)`) and keeps every other chain: its order can carry
   arrival times the merge cannot see, and balanced plain loop chains measured
   neutral to worse there. Chain merging is scoped to cells created by the
   expansion. `--stats` reports what merged on the
   `pass.abc loops:` line. Two alternatives were measured and dropped: an
   arrival-aware n-ary reduction in the blaster (RAW levels see only the
   region's own logic), and re-running the source's `pass.color` on the copy
   once carried loops are expanded, which loses as often as it wins.

   BSYN also checks private arithmetic before extracting ware modules.
   A conditional zero on either arm of a two-way mux can hide a common
   multiplier or adder operand. When both operators have a single use and
   matching carriers, the mux selects the varying operand. The zero
   condition can gate an early common factor in parallel with that mux.
   Otherwise it gates the result. Sharing saves area but can add delay at
   the carry inputs, so a late outer select keeps the two operators.
   For a subtraction with a gated subtrahend,
   BSYN estimates the local logic depth of the two operands and the guard.
   When the guard is more than one level later than either input, the
   subtraction runs in parallel with the guard and the result mux selects
   the difference or the unchanged minuend. The estimate stops at registers,
   unknown operators and the bounded look-back. Use `-d arithmetic-order`
   to see how many pairs and guards changed.

   Wide standalone Brent-Kung comparisons use the carry up-sweep with
   OR propagates, avoiding the sum XORs. A local subtraction can supply the carry
   logic even through same-width signed casts. When the same two words have
   both signed and unsigned order checks, they can reuse a local equality
   test’s XORs unless those XORs also drive a data result.
   Equality and multi-bit control reductions use balanced trees, exposing
   wider cuts to the mapper.

   `bit_facts.cpp` answers "which bits of this value are provably 0" for the
   module boundary of a lowered memory, which would otherwise hide the answer
   from the mapper. The lowering clears at the memory's output
   the read-port bits no reader observes, feeds the bits a parent drives with 0
   to the module as constants, and passes a write-enable lane vector that is one
   condition on a constant lane pattern (`cond * K`) as that one bit, so the
   module's lanes share one net instead of costing an enable product per lane.
   The mask cell takes the color of the logic it feeds (a different color is a
   different region, and the constant would not cross it).

   When every port writes a whole word under one condition per port and
   the port count times the mask width exceeds 64, RTL lowering uses one
   enable per write port. Smaller banks retain their lane structure for
   mapping quality. A partial mask on any port keeps all lanes intact.
   Use `-d memory-word-enable` to see the banks that qualify.
   Within one lowering run, identical generated RTL, reset, initial contents
   and observed read bits let repeated banks share the import work. Each
   bank gets a separate graph with its own state and instance wiring.

   Explicit SRAM cells declared by the selected Liberty remain opaque `Sub`
   instances. They bypass native-array lowering; their physical geometry is
   supplied by the corresponding LEF. The library interface alone does not
   authorize replacing an inferred array with unspecified collision semantics.
   **`synth.memory=sram` (default auto) is that authorization, for an array with no SRAM cell to bind**
   (`sram_macro.cpp`): a memory the fold policy keeps native becomes a generated macro, whatever its port
   count. `synth.memory=auto` then folds (the mappers' `memory=sram`) only a memory below `synth.memory.max_bits`
   (2048, the smallest macro) or one no macro can realize -- forwarding between ports, power-on contents, a
   whole-array update/reset/read, a loader image, an unknown size -- and keeps every other native, so the
   over-3-port arrays `auto` bit-blasts (register files, rename tables) are macros too; `synth.memory=flops`
   and `macro` still win. After each mapping, each kept memory is enclosed in its `memory_module` (the pins
   `clk`, `rd_addr_k`, `rd_enable_k`, `rd_dout_k`, `wr_addr_k`, `wr_enable_k` (one bit per `wensize` lane),
   `wr_din_k`). The module keeps its body until the end, and every step that times the netlist binds the Liberty view
   of the macro in its place (`memory_views`). Then the module loses its body, and `<workdir>/synth/sram.lib` and
   `sram.lef` describe it: a
   clocked read for a synchronous read port, a combinational address-to-data arc for an asynchronous one
   (the register the source puts after it stays a flop), setup/hold against `clk` for everything else. The
   files join the timers' extra libraries and the placement LEFs, so the macro is placed fixed like an
   explicit SRAM macro. The physical model is analytic (area per bit and per port, pins over the four edges,
   constant delays). The initial sites alternate west/east for non-clock inputs and
   north/south for the clock and read outputs. With multiple read ports and multiple
   write ports the generator groups the data pins by bit along the perimeter.
   This keeps feedback paths local and leaves all control sites intact. Each edge targets the
   center of each pin's equal share of the edge. The planner uses the vertical layer's X pitch
   and the horizontal layer's Y pitch, with the lower edge of each rectangle on a local pitch
   multiple. It selects the nearest available position (ties toward the smaller coordinate)
   that leaves room for later pins. Pin-limited dimensions can grow to fit the interface.
   When routing layers are supplied, the planner checks the manufacturing grid and local
   same-layer spacing against neighboring pins and supply rectangles. Without a routing
   technology it uses analytical dimensions and checks geometric separation.
   With a routing grid, generated SRAM pins leave at least one track
   between adjacent terminals on the same edge for signal escape. When
   pins limit both dimensions, each terminal gets its own escape space
   on both sides. The
   outline grows only if the pins need more room than the array. Instance
   orientation, actual track alignment and via access remain placement and routing concerns.
   Area, access/setup/hold times, pin loads and voltage are multiples of the
   `synth.liberty` smallest NOT cell (`liberty::tech_proxy`: 11 NOT areas per bit, an 18 FO4 access, ...,
   ratios typical of a generated SRAM macro); `synth.memory.inverters_per_bit` and `synth.memory.access_fo4`
   override one quantity each;
   same-edge collisions are the macro's contract, as for any SRAM, which is why forwarding stays native.

3. **Regions.** `pass/partition` cuts the colored source into region bodies;
   `region_driver.cpp` (`Region_driver`) maps them: per-region options
   (`region_qor.hpp`), the region cache (`region_cache.cpp`), parallel lanes
   (`lane_scheduler.cpp`), memory admission, and the ware (architecture)
   trials. The cache keeps one IO decl per child name next to the cached
   pre-bodies. A child that keeps its name but changes its interface (a
   renamed or resized region boundary port) replaces that decl when a parent
   is stored, so the parent hits again on the next unchanged run. A row loaded
   from disk whose pre-body instantiates a replaced child was built for the old
   boundary: it never hits and is not persisted.
4. **Translation.** `region_blast.cpp` translates a region body into a RAW
   `Lnet` (`lnet.hpp`, built through `Lnet_ops` in `lnet_ops.hpp` with the
   operator lowering of `blast.hpp` and the adders and multipliers of
   `arith.hpp`), plus everything the read-back needs: crossing registers
   (`Seq_flop`), native boundaries, and the creation order of inputs and
   outputs. A cell that only moves bits (a concatenation, a slice, a shift by a
   constant) and has 4096 of them or more is not split into bits: it stays one
   bus for an output or a native cell that takes all of it. Logic reads the bits
   behind such a bus and never the bus itself. So a constant in a wide record
   folds, a signal that arrives twice is one signal, and a path does not end there. Whole words are built in dependency order. Words that wait for
   each other, such as the valid bit and the data of one bus, follow bit by bit
   (`bit_order.hpp`). Only a node with a bit that depends on itself stays native.
   `clock_gates` recognizes latch-based gates independently of library cells.
   Hooks also receive an owned `source_state` snapshot through `Region_ctx`:
   state/control identities, source spans, reset/init semantics, bit/stage
   correspondence and structural memory/ICG barriers. Native demotion never
   removes a source row; a signed semantic D reference undoes QN-only encoding.
5. **Mapping** is the backend's (`region_backend.hpp`, below).
   `tmap.hpp` declares the request and the result of a whole-design mapping. It
   runs on the private graphs, checks the owned output library and the top's port
   identities, widths and signs before returning it, and discards partial results.
   `tmap_cache` wraps the existing region cache with bounded snapshot integrity
   checks and atomic generation publication for the native mapping. It
   retains the replaced generation and any still held by readers, uses scoped graph libraries,
   and propagates process/time refusal independently of ordinary cache I/O failure.
6. **Read-back.** `region_writer.cpp` writes the backend's `Cell_netlist`
   (`cell_netlist.hpp`) into the region body: cells, registers with their
   LEC-visible names, native boundaries, source attribution. A register
   split into one-bit cells names bit i `reg[i]` and a lowered memory entry
   i `<mem>._mem[i]` (bit b: `<mem>._mem[i][b]`), following the
   bus-expansion standard in `core/bus_name.hpp`; semdiff and pass/lec parse
   the same spelling back to pair the cells with the source register.

## The Lnet (`lnet.hpp`)

A flat k-LUT network owned by one region (or one proof): nodes numbered
densely in topological order, node 0 the constant 0, each a constant, a source
(an input or a latch output) or a LUT of up to 8 fanins whose function is a
truth table over its fanins (replicated 64-bit for up to 6 inputs, 2 or 4 words
for 7 or 8). There are no complemented edges. Inputs, latches and outputs are
boundary tables; a LUT may carry its SOP as side data.

- **RAW** (`Lnet_ops`): the blaster's translation as recorded -- lazily created
  constants, explicit inverters, 2-input AND/OR/XOR folding only constants and
  `x op x`, and every output's creation position -- so a backend replays it
  object for object (`Constants::eager` for regions, `lazy` for proofs).
- **STRASH** (`strash()`): sources in CI order, structurally hashed 2-input
  gates with complemented edges folded into their tables, dead logic dropped.
  The unate cover's source network.

`LHD_SYNTH_LOGIC_DIR=<existing directory>` saves the Lnet of every mapped
region as `<region>.blif` for experiments outside the flow (`lnet_blif.hpp`).
Registers become ports there. A region that comes from the cache is not
blasted, so use `lhd.incremental=false`. `//pass/abc:rewrite_bench` reads these
files.

## The backend seam (`region_backend.hpp`)

A `Region_backend` gives each parallel lane its own session (`lane()`,
`start`/`stop`), contributes its recipe to the region-cache key (`plan`),
maps one region (`map(ctx, blast, rewrite, qor)` → `Cell_netlist`), reports
its projected memory, and owns whole-design sizing (`refine`) and scoring
(`score`). `Region_ctx` carries what the driver resolved for the region and
the services a backend calls back (admission, refusals, the graph lock).
`Driver_options::region_hook` is called with the RAW Lnet before the backend
and may return a `Region_rewrite`: logic over the same boundary for the
backend's flow (`flow`) or for technology mapping only (`tmap`), plus
decision evidence stored with the cache row.

### A mapped output keeps the inputs of its logic (`input_support.hpp`)

Regions are mapped one by one, and two of them may read each other at different bits of the same buses. That is no
combinational loop until a mapper gives an output a path from an input that its function does not depend on. ABC does so
now and then (choices, don't-care resubstitution through a node of another output), and such a false path can close a loop
through the other region. The netlist is then still equivalent, but it can not be timed, simulated or proved.

After every `map()` the driver compares the inputs each combinational output has a path from with those of its source
logic (`Region_blast::lnet`). An output with more of them gets its own copy of the gates that the extra inputs reach,
with those inputs at a constant and the result simplified. The rule looks at one region only, so a cached body is valid
in every design. It is rare: 1 output in 834 flows of the lhdtrack corpus (both mappers, asap7 and sky130), for 0.13 um^2.
`-d input-support` reports each repair. `map_cone` and the boundary remapping of ABC follow the same rule, against the
logic they replace.

## Cache salts

`synth_salt` hashes this package and the passes a mapped region depends on
outside its backend (the graph library, memory RTL generators and importers,
cprop, enableopt, bitwidth, color, the DFF pick, formal, the partitioner).
`//pass/abc:abc_salt` folds it in with pass/abc, `MODULE.bazel` and the ABC
patch, and `//pass/tmap:tmap_salt` does so for the native mapper, without ABC.
The region cache takes the engine salt from its caller, so an edit here
invalidates every backend's rows.

## Tests

`lnet_test` (Lnet, `Lnet_ops`, STRASH), `arith_test`, `lane_scheduler_test`,
`reassoc_test` (chain merging, guarded links, region/width/clock-gate/scope
guards) and `region_cache_test` are unit tests here (satopt's are in `pass/satopt`). The pipeline
end to end runs through `pass.abc` and `pass.bsyn`: `//pass/abc:*`,
`//lhd/tests:lhd_abc_*` and the `prp-synth-*` fixtures of
`//inou/prp:integration`, each proved with `lhd lec`.

The shared blaster maps general truncated remainder (`%`) with the restoring
divider network, restoring the dividend's sign for signed operands. The existing
non-negative power-of-two case remains a mask shortcut. A zero divisor yields the
dividend for remainder (the SMT-LIB bvurem/bvsrem convention). LiveHD treats
division and remainder by zero as X (`pass/lec/encode.cpp`: value 0 with an
all-ones x-mask), so this is one legal refinement and `lhd lec` does not constrain
it. Runtime divisors and non-power-of-two constants are supported.

## Register startup

A technology can declare `livehd_power_on : 0;` or `livehd_power_on : 1;`
inside a plain Liberty FF cell. This LiveHD attribute guarantees the power-on
value at the selected physical Q output. It is independent of the next-state
function. Both region writers use the transformed bit value when the mapper
changes a register's encoding. The generated logic model carries the same
initial value. A reset input alone gives no power-on guarantee.

If the system supplies an external power-on reset, use
`--set synth.power_on_reset=por` for an active-high input or
`--set 'synth.power_on_reset=!por_n'` for active low. Name an existing
one-bit input of the top module. Synthesis forwards it through the hierarchy
to resetless registers with constant startup values and maps each bit using
the library's asynchronous clear or preset cells. Registers with a functional
reset keep their reset. Uninitialized registers, latches and memory images
are unaffected. The compiled source design stays unchanged.

Assert this input at power-up before observing outputs or clocking the design.
Meet the cells' minimum pulse width and recovery/removal requirements when
releasing it before the first clock edge. Reasserting it during operation
will reset those registers again. For equivalence checking, use a reference
that models this external asynchronous reset. This option is incompatible
with `synth.drop_init=true` and pre-mapped inputs.

Without a matching implementation, synthesis preserves the bit in a native
register and physical handoff diagnoses the register. Explicit
`synth.drop_init=true` allows mapping to an ordinary FF and reports the
number of affected bits with diagnostic `dff-init-dropped`. It also lets
an array that the design writes become an SRAM macro (`synth.memory=sram`)
when only its nonzero power-on contents are in the way, and reports it with
`memory-init-dropped`; without the option that array becomes flops. A ROM,
which nothing writes, keeps its contents. The
[synthetic technology](../../tech/lhdfake2n/README.md) exercises these cases.

## Fanout buffering and placement

`synth.fanout.max` defaults to 48 data loads per driver. The slew and
capacitance limits of the library still apply and can ask for a tree
earlier. Set it to zero to keep data nets flat through synthesis and
placement, including primary inputs. Clock and reset limits remain
independent.

With `synth.fanout.trees=auto` (the default, `post` inside the mappers) the
mapper builds no fanout tree: synthesis does, after each region is mapped
(`fanout_trees.{hpp,cpp}`). A flow that stops at synthesis gets a fully mapped
netlist, and the logical definitions, their cache keys and LEC see the trees.

- **Buffer and inverter selection.** The region planner keeps separate lists
  for each polarity, ordered by input capacitance and by area. Delay can vary
  out of order because a larger cell can load its driver more. For long lists
  the planner uses the minimum input capacitance, unloaded delay and delay
  slope in each group of eight to bound its best possible timing. It skips a
  group only when it cannot improve the current plan. Within a net, cells
  with the same slope can reuse the delay of the same subtree. On lighter
  branches the planner takes the first smaller cell in area order that
  meets the first branch's delay and input capacitance limits.

- **Trees of a region.** They are built from the delays of the cells and the
  wires of the unplaced estimate. Each cell is a line over its load
  (`Cell_library::characterize_trees`: unloaded delay and slope from the
  Liberty, behind an unloaded edge). The wire of a net grows with its loads.
  Its metal loads the driver, and its resistance delays everything behind it,
  so a resistive technology gets more and shorter branches. A register drives
  with the slope of the library's median register, which is weaker than a gate
  (`Tree_context`). A net is looked at when it is over `synth.fanout.max`, or
  when its load alone costs its driver half a buffer delay. The builder
  compares the net as is, one level of cells, a funnel of two levels, a larger
  drive of the root and copies of a small root. It tries every number of
  branches the cap allows, so a higher cap never gives a slower tree. The most
  urgent loads stay next to the root.
- **Time to spare in a tree.** The trees of a region are built twice. The first
  time each is made as fast as it gets. With the arrivals of the region's
  inputs and the times its outputs are due, that shows how much later every
  net may be. The second time a net within 10% of the slowest path gets a tree
  that is fast for its area: under area x delay², a region of area A and delay D
  gives 2A/D of area for a ps, and a plan that is a little faster but needs
  many more buffers loses. Another net may use half of what it has to spare, and
  takes the smallest buffers that keep to it, or none.
- **Primary inputs in a synthesis-only run.** The fanout of a primary data input is a
  virtual buffer tree realized at the last stage the run reaches
  (`synth.place.virtual_data_buffers.realize=auto`): a synthesis-only run has no
  later stage, so synthesis builds it (the mappers' INTERNAL `input_trees`
  label) and the netlist compares directly with another tool's. With
  `realize=false` the netlist keeps the input's loads, and every synthesis
  timing (design sizing, covers, timing.json `designs[0].virtual_buffers`)
  times a net past `synth.fanout.max` as the tree its realization builds.
  After read-back, `pass/tmap/design_fanout` binds each primary bit to its
  direct loads across every instance. It counts an existing branch as one
  load and repairs excess fanout even with `synth.timing=false`. Timing
  enables slack ranking and sizing on the native timer (`synth.design_size`).
  A sign extension can exceed the cap through a single bus connection.
  In that case a buffer tree feeds groups of repeated sign bits, preserving
  the low bits. A broadcast buffer that still exceeds the cap can share
  an entry buffer among loads of the same receiving port bit. Synthesis
  rechecks physical loads across instances and retries structural repairs
  while the total excess decreases. Unresolved violations still fail the run.

- **Explicit Liberty gates.** `synth.size_explicit_cells=true` (default) lets
  whole-design and physical sizing adjust the drive strength of a combinational
  gate instantiated in the source as load and wire RC estimates improve.
  Variants must match the function, pin names and Liberty `cell_footprint`.
  The instance keeps its name and pin assignments. Explicit buffers and
  inverters remain in the netlist. Use `--set synth.size_explicit_cells=false`
  to keep the original masters while still sizing mapper-created gates.
  This permission does not start a sizing pass or override fixed placement.

- **Color policy.** A Pyrope block can pin a tighter limit with
  `::[synth.color="lane",synth.fanout.max=8]`. The entire driving color
  inherits it, even across separate snippets. Conflicting pins in a
  named group are errors. For a numbered region use
  `--set 'synth.region_opts={"4":{"fanout.max":8}}'`. A source pin
  wins over a CLI region setting, which wins over a graph region setting.
  Each must be an integer of at least two. The design cap bounds the
  result and zero still disables synthesis data trees. See each member's
  `fanout_max` and `fanout_origin` in `synth/synth_groups.json`.
- **Pin audit.** With `--workdir W --set synth.fanout.audit=true`,
  `W/synth/fanout.json` is a fresh hierarchical binding after cover
  selection, sizing and packing. Every row lists the driver and its
  immediate sink pins, including individual port bits. A tree input counts
  once on the parent. Look up its output separately for downstream loads.
  The report groups counts by role, driver type and crossings. It lists
  deferred trees separately from the enforced limits. For crossings,
  `local` and `remote` count actual pins. `boundary` identifies the
  virtual buffer owner. `levels` describes the budgeted tree from the
  leaves up to the root, with the color and instance context of each
  stage. Use `sinks` for the actual connectivity after realization.
  Check unresolved, undriven, multiple-driver and opaque counts
  alongside the excess. Timing adds load, slew, slack and electrical
  violations. A placed run records this snapshot before physical edits.
  Compare it with `W/synth/place/fanout.json` and, after detail routing,
  `W/synth/place/fanout_routed.json`. Both count DEF contacts by LEF and
  port direction. Inspect `over`, `excess` and `unresolved` separately.
  In a synthesis-only run, data and clock trees have independent controls.
  `synth.place.virtual_clock_buffers.realize` defaults to `auto`.

  | Clock setting | From a primary clock pin to ICG, register or memory clock pins | From ICG outputs |
  | --- | --- | --- |
  | `auto` | Direct, with no wire RC in `synth.map.spef` | Realize under the gated-clock limit and include RC |
  | `true` | Build a tree when needed under `synth.fanout.clock_max` and include RC | As in `auto` |
  | `false` | Direct, with no wire RC | As in `auto` |

  The fanout audit records the actual loads of an ideal clock with
  `virtual=true`, `limit=0` and the CTS budget `synth.fanout.clock_max`
  (24 by default, range 2–30). A clock bit selection or polarity change
  preserves the primary clock policy. Independently, `synth.clock.icg_fanout=auto`
  inherits that limit for gated branches. A value of zero defers those trees
  and omits their RC. A value of at least two sets their cap.
  A numeric `synth.clock.icg_input_min`
  opts into mapper primary clock buffering at that register-bit threshold.
  The synthesis estimate and the SPEF use the same RC snapshot. ICG enable
  pins remain timed data sinks. With placement, `auto` resolves to `true`
  and leaves the physical tree to the selected clock synthesis stage.
  Imported netlists retain their supplied clocks and RC policy.

- **Reset.** `synth.fanout.reset_max` defaults to 32 loads per driver in
  synthesis and placement, independent of the data limit.
  Set it to at least two for a different cap or to zero to inherit
  `synth.fanout.max`. With both at zero, data and reset nets stay flat
  through placement. Register reset annotations follow the
  signal through ports, buffers and inverters even when the reset becomes
  data logic. A timing exception alone does not identify a reset or waive
  its limit. Clock distribution uses the clock options.

  Buffers and inverters are one family of tree cells
  (`Cell_library::tree_buffers`, `tree_inverters`). A level is either kind,
  and every load sits behind an even number of inversions: an even source
  feeds its loads directly, through buffers, or through inverters over a tree
  that inverts once more; a source behind an odd count only through inverters.
  A root that is no region output may also become its complement cell
  (`inverting_twin`: AND2 to NAND2) over an odd tree, where the first inverter
  level does the work of the root's own output stage. Which chain wins is the
  library's call. The cell lines are behind an ideal input edge, which
  flatters a single stage, so an inverter is charged what a real edge adds to
  it less half of what it adds to the tree buffer (`edge_cost`): where the
  library's buffer is faster than a pair of its inverters on the same loads,
  the buffer then wins, as it does in OpenSTA, and the pair wins where it
  replaces two buffer levels. A region port reads the root of its tree, not a leaf: the
  read-back steps back over kept buffers and over pairs of inverters
  (`Registers::port_bypass`).
- **Placed run** (`synth.place`). BSYN with fast timing leaves the wide data nets
  whole, and the placement builds their trees from the positions of the sinks,
  on the global route or after global placement -- see "Virtual buffer trees" in
  `pass/place/README.md`. With an SDC it builds them itself, as in a
  synthesis-only run, when the placement does not take them over
  (`synth.place.virtual_buffers=false`), or on request without routing
  (`synth.place.virtual_data_buffers.realize=true`). Most of these trees are on nets
  under the cap, where a buffer takes the loads that can wait off a slow gate,
  and the netlist meets its clock because of them. The placement keeps these
  buffers and adds what its wires need. In any other placed run, such as one of
  another mapper, only the nets over the cap get a tree (`fanout_cap_only`), of
  buffers alone and with no root copied or complemented. The placement then
  treats each one as a virtual buffer-tree node (driver, loads, fanout cap) that
  it realizes from sink positions.
- **Output ports** (`synth.fanout.output_buffers`, on by default). An output
  bit whose net internal logic reads too gets a buffer of its own at the top
  of the design. The load of the port and its wire then stay off that logic.
  The buffers are ordinary cells (`xo_<port>_<bit>`), and later steps remove those
  that do not pay. While the trees of the design are virtual these buffers are
  too: the timer gives the logic the input of the buffer for a load and the port
  the delay of the buffer, with the strength that the realization will build
  (the smallest one that gets there at most 20% later than the fastest one, less
  when it saves little area). An output that nothing else reads
  gets none here, since its buffer would only add a stage. If its driver
  is too weak for the load, the last realization puts a buffer behind it.
  Clock and reset outputs keep their trees. An input port behind a driving cell
  (`set_driving_cell`) is different. No step can resize that cell, so whatever
  the option says, an output port on such an input gets its buffer after the
  first mapping when the input misses setup and switches earlier without the load.
- **Long wires** (`synth.fanout.repeaters`, on by default). The pin of a macro
  can be anywhere on its outline and a port anywhere around the design, so
  their nets get a [length](../timing/README.md#wire-sdc-and-placement-ranking)
  that grows with the macro or the design. The delay of a wire grows with the
  square of its length whatever drives it, and a tree is no help for the one
  reader that most of these nets have. A synthesis-only run cuts such a wire
  into parts with a buffer between them (`xr_<instance>_<pin>_<bit>_<n>`)
  where it costs setup time or breaks a limit of the library. Each reader
  that is far away gets a wire of its own from the driver. The step runs
  after the trees and before sizing, for each mapping and cover, and for the
  new logic of an edited design. It times the design once with every long
  wire as fast as it gets. Then it takes the smallest repeaters for each wire
  that keep its paths ahead of the slowest one. `synth.place` plans repeaters
  from the positions instead.
- **Narrower trees** (the same option). The widest stage that the fanout cap
  allows needs the fewest buffers. But its wire grows with the number of its
  readers, and so does the way to each of them. With resistive wires a stage
  of forty readers waits longer for its wire than two smaller stages wait for
  theirs and for the buffer between them. So after the repeaters the step
  goes over the nets with four or more readers on the slowest paths, and over
  those beyond a limit of the library. For each net it estimates the trees
  with 2 to 40 loads per stage and with every strength of the library's
  buffer. It takes the tree that gives the most urgent reader the most slack
  after a price for the area of the buffers, and leaves the net alone if none
  gains more than its price. The readers behind one input of another module
  count as one load that takes the room of all of them, because the module
  that drives them cannot tell them apart. If they are more than a stage is to
  have, they get buffers in their own module. In a placed run only the nets
  beyond a limit get such a tree. For the others the placement does better: it
  brings the urgent readers of a net together and plans buffers for the rest.

- **Nets that cross regions.** Count local pins separately. One remote
  color contributes one input load, even if several cells read that bit.
  The receiving color owns the virtual buffer for those cells. With two
  or more remote colors the driver owns the virtual tree, and each
  receiver presents ordinary cell pins. Two occurrences of a reused
  definition are distinct readers. A single remote pin needs no buffer.
  The mapper reserves a slot at the output for the crossing and includes
  the input budget and broadcast decision in the region cache key.
  `-d fanout-share` shows the word-level estimates before mapping.

  Ware already isolates a data input with multiple internal consumers
  using a real buffer or an inverter pair. Its input is one load. The
  integrated check still counts the pins behind that stage and includes
  the clock pins of generated register files. Native memories contribute
  their external pins, with a shared clock counted once per memory.

  The integrated binding follows each bit through ports and wiring and
  recomputes ownership from mapped pins. Synthesis checks the selected
  cover after sizing and packing, even with timing and reporting off.
  Realized trees must meet the limit on every driver. For deferred trees
  each level must cover its loads within the role-specific budget.
  A failed check stops synthesis. Only a Bazel `-c dbg` build accepts
  `synth.debug_colors=true` to inspect a failing handoff. Its default
  is false.
- **Register replication** (`synth.fanout.replicate=N`, default 0,
  `register_replicate.{hpp,cpp}`). A tree adds levels to every reader of a
  net; a register can instead be copied. A flop whose Q loads exceed
  `synth.fanout.max` gets up to N replicas (same D, clock, enable, reset and
  initial value, named `<reg>__rep<k>`) when Q is on the deep side: the
  word-level logic after Q is at least two levels deeper than the logic
  before D and at least half the deepest path of its definition (`-d
  fanout-replicate` traces each candidate). Replicas first move into the
  colors that read the register (a crossing 1:N net becomes N crossing 1:1
  nets of D, which has the slack), then split the register's own readers,
  deepest first. It runs right before the cut, after
  `synth.merge_registers` (which would merge the copies back). `lhd lec`
  pairs a replica with the register it copies (the implementation-side
  twin of the reference's merged state, `pass/lec/query.cpp`).

`synth.fanout.trees=mapper` is the mapper's own buffering (ABC `buffer -N`).

## Alternative covers

A mapper covers the logic against a delay model that does not see loads, so
which of its recipes ends fastest after the trees and the sizing differs by
design. In a synthesis-only run whose sized design misses the SDC
(`synth.covers=auto`), `lhd synth` maps and sizes alternative recipes.
[BSYN's unplaced cover search](../../synth/bsyn/README.md#seed-alternatives)
works at any design size, subject to the timer budget and optional area
limit. Comparisons using only the sizer run up to 100,000 timed combinational
cells and stop at the first passing cover. The chosen recipe is mapped
again so the reports and records reflect its settings. Each cover maps
with a region cache of its own (one made for the covers when the run has
none), which makes that last mapping a lookup. Each recipe costs one more
mapping.

The recipes are in `cover_recipes` (`lhd/lhd_kernel_synth.cpp`). The mapper
skips any recipe that would override an explicit option.

- **BSYN.** The base `balanced` seed competes with `clean` and, on timed runs, with
  `native`, the logic as elaborated. Arithmetic, shifter and ware alternatives join when
  the design has such operators. See [the BSYN covers](../../synth/bsyn/README.md#whole-design-control).
- **ABC cell delays.** The default ABC cover counts every cell as one level
  (`pass.abc.cells=unit`): the smallest area, and
  the least delay when the levels are alike. They are not: a complex AND-OR cell
  can cost several NANDs' worth of delay, and the unit cover takes it wherever
  it saves a level. Every ABC recipe covers with `timed` cell delays instead.
  Timed alone gains frequency at a clear area cost, which is why it is a cover
  and not the default; fixed-priority arbiters, one-hot muxes and shifters gain
  the most.
- **ABC restructuring ahead of the mapper** (`pass.abc.pre`) with prefix adders.

Flattening is per color: a color can span module boundaries, its hierarchy is
inlined with dotted instance names, and distinct colors remain separate
mapping regions. `synth.flatten_debug_only` (default `false`) is for
debugging and benchmarking only: `true` asks `lhd synth` for one color and
disables cover search. Optimization never selects whole-design flattening.

The ABC recipes were picked by greedy forward selection over a larger candidate
set on the geomean of the best slack per design with an unreachable period: a
handful of recipes captures nearly all of what the whole set gains. The ABC recipes map with
`pass.abc.mfs=false`, disabling area work that costs much of the pass's run
time on arithmetic for little slack. No recipe is a good default: each loses
on a good share of the designs, and the timed ones cost area.
