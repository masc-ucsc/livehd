# SSyn

SSyn is an opt-in AIG mapper with SAT search on small, single-color
combinational windows. BSYN remains the default. To optimize an existing mapped Verilog netlist,
also pass `--set synth.input_mapped=true --set compile.slang.liberty_cells=true`.

```sh
bazel build -c opt //lhd //tech/lhdfake2n:base
case=synth/qor/revmap/34_bigger_xnor4_mux4_and2
bazel-bin/lhd/lhd synth "$case.prp" --top top --set synth.mapper=ssyn \
  --set synth.liberty=bazel-bin/tech/lhdfake2n/base/cells.lib \
  --set synth.sdc="$case.sdc" --workdir /tmp/ssyn34 \
  --emit verilog:/tmp/ssyn34.v --result-json /tmp/ssyn34.json
```

For a short diagnostic on cases 14 and 34, add
`--set synth.ssyn.search=guarded --set synth.ssyn.windows=1`.
This limits the search to one window and omits free wiring and path
refinement. Execution time depends on the library, machine and input.

Search requires native tmap, Liberty, SDC and the fast timer. Backward
search and placed DEF input are unsupported. All options below have the
prefix `synth.ssyn.`. They participate in the synthesis restart manifest.

| Option | Default | Meaning |
| --- | ---: | --- |
| `choices` | true | Cover the original operators and the optimized AIG together. False covers the AIG alone. RTL input only. |
| `remap` | 1 | Rounds that map the regions on failing paths again with their measured input arrivals. Zero skips them. RTL input only. |
| `windows` | 512 | Maximum windows per design, counting revisits. Zero preserves the native USyn comparison control. |
| `slots` | 8 | One gate per SAT slot, 1 through 32. A two-output gate uses one slot. |
| `inputs` | 10 | Distinct boundary input signals, 1 through 32. |
| `proposals` | 200000 | Maximum single-function input bindings enumerated per window. Zero skips decomposition. |
| `conflicts` | 20000 | Conflict allowance per window, up to 2147483647. Zero disables search. |
| `calls` | 4096 | Incremental trials and full rebinds per design. Zero disables search. Allow at least two calls for a ranked edit. |
| `search` | depth | `fixed`, `free`, `guarded`, `staged`, `depth` or `depth_drive`. |
| `cones` | true | Start at low-slack outputs and split at shared logic. |
| `virtual_buffers` | false | Time data trees during SAT and defer their construction. RTL input only. |

## From RTL to the first mapping

1. The shared region driver takes the direct path used by BSYN. It imports
   and balances each region, expands XORs into ANDs and complemented edges,
   then sweeps, balances, rewrites, resubstitutes and balances again.
   This stage preserves primary outputs and register inputs. It chooses
   no technology cuts or cells and runs no USyn endpoint search.
2. By default the shared mapper covers one graph that keeps the original
   operators beside the optimized AIG as structural choices, so it can
   pick an XOR or a shallower form where that pays. With
   `synth.ssyn.choices=false`, `aig.cpp` selects cuts on the optimized
   graph alone. For each node the
   shared enumerator merges the fanin cuts and SSyn ranks the resulting
   supports by match availability in either polarity, depth and area flow
   (unit cost divided among readers). It keeps the fanin pair plus up to
   `pass.usyn.tmap_cut_limit` alternatives. The shared binder chooses
   phases, cells and pins on these cuts. Area rounds reuse the same cuts.
   Post-cover cleanup follows `synth.tmap_peephole`. The default maps
   once per region. Explicit generator choices and
   `synth.covers=full` still apply.
3. `remap.cpp` times the sized design. The first cover assumed that all
   inputs of a region arrive together. Regions on failing paths are mapped
   again with the measured arrival of their late inputs and a delay target
   of 80% of the clock period, both counted from the clock edge. A target
   counted from the region inputs would leave almost no output with slack,
   and no area recovery.
   All other regions are reused. The new design replaces
   the old one if it adds no violation and lowers the objective below.
4. SAT can change wiring and cells within each window. By default it
   follows fanout repair and sizing. Mapped input enters here directly.

`--bench` reports region preparation and binding together as
`synth.ssyn.aig` and timed SAT search as `synth.ssyn`. Use
`-d backseed-aig,backseed-time,ssyn-aig` for per-region optimization
counts and times. Region times overlap across workers. The pass name
in the recipe remains `pass.usyn`. Set `synth.ssyn.calls=0` and
`synth.ssyn.remap=0` to time the AIG mapping alone. Set `synth.ssyn.windows=0` to reproduce the
original USyn control instead.

