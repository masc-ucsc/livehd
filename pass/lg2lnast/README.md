# pass.lg2lnast (prototype design)

Goal: lower an lgraph (after `pass.bitwidth`, so every pin carries its proven
range) back into **LNAST** that is *ordinary compiler input*: `upass` -> `tolg`
accepts it and the resulting lgraph is **LEC-equivalent** to the one we started
from. Once an LNAST function carries explicit bits/sign, the simulators (slop
and LLVM) can be generated from it directly, shared LNAST passes (balanced OR,
select merge, chain collapse; later the lnast-aegraph) run once for every
backend, and a very large LNAST function can be split by size so its kernels
compile in parallel.

## Contract

1. Output is one `Lnast` per graph, in the dialect the Pyrope front end already
   emits (`lhd compile x.prp --emit-dir lnast-dump:D` shows it). Nothing
   lg2lnast-specific rides in the tree: `upass`/`tolg` must not need to know it
   came from an lgraph.
2. Round trip is the acceptance test: `lg -> lg2lnast -> ln: -> compile -> lg'`,
   then `lhd lec lg:A lg:B` proves `lg == lg'` (suite designs: xs_alu, dino,
   picorv32 first).
3. Every statement result has an explicit `type_spec` taken from the pin's
   proven range, so the front end's overflow rule ("may not fit its declared
   range") can never fire on a value the lgraph already proved.

## Dialect mapping (observed shapes)

| lgraph | LNAST |
| --- | --- |
| graph inputs / outputs | `top/io`: two `tuple_add`, each element `store(ref name, const nil, prim_type_int(max,min)[, stages(const d, const d)])`; outputs carry `stages` |
| register (default clock/reset) | `declare(ref r, prim_type_int(max,min), const 'reg', init)`; reads use `r`, the next value is `store(r, tmp)` |
| `Sum` (even sink pid +, odd -) | `plus` / `minus` chain: `op(dest, a, b)` |
| `And Or Xor Not Mult Div Rem` | `bit_and bit_or bit_xor bit_not mult div mod` (`op(dest, a, b...)`) |
| `Ror Rxor Popcount` | `red_or red_xor popcount` |
| `Get_mask` / `Set_mask` | `get_mask(dest, src, lo, hi)` / `set_mask(...)` |
| `Concat` (lane table on the cell) | `concat` with `Lnast_builder::Concat_lane{value,bits}` |
| `LT GT EQ` | `lt gt eq` (`ne le ge` as the negation the front end spells) |
| `SHL SRA Sext` | `shl sra sext` |
| `Mux` | `if` / else statements writing one tmp (what the front end emits for `if s { a } else { b }`) |
| `Hotmux` | `unique_if` |
| temps | `%<name>_<n>` (`Lnast_builder::create_lnast_tmp`), never a user identifier |
| sources | `src=` attribute copied from the cell (`srcid`) so diagnostics keep pointing at the original text |

## Status (milestone 1, in progress)

Run it: `lhd pass lg2lnast --top T lg:IN --emit-dir ln:OUT` (or `lnast-dump:DIR`).
Round trip: `lhd compile ln:OUT --top T --emit-dir lg:IMPL`, then
`lhd lec --ref lg:IN --impl lg:IMPL --top T --set formal.effort=proof`.

Covered, and proven `proven-full` by `lg2lnast_roundtrip_test` (plus the
XiangShan `Alu` hierarchy and `matched_filter`): Sum, And/Or/Xor, Not (typed and
untyped), Mult/Div/Rem, Get_mask, Sext, Concat, SHL/SRA, Ror/Rxor/Popcount,
LT/GT/EQ (as `if c {1} else {0}`: comparisons are Bool in LNAST), 2-way Mux,
Hotmux (`unique_if`), flops, dotted tuple-leaf port names, and `Sub` instances
(`fcall` + `tuple_get`). Cells are emitted in dependency order (Kahn), not hhds
`forward` order, which is not topological around loop-last cells.

Flops keep their register names (what keeps LEC fast). Clock, negedge, reset
value, reset signal, sync/async and power-on initial are always spelled as the
front end's `attr_set clock_pin|posclk|initial|reset_pin|sync|negreset`, so the
result never depends on the default-clock naming rule. Enable is an `if`.

