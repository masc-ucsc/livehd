# Physical ware generators

Use a native mapper and a Liberty file. The default `synth.ware.direct=auto` lets
timing select the circuit in a synthesis-only run. `synth.ware.direct=false` keeps
the generic flow. BSYN searches per block:

```sh
bazel-bin/lhd/lhd synth design.v --top top --workdir W --stats \
  --set synth.mapper=bsyn --set synth.liberty=cells.lib --set synth.sdc=top.sdc \
  -d ware-direct
```

For native USYN use `--set synth.mapper=usyn --set pass.usyn.tmap=native`.
The ABC adapter does not dispatch these generators.

* **auto** chooses a recipe per block with the whole-design cover timer (BSYN).
  The generic design and the ordinary covers run first. The search then starts
  with every adder and product at its smallest recipe. Each round moves only the
  blocks with negative slack one step up: `ripple`, `carry4`, `carry1`, and
  finally `logic`, which returns the operation to the mapper. Register files get
  one trial on the best plan: their smallest circuit when the design meets its
  constraints, else their fastest. At most six rounds run, within the cover budget.
  Every plan is timed as a whole design, so a fast block whose area or load
  hurts other paths does not win by itself. When the generic design already
  meets its constraints, the smallest plan that still meets them wins.
  This requires synthesis without placement and enabled covers. USYN without
  the cover timer tries one whole-design cover with the smallest recipes.
* **smallest** and **fastest** bind every eligible block with that circuit,
  including during placement. For an operator `smallest` is `ripple` and
  `fastest` is `carry1`. A register file has one circuit today, so both build
  it (see [2w-ware](../../todo/livehd/2w-ware.html)). `pass.usyn.ware_plan` still
  overrides single blocks. Use `--set synth.covers=false` to isolate this
  binding. For a direct BSYN comparison also use
  `--set synth.backsynth.rounds=0`. Explicit arithmetic choices take
  precedence. A request for a BSYN seed proof uses the normal proof-producing
  path. Use LEC to verify the emitted direct netlist. The old value `true` is
  refused: use `smallest`.
* **false** keeps the generic mapping for every block without its own attribute.
* **::[synth.ware.direct=auto|false|smallest|fastest]** sets the same choice
  for one block: an addition, a product or a memory (in Verilog,
  `(* \synth.ware.direct = "fastest" *) reg [31:0] rf [0:31];`). A module or
  block attribute applies to every such operation inside it. The attribute wins
  over the option, over every plan of the `auto` search and over the
  operation's other source attributes. `false` keeps the block generic.
* **synth.ware.seed** defaults to true. Set it to false to measure the same
  generated design with the ordinary initial placement. On a fresh cell placement
  the placer can apply relative positions after the quadratic seed. A supplied
  start map, restart, previous placement or fixed cell takes precedence.
  `-d ware-seed` reports how many occurrence groups it initialized.
* **pass.usyn.ware_plan** sets recipes by hand, as `key=recipe,...`, with recipes
  `smallest`, `fastest`, `ripple`, `carryN` and `logic`. The key is
  an instance name such as `_g_mult_0`, `@module` for an operation that is a
  whole module, `memory` for all register files, or `*` for the rest.
  `*=carry4` measures one recipe everywhere.
* **synth.wire_spread** defaults to false. It changes the length estimate of
  every unplaced net with several sinks, generated or not. See
  [wire length](measurements.md#wire-length-before-placement).
* **synth.memory** still determines which memories become flops. Use
  `--set synth.memory=flops` to request that realization for the comparison.
  An operation the generator accepts gets a module of its own when it sits in
  a larger region. A standalone operation is bound in place.

## Instance names

A generated cell is named `_g_<role>_r<row>_c<column>_<serial>`, for example
`_g_csa_r3_c17_42`. Roles are `pp` (partial product), `csa` (compression),
`cpa` (carry chain), `cla` (lookahead), `dec` (decoder), `hold` (storage
feedback) and `rd<port>` (read path). An operation inside a larger module is an
instance `_g_add_<n>` or `_g_mult_<n>`, so the path of a cell names its block.
Operations keep their number under every plan. Storage bits keep
`_mem[row][bit]`, which equivalence checking pairs by name. Names survive
Verilog and DEF, where attributes do not. [identity.hpp](identity.hpp) writes
and parses them. The cover search uses them to find the slack of each block.
The sizer does not read them yet.

## How to extend the generator

1. [Generator](generator.hpp) operates on the private synthesis copy.
   `extract` uses the existing ware specializer to share eligible arithmetic
   definitions and preserve the typed boundary. USYN calls `defer` to carry
   those operations through its logical graph. BSYN can consume them directly.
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
   direct and generic runs. Per-occurrence measurement replay remains open.
3. Each cell carries a logical row and column in `attrs::ware_slot`.
   [Layout](layout.hpp) packs co-located cells, aligns columns across rows
   using actual master dimensions and reflects each occurrence to agree
   with its starting coordinates. This creates no fence or fixed cell.
4. Add an end-to-end case to [generator_smoke.py](generator_smoke.py) and
   compare timing on the same RTL. The [RTL directory](rtl/) also contains
   the original Verilog models. The old `ware/rtl` path is a compatibility
   symlink for runfiles and existing consumers.

### Supported circuits

* Two equal-width unsigned operands with a full sum including carry. An HA
  starts the chain. Subsequent FAs share their sum and carry logic. `carryN`
  cuts the chain into groups of N bits and takes each group's carry from a
  prefix tree of NAND, NOR, AOI21 and OAI21 cells in alternating phases. A
  library without one of the four falls back to `ripple`.
* Two unsigned operands with a full product. Partial products feed stages that
  reduce the columns to 6, 4, 3 and 2 bits, followed by the same carry chain
  and its recipes.
  Both arithmetic paths require widths of at least two and both paired
  functions. Signed, truncated and fused arithmetic stay with generic mapping.
* Power-of-two depth, one rising-edge whole-word write and one or more
  always-enabled asynchronous reads of committed state. No forwarding,
  initialization, reset, partial lanes or undefined collision policy. Each
  storage bit has a stable `_mem[row][bit]` identity. A shared write decoder
  drives feedback muxes. Four-way local reads use a two-bit predecode and
  NAND reduction where available. A binary mux tree handles the remaining
  levels. Without a mux cell the binder builds it from NANDs.

## Fast comparison

```sh
bazel test -c opt --config=all //synth/ware:all
python3 synth/ware/compare.py "$LIB" --node 130 --blocks add --widths 4 8 --prove
python3 synth/ware/compare.py "$LIB" --node 130 --mapper usyn --blocks mul rf --prove
```

Supply the process node of the selected library. The script prints paired
generic and direct results. A fallback has its own label. Positive period
change means slower. `--prove` requires a full, unbounded LEC verdict for
each direct arm. Tests use repository fixtures, including synthetic cells
with unfamiliar names, negative phases and a forbidden master.

See [measurements](measurements.md) and the [longer-term proposal](../ware.md).