## Timing and sharing experiment

The window and timing-call limits apply across all colors. For a quick pass
on a large design use `synth.ssyn.slots=6` and `synth.ssyn.conflicts=1000`.

The cone selector counts distinct downstream boundary sinks per gate,
saturating at four. Reconvergent paths to one sink count once. Small
connected components can fit in a single multi-output window. Two
private cones with the same boundary nets can also share a window when
the library has a two-output cell of that input width. SAT checks both
assignments of the outputs to the cell's pins. For larger
components it walks back from the lowest-slack root, prioritizing the
lowest-slack predecessor. A gate whose consumers are all inside can
always join, subject to size and legality checks. For gates still used
outside, stop at two sinks. Within 10% of the clock period of worst
slack the threshold rises to three and within 5% to four. With multiple
clocks only roots at worst slack receive the higher threshold.

Each cut becomes a candidate root. All escaping signals remain outputs,
so SAT can replicate logic for one branch while preserving the others.
The full-design objective charges the extra area. Unrelated unary chains
and single cells are skipped. After a batch, already searched cells
stay outside later windows. Newly inserted cells can be revisited if
the design still fails setup. The solver gets at most two extra slots
over the current cell count, subject to `slots`. The three sharing tiers
use one quarter, one half and all of `conflicts`, respectively.

With `synth.ssyn.virtual_buffers=true` SAT runs before the buffer trees
exist. Building and sizing the trees afterwards can move the timing more
than the search did, so by default SAT works on the built trees.

Virtual buffers require fast timing, post-mapping trees and
`synth.fanout.max` of at least two. SAT excludes identity buffers. The
timer charges tree load, delay and area and checks the updated fanout.
A driver already timed as a tree gets one repair level in the depth
sweep, including when the tree has removed a load violation.
For synthesis alone, `pass.tmap.realize` builds and sizes the final
trees once after `synth.ssyn`. If the timer planned no trees, SSyn
skips optional load isolation on direct nets. Required fanout and
electrical repairs still run. Placement can take over realization.
To measure search without realization, add
`--set synth.place.virtual_buffers.realize=false`. This leaves a flat
data netlist. Its cell area excludes modeled trees. Compare
`qor.ssyn.before` and `after` for estimated tree-inclusive scores and
use the realized run's `qor.sta` for final comparisons.

## What is searched

* `window.cpp` orders the boundary signals and collects every escaping
  output. The timing graph detects paths that leave the window and return,
  including paths through module ports. Editing a definition affects all
  occurrences. Arrival, slew and output load use maxima, required time
  uses the minimum and full timing charges every occurrence. Extraction
  stops at colors, state, control nets and protected instances.
* `logic.cpp` indexes Liberty truth functions and their strengths.
  `encode.cpp` selects cells, connections, and output drivers together.
  Numbered slots remove cycles. Pin symmetry comes from both output
  functions. The default assumptions bound depth to at most one level
  beyond the incumbent (at least two when space permits), gate area to
  1.5 times its area, and internal fanout to the configured cap when
  enabled. Costs round down to 128 units across the area budget. The
  decoder checks exact minimum-strength area before sizing.
* `--set synth.ssyn.search=depth` runs the staged search with progressively
  looser maximum depths. The first cap is the longest path ignoring
  noninverting buffers. The last counts every mapped cell plus one expected
  buffer on each driver that exceeds its Liberty maximum capacitance.
  The setup load includes sink pins, output loads and modeled wires.
  Each path and occurrence is counted separately before taking the maximum.
  A single overloaded port can therefore add a level even at fanout one.
  The allowance permits restructuring or a stronger driver. It does not
  insert a buffer or waive the final electrical checks.
* `depth_drive` starts one level above the buffer-free depth. Its final cap
  is the greater of the repair estimate and the mapped depth plus one.
  When that cap is exactly one above the mapped depth, only buffers and
  inverters can occupy the extra level. All caps are limited by `slots`.
  Both modes share the window's conflict budget across caps, reuse the
  solver and refine at the final cap. Timing ranks candidates across caps.
* Begin with zero, ones and one-hot rows. A candidate has to match all
  outputs for every assignment. Up to 12 inputs, simulate exhaustively
  and add mismatching rows. Above that, a separate SAT miter either
  proves equivalence or supplies a counterexample. An inconclusive
  result cannot authorize an edit.
* `fixed.cpp` expands the live cell functions into a structurally hashed
  AND/inverter graph using Shannon decomposition. The fixed control
  takes greedy cuts of at most four leaves before SAT chooses cells.
  This tests one cut policy. It does not enumerate every possible cover.
  Free mode skips proposals. Guarded mode uses only proposed source sets.