Memories (milestone 2 of the prototype): per-port read/write (`store(mem, addr, d)`
under the enable, `tuple_get(mem, addr)`), sync read ports as `<mem>__rd<i>` registers
loaded from the same read, the whole-array `update` bus (`set_mask(mem, mem, bus, 0,
size*bits)` under `update_enable`), the async `read_all` bus (a concat of every entry),
a zero `initial` image with optional sync/async `reset`, one clock or one clock input per port, `ordering "old"`
(fwd = undef = 0). Reads are worklist items, so a write whose data depends on a read of
the same memory is not a cycle; writes are emitted after every combinational cell.
Proven on the XiangShan `RenameTable` (70k lines of Verilog) and on flat dino.

A graph outside the subset is skipped with a `graph-skipped` warning naming the
reason, never lowered partially.

Added for the minion/boom/gemmini work: memories with byte/bit write enables (`wensize` lanes)
lower to a read-modify-write of the entry with one conditional `set_mask` per lane (`__wlaneN`);
that form is verified by simulation (`lnast_llvm_diff_test`, `mem_bytes`) but LEC refutes its
round trip on an uninitialized memory, so it is not in the LEC list. A Sub instance cycle (the
`fcall` form needs every argument before any output) is broken with a settled net, not by splicing
(item 11 below); `lgassert` markers are skipped, and so are `lgundef` and `fproperty` except for `lhd sim`
(`lower(..., sim_markers)`), which keeps each as `fcall(<marker name>, lgundef, store(cond, c))` for
`lnast_llvm` to report (sim.warn_undefined; tolg has no such module). The marker of an assertion holds in its
false cycles and is named after its kind (`assert`, `assert_always` or `assume`) and message; `assume_nocheck`
has none. In a rolled loop it covers the active trips. For the same warnings, the LNAST nodes lowered from a Div/Rem or a memory carry the
cell's source line (`srcid`). `Latch` cells are registers
with `latch`/`enable`/`enable_high` attributes (the front end's `reg l:[latch=true, enable=g]`) and a
`Clock_cell` is `Clock(clock_pin=clk, enable=en)`. Cells are ordered before any statement is built.
A REGISTERED memory's `fwd` rows must each be a prefix of
its write ports (each read forwards the colliding data of the first writes, in port order); a runtime or
non-prefix matrix, or `fwd` and `undef` both driven, is declined (a matrix is never read as "absent"). An
`undef` (ordering none) collision reads the committed value; for `lhd sim` (`sim_markers`) each read port with an
`undef` row also gets a `memory collision` marker, `fcall(<marker name>, lgundef, store(cond, c), store(memory, m)[, store(clock, c)])`,
whose condition is "enabled read and enabled write at one address". `lnast_llvm` evaluates it at the clock
edge of the write (`__store_clock_pin`; one marker per write clock) and, for a sync read with another clock, of the read
(`clock`), and fails the test. There is no marker for a whole-array read, a fluid-gated memory or a memory with an `update` bus. A compact loop with a run-time `break` or
`continue`, or a run-time activation, stays one `for` whose trips are predicated (`Lowering::lower_loop`:
the first trip takes the loop's activation, trip k is active when trip k-1 was and set its
`next_active`). Memory ports may use different clock inputs of the module, without `reset` or `fwd`; `lnast_llvm`
declines write ports on opposite edges. Known gaps: other splits of a memory's clocks; n-ary Mux/compare, LUT,
a state element in a compact-loop body.

Memory initial images: a constant `initial` of any value is the memory's power-on contents and its reset
reload, spelled `attr_set(m, "initial", <const>)`: the packed size*bits constant, entry 0 in the low bits
(04b-attributes.md), which tolg and `lnast_llvm` both read (0 for a zero image). `lnast_llvm` reloads it with
`Cgen_llvm::array_load_if` on reset and the runtime puts it entry by entry at power-on.

Combinational arrays (memory `type` 2, the front end's `mut a:[N]T`) have no storage and no clock. They
are ONE packed bus (entry 0 low): its base is the `update` bus, else the image, else 0; each write port
is a masked merge at `addr * bits` in port (program) order; read port r takes the entry at `addr * bits`
(`sra` + mask) from the bus after the first `rd_prefix[r]` writes, the `fwd` matrix row of that read
(no matrix: all of them), and the whole-array read bus is the bus after every write. An address past the
array shifts everything out: a read gives 0 and a write changes nothing. Declined: a reset or update
enable, byte-enable lanes, a sync read port, a forwarding row that is not a prefix.
Lowering such an array as an `old`-ordering register memory instead reads last cycle's contents.

## Milestone 3: LLVM straight from the typed LNAST

`pass/lnast_llvm` lowers the LNAST this pass emits (typed statement results, `if`/`unique_if`,
registers with `attr_set` clock/reset, memories, `fcall` instances) to native state kernels built with
`Cgen_llvm`, with no lgraph, color plan or cgen_sim involved. Two front doors:

- `lhd pass lnast-llvm --top T lg:IN --emit-dir sim:OUT` writes the kernels and their descriptor
  `kernel.dut.json` (the format `lhd sim` writes, [sim/formats/dut.md](../../sim/formats/dut.md));
  `lnast_llvm_run OUT CYCLES` drives them with a closed-form stimulus.
- `lhd sim` simulates a Pyrope testbench on them. It is the only flow: there is no `LHD_SIM_LNAST`
  switch and no inou.cgen.sim fallback any more, and a design outside the subset is an error.
  `sim/dut/lnast_sim.cpp` (`emit_sim`) lowers each DUT through this pass into kernel objects and
  writes its `<stem>.dut.json` descriptor: the objects, the kernel schedule and every field's state
  words. `sim/tb_llvm` compiles the testbench to a native object too, and `lhd_simrt`
  (`sim/runtime`) loads both through OrcJIT; power-on and observation read the descriptor's field
  table. No C++ is generated. See [the simulator architecture](../../sim/README.md) and
  [the simulation formats](../../sim/formats/README.md).

How a design becomes kernels (`lnast_llvm.cpp`):

1. **One walk, recorded.** The hierarchy is walked once (instances inlined with their own register
   and memory state, `if` arms merged by `mux`) and every `Cgen_llvm` call is recorded on a *tape*
   instead of being built at once. State is one flat allocation of 64-bit words.
2. **Views.** A clock period is: *edge* kernels (the next state and the memory writes), a *commit*
   kernel, *settle* kernels (the outputs, on the new state). Both views are replays of the same tape
   pruned to what they publish, so the logic is evaluated once per period plus the output cone again;
   the settle kernels alone settle the outputs without an edge (power-on, a loaded checkpoint).
3. **Order.** The walk records statements breadth first (dependency order), which keeps nearly every
   value live at once. Each view is re-ordered depth first from its results, so a value is computed
   next to the cone that reads it. Reads and writes of one memory keep their recorded order (memories
   are written in place; a byte-enable write is a chain of read-modify-writes).
4. **Kernels.** The ordered ops are cut into intervals: an interval of a topological order never
   closes a cycle. Each interval is replayed into its own `Cgen_llvm` on the shared compile workers,
   and a value read by another kernel crosses through a state word. Size is counted in machine words
   of code (`LHD_SIM_LNAST_CHUNK`; 1250, or 150 with activity gating, below). A view that fits in four times that is ONE kernel: a
   cut makes whatever crosses it unconditional, and picorv32 cut in two executed 4,234 instructions a
   clock against 2,807 whole, at half the speed. A larger view is cut into kernels of one to two
   times the target, each at the seam in that window where the fewest live words cross. There small
   kernels win twice: boom as one kernel spent 364 s in instruction selection; as 13 kernels 7.8 s of
   LLVM and 26.4k cycles/s; as 50 kernels 1.7 s and 35.4k.
5. **Registers.** A register's next value is stored straight into the register when no later kernel
   still reads the old value (boom: 14,269 of them), else into a pending word the commit kernel copies.
   `r' = c ? x : r` landing in place is published as `if (c) r = x`, one branch per enable: a disabled
   register is not rewritten, what only `x` needs can sink under the test, and LLVM's scheduler no
   longer sees hundreds of selects sharing one flag (one such block took 23 s to schedule).
6. **Memories** live in the state and are written in place as `if (enable) mem[address] = data`: a
   disabled port touches nothing. A design that decodes its own write address arrives as one port per
   entry (dino's register file: 64 constant-address ports); as read-modify-writes those were 64
   dependent load/store pairs every clock (dino 4.41M -> 5.84M cycles/s).
7. **Reset** is kept out of the hot path: next state is computed without it and the commit kernel
   stores the initial values of each distinct reset signal's registers in one unlikely branch (the
   memory clear is an unlikely branch too). An asynchronous reset is evaluated like the synchronous
   one (every step has an edge and the testbench samples after it).

Acceptance: `//pass/lnast_llvm:lnast_llvm_diff_test` drives the same closed-form stimulus into the
kernels (`lnast_llvm_run`) and into `lhd sim` (the lg with a Pyrope testbench that `tests/gen_tb.py`
generates from `kernel.dut.json`, run with `sim.init_zero=true`), and compares the per-cycle `TRACE`
lines byte for byte. The kernels are also run cut into small kernels (`LHD_SIM_LNAST_CHUNK=1`) and
with activity gating (`LHD_SIM_LNAST_GATE=1`) against the same reference; with `LHD_EXTERNAL_SIM`,
a few designs are also checked against Icarus Verilog.

8. **Clock phases.** The root clock is a value on the tape (a constant in each view), so what reads
   it folds: three views make one period -- *rise* (clock low, ending in the rising edge: posedge
   registers, memory writes), *fall* (clock high, ending in the falling edge: negedge registers;
   present only when something happens there) and *settle* (clock low again: the outputs). A clock
   gate `Clock(clock_pin=clk, enable=en)` is what an ICG is, `clk & h` with the latch `h` following
   `en` while `clk` is low; a register on a gated clock takes its edge only while every gate on the
   way to the root clock is on (a hold, published under that condition like any enable).
9. **Latches.** A latch reads as `enable ? data : held` in every view, and `held` follows under the
   same enable, in place. The latch op is created when the walk first needs it and completed when its
   data is known, so the tape is a dataflow graph and each view orders it for itself: a latch that is
   closed in a view (its enable folds to 0 there) contributes only its held value. A level reset is a
   mux over the plain latch. Two-phase logic on a GATED clock is a structural ring in neither view
   (with the gate off the gated clock stays low through the high phase): a latch's data is evaluated
   with every latch that is provably closed while this one is open -- the two enables hold one
   condition with opposite polarities -- read as its held value (minion: 65 such reads, 1,589 ops
   cloned). A ring that remains is reported with the latches on it.

10. **Activity gating** (a design of more than 20,000 words of code; `LHD_SIM_LNAST_GATE=0|1` forces
   it). A kernel is a function of the state words it reads, so it need not run again until one of
   them changes. Every kernel owns one bit of the *dirty* words at the start of the state; the caller
   runs a kernel only when its bit is set, clearing it first (a test per dirty word, per eight
   kernels and per kernel, with direct calls: scanning for set bits and calling through a table
   lost a fifth on boom, one indirect call site the processor cannot predict). Whoever changes a
   state location sets the bits of the kernels that *read* it and of the *other* kernels that write
   it -- a latch's held value is written in every phase it is open and a memory by each of its
   ports, so the location holds what the last one wrote and the others have to assert theirs again.
   - A store compares before it marks. Stores that wake the same kernels share one accumulator
     (`acc |= old ^ new`) and one test; under an enable the compare sits inside the guarded block.
   - A register that is not written in place changes at the commit, not when its next value is
     stored: its marks go to a second set of words that the commit kernel ORs into the dirty words.
     (Set at once, a later kernel of the same view would run now, on the old value, and be clean
     when the value does change.)
   - A reset marks everything; the testbench marks the readers of an input it changes, and everything
     after power-on or a loaded checkpoint.
   - A value crossing kernels has a state word per view: the same op is a different value in another
     clock phase, and two views taking turns on one word would never let its readers rest.
   - Gated kernels are small (150 words): a kernel is also the unit that is skipped. minion runs
     15% of its kernels a clock and boom 65%:

     | words per kernel | 1250 | 600 | 300 | 150 | 75 | 40 | not gated (1250) |
     | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
     | minion, cycles/s | 84k | 102k | 114k | 134k | 118k | 87k | 29.1k |
     | boom, cycles/s | 23k | 31k | 31k | 36k | 35k | 27k | 34.3k |

   - A register that only copies state (a pipeline stage, `r' = q`) computes nothing and belongs to
     no kernel's logic; gated, such registers get small kernels of their own ahead of the others, a
     chain of copies reader first so it stays in place. Left to the first kernel they were one block
     of 1,500 stores and compares on boom that took as long to compile as forty other kernels.
   - A small design is a kernel or two that run every clock anyway, and cut small enough to skip
     anything it loses more at the cuts (picorv32 6.5M -> 2.3M cycles/s): it is not gated.
   To see how often each kernel ran: `lhd sim --set sim.eval_counts=true` writes each kernel's calls
   (and cycle-counter ticks) per instance to `<workdir>/sim/eval_kernels.txt`, and
   `lnast_llvm_run DIR CYCLES CALLS_FILE` writes the calls per kernel of a standalone run.
   - *Token regions* (`--set sim.tune.region=off|on|auto`, default `auto` since 2026-11-29 (owner-approved; measured: no design regresses); the debug
     variable `LHD_SIM_LNAST_REGION=0|1|auto` overrides it; minimum size `LHD_SIM_LNAST_REGION_MIN`, 32 words
     gated and 64 not under `on`). A register that loads only under a runtime
     guard (`if (P) r = d`: a stage payload under its token valid, an empty register's fill, a clock
     gate's enable) holds while P is off. The ops only such registers of ONE predicate need form a
     region: emitted as one block (after every reader of its registers, so they stay in place) and cut
     into kernels of their own, which nothing outside reads. The caller runs those kernels exactly while
     P holds (`edge_guards` in the kernel descriptor), with no dirty bit and no compare of what they
     read, gated or not; a region with a pending register, a reader outside it or a predicate it cannot
     read before the call keeps ordinary dispatch. `LHD_SIM_LNAST_TIME=1` prints the regions found,
     taken and kept. Measured 2026-11-29 (lhd_simrt, best of 3): mixed_soc 36k cycles gated 7.14 s ->
     6.56 s (ungated default 6.94 s), boom 100k 645 -> 634 ms ungated and 833 -> 819 ms gated, RocketTile
     500k 137 -> 142 ms ungated and 252 -> 264 ms gated; an 8-lane token fixture (sim.eval_counts on) gated 3.24 -> 1.76 ms
     with regions of any size (its regions are below the default minimum). Not a win everywhere, so off.
     Inside a region kernel the predicate is known to hold (TG2): its roots store without a guard branch and
     the predicate reads as a constant where its value is implied, and a spill read only by the region's
     later kernels is stored right away even gated. So a region kernel must never run while its predicate
     is off: both dispatchers test it before every call. `auto` is a static cost model (`Region_costs` in
     `pass/lnast_llvm/lnast_llvm.cpp`; `LHD_SIM_LNAST_REGION_COST` overrides its numbers for calibration):
     per region and cycle, words saved while the predicate is off (an idle share guessed from the predicate:
     a token valid or a clock-gate activation, else any enable; ungated, only a share, since LLVM already
     sinks guard-only work in one kernel) against the predicate test and call per region kernel, the words
     it reads that other ops compute, and the words its block makes cross kernels (`region_seam_words`:
     values live across the block, weighted by the chance they stayed in one kernel before). An ungated
     view that would be one kernel gets no region; a design too large for activity gating (over 1M words)
     is gated when the regions auto would take gated (a trial on a copy of the view: the same minimum, gain
     test and seam drop) cover 20% of it or more, and planned again ungated when the regions that survive
     `qualify_regions` once it is cut cover less (`LHD_SIM_LNAST_GATE_WORDS=min,max`, debug, moves the two
     activity-gating bounds, 200k and 1M words, for tests). Measured 2026-11-29 (lhd_simrt best of 5, mixed_soc
     best of 3, checksums equal in every run): RocketTile ungated off/on/auto 134/140/135 ms (auto makes
     no region: one kernel), gated 248/263/251 ms; boom ungated 642/645/644 ms, gated 832/818/822 ms;
     mixed_soc off (ungated) 6.94 s, on (ungated) 6.76 s, auto 6.56 s (it gates, 1,852 region kernels of
     6,928), forced gated off/on 7.16/6.59 s; the token fixtures form no region in any mode (all below the
     minimum). Verilator on Verilog regenerated from the same Pyrope: mixed_soc 5.21 s, boom 527 ms,
     RocketTile 178 ms.

11. **A module is lowered once, on its own** -- the unit that is reused when it did not change.
   Instances that depend on each other in a ring (a call needs an output of a call that needs one
   of its own; an instance that reads its own output) have no statement order in which every
   argument exists before its call. lg2lnast calls one of them early and passes what does not
   exist yet as the *settled* value of a net assigned further down: `declare net mut`,
   `delay_assign tmp net 1` (Pyrope's `net.[defer]`), and `store net value` once the driver is
   lowered. The instance waiting for the fewest drivers goes first, a choice that depends on the
   graph alone. In the walk such a read is a *wire* op, completed at the end of its frame and then
   resolved away (readers take the value itself), so the kernels see the same dataflow as if the
   instances had been merged; a true combinational loop is found when the view is ordered. A clock
   that arrives through such a net has its gates resolved after the walk.
   Earlier the ring instances were spliced into their parent, and everything behind the ring with
   them: minion's top swallowed most of the design, 9.1 s of the flow's 10.4 s (2.3 s now), and no
   module could be reused on its own.
12. **Readers first.** A register is written in place only when nothing reads its old value after
   the kernel that writes it, so in a view that is cut the cone that reads a register is emitted
   before the cone that computes its next value (a pipeline: last stage first). The order of the
   emission starts is a depth-first topological order of "must precede", derived from the order
   just made, for a few rounds; the order kept is the cheapest counted after the cut (four per word
   of register not in place, one per word crossing kernels), which is often the recorded one for a
   small design. minion: 2,725 registers with a reader behind their writer -> 17, 1,175 words copied
   at each commit -> 65, 135k -> 196k cycles/s; boom 29.9k -> 35.1k.

13. **Short lifetimes.** In a view that is cut, the operands of an op are emitted deepest cone
   first (Sethi-Ullman): while the long cone is computed nothing else of that op is held, so a value
   lives for a shorter stretch of the order and fewer values cross a cut (minion: 26,678 -> 23,026
   crossing values, 193k -> 200k cycles/s; boom 8,476 -> 8,122). Inside one kernel LLVM schedules
   the block itself and the effect is noise in both directions (dino +6%, picorv32 -4%), so a view
   that stays one kernel keeps the recorded order. `LHD_SIM_LNAST_ORDER=rec|deep` forces either.

Power-on is `power_on` in `sim/runtime/lhd_sim_llvm_rt.cpp`, from each field's `fill` in the DUT
descriptor, which `Gen::run` sets ([`sim/formats/dut.md`](../../sim/formats/dut.md#power-on)): a
register with an initializer takes it; with neither an initializer nor a reset it is unknown, or
zero under `sim.init_zero` (`fill` 1); with a reset alone it is unknown under both (`fill` 2). A
memory with neither is zero under both (`fill` 0: what a 2-state simulator reads back); a memory
with a reset alone is unknown (`fill` 2).
Unknown bits are drawn from the seed and the register's *name*, never from its position: an edit
elsewhere, or another order of the same design, does not change a register's power-on value.

lhdsuite, results equal to the inou.cgen.sim llvm backend for every seed tried (2026-11-10, opt
build, 128 jobs):

| core | setup s | host C++ s | cycles/s | inou.cgen.sim: setup / host C++ / cycles/s |
| --- | ---: | ---: | ---: | --- |
| boom | 7.6 | 5.6 | 36.0k | 53.6 / 16.6 / 18.2k |
| picorv32 | 0.4 | 5.1 | 6.40M | 0.7 / 5.2 / 5.58M |
| dino | 0.4 | 5.4 | 5.65M | 0.5 / 5.4 / 5.81M |
| bitcoin | 0.3 | 5.5 | 3.21M | 0.4 / 5.7 / 3.17M |
| minion | 39.5 | 5.5 | 200.0k | 122.0 / 38.4 / 34.0k |

Of that setup the flow itself (lowering, walk, LLVM) is 3.4 s on minion and 1.2 s on boom, where
inou.cgen.sim took 86 s and 47 s; the rest is the front end both flows share.

Three things keep generation proportional to what is simulated: lg2lnast merges the arms of a
`Hotmux` that carry the same value into one arm on the OR of their controls (minion decodes an
"undefined when these collide" value as about 257 arms of one unknown constant, 15,000 times: 3.8
million statements in one module); the walk builds the AND of the enclosing `if` conditions only
when a memory write asks for it; and only the modules the roots still call after splicing are
lowered (a module spliced into its parent needs no LNAST of its own: minion's frontend was lowered
three times). minion: 18.7M tape ops -> 318k, the walk 7.4 s -> 0.4 s.

Nested mux arms and the LNAST tree aegraph (2026-11-15). Under `lhd sim` a cell whose every use is
one data arm of one `Mux` (directly or through other cells of that arm) is lowered INSIDE that arm's
`if` block, so a mux tree is nested ifs (`Lowering::nest_arms`). The walk computes the same values
(an arm-local temp is not merged past its `if`, which also keeps the walk linear on a deep tree:
xs_mini16 went 0.8 s -> 17.9 s before that rule, 0.9 s after). Then, on a design of 50k lowered
statements or more, lnast_sim runs the tree aegraph (`upass::aeg::rewrite_staging`) on every module.
Its sharing is scoped to an `if` arm, so it never merges the exclusive cones cgen_llvm's conditional
regions skip; its gain is sharing across kernels, which LLVM cannot do. Below 50k statements every
lhdsuite design is one kernel, where LLVM's GVN already shares the same values (rocket, ibex: post-O2
instruction counts within 0.3%) and the step only reorders the kernel (rocket ran 11% slower). Same
output on every lhdsuite core; multi-copy medians vs before (an identical `drv.bin` copied to another
file can time up to 9% apart on this host, so a single copy cannot resolve a few percent): minion
-3.7%, cva6 -2.8%, boom +0.7%, xs_mini16 0.0%, xs_renametable +3.7% (open: the step forwards 31% of
its statements but removes 0.1% of the live ops, so it only reorders), single-kernel cores unchanged
(rocket's kernel is byte-identical). The step's clock inputs are a flop's clock_pin, a latch's enable
and every memory port's clock; treating register ENABLES as clocks too (which keeps their cones as
written) measured boom -1.3% instead, within noise of the correct model.

Timing switches: `LHD_SIM_LNAST_TIME=1` (phases), `LHD_SIM_LLVM_TIME=1` (per kernel); use an optimized
`lhd` (`bazel build -c opt`): a fastbuild `lhd` is 10-30x slower in LLVM and misleads.

A compact loop whose body holds state (bitcoin: N engines written as a loop over one module) is
expanded into its N instances first (`graph_util::materialize_occurrence`, in the flow's private copy
of the library); a stateless loop stays one `for`, and in the native code **a loop stays a loop**
(`Cgen_llvm::loop_begin/loop_end`): unrolled code is that many times the footprint. Only an
innermost loop of fewer than five trips is unrolled. `LHD_SIM_LNAST_UNROLL=N` (debug) unrolls any
loop of up to N trips, to see what unrolling would buy; `0` never unrolls.

What made a rolled loop slow was lane access at a position that depends on the index.
`le#[i*8..+8] = hash#[(31-i)*8..+8]` reaches the tape as arithmetic on the whole values -- a lane
read is `(y >> p)` cut to the lane, a lane write `(x & ((1 << p) - 1)) | (((x >> p) with its low
bits replaced) << p)` -- so bitcoin's 32-trip byte swap of a 256-bit hash did five 256-bit variable
shifts a trip (about 300 instructions). Inside loops the two shapes become one op each
(`recognize_lanes`: lane_get, lane_set), and a carried value that the loop touches only through them
lives in a buffer while the loop runs: an aligned lane is one load or one store, read straight from
the state when the source is a register (that byte swap: 8 instructions a trip). A carried value
that is also read whole inside the loop stays a plain value.

An array written inside a loop (`a[i] = v`) is, in the loop body's graph, a memory cell whose
contents are carried from trip to trip as one packed value: lg2lnast spells the write as that same
lane write on the carried value (a write that may not happen stores the entry's own value back),
and an indexed read as a lane read, so both end up as one store or load in the buffer. A lane read
spelled as a shift by the index followed by a constant slice (`(x >> i*32)#[8..<16]`) is one lane
read at the sum of the two.

| bitcoin, cycles/s | every loop rolled | default (rolled, lanes in a buffer) | every loop unrolled |
| --- | ---: | ---: | ---: |
| | 0.50M | 3.21M | 4.32M |

The other four cores have no loop left by the time they reach this flow and are the same in all
three. What still separates the rolled loop from the unrolled one is the loop itself (32 trips of a
byte load and store where the unrolled code is a few moves) and reading the 256-bit result back
right after it was written a byte at a time. Code size is the same either way here (23 kB vs
24 kB): the loop bodies are small.

Not covered yet. The run is declined with an error that names the construct:
- a register on a clock that is not a gate of the root clock: "`<what>` is clocked by a signal that
  is neither the clock nor a clock gate of it" (`Gen::clock_enables`);
- a `latch & clock` AND whose latch can be open while the clock is high: "a clock ANDed with latch
  '`<name>`' that is not closed while that clock is high (not a clean clock gate)"
  (`Gen::check_and_gates`);
- an `fcall` under a condition: "module instance under a condition" (`Gen::exec_stmt`);
- a testbench that drives a clock port of a DUT with several clocks: "independent clock waveforms
  are unsupported for ..." (`Test::configure_clocks` in `sim/tb_llvm/elaborated.cpp`);
- testbench access below the DUT's top level to a memory: "unknown scalar field '`<field>`' on DUT
  '`<module>`'" (`Test::port`). A testbench drives input ports only: "cannot drive
  '`<instance>.<path>`': not an input port".

Covered now:
- several root clock ports: they are one root clock that `lhd sim` steps together, and `Gen::run`
  warns `shared-tick-clock` ("tick drives these root clock ports together: ...");
- a register on an inverted (`clk | !latch`) clock gate: `Gen::exec_clock_gate` builds the gate and
  `Gen::clock_enables` follows it;
- negedge memories: their writes run in the `fall` view (`Gen::run`);
- observation runs (VCD, `--probe`, `--break-when`, state queries): `run_replay` in
  `sim/runtime/lhd_sim_llvm_rt.cpp` replays the test with `drv.tb.trace.o` between checkpoints;
- a testbench reading a register below the DUT's top level, by its dotted path (`Test::port`);
- an unknown (`?`) literal in the design: a `__unknown<N>` state element with `fill` 2 (`Gen::run`),
  drawn once per run from the seed by `power_on`; 0 with `sim.unknown_zero=true`.

## Compact loops: a `for`, never a call

A compact-loop `Sub` (`Subnode_loop`: index port, invariant inputs, carry in/out pairs, finals read from
the last trip) is lowered as a plain LNAST `for i in first..last { body }` with the body graph spelled
inline in the same scope: the index is the loop variable, a carry is an ordinary variable assigned at
the end of the body, a final is assigned every trip, and an invariant is the caller's operand. There is
no `fcall` and nothing is copied per trip. `lnast_llvm` turns the `for` into one native loop
(`Cgen_llvm::loop_begin/loop_end`: header phis for the carries, the body emitted once, LLVM told not to
unroll unless the loop has at most 4 trips and no inner loop), so the code footprint does not grow
with the trip count. `upass` unrolls the same `for` when the LNAST is compiled again, which is exact
(LEC `proven-bounded`/`proven-full`).

Memories are never copied into the loop. The front end hands a loop the whole array as one packed bus
(`read_all` of the memory) and the body indexes it through an array-view `Memory` on its `update`
input. When the only readers of that bus are loop bodies, no packed value is built and the body reads
`mem[i]` where the memory lives. When the bus is `mem` as modified by this cycle's write (`if c { mem[a]
= d }` before the loop: a mux of `read_all` and a masked-shift merge) the shape is recognized
(`find_overlays`), none of its cells is emitted, and the body reads `(c && i == a) ? d : mem[i]`.
Any other bus is still correct: the body slices the packed value (`(bus >> i*bits) & mask`).

Domains that are not `first..` with step 1 (a negative first index, any other step) count trips `0..count-1`
and derive the index in the body (`index = first + trip * step`). Module calls inside a body are spliced into
the body graph first, so the loop is still one `for`.

Not covered: loops that write a memory (the front end keeps those unrolled), break/continue (an
activation), and state elements inside the body.

## Stream interface (milestone 2)

`lnast/lnast_stream.hpp`: a minimal LNAST-to-LNAST pipeline, in the spirit of upass (a statement is
processed as soon as the producer finishes it) but without its symbol table or bundles. A producer
calls `begin(header)` (module name, attributes, the complete `io`) and then `stmt(tree, nid)` for each
top-level statement; a `Pass` forwards zero, one or many statements to its `next()` sink and may buffer
a lookahead window until `end()`. `Tree_sink` rebuilds an ordinary `Lnast`; `Chain` wires the stages.
Every stage speaks plain LNAST, so dropping a stage leaves valid compiler input.

`lg2lnast` is the first producer: `--set pass.lg2lnast.passes=balance[,more]` (also accepted by
`lhd pass lnast-llvm`). Stage `balance` turns n-ary `bit_and|bit_or|bit_xor` into a log-depth binary
tree of `%balN` temporaries. The round trip stays `proven-full` (the test runs every design with and
without it; XiangShan `RenameTable` too). Limitations: the producer still builds its whole tree
(the stream only avoids a second pass), source ids are not carried across trees, and
`lnast_llvm` buffers the stream because it walks the statements twice.

## Milestones

1. Combinational cells + flops with the default clock/reset; round trip + LEC.
   Out of scope for M1: memories, latches, `Clock_cell`, non-default clocks,
   compact loops (`Subnode_loop`), hierarchy beyond `Sub` as `func_call`.
2. LNAST-level cleanups shared with upass (balanced OR, same-condition select
   merge, chain collapse).
3. Generate LLVM straight from LNAST + bits/sign for the supported subset,
   behind a flag; compare against the current path bit-exactly with periodic
   state hashes.
4. Split very large LNAST functions by size so several kernels compile in
   parallel.

## Why not a cgen-private IR

A cgen-private IR would fix the long chains but stay invisible to every other
pass. As LNAST it is checked by LEC, reusable by upass and the lnast-aegraph,
and keeps slop and LLVM lowering independent of each other (slop remains an
independent oracle for the LLVM backend: both read the same typed LNAST but
lower it separately).
