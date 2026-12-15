# pass/abc — ABC technology mapping

## Choosing the technology mapper

Use `--set synth.mapper=abc` to select ABC synthesis with ABC mapping.
The default `lhd synth` flow uses USYN and native mapping. To use ABC only
for the mapping step of USYN, set `pass.usyn.tmap=abc`.

`--set synth.mapper=abc --set pass.abc.tmap=native` runs ABC AIG balancing
and rewriting followed by the [native Liberty cover](../tmap/README.md).
The bridge preserves register boundaries and initial values. It accepts
allow-listed `pre` steps, including source overrides. A custom ABC mapping
flow or ABC ware trials require `pass.abc.tmap=abc` (the default). The
technology report names the provider and changing it invalidates mapped
regions. A native cover can use `synth.tmap_wire_cost` and `synth.tmap_pairs`.

## Code organization

`pass/abc` is the **ABC calling interface** and nothing else: every file here
includes or calls ABC, and no other synthesis code does (abc_cleanup.md). The
region pipeline it plugs into -- the private design copy, simplification,
ware/memory modules, the cut into regions, the bit-level translation into an
`Lnet`, the region cache, the parallel lanes, the read-back and the ware
trials -- is backend-neutral and lives in [`pass/synth`](../synth/README.md).
`pass.abc` is that region driver bound to the ABC backend:

| File | Role |
|---|---|
| `pass_abc.cpp` | the `pass.abc` entry: options, the private copy, dead-logic drop, extraction, the driver run |
| `abc_map.hpp` | `Map_options` (the driver's options plus ABC's) and `Mapper` (driver + ABC backend) |
| `abc_backend.{hpp,cpp}` | `Abc_backend`: the session per lane, flow strings, the budget ladder, `map()` of one region, whole-design refine and score |
| `abc_native.cpp` | ABC combinational optimization and transfer of the resulting AIG to `Tmap_backend` |
| `abc_flow.{hpp,cpp}` | `execute_flow`: the flow, budget ladder and area candidate in one entered frame; SCL QoR |
| `abc_boundary.{hpp,cpp}` | the partition-boundary environment (static estimate, exact re-size) |
| `abc_io.cpp` | placement-aware whole-color remapper registration; typed IO/RC feedback, native-state cuts, and exact boundary re-size |
| `abc_lnet.{hpp,cpp}` | Lnet → ABC: `lnet_to_abc` (object-for-object replay) and `lnet_into_logic` (a hook's cover network as SOP nodes) |
| `abc_cells.{hpp,cpp}` | ABC mapped network → backend-neutral `Cell_netlist`; the Mio gate library as a `Cell_library` |
| `abc_satopt.{hpp,cpp}` | `prove_const0`: the satopt mux-fact proof network swept by `&fraig`, registered as satopt's bit prover |
| `abc_tmap.cpp` | optional `abc` technology-mapping provider for a complete logical design; owned output and mapping-only region handoff |

The native unate synthesis entry (`pass.usyn`,
[`pass/usyn`](../usyn/README.md)) requests mapping through the optional
`pass/synth/tmap.hpp` provider. `abc_tmap.cpp` registers it when this package is
linked; the independent synthesis closure has no dependency on that registration.
The provider maps the complete selected logical network using the mapping-only
handoff (`strash; &get -n; &nf; &put -o`, plus applicable buffering/sizing).
It runs no ware trials, alternate synthesis recipe, SATOPT or sequential rewrite.
Source graphs and the USYN selection artifact remain unchanged. Refusal discards
the private output, with time/memory/caller admission checked around tmap commands.
The public CMOS entry uses this provider with a separate persistent mapped-region
cache when a named workdir and `lhd.incremental=true` are supplied. Its identity
includes the provider code, Liberty content, resolved state-cell choices and
mapping recipe. The shared `tmap_cache` wrapper checks complete snapshot integrity
before loading graph bodies and atomically publishes new generations. A warm hit
restores mapped regions without starting ABC; native USYN decisions stay in their
independent logical cache and artifact.

`lhd pass abc --top <mod> lg:dir --emit-dir lg:netlist` technology-maps a
design to a standard-cell netlist. `--emit-dir verilog:DIR` or
`--emit verilog:FILE` emits that mapped netlist directly; an `lg:` output is
optional and can be requested alongside it. LNAST/Pyrope outputs are rejected
before the pass runs. A prior coloring (`pass color synth`) is
**optional**: it controls how the design is split into per-region modules. With
no coloring (or for any node left at color 0), color 0 is treated as just
another color — the uncolored logic becomes a single `<mod>__c0` region — and
the pass emits one warning that it is partitioning an uncolored design.

It reuses `pass.partition`'s decomposition seam
(`Pass_partition::build_decomposition` + a body-builder hook): one module per
color region. Compact loop bodies use one synthesis color, even across ordinary
arithmetic cuts and region-size limits. In the virtual flat view a loop remains
an opaque node, so surrounding ordinary modules can still merge normally.

Independent loops map their shared body separately. After mapping, ABC's private
output library expands the physical instances and stitches their index and
invariant inputs before timing and physical-area accounting. The source library
stays compact. `--set synth.unroll_carry=true` (default) expands carry-dependent
loops before mapping, allowing optimization across iterations. Set it to `false`
to benchmark separate body mapping followed by carry-chain stitching. Runtime
activation propagated between iterations also counts as a carry dependency.
Both modes preserve combinational carry semantics; neither adds clock cycles.

`compile.unroll=false` remains the sole frontend loop switch and defaults to
false. Use `compile.unroll=true` to benchmark general source-loop expansion;
there is no separate ABC expand-all option. Array carriers follow the same rule
as scalar carriers. A whole-array carry is conservatively dependent even when
its individual element updates might be independent.

For expanded carry loops, ABC folds iteration indices and control constants.
Carry-independent data computations are extracted into a shared body before
expansion. ABC maps that body once and reconnects its instances to the expanded
carry chain. Index-only routing stays with the carry so constant propagation can
simplify the per-iteration masks and connections.
Bodies with explicit ABC region options remain boundaries. Shared pattern sites
are specialized when their inputs become constant; dynamic sites retain reuse.
The body-builder hook replaces each region with an ABC-mapped netlist.

## SAT simplification

pass.abc runs no satopt of its own, and neither does pass.usyn: the engine
([`pass/satopt`](../satopt/README.md)) is an independent pass. With
`--set pass.satopt=true` it runs in the compile step and, under `lhd synth`, ahead
of either mapper (a synthesis-profile run before pass.color, the colored
`boundary` stage after it), so both mappers receive the same optimized design. It
is off by default, including for `lhd synth` and `lhd lec`. A standalone
`lhd pass abc|usyn` maps its lg: input as given. `abc_satopt.cpp` registers the
ABC `&fraig` mux-fact prover that satopt uses when ABC is linked (without it,
satopt skips mux-arm bit facts only). pass.abc still drops dead logic from its
private copy before partitioning.

## Parallel synthesis

`lhd synth` and standalone `lhd pass abc` share `--set abc.threads=0`:
use up to 8 workers (or the machine's available logical CPUs when fewer) as a
throughput-oriented automatic cap. A positive value explicitly caps that count
and may opt into more workers; `1` selects serial mapping.

Independent regions within a definition can optimize concurrently in private
ABC sessions. Graph translation, netlist read-back, cache access and graph
library updates are serialized. Partition-boundary refinement and ware trials
run after every region is complete. Source/pre-body storage is held in bounded
batches, and parsed worker libraries are reused across those batches.

DSD truth tables and result scratch belong to each ABC manager. A cached
session can therefore survive the thread that created it and be entered by a
later worker. `abc_session_smoke` checks independent session results and reuse
after worker-thread exit.

Before launching a worker, the scheduler checks aggregate process physical
footprint, outstanding reservations for running jobs, and the next region's
projected memory against **half of installed RAM** (or a smaller configured
process budget). The projection uses the existing AIG-size predictor plus an
allowance for a private ABC session and its Liberty tables. Reservations cover
workers that have not allocated yet; actual footprint takes precedence when
it exceeds the projection. Insufficient headroom waits for running jobs; when
no worker can be admitted, the caller maps serially under the existing memory
limits. Unknown host memory also selects serial execution.

There is no up-front design-size gate and no override: every design is
attempted (setting the removed `allow_oversize` option is a usage error that
names it). A region that will not fit under the measured process ceiling
(`lhd.ram_max_mb`, auto = 80% of physical RAM, host-wide: shared by every live
lhd process of this user, so this run's ceiling is what the others leave) is refused with a `memory-oversize` error whose message starts
`TIMEOUT-memory:` and names the limit, before any ABC command runs and without
a partial netlist. The admission also compares the process ADDRESS SPACE with
the RLIMIT_AS backstop (virtual memory runs above RSS: malloc arenas, thread
stacks, reservations), and refuses while a margin of the budget is still left,
because ABC does not null-check its mallocs. An allocation that still fails
(`std::bad_alloc` at the RLIMIT_AS backstop, for example during the unsampled
whole-design flatten) ends the pass with a `memory-exhausted` TIMEOUT-memory
error instead of a crash, and a SIGSEGV with the address space at the cap
prints a `TIMEOUT-memory` diagnosis (exit 7) instead of "a livehd bug".

`qor.json` includes `parallel.requested`, `limit`, `peak_workers`, `peak_abc`,
`memory_limit_bytes`, and `memory_waits`. `peak_abc` counts overlapping ABC
optimization phases. Process peak RSS remains meaningful with threads;
`color_peak_rss_kb` is omitted for concurrently scheduled regions because a
process-wide sample cannot attribute memory to an individual thread. Region
reports keep partition order, and changing the thread cap does not invalidate
otherwise reusable region-cache entries.

## Flow

```
lhd compile ...                         --emit-dir lg:orig
lhd pass color synth --top m lg:orig
lhd pass abc         --top m lg:orig    --emit-dir lg:netlist   # this pass
lhd pass partition   --top m lg:orig    --emit-dir lg:restruct  # the LEC twin
lhd pass liberty gensim file.lib        --emit-dir lg:models    # cell behavior
# LEC: cgen(netlist)+cgen(models) ≡ cgen(restruct), per module
```

## How it maps (`pass/synth/region_blast.cpp`, `abc_backend.cpp`)

Per region (`Region_body` from the partition seam):

1. **to ABC** — bit-blast each comb cell into the region's RAW `Lnet`
   (`pass/synth/lnet.hpp`: 1-bit AND/OR/XOR/INV gates, inputs, latches and
   outputs in creation order), then replay it into a 1-bit AIG netlist
   (`ABC_NTK_NETLIST`/`ABC_FUNC_AIG`, `abc_lnet.cpp`), object for object. The
   same Lnet is what `pass.usyn` (`synth.mapper=usyn`) covers, with no ABC
   logic synthesis in between. Multi-bit module IO becomes per-bit ABC
   PIs/POs (the bit-blast boundary). Supported cells: `and/or/xor/not/ror`,
   `mux/hotmux`, `get_mask/set_mask/sext` (constant endpoints/position), `sum` +
   `lt/gt/eq` (via the selectable adder library), `mult` (a simple
   single-cycle array multiplier whose partial-product additions reuse the
   selectable adder; sign/zero-extended to the magnitude width then multiplied
   mod 2^W, matching the LEC for signed and unsigned alike), `shl` (a constant
   amount becomes pure bit re-wiring, a runtime amount a combinational barrel/log
   shifter), `sra` (right
   shift: arithmetic for a signed operand, logical otherwise — a constant amount
   re-wires, a runtime amount is a barrel shifter), and constants. `div` uses
   restoring division with the selectable adder. Each operand retains its sign;
   the quotient is computed at the full operand width before narrowing to the
   result width. Nontrivial `rem` still reports an unsupported-operation error.
   Anything else is still an `unsupported-cell` error.

   Width note: `mult`/`sra` size their result at the LEC's literal
   `real_width`; unsigned widths contain no hidden sign slot.
2. **flow** — `Abc_NtkToLogic` → run `pass.abc.flow`. With `delay` set, the
   built-in timing flow uses ABC9 flow2's 6-input LUT restructuring, then
   `&st; &nf {D}; &put -o` for standard-cell mapping. Without a delay, the
   area default is the former baseline:
   `strash; &get -n; &fraig -x -C 500; &put; dc2; strash; &get -n; &dch -f -C 500; &nf {D}; &put -o`.
   Both append `buffer -N {F}; dnsize {B}`; that `buffer` also trees a primary
   input's fanout, because pass.abc declares its stand-in driver
   (`boundary_drive`) as ABC's driving cell -- ABC only buffers an input that
   has one (`buffer -p` is inert). The LUT mapper uses unit levels,
   not ps, so it does not receive the physical `{D}` target. `&scorr` is omitted
   to preserve register correspondence (it was a no-op in the combinational
   mux sweep). Mapping uses the `read_lib -s` Liberty — its **unit-delay
   GENLIB**: `&nf` minimizes logic depth on the smallest cells and every
   physical decision belongs to the SCL sizing steps and the budget ladder
   below ("A budget is a budget in BOTH directions"). The final `&put -o` hands the mapped network back with
   a gate that drives several outputs decoupled by a *buffer* instead of a
   *duplicate* of the gate (see the identity-buffer note under step 3); an
   explicit `flow` replaces the whole default. With a `delay` target a region
   whose delay flow met its budget is mapped a second time for area
   (`kAreaFlow`: the former baseline + `buffer -N {F}; upsize {B};
   dnsize {B}`) and the smaller netlist that still meets the budget is kept. `-s` skips multi-output cells — fa/ha
   supergates cannot be read back and previously collapsed their cone to
   const0 silently; the read-back now also hard-errors on any unreadable
   mapped node. The result then passes through `Abc_NtkToNetlist`. Retiming
   (`dretime`) is deliberately
   NOT in the default seq flow: it reshapes the latch
   count/order, which drops register name preservation (post-synthesis LEC
   tier-1 correspondence) and the din-cone source attribution, and
   it is a latency-visible transform the cycle-accurate loop gate forbids.
   Opt in explicitly via `flow` when that is understood.
3. **from ABC** — each mapped gate becomes a 1-bit blackbox `Sub` named after the
   Liberty cell (`Mio_GateReadName`), with pins from the Mio gate. Multi-bit
   outputs are reassembled with a `Set_mask` concat; inputs are bit-selected with
   `Get_mask`. PI/PO correspondence is matched by **creation order** (ABC
   preserves CI/CO order across the flow).

   **Identity buffers are aliased away, not read back.** ABC "decouples" every
   CO driver when `&put` rebuilds the logic network and again in
   `Abc_NtkToNetlist` (`Abc_NtkLogicMakeSimpleCos`): a CI that drives a CO gets
   a Liberty buffer, and a gate that drives two or more COs gets a duplicate of
   itself — or, with the built-in flows' `&put -o`, a buffer. Every PI→PO,
   flop-Q→PO, PI→flop-D and blackbox-boundary feed-through bit therefore came
   back as a real cell: on the lhdtrack corpus (asap7, `syn_lhd_verilog`)
   20,905 buffers = 4.1% of all cell area against yosys's 4, and 512 of
   `br_demux_onehot`'s 528 cells (31.26 vs yosys 1.40 µm²) were exactly that.
   Yosys never pays it because its ABC sub-netlist is built per signal, so no
   signal is both PI and PO and no CO shares a driver. The read-back therefore
   treats a single-input non-inverting gate (Mio truth `0xAA..`, the library
   buffer test) whose output net feeds **only COs** as a wire
   (`is_identity_gate`/`only_co_fanouts`, pass 1b): its output net is aliased to
   its input net, no `Sub` is minted, and `get_net_driver` follows the alias
   lazily so a latch-Q driver that only exists after pass 1c still resolves.
   `buffer -N` fanout buffers always feed at least one node, so they are never
   touched (they matter: `max_fanout=0` took `br_amba_axi_shrinker` from 292
   to 1146 ps). `gates`/`area` count only the cells minted (the incremental
   cache stores that row), and the per-region/total QoR JSON carries the
   `bypassed` count. The region `delay` still includes one buffer on a
   feed-through path — pessimistic by one buffer delay only when that path is
   the region's critical one. `lhd_abc_test.sh` pins the contract on a
   PI→PO / PI→flop-D / flop-Q→PO / shared-gate→2 PO fixture (no `BUFx1`,
   `gates` == the one real cell).

### Sequential (`register=true`)

Registers cross into ABC as 1-bit **latches** (`Abc_NtkCreateLatch` +
`Bi`/`Bo`) so ABC can optimize the logic between them. Each flop's Q-net seeds
`bitnet` as a source; its latch D is wired (after the comb loop) to the folded
next-state `reset? rval : (enable? din : Q)` — a **synchronous reset** is a
D-cone mux with priority over the enable, exactly cgen's
`if (rst) q <= rval; else if (en) q <= din;` and pass/lec's
`ITE(rst, init, ITE(en, din, q))`, so it crosses like any other next-state
logic and its register maps to a plain DFF cell under the register name
(`r`, `r[<bit>]` -- the bus-expansion standard, `core/bus_name.hpp`), with the `initial` dropped: it is the reset value, realized
on D, not a power-on value (cvc5 and lgyosys both prove the folded netlist
against the `reset_pin`+`initial` source; a plain DFF powers on X exactly like
the source register's own cgen). Keeping those registers native cost br_delay's
Pyrope flow 32 native flops that yosys's normalize then mapped to DFFHQNx1 +
64 INVx1 + 24 extra HB1 (18.196 vs 17.729 um^2, 114.5 vs 102.8 ps on ASAP7),
and left every reset-cone node native with fanout 77-113 (br_amba_axi_demux
2045 ps). An **asynchronous-reset** register (`async` pin asserted: tolg's
`sync=false` / `reset_style=async`, slang's `posedge clk or posedge rst`) can
not fold its reset into D (the event would land only on a clock edge). It maps
onto the Liberty's **clear/preset flop cells** instead
(`Dff_selection::areset_ladder`): it still crosses as a latch, with D =
`en ? din : Q` and the reset left out, and on read-back each bit takes the
cheapest cell whose asynchronous pin forces that bit's reset value (a clear
for 0, a preset for 1 -- stated in terms of the output pin, so ASAP7's
DFFASRHQNx1, whose QN shows IQN, resets a bit to 0 through `SETN`); a dual
cell's other pin is tied inactive, and the QN D-side inversion works as for
the plain cell. The pin is wired straight from the region input the reset
traces to (through 1-bit identities and `Not`s; one shared INV per input when
the polarities disagree), or -- for a reset computed inside the region (a
reset synchronizer's register, a scan-mode mux) -- from an extra ABC PO at the
level the pin wants, so mapped logic drives it. The register stays a native
boundary (`reset-native`, naming the precise reason) only when the Liberty has
no clear (or preset) cell for a needed value, the reset value is not a
constant, the reset is multi-bit, or a user `flow` may reshape latches; its
surrounding data logic is still mapped.

**Reset distribution.** The clear/preset pins never enter ABC's logic network,
so a region input, a polarity inverter or a mapped reset cone may drive every asynchronous flop
of a region on one net. Synthesis-only runs bound it after hierarchy read-back.
For placement, `pass.pcrs` (pass/place/pcrs/README.md) strips and rebuilds reset
distribution under `synth.fanout.reset_max` (default 18, zero inherits `synth.fanout.max`).
Placement can pipeline the tree
(`synth.place.pcrs.reset_pipeline`).

A register on a **latch-based clock
gate** (`always_latch if (!clk) en_l = en; assign gclk = clk & en_l;`, minion's
`prim_clk_gate`) maps too: the gate itself becomes the Liberty's **integrated
clock-gate cell** (`Dff_selection::icg_ladder`: a `clock_gating_integrated_cell
: latch_posedge*` cell whose pins come from its `clock_gate_*_pin` attributes
and whose gated output is `CLK & <state>`, smallest area first, dont_use
skipped -- ASAP7 ICGx1, sky130 dlclkp_1; a rung per doubling of clocked bits
past 8), with its test pin tied 0. The blaster recognizes the AND of a region
input (or of another recognized gate's output: a chain) with a 1-bit latch
transparent exactly while that clock is low, whose Q feeds only the AND; the
latch and AND are absorbed, the latch's D crosses as an extra ABC PO driving the
cell's enable, and the gate output becomes a PI read back from the cell -- so
the registers cross as ordinary latches clocked by the cell (a negedge one
through the shared clock inverter) and any other reader of the gated clock
keeps working. Anything else (the active-low `clk | ~latch` flavour, a latch
with a reset or open on the wrong phase, a Liberty without such a cell) keeps
the gate native (`icg-native` for a recognized gate without a usable cell); pass.color
keeps a gate's latch in its AND's color so the two meet in one region.
`synth.clock.derived=true` (the default, shared with pass.usyn) maps those registers to ordinary
DFF / clear / preset cells instead, clocked by the mapped clock logic: the clock
net crosses ABC as one PO per net (`__dclk<n>`, after the latch-cell POs), the
read-back wires every cell's clock pin to that mapped net in pass 2b and the
clock fanout tree buffers it like an ICG output. As with USYN, early realization uses
`synth.clock.icg_fanout=auto` to inherit `synth.fanout.clock_max` (default 8).
When PCRS will build the tree, automatic mode leaves the gated sinks together for placement.
An explicit zero defers gated clocks, and a value of at least two forces early buffering.
The primary clock stays whole unless a numeric `synth.clock.icg_input_min` is supplied. It needs a DFF cell and a flow
that keeps every latch as crossed, like the ICG and async cells; a negedge
register takes the inverted mapped clock net, while a multi-bit clock stays native.
With `synth.clock.derived=false`, unsupported gates keep their registers native
with the precise `derived-clock-native` reason. Use derived-clock mapping
when a physical flow follows (placement refuses a native flop) and the Liberty
has no usable ICG cell, e.g. ASAP7 with `ICG*` dont_use. A register
clocked by the OUTPUT OF A MODULE INSTANCE in its own region (a clock-gate wrapper
whose body maps in a child region, next to a flattened sibling block) is also a derived
clock, but it needs no ABC clock PO: with `synth.clock.derived=true` the instance is a
native boundary box, so the register still crosses as a latch and its DFF clock pin is
wired straight to the rebuilt instance's output, whatever the register's edge
(`lhd/tests/lhd_abc_instance_clock_test.sh`); without the option it stays native like any
other derived clock. Latch
init comes from a resetless power-on constant only (a reset-backed latch is a don't-care to ABC:
the cell it maps to powers on X). On read-back, latches rebuild into native
flops or plain Liberty DFF cells according to the `register` option:
a single-root region (one register name) collapses to one named flop, a 1:1
multi-register region rebuilds one flop per register, and a retiming-reshaped
region falls back to `<region>__r<n>` 1-bit flops (all LEC-correct).

**Data latches** (a level-sensitive `Latch`, never an ABC latch: it stays a
native boundary whose Q bits are PIs and whose D crosses as POs) map onto the
Liberty's own **transparent latch cells** (`Dff_selection::latch_ladder`, read
from `latch(IQ,IQN) { data_in; enable; [clear; preset] }` groups: per enable
polarity -- ASAP7 DHLx1 `CLK` / DLLx1 `!CLK`, sky130 dlxtp GATE / dlxtn GATE_N
-- and per reset value, smallest area first with a same-shaped drive ladder;
dont_use, isolation, level-shifter and clock-gate cells, and any cell with an
input beyond data/enable/bare clear-preset, never qualify), one cell per bit
named after the latch (`<latch>[<bit>]` per core/bus_name.hpp, with aggregate
provenance, when wide).
The enable reaches the cell natively when it traces through 1-bit identities,
Nots and `x == 0` to a region input or to a recognized clock gate's output
(the ICG cell drives it -- minion's register-file preview latches), picking the
polarity that needs no inverter (the other one plus one shared INV when the
library has only that); a computed enable (`clk && en`, a reset the reader
folded into it) crosses as one PO at the level the cell wants. A Latch with its
own `reset_pin` (a Pyrope `reg x:[latch=true] = v`) maps onto clear (bits
resetting to 0) / preset (to 1) latch cells, or -- when the library lacks one --
folds the reset (`rst ? init : (en ? d : q)` == enable `en | rst`, D `rst ? init
: d`, exact for a level-sensitive latch) onto plain cells. A QN-only cell takes
an inverter on D. The latch stays native with the precise reason
(`latch-native`) only for a Liberty without a usable cell, a constant or absent
enable, a power-on `initial` without a reset, or a non-constant polarity /
reset value. gensim models each latch cell as `Latch(din, enable)` (`Not(CLK)`
for an active-low cell, `Not(D)` for a QN one, the Latch reset for clear/preset).

**DFF cell choice** (`pass/liberty/liberty_dff.cpp`): the smallest-area plain
posedge D-flop in the Liberty — an `ff` group with a bare posedge `clocked_on`
(a `!CLK` cell is negedge and never qualifies), a `next_state` that is one pin
or its complement (`D`, `!D`, `D'`), no clear/preset, one D and one CLK input,
and a Q output (a Q/Q_N cell uses Q) or, failing that, a QN output. Ties break
on fewest outputs, then non-inverted Q, then name. On ASAP7 that is
**DFFHQNx1** (0.2916 um^2; its only output is QN and its `next_state` is `!D`,
i.e. QN(t+1) = !D(t)) over the Q-only DFFHQx4 (0.3645); on sky130 dfxtp_1.
`dff_cell=<name>` forces one cell.

For a **QN cell** exactly one inversion per register must live in the mapped
logic, and the read-back always wires the cell's QN pin as the register's Q,
so it lands on the D side. Under the built-in flow the latch crosses ABC as
`BI <- ~next_state`: `&nf` folds the complement into its own phase assignment
(NAND/NOR/AOI/OAI/XNOR are costed in both phases) and mints an INV only where
nothing absorbs it (a D fed straight by a port — still cheaper than the
feed-through buffer it replaces). It perturbs the mapping either way (same
binary, asap7: br_credit_sender comb 67.0 -> 60.2 um^2, br_arb_rr 14.7 -> 18.0)
but costs only +52 um^2 of comb over the 10-test set against ~560 um^2 of flop
savings. That encoding is exact only under combinational transformations (the
machine ABC sees is `BO' = ~F(BO,x)`), so it is gated on the built-in flow; a
user `flow` (or a `large_flow` tier), which may retime, keeps the
AIG honest and the read-back absorbs the inversion locally: a mapped root
inverter feeding only that latch is dropped, any other single-fanout root gate
is swapped for the cheapest Liberty cell computing its complement over the same
pins (`twin_index_`: AND2x2 -> NAND2xp33, AOI21xp33 -> AO21x1) when that beats
an inverter, and what remains gets one min-size inverter `<reg>__dinv` on D
(fanout 1). That path is exact under any flow but costs ~0.03 um^2 per flop on
ASAP7, which is why it is the fallback. yosys's dfflibmap keeps a Q-side INV
instead, which survives on ~40% of ASAP7 flops. A reshaped latch count under
the AIG-side encoding is a fatal internal diagnostic (unreachable: the built-in
flow never retimes). A register that keeps a resetless power-on init is rebuilt
native and never takes either path. `pass.liberty gensim` models a QN cell as
`Flop(Not(D))` -- the model's state cell holds the QN pin's value, because
pass/lec shares that state's power-on symbol with the source register (or
memory entry) it is named after; `Not(Flop(D))` shared the complement and
refuted every resetless register read before its first write on ASAP7 only.

**Drive ladder**: ABC's `buffer -N` tail never buffers a latch output (a CI),
so a register's Q fanout is uncapped and the read-back sizes the cell itself
from the same-shaped Liberty siblings sorted by area (ASAP7 DFFHQNx1/x2/x3):
Q-net fanout <= 8 -> x1 (the fastest rung there per the NLDM tables, and 97% of
registers), <= 16 -> x2, above -> x3 — measured br_amba_axi2axil 542 -> 637 ps
on x1 alone, 574 with the ladder. `abc.json` reports the pick and the per-rung
instance histogram under `"dff"`; the incremental cache is salted with the
resolved cell (`name:d:clk:q:inverted`), and `pass/liberty/liberty_dff.*` is
part of the code salt.

### Memory modules (`memory=auto` by default)

Every memory retains a named instance boundary. With `memory=false`, ordinary
memories instantiate the appropriate `ware/rtl/cgen_memory_*` implementation.
Whole-array/update forms, whose RTL was previously emitted inline, are enclosed
in a specialized memory module too.

With `memory=true`, `pass/synth/memory_module.cpp` generates the same memory RTL, elaborates
and lowers its storage to flops inside a specialized
`cgen_memory_<R>rd_<W>wr_lowered_<id>` module, and hands that body's logic to ABC.
The parent retains the original memory instance name, using cgen's reversible
identifier encoding in Verilog. Parent synthesis flattening preserves this
boundary. Other consumers, such as whole-design STA, can flatten the body.

Module identities derive deterministically from the containing definition and
memory name. Constant configuration and constant-address ports specialize the
body. The runtime ports remain declared. LEC can use the instance correspondence
and separately check the native and lowered memory implementations; a matching
name alone is not an equivalence proof.

`memory=auto` (the default) picks per memory: fold the ones no macro could be,
keep the rest native. A memory folds when its storage is within `memory_max_bits`
(default 1024, `0` = no size limit) **or** when it has more than 3 ports — no SRAM
compiler or standard-cell library offers such a macro, so flops plus decode is the
only realization it has, whatever its size. Either outcome is reported per memory
as a one-line note naming it, so raising the limit (or forcing `memory=true`) is a
deliberate step. `memory=true` and `memory=false` are the unconditional overrides
and do not consult `memory_max_bits`. `register` controls whether flops inside a
lowered memory are mapped to Liberty cells.

### Blackbox boundaries (memories + hierarchical `Sub`)

A region `Memory` left native (`memory=false`, or one of the shapes above) or a
child `Sub` instance is never bit-blasted: its consumed
output pins become fresh ABC PIs (sources), its combinationally-driven inputs
become ABC POs (the cones feeding them), constant inputs are recreated directly,
and the node is rebuilt natively (a `Sub` is re-linked to the partitioned child
def) and reconnected. Boundary PIs/POs are appended after the region ports so the
region read-back stays index-aligned.

ABC's frame is global: one `Abc_Start`/`Abc_Stop` per run, the library loaded once before
the region loop.

### The library a session loads (`abc_scl.hpp`)

ABC never reads the Liberty file. `read_lib` is two steps -- ABC's Liberty reader turns the text into a compact
binary of the cells it can map with (the SCL image), and `Abc_SclReadFromStr` builds the library from it -- and the
first one holds the whole file plus one item per attribute (about 2.6x the file: 8.1 GB for a 3 GB library), which
every session, one per parallel lane, repeated. Now:

1. `pass/liberty` streams the Liberty and writes the part ABC's reader looks at (`liberty_abc_view.hpp`: the
   header and, per cell, attributes, pins, functions and NLDM tables; CCS, LVF, noise and everything else ABC has
   no lookup for is dropped). One cell body is the most it holds: a 3 GB CCS library becomes a 96 MB view in 5 s
   with 12 MB of memory. Under `lhd synth` the view is made from the library's slim copy
   (`pass/liberty/liberty_slim.hpp`, already without the CCS, LVF and noise tables), in a fraction of a second.
2. ABC's own reader makes the image of that view, once per library.
3. The image is kept in the process (every lane loads it: tens of milliseconds instead of a parse) and, under a workdir, in
   `<workdir>/abc_cache_lib/` for the next run, keyed by the Liberty's path, size and time of last write, the
   mapper salt and the view version. A damaged file is read as absent.

The image is the reader's, so the library and the GENLIB are the ones `read_lib -s` builds from the file:
`abc_scl_test` holds the image of the view equal, byte for byte, to the image of the file, and the loaded session
equal to a `read_lib -s` one. To hold a PDK library to the same contract (checked this way: ASAP7 NLDM and CCS,
sky130 hd/hs, gf180, NanGate 15 nm NLDM and CCS):

```
bazel test --config=all //pass/abc:abc_scl_test --test_env=LHD_ABC_VIEW_LIBS=/abs/a.lib:/abs/b.lib.gz
```

The worker-admission projection counts the image a session loads, not the Liberty file, once the image exists.

### Partition boundaries: loads, drivers and budgets beyond the region (`boundary`, `abc_boundary.cpp`)

A region is mapped as its own module, so inside ABC its ports are PIs and POs,
and ABC's SCL timer -- the engine behind the `buffer`/`upsize`/`dnsize` tail,
the budget ladder and the QoR timer -- used to see nothing beyond them: a PO
drove no load, a PI came from an ideal zero-slew driver, and `buffer -N` never
treed a PI's fanout. The driver of a net crossing into five regions was sized
for fanout ONE, every sink region assumed an infinitely strong source, and a
path through three regions got the whole period three times over. Measured
before this landed: picorv32's worst region reported 4.2 ns while
`pass.opentimer` found 9.6 ns on the stitched design; the xs renametable 4.7
ns against 131 ns. This is the lesson every hierarchical flow (OpenROAD's
hierarchically linked mode, the commercial tools) settled on: partition
boundaries need port load annotations and arrival/required budgets, and a net
crossing a boundary is buffered as a whole net, not as the stub inside one
partition.

This boundary sizing is opt-in (`pass.abc.boundary=true`, default `false`).
Disabling it preserves imported cell sizing from this refinement; ordinary
ABC mapping and input-fanout buffering remain enabled.

The realization keeps the per-region modules (the incremental cache, the
per-module LEC twin and the memory admission depend on them) and hands each
region's ABC session a per-PI/PO **environment table** -- `SC_Bnd`, which the
local `packages/abc.patch` teaches the SCL timer to honour (`map/scl/sclSize.[ch]`;
the mappers never read it, so `&nf`'s unit-delay depth mapping is untouched):

- per PO: the external load in fF, and a **virtual downstream delay** in ps
  (the departure of everything the port feeds: a required time spelled as
  extra path length, so every slack/window/max-delay reader of the timer sees
  it without knowing about boundaries);
- per PI: the **driving cell** (its load-dependent delay and output slew, any
  input count -- the slowest input arc) and an **arrival time**.

It is filled twice:

1. **Phase A, the static estimate** (`Mapper::fill_static_boundary`, before
   the region's flow runs). From the SOURCE graph: per output bit the number
   of consumer pins outside the region times the library's *typical input
   pin* (the mean input capacitance over the smallest cell of every
   single-output class), plus `io_load` when the port feeds a graph output;
   per input a stand-in driver (`boundary_drive`: the library's smallest
   ordinary buffer, chosen by delay so a delay line never wins). A pure
   function of the source graph and the Liberty -- cold and warm runs agree.
   The same stand-in is declared as ABC's driving cell (`set_driving_cell`
   in yosys's `abc -constr` terms), which is what makes the `buffer -N {F}`
   tail tree a PI whose fanout inside the region exceeds the cap (the sink
   side of buffering a crossing net whole; the driver side is the PO load).
2. **Phase B, the exact refinement** (`Mapper::refine_boundaries`, once every
   region is mapped or restored, before the cache is saved). Every def
   reachable from `--top` -- region modules and wrappers alike -- is
   **re-imported** from its mapped LGraph body into an ABC mapped netlist
   (Liberty cells become mapped nodes, DFF cells latches, the read-back's
   `Get_mask`/`Concat`/splitter glue is followed bit-wise by `core/pin_tracker`,
   instances and native state become PI/PO cuts that remember what they stand
   for). Every port bit is then **joined through the wrappers**: a PO's load
   is the sum of the Liberty input caps of the pins it reaches in the sink
   regions (recursively through child instances and feed-throughs; the max
   over parents for a def instantiated several times; `io_load` at the top),
   a PI's driver is the cell behind the crossing net (through feed-throughs;
   the stand-in for a flop Q, a memory or a primary input). Each region is
   re-sized in place against that table -- `upsize -D`/`dnsize -D` to its
   budget, the same objective the ladder uses -- in **rounds**
   (`boundary_rounds`, default 1): a round times every def, sizes it, and
   records the arrival at each output driver and the departure at each input;
   between rounds a def input inherits the arrival of its parent-side driver
   and a def output the departure of every sink it feeds, so a path through k
   regions is seen whole after k rounds. The default is ONE round -- the exact
   loads and drivers are what buys nearly all of the re-size, and each further
   round re-times and re-sizes every def again for the propagated budgets
   alone. Raise it when a long comb chain across regions is the timing
   problem. Cell swaps keep pins and topology
   (a same-class Liberty cell with the same pin names, or the swap is
   skipped), so the netlist is rewired in place and the partition LEC twin is
   untouched -- `//lhd/tests:lhd_abc_boundary_test` proves the refined netlist
   against it.

The incremental cache stores the **refined** bodies (save runs after the
refinement, `Incr_cache::refresh_qor` brings the row's area/delay in line),
and an all-hit run skips the refinement: every region identical to its cached
body means the whole design, hence every environment, is the one the cache was
written under -- so it still starts no ABC. A partial-hit run re-imports and
re-sizes everything (hits start from their refined bodies, misses from their
fresh mapping); a chain of comb regions longer than `boundary_rounds` keeps
its tail budgets estimated.

`qor.json` reports it: `total.boundary = {bits, resized, rounds}` and per
region `boundary = {bits, resized, delay_pre, area_pre}` -- the region under
the exact environment BEFORE the re-size, next to its re-sized `delay`/`area`
(`delay` now includes the arrivals and downstream delays, so it is the
whole-path view the region has, not just its own cone). Measured on picorv32
(sky130, `delay=5000`, at the then-default `boundary_rounds=3`):
`pass.opentimer` 9.58 -> 8.97 ns (-6.4%) at +0.6%
area, with the re-size touching 79 cells; the remaining gap to the target is
mapped logic depth across regions, which sizing cannot buy back. On the xs
renametable (769 regions, 941k crossing bits, 18.6k cells re-sized) the
propagated budgets make the worst region report the same 130 ns path the
whole-design timer finds -- a chain through hundreds of shared `pat_*`
instances that no sizing shortens (STA 130.9 -> 130.5 ns) -- while the
estimate, by shrinking the slack the `&nf -R` area recovery trades away,
costs +4.8% gates / +2.3% area there. What it needs:
a Liberty with 2-D NLDM tables (the buffering tail's own gate) for Phase A, and
a `delay` target on top for Phase B (there is no budget to size to without
one). Not covered yet: a required time at a primary output or an arrival at a
primary input (no SDC channel into pass.abc), re-mapping -- not just re-sizing
-- a region whose propagated budget it cannot meet, and re-picking the DFF
drive rung from the Q net's total fanout.

### Whole-design flatten (`synth.flatten`, off by default)

The decomposition is per-def by default: every module reachable from `--top`
gets its own wrapper + `__c<color>` region modules, and child instances stay
blackbox boundaries. With `synth.flatten=true` the instance hierarchy is structurally
inlined first (`pass/partition/flatten.cpp`: child bodies cloned per instance,
node/wire names prefixed with the dotted instance path, srcids/colors carried)
and ONE decomposition runs on the flat def. A single resulting region — the
`pass.color flat` case — is emitted directly under the top's own name and port
list. Preserved memory and arithmetic ware definitions remain child modules.
For a single netlist module, disable the three `color.ware_*` options when
coloring and use a design without preserved memory modules. All other
cross-module `get_mask`/`set_mask` bus-packing glue disappears with the module
boundaries. STA can flatten preserved implementations for timing; native
memories and external IP retain their opaque PI/PO cuts. `auto` flattens exactly when
the active coloring came from `pass.color flat`; a multi-color coloring under
`flatten=true` still produces the wrapper, with regions spanning the former
hierarchy.

## Options (`--set pass.abc.<flag>=value`)

The option namespace matches the command path (`lhd pass abc`); after the
`pass abc` words the key may be abbreviated (`--set adder=cla`).

| flag | meaning | default |
|------|---------|---------|
| `flow` | ABC command string (`{D}`/`{L}` substituted), run verbatim — see below | built-in comb/seq default |
| `register` | map flops to Liberty DFF cells (`true`; falls back to native flops when the library has none) vs keep them native `always @(posedge)` (`false`) | `true` |
| `register_max_bits` | with `register=true`, keep a region's flops native when their total Q width exceeds this many bits (`register-kept-native` diagnostic; `0` disables — the default, since a bit-blasted 64x64 memory alone is 4096 bits and a native register is one the downstream normalize maps instead of pass.abc) | `0` |
| `dff_cell` | explicit Liberty DFF cell for `register=true`, with unused asynchronous controls tied inactive (empty selects the smallest-area plain posedge D-flop, including QN cells, falling back to a clear/preset flop when necessary). An explicit name disables the drive ladder. | `` |
| `memory` | kernel-owned: set from `synth.memory` (flops = `true`, macro = `false`, auto, sram; `pass.abc.memory` is retired). Lower memory RTL and ABC-map its body in a separate module (`true`), preserve its native implementation (`false`), or decide per memory (`auto`: fold within `memory_max_bits`, or over 3 ports whatever the size); every mode retains the memory instance boundary | `auto` |
| `memory_max_bits` | kernel-owned: set from `synth.memory.max_bits` (`pass.abc.memory_max_bits` is retired). With `memory=auto`, fold a memory whose `bits x size` is within this many bits and keep a larger one native, with a one-line note naming it (`0` = no size limit); `true`/`false` ignore it | `1024` |
| `memory_prune_reads` | with a lowered memory, clear at the memory module's output every bit of a read port that no reader observes (all readers are constant `Get_mask` windows of the word, or there is none), and feed constants for the input bits the parent provably drives with 0 (a lane-enable vector of `cond ? K : 0`, a narrow address), so the mapper drops the read-mux and write logic of those bits; the observed bits are unchanged. With it set the memory modules are built before the ware modules, so the shapes that feed a port are still visible | `true` |
| `ware_zero_bits` | clear, inside an extracted ware shifter, the data-operand bits its parent provably drives with 0 (a lane placed by a constant left shift, a value narrower than its port), when at least an eighth of the operand's bits are, and every provably-zero bit of the shift amount (the five low bits of a word select's `idx * 32`, each a whole barrel stage): the module boundary otherwise hides the constants from the mapper. The cleared-bit pattern is part of the module identity; the mask cell takes the shifter's color so it maps in the same region | `false` |
| `adder` | `auto` starts with RCA for an untimed map and with Brent-Kung when a `delay` budget is set (an SDC clock gives one), and trials the others under `synth.tune.profile=on`; an explicit `rca`/`cska`/`cla`/`prefix`/`brent` disables adder selection | `auto` |
| `cells` | the delay of a cell in the mapper's cover. `unit` counts every cell as one level (`read_lib -s`'s unit-delay GENLIB): the smallest area, and the least delay when the levels are alike. `timed` gives each cell its own delay (the gain-100 GENLIB): faster when the unit cover leans on two-stage AND-OR cells, and larger (lhdsuite at ASAP7 with an unreachable period: +8% frequency, +21% area). `synth.covers` tries its recipes with `timed` | `unit` |
| `mfs` | keep the built-in timing flow's `&mfs` steps (don't-care resubstitution after each of its four LUT mappings). Area work: on the lhdsuite `mul_three` they are 75% of the pass (117 s against 28 s) for 1% of slack. `false` drops them; `synth.covers` maps its recipes without | `true` |
| `barrel` | `auto` trials reversed mux stages; explicit `log`/`reverse` fixes stage order | `auto` |
| `threads` | maximum ABC workers (`0` = automatic cap of 8 or available CPUs when fewer); `lhd synth` sets this through `abc.threads`, which defaults to `0` | `1` |
| `block_size` | CSKA/CLA block width (`synth.block_size`; `auto` derives it from the width) | `auto` |
| `multiplier` | `auto` starts with `tdm`. An explicit `array`, `tree`, `csa`, `tdm` (alias `sn`) or `dadda` locks the multiplier family | `auto` |
| `delay` / `load` | the timing BUDGET in ps / the load: `{D}` / `{L}` expand to the full flag (`-D <val>` / `-L <val>`) when set, to nothing when empty — `&nf {D}` needs `-D`, a bare value is silently ignored by ABC. `delay` is also the target the built-in objective sizes to and judges the area candidate against (see below); `{B}` is the per-region budget (`delay` minus `reg_margin` when the region holds flops) as `-D <ps>` | empty |
| `synth.area_relax` | max percent of a MET delay budget to trade back for area, via ABC's `&nf -R` (bounded by the real slack too); `0` disables that remap — see below; shared with pass.usyn | `100` |
| `area_flow` | AREA command string: empty = the former baseline (`&fraig`/`dc2`/`&dch`/`&nf`); used without delay or as a second candidate after meeting a delay budget. Built-ins append `buffer -N {F}; dnsize {B}`, adding `upsize {B}` before `dnsize` for a timed candidate. `none` disables only the second candidate. Custom strings run verbatim (`{D}`/`{L}`/`{F}`/`{B}` substituted, no tail appended); explicit `flow` takes precedence | empty |
| `reg_margin` | register overhead subtracted from `delay` to form a flop-bearing region's budget: `auto` = the mapped DFF cell's clk→Q + setup read off its Liberty timing tables (ASAP7 DFFHQNx1 83.9 ps, sky130 dfxtp_1 528 ps), a number = that many ps, `0` = no margin — see below | `auto` |
| `synth.boundary` (shared with pass.usyn) | size every region against what lies beyond its partition (see "Partition boundaries" above): the static estimate while it maps, the exact re-size once every region exists | `false` |
| `fanout_trees` | `post` builds data fanout trees after mapping, exempts design primary inputs (their fanout stays a virtual tree unless the INTERNAL `input_trees` label asks for it: `lhd synth` sets it in a synthesis-only run unless `synth.place.virtual_buffers.realize=false`) and keeps deeper paths on shallow branches. The `lhd synth` setting `synth.fanout.trees=auto` selects this mode. `mapper` uses ABC buffering. | `mapper` (standalone pass) |
| `fanout_replicate` | `synth.fanout.replicate`: replicas allowed per register whose Q fans out past `max_fanout` (0 to 64), added before the regions are cut and only when the logic after Q is deeper than the logic before D (see "Fanout buffering and placement" in pass/synth/README.md). Region inputs are always fanout-treed (the former `boundary_buffer` is retired): a crossing net's region keeps its share of `max_fanout`, a primary input's the whole cap | `0` |
| `boundary_drive` | stand-in Liberty cell driving a region input whose real driver is not a mapped cell (a primary input, a flop, a memory or child output, every input under the estimate): empty = the library's smallest ordinary buffer, `none` = an ideal driver | `` |
| `boundary_rounds` | rounds of the exact re-size (a path through k regions needs k rounds) | `1` |
| `synth.io_load` | load in fF on a primary output of `--top` (and on a port whose sink cannot be resolved), shared with pass.usyn and pass.opentimer; `auto` = 16 input capacitances of the smallest NOT cell (4xFO4) | `auto` |
| `verbose` | extra per-region prints (assume constraints, …) | `false` |
| `synth.flatten` | whole-design flatten, shared with pass.usyn and pass.partition — see below | `false` |
| `qor` | write the QoR JSON (below) to this file | empty (`lhd pass abc` defaults it to `<workdir>/qor.json` under `--workdir`) |
| `region_opts` | per-region (color-keyed) overrides, JSON — see below | empty |
| `state_sweep` | delete the registers (and the cells behind them) that no top output, memory or body-less cell can observe, and keep of the other registers only the bits something reads, on the private copy, tracking the demand per bit across the instance hierarchy (`pass/synth/state_sweep.hpp`). Also spelled `synth.state_sweep`; `pass.usyn` takes it too. Opt-in: Yosys gets the same from flattening and `opt_clean`, LiveHD kept dead counters, unread status words and the unused upper half of wide output registers | `false` |
| `flat_sweep` | flatten the mapper's private top, refine undriven bits to zero, and fold constant registers across instance boundaries; compiled graphs and their cache stay hierarchical. Also spelled `synth.flat_sweep`; supported by ABC and USYN | `false` |
| `merge_registers` | merge registers that are the same machine (same clock, enable, reset and reset value, width, sign and D driver) on the private copy, repeating until nothing merges (`pass/synth/register_merge.hpp`): Yosys's `opt_merge` on flops. Also spelled `synth.merge_registers`; `pass.usyn` takes it too. Opt-in: NVDLA's SRAM wrappers hold twin read-data registers LiveHD kept (528 flops in partition_a) | `false` |
| `large_flow_latches` | a region at or above `large_ge` is mapped by the size tier's flow, which counts as a user command list that may reshape latches: clock-gated, derived-clock and asynchronously reset registers stay native flops (`icg-native`, `derived-clock-native`, `reset-native`), which placement cannot take. The tool's own default `large_flow` only strashes and maps, so `true` treats such a region like the built-in flow and maps those registers to cells. A user-supplied `large_flow` keeps the old rule. Opt-in: coralnpu's coarse-partition region is one such region (8.2k registers) | `false` |

Technology mapping requires a Liberty cell library. Set `synth.liberty=cells.lib`
on the command line or in the config file. The CLI passes the resolved library
to the ABC pass through its internal `library` label.
Automatic ware selection has no global flag either — it is per family
(`color.ware_arith`, `color.ware_cmp`, `color.ware_shift`), per Pyrope
synthesis section, or per color through `region_opts` (see below).

When a delay target is requested (`delay`, or a `region_opts` `delay` supplied
through `--set`) and the Liberty contains 2-D NLDM slew/load tables, the SCL
steps may run: the `buffer -N {F}; dnsize {B}` tail, the `upsize`/`dnsize`
steps of the budget ladder below, and the `stime`-shaped SCL timer that
reports the regional delay/area in picoseconds. By default the **mapper itself
stays on `read_lib -s`'s unit-delay GENLIB** (every pin 1.00): `&nf` produces
a min-depth mapping on the smallest cells and the sizing steps own every
physical decision. `pass.abc` used to replace that GENLIB with one derived
from the NLDM at ABC's gain-100 operating point whenever a delay was set; it
made `&nf` chase a delay it had no budget for, and measured over the 15
lhdtrack designs below it cost 1.50× yosys's area on ASAP7 (unit delay +
sizing: 1.07×) and 1.04× on sky130 (0.96×). These measurements predate the
current flow2 timing default and retained baseline area flow.

`cells=timed` asks for that gain-100 GENLIB. It is the faster cover when the
period cannot be met: a unit level may be a two-stage AND-OR cell (ASAP7
`AO222x2`: 45 ps, three NANDs' worth), which the unit cover takes wherever it
saves a level. Over the lhdsuite designs at ASAP7 with an unreachable period
the timed cover alone ends 8% ahead in frequency and 21% larger, after trees
and sizing; fixed-priority arbiters, one-hot muxes and shifters gain 20 to
50%. `synth.covers` tries its recipes with it when the sized design misses the
SDC, so the default stays the small cover.
Libraries containing only scalar delays keep the unbuffered, unsized
logic-depth mapping and produce a note.

Two caveats, both about `{D}` itself:

- The numbers are **picoseconds regardless of the Liberty's `time_unit`** — ABC
  normalizes every SCL library to ps/ff on read (`Abc_SclLibNormalize`), so a
  `time_unit : "1ns"` Liberty still reports and consumes ps here.
- The pinned ABC revision's `&nf` **parses `-D` but never reads it**
  (`giaNf.c` only consults `MapDelayTarget`, which `-D` does not set), so `{D}`
  alone selects the QoR units, not a mapper constraint. The only relaxation
  knob `&nf` honours is `-R <pct>`, a percentage of the mapper's OWN achieved
  delay (logic depth here) — which is what `area_relax` drives (below). A
  per-output required time would still have to come from ABC's
  `read_constr`/`Scl_Con` channel.

### A budget is a budget in BOTH directions (`reg_margin`, `area_relax`, `area_flow`)

Because `&nf -D` is inert, the built-in flow used to map every region for
**minimum delay** and then keep it, no matter how much timing slack the target
left. That is invisible under a tight ASAP7 constraint and enormous under a
relaxed sky130 one, where a mapped region beats its clock by 6–380× and pays
area for speed nothing asked for.

**The budget.** ABC's SCL timer sees one region's combinational cone; the
period OpenSTA checks also pays the launch flop's clk→Q and the capture flop's
setup. Measured on the lhdtrack netlists (OpenSTA minus the SCL comb delay):
75–87 ps on ASAP7 `br_arb_rr`/`br_counter_incr` (DFFHQNx1), 250–440 ps on
sky130 (dfxtp_1). So a region that holds flops gets the budget `delay −
reg_margin`, where `reg_margin=auto` reads the mapped DFF cell's clk→Q
(`cell_rise`/`cell_fall` of the CLK `rising_edge` arc at zero clock slew and
the middle load) plus setup (`setup_rising` `rise/fall_constraint`, table
center) off its Liberty timing tables, scaled by `time_unit` to ps
(`liberty_dff.cpp`): 73.0 + 10.9 = 83.9 ps for DFFHQNx1, 328 + 200 = 528 ps
for dfxtp_1, 0 for a Liberty whose flops carry no tables. The budget is
spelled into `{B}` (`-D <ps>`, floored to whole ps because ABC's `-D` is an
integer) before any of the region's flow strings are resolved, so the tails
size to it and the incremental recipe carries it.

So after the flow, `pass.abc` times the mapped network with the SCL timer and
walks a ladder, cheapest step first, each only while the previous still
misses the budget:

1. the flow's own `buffer -N; dnsize -D <budget>` (already run);
2. `upsize -D <budget>; dnsize -D <budget>` — `upsize -D` stops as soon as the
   SCL delay is inside the budget, the down-size recovers around it;
3. `upsize; dnsize`, the UNBOUNDED speed-grade sweep: `upsize` without a target
   chases the fastest cell assignment and `dnsize` then preserves that delay.
   Only for a real miss.

Under budget (steps 1–2 met it) the measured slack is handed back as
`&nf -R <pct>`, capped by `area_relax` and by the slack itself, and the mapper
is re-run: `&undo` restores the GIA `&nf` consumed, so `&fraig`/`dc2`/`&dch` —
the expensive part — run once. `-R` relaxes the mapper's depth model while the
slack came from the SCL timer, so a miss after the remap is repaired with step
2. `&undo` reverses exactly ONE step, which is why there is no second undo.
The remap spends slack, never the budget: when even the repair leaves it over
the budget, the mapping from before the remap (which met it, kept as a
duplicate) is restored -- otherwise the region came back upsized past its
budget and, no longer meeting it, also lost its area candidate (a 256-term
guarded XOR accumulator: 253 ps before the `-R 58` remap, 437 ps after it,
572 um^2 / 424 ps sized, against 566 um^2 / 312 ps restored; on the lhdtrack
corpus no ABC region overshot, two `usyn` tmap regions did).

**The area candidate.** A region that met its budget is then mapped a second
time from a duplicate of the same pre-flow logic network with `area_flow` —
the former baseline + `buffer -N; upsize -D; dnsize -D`
(size to the budget before recovering area) — timed by the same SCL
timer, and the netlist with the smaller SCL area **among those that meet the
budget** is kept; the delay flow wins a tie and every region where the
candidate could not qualify (no target, a custom or size-tier `flow`, the
dummy-PO sentinel, `area_flow=none`, `input_ge` over `large_ge`). Both are
complete mapped logic networks with the latches untouched (both map the logic
between them; the QN encoding's `~f` and the identity-buffer bypass work
unchanged — flop counts and LEC verified), so the read-back does not care
which one won. The QoR row records the decision (`budget`, `candidate`,
`delay_flow`/`area_flow` SCL pairs).

`abc_flow.cpp` executes this complete sequence in one entered ABC frame, retaining
the live GIA undo state and owning the temporary candidate networks. The mapper
checks its region time and memory limits before and after command groups and
timing, and before starting the area candidate. Refusal stops subsequent phases
and prevents readback/publication. These checkpoints are cooperative: a running
ABC command or SCL timing call cannot be interrupted.

Historical measurements below are from the previous timing/amap objective,
not the new flow2/baseline defaults. Measured over 15 ../lhdtrack designs plus `br_amba_axi_demux` (geomean vs
yosys+abc, area / OpenSTA delay, designs meeting their period), the tree
before this objective vs after:

- **ASAP7**: area 1.50 → **1.07** (−29%), delay 0.81 → 0.88, met 7 → 5 of 16.
  `mul` 42.1 → 26.0 µm², `br_enc_gray2bin` 36.9 → 17.6, `br_ecc_sed_decoder`
  18.2 → 4.6, `br_ecc_secded_encoder` 24.9 → 11.1, `br_arb_rr` 22.6 → 16.4
  (436 → 395 ps, now meets 400), `br_amba_axi_demux` 437 → 382. The two
  periods lost are `icmp` (100 ps target: 74 → 102 ps at 5.5 → 3.4 µm²) and
  `br_enc_gray2bin` (200: 171 → 239 at half the area) plus `secded` (100:
  98.5 → 120): on those a min-depth mapping plus the unbounded `upsize` sweep
  cannot buy back what the physical-delay mapper's cell choices gave, and
  `br_amba_axi2axil` (550 → 633 ps at 222 → 218 µm²) is the same effect on a
  design that misses either way.
- **sky130**: area 1.04 → **0.96** (−7%), delay 0.83 → 0.83, 16/16 inside the
  20 ns period. `br_enc_countones` 903 → 741 µm², `br_counter_incr` 442 →
  384, `mul` 1738 → 1615, `br_amba_axi2axil` 14976 → 13654, `barrel_shifter`
  206 → 165.
- pass.abc wall on `br_amba_axi2axil`: ASAP7 1513 → 1597 ms, sky130 640 →
  900 ms (the second mapping runs only where the first met its budget).

A delay target that arrives ONLY through the graph-embedded `coloring_info`
`region_opts` channel still sizes and times against the SCL library, but a
run-level `delay` or a `--set` `region_opts` delay is what enables the SCL
path in `start()`.

### Per-region overrides (`region_opts`)

`flow`/`delay`/`load`/`adder`/`block_size`/`multiplier` can be overridden **per
color region**, so an agent can spend synthesis effort on the critical region
only:

```
--set synth.region_opts='{"1":{"flow":"strash; resyn2; &get -n; &dch -f; &nf {D}; &put","delay":"2"},
                             "4":{"adder":"cla","block_size":4}}'
```

Keys are color ids (the region `<mod>__c<N>` suffix). Unset fields inherit the
global options. Two sources, later wins: a `"region_opts"` member embedded in
the source graph's `coloring_info` JSON (the Pyrope block-attribute channel),
then the CLI JSON above. Unknown option names, non-integer color
keys, or malformed values are **hard errors** — a mistyped hint never silently
no-ops. Each application is logged
(`region '…': color N options override applied (…)`); a region whose
overridden flow fails to produce a mapped netlist fails with the region's name
in the diagnostic while other regions still map.

> Known limitation: `adder=cla` with the auto block width on a wide `mult`
> produces an AIG that ABC's default `&dch` step aborts on (an ABC-internal
> failure that exits without a diagnostic). Set `adder=rca` or `cska`
> explicitly, or a small `block_size`, for multiplier-heavy designs: the
> default `auto` trials `cla` at the auto block width on any region holding a
> `mult` (the ware trials in `pass/synth/region_driver.cpp`).

### The `flow` string and abc.rc scripts

`flow` is handed verbatim to ABC's `Cmd_CommandExecute`, one `;`-separated
command at a time. Both the classic AIG commands (`balance`, `rewrite`,
`refactor`, `resub`, `strash`, `fraig`, `dch`, `if`, `mfs`) and the GIA `&`-space
commands (`&get`/`&put`, `&dch`, `&fraig`, `&if`, `&nf`, `&deepsyn`, `&resub`,
`&mfs`) work as-is.

LiveHD drives ABC through the library entry (`Abc_Start`), which — unlike the
`abc` binary — never sources `abc.rc`, so its **named synthesis scripts are not
present by default**. The pass therefore installs the standard `abc.rc` scripts
as aliases at startup (`abc_backend.cpp`, `kAbcAliases`), so a script name can be
used directly in `flow`:

- short building blocks: `b rw rwz rf rfz rs rsz st f dret`
- AIG opt scripts: `resyn resyn2 resyn2a resyn3 compress compress2 choice choice2`
- resub scripts: `resyn2rs compress2rs src_rw src_rs src_rws`
- GIA scripts: `&dc3 &dc4`

A custom `flow` replaces the whole built-in string, so it must still end with a
technology-mapping step (`&nf {D}`) for the read-back to find cells, e.g.
`--set pass.abc.flow="strash; resyn2; &get -n; &dch -f; &nf {D}; &put"`. Run
`lhd describe pass.abc.flow` for the in-tool cheat-sheet + the upstream `abc.rc`
link. Keep `kAbcAliases` and that help text in sync.

## QoR read-back

`regions[].logic_depth` reports integer mapped-gate levels from ABC, independent
of the timing library and delay target. State and region boundaries cut paths;
the count is taken before read-back aliases identity buffers. The summary's
`total.max_region_depth` is the maximum over instantiated regions, not a
whole-design path across partitions. Both fields survive incremental cache
reuse and appear in the pretty report (`--stats` adds the per-region rows).

After each region's flow, while ABC still holds the mapped *logic* network, the
pass reads back the region's **gates / Liberty area / critical delay**
(`Abc_NtkDelayTrace` over the unit-delay GENLIB — logic depth, the same
estimate ABC's `print_stats` shows after mapping; with a `delay` target and an
NLDM Liberty, see above, the delay/area are instead the SCL `stime` numbers in
picoseconds, the same timer the budget ladder judged by)
plus the **worst-arrival region output**, which stays the `Abc_NtkDelayTrace`
worst output, source-attributed to `file:line` through the output driver's
`srcid`. One line
per region goes to the step log, a `pass.abc qor:` summary follows the region
loop, and with `qor=FILE` the whole thing is written as JSON:

```json
{"schema_version":1, "top":…, "library":…, "register":…, "delay_target":…,
 "total":{"regions":N,"input_nodes":IN,"input_ge":IGE,
          "gates":G,"area":A,"max_delay":D,
          "area_candidate_won":n,"delay_candidate_won":m,
          "critical_region":…, "critical_output":…, "critical_src":"file:line"},
 "regions":[{"module":…,"color":C,"input_nodes":in,"input_ge":ige,
             "gates":g,"area":a,"delay":d,"resynth":0|1,
             "budget":ps,"candidate":"area"|"delay",
             "delay_flow":{"delay":d1,"area":a1},"area_flow":{"delay":d2,"area":a2},
             "critical_output":…, "critical_src":…}, …]}
```

`budget`/`candidate`/`delay_flow`/`area_flow` are the mapping objective's
decision record (see "A budget is a budget in BOTH directions"): the region's
ps budget, which mapping it kept, and what each looked like to the SCL timer
when the choice was made. They are diagnostic only — absent on a cache hit and
on any region where no comparison ran — and `area_candidate_won` /
`delay_candidate_won` in `total` count the decisions, so "the candidate never
qualifies here" and "it qualifies and loses" are distinguishable without
reading every row.

`lhd pass abc --workdir W` defaults `qor` to `W/qor.json` and embeds the file
as the result envelope's `"qor"` member, so an agent loop reads its score
straight from `--result-json`. **Per-region numbers only**: the delay is ABC's
mapped estimate inside one region — paths crossing region or blackbox
boundaries are invisible here (`pass.opentimer` is the whole-design scorer).
A region whose flow fails contributes no row; a `delay` below 0 (or absent in
the JSON) means the mapped network exposed no delay data.

`--stats` keeps the aggregate/worst-path report and additionally renders every
`regions[]` object as one pretty line. A cold/full synthesis marks every row
`resynth=1`; an incremental run still reports every color, marking cache hits
`resynth=0` and only rebuilt misses `resynth=1`. JSON diagnostic output keeps
one object per color in the same `regions` array.

## Source-map carry-through

ABC's `strash`/`dch` destroy per-node provenance, so after mapping each gate is
re-attributed to the **original output cone** it feeds: each output port's driver
`srcid` is re-minted into the body locator (`import_from`), and one shared
backward traversal stamps each gate `Sub` from the lowest-index output cone that
reaches it (a stable primary anchor for gates shared by several outputs). The
output `Concat` glue carries the port srcid too. The
emitted netlist therefore points back to the pre-ABC RTL (verify with `cgen --set
cgen.srcmap=1`). Attribution is per-cone, not per-gate — ABC's optimization is
lossy, so exact gate lineage is unrecoverable.

## Incremental reuse (`pass/synth/region_cache.cpp`)

The oracle loop — edit a little RTL, resynthesize, compare QoR — changes a handful
of regions per iteration; the rest map to the *same* netlist. `--workdir W` turns
on a persistent per-region cache (under `W/abc_cache`) that skips ABC for any
region whose pre-ABC logic is unchanged (the one shared switch is
`--set lhd.incremental=false`; there is no per-pass cache flag). The cache is a **speedup, never an oracle
of record**: a miss only costs an ABC run, and every reuse is gated by an *exact*
structural compare (not a digest whose collision would miscompile). Regions
correspond by **module name**, and are stitched into the fresh wrapper by
**declared port name** (the partitioner emits content-stable, nid-free names).
Installing a cached body copies its numeric pin table, so same-name reuse also
requires identical name-to-port-ID bindings. If an edit reorders those IDs, the
entry misses and remaps; named structural equality alone cannot authorize the
copy. Cross-name discovery uses exact comparison with numeric IO identities.

```
Algorithm INCREMENTAL-ABC(design D, cell library L, persistent cache C)
  salt ← hash(L, seq/mem mode, recipe schema)      # global inputs the per-region compare can't see
  if C.salt ≠ salt: C ← ∅                           # a library/mode change invalidates the whole cache

  R ← PARTITION(D)                                  # one module per color region, children before parents
  for each region r ∈ R:                            # children-first, so a parent's child defs already exist
      r.pre  ← BUILD-PRE-BODY(r)                     # r's pre-ABC logic (same construction as the cold path)
      recipe ← RESOLVE-RECIPE(r, L)                  # the exact ABC script this region would run
      if r.name ∈ C  and  C[r.name].recipe = recipe  and  EQUIVALENT(C[r.name].pre, r.pre):
          netlist[r] ← C[r.name].mapped             # HIT — reuse the cached netlist in place; ABC never runs
      else:
          netlist[r] ← ABC-MAP(r, L, recipe)        # MISS — translate lgraph→ABC, optimize+map, read back
          C[r.name] ← ⟨recipe, r.pre, netlist[r], ports⟩     # store for the next run
  SAVE(C)
  return netlist

# "Is the fresh region logic identical to the cached one?"  Name-anchored and EXACT.
function EQUIVALENT(a, b)
  if STRUCT-IDENTICAL(a, b):   return true          # fast: one joint forward-signing pass
  if TRAVERSE-BIJECTION(a, b): return true          # exact fallback for genuine combinational loops
  return false

# Fast path. State cells and submodules are CUT POINTS, seeded across sides by hierarchical
# name; sign every node forward from its inputs to a fixpoint. Identical iff the node sets are
# in bijection AND every compare point (graph output, cut input) folds equal on both sides.
# Inconclusive when a real combinational loop stalls the signing.
function STRUCT-IDENTICAL(a, b) → {yes | no | inconclusive-cycle}

# Exact path. Build a real node bijection: pair the named sources (graph inputs, cut outputs,
# constants), walk both graphs in lockstep pairing each matched signal's consumers, then VERIFY
# every node is paired 1:1 and every edge maps consistently under the pairing. A traversal
# bijection cannot false-positive like a hash, so it decides the cyclic regions signing can't.
function TRAVERSE-BIJECTION(a, b) → {yes | no}
```

Boundary-change propagation is automatic and needs no invalidation logic: edit a
region and its `r.pre` differs → it misses and re-maps; a neighbor sharing the
changed boundary net also sees a different `r.pre` → it misses too; an
internals-only edit leaves every neighbor's boundary (hence `r.pre`) unchanged, so
only the edited region re-maps.

**Boundary naming (Proposal 2, canonical + reproducible).** Reuse stitches by port
name, so the names must be reproducible across recompiles. A boundary INPUT is
named by a **bidirectional** content signature — its *producer* cone (backward,
`cone_sig`) combined with its *consumer* cone (forward, `fwd_cone_sig`: how the
signal is used downstream, incl. the packed-state bit masks that pick a lane). Two
inputs collide only when they are structurally indistinguishable in BOTH
directions — a genuine boundary **automorphism** (truly replicated lanes). Such a
region is marked **reuse-ineligible** and always re-maps: `EQUIVALENT` cannot guard
it, because a true automorphism swaps inputs *and* outputs together, so the
name-anchored compare passes even when an arbitrary per-run tiebreak bound the
lanes' ports the opposite way, and the by-name stitch would wire the wrong nets
(observed as an LEC refutation before the input signature was made bidirectional).
The consumer cone dissolves the *false* ties — two lanes fed by identical logic but
used differently (e.g. writing different bits of one conflict-matrix flop) now get
distinct, reproducible names, so they become eligible and reuse soundly. Only the
genuinely-symmetric residue stays refused (a swap there is a real equivalence, so
refusing is merely conservative). Every eligible region goes through `EQUIVALENT`,
which reuses it when the reproducible naming matches and misses otherwise — never a
false reuse.

## Status

Combinational mapping (`register=false`) is complete and LEC-verified
(`//lhd/tests:lhd_abc_test`), with source-map carry-through (above) and the
selectable `sum`/comparator bit-blast (`//lhd/tests:lhd_abc_arith_test`).
Sequential mapping (`register=true`) — flops↔latches with name preservation +
single-root remap, and memory/`Sub` blackbox boundaries — is complete and
LEC-verified (`//lhd/tests:lhd_abc_seq_test`: flops, memory in every mode, and
a 3-level hierarchy) and is the default (`register=true`). The memory bit-blast
(`memory=true`, or `auto` above its thresholds) covers constant-address ports, per-lane
muxes, const/const forwarding and `read_all` are LEC-verified by
`//lhd/tests:lhd_abc_memlower_test` (a 32x8 constant-index multi-writer tile
through slang, proven with both lgyosys and cvc5, plus a gate-count guard) and
the write-priority case of `//lhd/tests:mem_ordering_test`. The `mult`/`shl`/`sra` bit-blasts
(array multiplier, constant + runtime barrel shifters) are LEC-verified by the
arith fixture. `div` (and `mod`, which lowers through `div`) stays blackboxed.
QoR read-back (gates/area/delay + `qor.json`, above) is in. Not yet
implemented: per-region `flow` overrides.


Synthesis partitions come from `pass.color synth`, whose default mode is
`cones`: one backward cone per register `din`/`enable`, merged under a 30,000
predicted-AIG-gate threshold (`pass.color.synth.max_gate`). `--set
pass.color.synth.mode=synth` (or `pipe`) instead propagates one id forward and
reshapes with the 500–5,000 GE size window
(`pass.color.synth.min_ge`/`pass.color.synth.max_ge`), which `cones` ignores.
Under `lhd synth --set synth.mapper=abc` the ABC color profile also cuts at every
`pass.color.synth.stop_*` operator (mux/arith/cmp/shift), keeping ABC regions
small; `synth.mapper=usyn` turns those cuts off. `max_gate` is a soft target:
a color under `pass.color.synth.min_color_nodes` (default 12) nodes that is also
light (at most `max_gate`/64 predicted) joins the color it overlaps most, past
`max_gate` if need be. Dead combinational logic -- typically a Hotmux nobody
reads, which compile keeps for its `unique if` obligation -- shapes no color
and is deleted from pass.abc's private copy before satopt and mapping (on
minion: 32k dead nodes, 17,540 colors down to about 1,400, and the select proof
went from 3.7M candidates to 8k). These
smaller regions target incremental mapping within the 16 GiB per-color budget. Indivisible nodes and estimation
errors can exceed the partition target. The process memory budget is capped
at physical RAM minus max(2 GiB, 25%); an environment override can lower this
ceiling but cannot raise it. The macOS address-space backstop includes allocator
headroom, so physical-footprint admission remains a separate check.

### Automatic ware selection

`color.ware_arith`, `color.ware_cmp`, and `color.ware_shift` default to true.
They preserve large adders (>8 result bits), multipliers/dividers, wide LT/GT
comparisons (>8 operand bits), and runtime SHL/SRA shifters (>8 result bits)
as separate optimizable modules. Constant shifts remain wiring. Each control
is independent of its `color.stop_*` counterpart: stopping a color does not
require a ware module, and a ware module is preserved even with stopping off.
The color pass persists the choices for a later standalone `pass abc` invocation.

Ware definitions use native LGraph operators and GraphIO port declarations.
Each input and output has its own width and signedness; Sum retains every
positive/negative operand and output. Constants are specialized into the body.
Equal realizations within a section share a definition. Finite output slices
bound the requested result width; a right shifter retains its full input width.
Shift counts retain all their bits, so an oversized count produces zero or sign
fill instead of wrapping to a smaller count.
The Sum builder compresses three operand rows at a time without propagating
carry, then uses the selected adder for the final addition.

`--set synth.adder=brent` selects a Brent-Kung sparse parallel-prefix
adder, including non-power-of-two widths and incoming/outgoing carry. It is an
explicit alternative to `rca`, `cska`, `cla`, and `prefix`; the `auto` default
and its candidate set are unchanged. For a fixed arithmetic comparison, also
pin `synth.multiplier=tdm` and `synth.barrel=log` so those operators
do not trigger automatic implementation trials.

`--set synth.multiplier=tdm` (the older spelling `sn` is still accepted) selects the three-greedy column compressor, the construction ABC's SN frontend also uses:
unsigned partial products or signed Baugh-Wooley encoding at native operand
widths, a depth-ordered column full-adder compressor, and one final selected
adder. Mixed operands add a zero sign guard to the unsigned operand. The
seven-AND full-adder and scheduling follow ABC's `snBlast.h` / WLC algorithm.
Select `adder=brent` to match SN's final adder. The compiler default and auto
multiplier candidates remain unchanged; `array`, `tree`, and `csa` remain
available. Use `--set synth.multiplier=dadda` for [parallel reduction and accumulation](../../synth/bsyn/README.md#timing-driven-multiplier-selection). An explicit `tdm` choice performs no multiplier trials. `x*x` with `tdm` uses a squarer that places each symmetric partial product once.

After baseline mapping and boundary sizing, the enabled ware families compare
alternative implementations of adders/comparisons, multipliers, and runtime barrel shifters.
Arithmetic can remain inlined: its containing color is the trial unit. Explicit
global or per-color `adder`, `block_size`, `multiplier`, and `barrel` selectors
are authoritative. An explicit multiplier also fixes its internal adder.

With `synth.delay` set to a positive timing target in ps, trials use Liberty NLDM
timing across the stitched occurrence hierarchy. Region ports are wiring in the
temporary timing network, so actual mapped fanout crosses color boundaries.
State inputs and outputs cut timing paths. Primary outputs use `io_load`; state
and opaque boundaries use a typical pin load and the configured stand-in input
driver. This is a pre-layout combinational timing estimate; final STA still
checks the selected design and its clock constraints.

Colors on violating paths are eligible. If the target is already met, colors on
the worst paths remain eligible for speed improvement. The fastest measured
candidate wins, even if it is larger. Sorted endpoint delays break ties between
multiple critical paths; mapped area breaks timing ties. If no candidate meets
the target, the fastest measured design is retained and the log reports the
miss. Without a timing target, every eligible color is searched for lower mapped
area, including colors outside the longest path. Area counts every occurrence
of a shared definition.

Trials re-lower the original operators, run ABC, and score the assembled design.
Rejected trials restore the preceding body and QoR row. A color is visited once;
the search is greedy across colors rather than an exhaustive whole-design
combination search. Within a color, the selector combinations are enumerated (at most three
adders times two multipliers times two barrel orders), so trying one operator
does not miss a better combination with another. Reports expose
`ware_trials` and `ware_selected`; logs record the objective, delay, area, and
each acceptance decision.

`--set color.ware_arith=false`, `color.ware_cmp=false`, and
`color.ware_shift=false` disable extraction and automatic trials for their
respective families. The former global `abc.ware` option has been removed.
Explicit architecture selectors still map through ABC. Pyrope section `ware`
and `synth.region_opts` remain section-specific trial permissions.
`large_ge` bounds trial admission, and
the scorer honors the ABC memory budget. Incomplete combinational models,
cycles, or unavailable Liberty timing retain the baseline with a diagnostic.
Multiplier `tree` is a balanced sum of partial products, not a carry-save
Wallace/Dadda implementation.

The persistent region cache stores the independent baseline before trials,
including width-specialized ware definitions flattened inside their boundary.
Extracted ware candidates are cached separately under `abc_cache/ware/`, with
architecture, source structure, recipe, Liberty, and mapper identity checked
before reuse. `lhd.incremental=false` disables both baseline and candidate reuse.
Winners depend on the surrounding design, so a warm run re-scores every eligible
candidate against current stitched timing/area. Inlined-region trials are rebuilt.
A context-dependent winning decision is never reused as a local cache entry.

### Pyrope section ware and timing attributes

A synthesis section accepts `ware=true|false` and `delay=<integer ps>` alongside
its existing `abc='<flow>'` and `color=…` attributes:

```pyrope
mod compare(a:U64, b:U64) -> (y:U1@[0]) {
  {::[color=2, ware=true, delay=500]
    y = a < b
  }
}
```

`ware=false` disables implementation trials for that section. `delay=500`
requests a 500 ps mapping budget and timing-based ware selection. `delay=0`
clears inherited timing and selects area. The timing scorer considers stitched
paths through the section, including logic outside its boundaries; this is not
a clock declaration or a new pipeline stage. In a design with timing targets,
area trials also preserve the existing stitched timing of other sections.

Global ABC options supply defaults. Section attributes override those defaults;
explicit `synth.region_opts` entries override section attributes. For example,
`--set synth.region_opts='{"2":{"ware":false}}'` disables the source example's
search. Source attributes are preloaded before ABC chooses its Liberty timing
model, so a source-only target has the same NLDM mapping behavior as an
equivalent CLI target. Conflicting ware/delay settings on the same color and
malformed attribute values are errors.

The live `lhd_block_attr_test` compares both channels, ware on/off, timing/area,
warm replay, and mapped equivalence using `abc_ware_attr.prp`.