* `propose.cpp` tries forcing literals, observable rows, shared parity
  and select splits up to eight inputs. It also proposes paired outputs,
  the incumbent wiring, isolated copies and buffered loads. Each group
  has its own assumption. `solve.cpp` first fixes the groups, then
  opens internal edges while keeping the direct inputs. Staged mode
  reserves at least a quarter of the conflict allowance for free search.
  After timing it reopens individual gates along the estimated critical
  path of the best local trial. Learned clauses and counterexamples
  survive these changes. The SAT bridge returns a verdict, so the
  budget charges the full requested allowance even for early returns.
  The 30-second per-call deadline is a hang guard.
* `trial.cpp` accumulates branch loads and makes two sizing sweeps over
  strengths and symmetric pin swaps. It estimates the path from trial
  arrivals and the original output requirements. This is a heuristic.
  Reversible setup trials rank the edits. Constant drivers require
  a full bind because the incremental graph has no driver pin for them.
* `ssyn.cpp` works in epochs. An epoch binds the design to the timer once.
  Disjoint windows are solved in parallel in fixed batches and timed in
  deterministic order. The best legal trial of a window stays in the timing
  engine, so the next batch sees the new slacks without another bind.
  Equal ordered truth tables allow joint trials. New nets take over the
  virtual tree policy of the net they replace. At the end of the epoch, all
  edits are installed on one private graph copy and timed in full. If that
  fails, shorter prefixes are tried. A design whose edits all hold costs
  one full check, whatever its size.

For a single clock, the objective is whole-design area times
`(period_ps - worst_setup_slack_ps)^2`, even when setup fails. The mean
slack of the endpoints that failed at the start is added to the delay, so
an edit on one of several tied paths already counts. For
multiple clocks or an undefined delay, prefer higher worst slack, then
less area. Full acceptance checks loops, fanout, electrical limits,
endpoint coverage, hold floors and passing setup endpoints against both
the original and current netlists. Violations present at the start may
stay but not grow. A rejected trial never edits the
published design.

## Reports and checks

`qor.ssyn` contains counts and limits, the before/after scores, accepted
stages, and full trial scores. `search` contains one row per window.
Cone rows include `root`, `members`, `slack_ps`, `sharing_limit` and
the effective `slots` and `conflicts`. `shared` counts non-root cells
with an escaping value. It does not count copies created by SAT.
`depth`, `logic_depth` and `repair_depth` give mapped, buffer-free and
estimated repaired depth. `models_by_depth` counts unique verified candidates
before refinement at consecutive caps starting at `first_depth`.
`first_ms` includes proposal generation and verification and is zero if
there was no model. `sat_ms` counts solver calls including miter checks.
`search_ms` includes construction and verification and excludes ranking.
`timed` counts incremental attempts. `rejected` counts failed proposal
assumptions. `limited` includes exhausted allowances or an inconclusive
miter. Only `bounded_unsat` records infeasibility within the encoded bounds.
A fixed mode window may have `no_cover` before any solve.
`trials` lists the full checks with the number of `edits` in each. The
recipe has one `synth.ssyn.remap` line per remap round.

```sh
bazel test -c opt --config=all //synth/ssyn:solve_test //synth/qor:ssyn_smoke
bazel test -c opt --config=all --config=qor //synth/qor:all
bazel query 'somepath(//synth/ssyn:all, //synth/bsyn:all) + somepath(//synth/bsyn:bsyn, //synth/ssyn:all)'
```

The two mapper libraries are independent. The existing BSYN black-box
tests run the combined `//lhd` executable, so an all-targets query in
that direction reaches SSyn through the CLI. The SSyn CLI test lives
beside the reverse-mapping checks. The optional QoR tests prove each
emitted SSyn netlist against the source before checking the unchanged
reference threshold.

## Origin and scope

The timer, endpoint naming and guards adapt `synth/bsyn/backtiming`
at LiveHD revision `95a2bb5c74be4ff8dc3d4d2755183cc3832f6fd7`.
The trial, install, sizing and grouping algorithms draw on `backtrial`,
`backedit`, `backpath` and `backrequest` at the same revision. The
region walk and port arrivals of `remap.cpp` adapt its `Cover_search`. Port
later fixes by hand. SSyn uses the shared timing, fanout, technology and
SAT layers directly. The native provider reuses BSYN’s graph preparation
without creating backward bindings or running backward search. SSyn has
no cross-color edits, placement feedback or persistent SAT structure cache.
