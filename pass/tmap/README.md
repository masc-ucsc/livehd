# pass/tmap — the native technology mapper

`pass/tmap` covers a logic network with the combinational cells of a Liberty
library. It is LiveHD code and links no ABC. It also holds the
gate sizing that follows the cover and accepts structural choices from its caller.

[BSYN](../../synth/bsyn/README.md), the default synthesis flow, maps with it and
reuses its match library in the backward search. `synth.mapper=abc` maps with ABC.
The [physical ware generators](../../synth/ware/README.md) share the same
technology catalog and can bind arithmetic and register files before bit blasting.

```
lhd synth design.v --top top --set synth.liberty=cells.lib --workdir W
```

## Opt-in depth recovery

```
lhd synth design.v --top top --workdir W --stats --result-json result.json \
    --set synth.liberty=cells.lib --set synth.sdc=top.sdc \
    --set synth.depth.max=24 \
    --set synth.fanout.max=12 --set synth.fanout.audit=true
```

The flow keeps its ordinary mapping as a control. The following
settings are experimental. The values in the command are examples.

| Setting | Default | Effect |
|---|---:|---|
| `synth.depth.report` | false | Report structural witnesses and setup timing without requesting a mapping change. |
| `synth.depth.max` | 0 | Soft gate target. Count inverters. Count identity buffers only in stage depth. |
| `synth.depth.protect` | false | Protect arrival through recovery even when no depth goal is set. |
| `synth.depth.adaptive_cuts` | false | Widen the priority cut list at critical nodes. |
| `synth.depth.guard_percent` | 2 | Minimum retained positive slack, capped at the original slack, in percent of setup budget. |
| `synth.depth.area_percent` | 1 | Maximum whole-design area increase. |
| `synth.depth.relax` | false | Allow a loss of up to 0.2% of its path delay on a non-worst failing endpoint only with compensating WNS, TNS and worst-ten improvements. |

A depth target or protection enables reporting. Read
`designs[0].logic_depth` in `W/synth/timing.json` and the
`synth.depth.accepted` or `synth.depth.rejected` entry in the result recipe.
Each launch class is counted separately per capture. A structural witness
follows Boolean support. Its `structural_estimate` replays compatible transitions
in a single launch group at the path corner using the computed slews. The
`setup_predecessors` witness follows the actual worst setup path. Missing arcs
leave the structural delay unavailable. A structural path need not be sensitizable. Check `unsupported`, `timing_cells_complete` and
`constraints_complete` before interpreting a slack. Use `-d depth-cover`
on a cold run for per-output stages. The stage breakdown
separates launch arrival, logic, wire and buffer delay along the latest branch.
The `hold` section includes ideal-clock checks and reports null slack when no
endpoints are checked. Its units are ps regardless of Liberty units.
When STA is disabled or another timing engine is selected, read the structural
report directly from `W/synth/depth.json`. The untimed comparison ranks the
longest chain first and reports no setup witness.

The first delay cover fixes the recovery bounds. After fanout repair and sizing,
the driver checks the original and candidate designs under the same constraints
and wire model. It keeps the original when the check fails. This additional
mapping and timing work can be expensive. A depth target remains a goal even
when all allowed transformations miss it. Report the remaining excess.

For SRAM benchmarks use `synth.memory=sram` with
`synth.memory.require_sram=true`. Set `synth.memory.max_bits` to the first
array size in bits that must remain a macro. Check `W/synth/sram.txt` and the
actual number of instances in the mapped hierarchy.

## Where it plugs in

| Entry | Used by |
|---|---|
| `map_design` (`pass/synth/tmap.hpp`, `tmap_provider.cpp`) | BSYN, once per seed, cover and remap round |
| `Cone_provider` `native`, `native.area`, `native.color`, `native.color.delay` (`pass/synth/cone_map.hpp`) | native placement cone and whole-color trials |

Both run the shared region pipeline (`synth::Region_driver`) over
`Tmap_backend`, a `synth::Region_backend`. Preparation, partition, memory
modules, registers, clock gates and read-back are the ones pass.abc
uses. The backend keeps latches as they cross (`preserves_latches`).

The library `//pass/tmap:pass_tmap` is `alwayslink` and registers the cone providers
at load. `//lhd` links it in every build. With `--define=livehd_abc=false` the
whole path runs with no ABC in the binary: `lhd synth`,
`lhd pass liberty gensim` for the cell models, and `lhd lec` on the mapped
netlist (see [the ABC-free build](../../lhd/README.md#abc-free-build)).

## Files

| File | Content |
|---|---|
| `synth/ware/truth.hpp` | 64-bit truth tables of up to 6 variables |
| `synth/ware/match_library.{hpp,cpp}` | Liberty cells indexed by the function they compute under every input permutation and input negation |
| `mapper.{hpp,cpp}` | the subject graph (`Subject`), `subject_from_lnet`, the mapper (`map`) and the netlist timer (`time_netlist`) |
| `peephole.{hpp,cpp}` | opt-in rewrites of a mapped region across cover boundaries: small cones to one or two cells, absorbed inverters (`peephole`) |
| `sizer.{hpp,cpp}` | gate sizing and pin swap of one mapped region against the region budget (`size_netlist`) |
| `design_fanout.cpp`, `fanout_audit.cpp` | hierarchical tree repair and post-edit sink recount |
| `design_repeaters.{hpp,cpp}` | buffers along the wires to macros and ports before there is a placement (`add_repeaters`) |
| `tree_widths.{hpp,cpp}` | how many loads a stage of a fanout tree is to have when its wire is resistive (`tree_widths`) |
| `stage_times.{hpp,cpp}` | the delay of a net with other buffers, wires and loads than it has, for the two planners above |
| `bus_bits.hpp` | cells in the wires of single bits of a bus |
| `dead_gates.{hpp,cpp}` | removes the cells that no output or memory of the mapped design depends on, and folds the gates that read constants |
| `synth/ware/paired_cells.cpp`, `design_pairs.cpp` | two-output Liberty inventory and atomic mapped graph replacements |
| `design_sizer.{hpp,cpp}` | gate sizing and pin swap of the whole mapped design on the native timer, on the cells [the shared selector](../timing/README.md#setup-targets) selects (`size_design`) |
| `size_plan.{hpp,cpp}` | incremental BSYN sizing decisions by mapped definition, with one-edge boundary selection |
| `tmap_backend.{hpp,cpp}` | the `Region_backend`; it reports the cover and reads the workdir physical record |
| `tmap_provider.cpp` | the whole-design mapping and the cone providers |
| `test_library.hpp` | test support: small libraries and bit-parallel simulation |

## Method

1. **Match library.** Each single-output combinational cell of up to 6 inputs
   is a candidate. Cells of the same function are one class, and the class
   keeps its smallest cell. Equal-area variants are ranked by the sum of their
   pin delays at the reference slew and load. Sizing can select a larger drive
   strength after covering. Each class is entered under every input permutation
   and input negation. A lookup
   takes a truth table and a leaf count and returns the cells that compute it,
   with the pin of each leaf and the leaves that must be complemented.
   A function no cell computes can still have a *tied* match: a cell of
   three to six pins with one pin pair on the same leaf in both phases
   (`s·a + !s·b` on an AO22, for a library with no mux). These are enumerated
   for every pin pair of every class, kept only where no ordinary match
   exists, and returned by a separate lookup. The mapper offers them after
   the ordinary matches of a cut: the leaf is read on both phases of its
   node, so readers on the same select share one inverter.
   The parsed library is reused while its path, size and modification time match.
   For seven through nine inputs, the mapper evaluates the full Liberty
   function in 64-row blocks. It accepts disjoint AND groups feeding an OR,
   their duals and either output phase. Every row must match and every input
   must participate. A timed library must supply delay tables for all pins.
   The index uses sorted group sizes and a pin permutation. This avoids
   enumerating all permutations and phases of nine inputs.
2. **Subject graph.** A structurally hashed AND/XOR graph with complemented
   edges, built from the region's LUT network. A LUT of more than two inputs is
   expanded on its inputs. XOR nodes are used only when the library has an XOR
   or XNOR cell; otherwise an XOR is three ANDs.
3. **Cuts.** When the library has wide gates, each AND root also gets
   grouped cuts over two associative levels, for every group shape in the
   library. Either level can stop at an inner node, so a wide gate can
   take a part of a longer sum. When no shape fits exactly, a leaf may
   feed two pins: a product of one input then fills a group of two. The
   mapper looks at up to 64 cuts per root and shape, adds those of the
   equivalent structures, and keeps the earliest and the cheapest for each
   phase next to the ones in use. The delay round sets the target of the
   region at reference loads, so it only sees the cuts that take a whole
   sum. After it, a product with a sum as a factor is also distributed:
   `a & (bc | de)` is the two groups `abc` and `ade`. Such a cut loads the
   net of `a` twice, which the reference loads omit, so it only competes
   on cost. Each product expansion visits at most twice the maximum gate
   pin count in AND nodes. This bounds the work even when many paths reach
   the same leaves. The mapper tracks the phase of each leaf and
   evaluates these cuts in delay, area-flow and exact area rounds. A shared
   product retains its other readers. Grouped cuts stay outside the
   ordinary cut merge and the six-input peephole.
   Priority cuts of up to 6 leaves with their truth tables, 12 per
   node besides the node's fanin cut. Supports are reduced and dominated cuts
   dropped.
4. **Both phases.** Every node is mapped in both phases. A phase is a library
   cell over a cut, or an inverter on the node's other phase.
5. **Rounds.** One delay round picks the fastest cover. Two area-flow rounds
   rebuild the cuts ranked by area flow and choose, per phase, the cheapest
   cell that meets the phase's required time. Two exact-area rounds then choose
   by the area a cell really adds or frees in the cover. A node moves from
   candidate to candidate, and the next one enters before the last one leaves:
   only the cells that the two do not share are walked, not the cone behind
   them, so the work grows with the number of gates also where one output owns
   a deep cone (`Map_stats::exact_steps`). A target the delay
   round cannot meet is relaxed to what it reached, and no later round makes an
   output later than that. So a node that cannot be in time takes its earliest
   cell, whatever that one costs: area saved there would make every node behind
   it later still. Every round is one forward
   pass: no trial networks, no backtracking.
   A cell is priced behind two inputs of the reference inverter, about what a
   net drives before its readers are known. At four, cells of several stages
   look faster than the single stages they replace: a three-input XOR beats two
   two-input ones there and loses behind its real load.
   With `synth.wire_spread=color` the net also drives wire. The color is
   placed as one region, so the wire follows the square root of the area of
   the current cover, and every round reprices the cells behind it. When the
   wires grow, what was in time before stays in time.
   The rounds price a cover cell by cell at reference loads, so the cover of
   the last round is not always the smaller one once its cells are rewritten,
   sized and timed under their loads. When the target can be met, the cover
   of the first area round is finished and measured as well, and of two
   covers that meet the target the smaller one is the result
   (`Map_stats::early_cover`). The cover of the last round stays when it
   misses. A cover whose cells miss the target at their
   reference loads is not finished twice: the extra work is skipped whenever
   that estimate already misses.
   With `synth.tmap_wire_cost=N` (0 to 100, default 0), a driven net
   costs N percent of a reference inverter's area plus a term for pin
   capacitance. Independently of that surcharge, post-mapping trees
   contribute area even at N=0. Area flow shares the projected tree over
   its readers. Exact recovery charges the difference between the two
   tree costs when a pin is added. The estimate counts partially filled
   stages of the timer's balanced tree, reserves room for root isolation,
   and budgets the largest eligible buffer area until sizing. Virtual
   region inputs with multiple readers reserve a boundary cell. When an
   inverter serves multiple readers directly, its distribution cost is
   the difference between the conservative unary cell area and the area
   already paid for logic inversion. A local gate can also need a tree
   below the cap if its Liberty fanout limit
   or estimated capacitive load requires one.
   A cut can repeat part of a shared term when the eliminated
   nets outweigh the extra logic and upstream loads. This is a connectivity
   estimate. Measure the repaired, routed result separately. Automatic
   cover trials include a zero-wire-surcharge control when enabled.
6. **Fanout.** A positive `synth.fanout.max` sets a ceiling. With virtual
   data buffers, the mapper times each combinational cover using the pins
   it actually drives and the estimated wire load. For a gate driving three
   or more readers it compares direct drive, one buffer and balanced trees
   at the available drive strengths. Above the ceiling only trees compete.
   The estimate includes the driver's delay into the first stage and checks
   Liberty load and fanout limits. It does not insert cells. In regions with
   registers or inputs driven by another region the mapper prices required
   trees and leaves optional buffering to design timing, where the upstream
   arcs and pin loads are available. The region cache records whether the
   region has such an input.
   With regional wire estimates the first timing pass also tries narrower
   stages on critical trees over the limit when no reader benefits from
   bypassing the tree.
6b. **Peephole** (`synth.tmap_peephole`, on by default since 2026-12-11,
   `peephole.hpp`). After the cover, before the fanout trees and the sizing:
   from every cell (outputs first) cones of up to five neighbouring cells and six
   leaves are grown towards the inputs; the cone's truth table becomes one
   library cell or two (an inner cell over a bound set of leaves and a root
   cell over its output and the other leaves, found from the cofactors), when
   the area of the cells that leave is larger. An inverter read by several
   cells leaves when every reader can take its input with that pin
   complemented, and a cell read by an inverter becomes its complement on the
   inverter's net. Matches never complement a leaf. Timing: the region netlist
   is timed with real loads and required times (the target relaxed by the worst
   miss); a rewrite may make its output later only while that output keeps a
   guard band of 10% of the latest required time, and may load an input net
   only when that net keeps the guard band. Two passes.
6c. **Paired cells** (`synth.tmap_pairs=true`, default off). After
   whole-design sizing, `design_pairs.cpp` considers two live NAND2 or
   NOR2 results in one definition and color. It also considers sibling
   BUF/BUF and BUF/INV branches in synthesis-only runs. The inventory uses
   each Liberty output function and its support. Two NAND/NOR lanes
   may share zero, one or both inputs. A shared input pin
   counts once. Distinct pins tied to the same net count separately.
   Each result keeps its own driver pin and loads. A timed trial checks
   setup, hold and electrical limits and restores both lanes on rejection.
   In global planning, a sibling pair on one tile can use a dual
   identity buffer if the combined input load does not increase.
   The alternate frame is routed with one physical instance, three
   signal pins and two separate nets. The original guides and both
   branches stay available on replay. At realization,
   `pass/place/paired_forks.cpp` also considers a buffer and an
   existing inverter sharing the source. It checks the footprint and pin shapes, refreshes
   changed parasitics and evaluates the two branches together. On failure
   it retries interchangeable outputs once with reversed assignments.
   A retained route plan must be rebuilt and pass at real capacity.
   The single-output plan remains the fallback. An overloaded root
   without a tree can spend a single remaining slot on a shared fork.
   With a cap of four, three direct loads plus the shared input fit
   alongside two groups of four. Both synthetic buffer forks reduced
   routed wire. The NAND and NOR pairs
   saved area in both experiments, but saved wire only in the unconstrained
   runs. Check a candidate library with its actual timing constraints.

   The [fanout measurements](#fanout-measurements) show how a higher wire
   price can reduce net count at the expense of mapped slack.
7. **Sizing.** With NLDM tables and a required time, the cells of the cover
   are sized (`sizer.hpp`). A full timing of the netlist precedes every sweep.
   One sweep moves the latest input of a cell with negative slack to another
   pin that reads the same way, when that helps. Up to three delay sweeps then
   move such a cell to the next larger cell of its function, and up to two
   area sweeps move cells back down. A move is judged on the cell's local
   region: its output, and the nets that drive it, which see other pins. An
   area move may not make a slack negative, nor a negative slack worse. The
   netlist keeps its structure.
8. **Timing.** With NLDM tables the rounds use each pin's delay at a reference
   slew and load. The mapped netlist is then timed with the load and slew every
   cell really sees, and that is the delay the region reports. A library
   without tables maps with unit delays, is not sized, and reports cell depth.
9. **Design sizing.** The sizing of item 7 is a cold regional estimate: a
   region does not know when its inputs arrive nor what its outputs drive
   outside it. With design sizing enabled (automatic for constrained BSYN), `lhd synth`
   sizes the whole mapped design again after mapping (`design_sizer.hpp`,
   phase `pass.tmap.size`): the hierarchy is timed in place by `pass/timing`
   with the SDC and the synthesis wire estimate, as the timing report times it.
   - *Candidate comparison.* With local sizing disabled,
     [bounded BSYN sizing](../../synth/bsyn/README.md#sizing-large-candidate-mappings)
     limits the strength search for large competing mappings. Narrow
     windows use timed path trials. Wider windows try adjacent strengths
     in batches. Only the winning graph continues to the regular handoff.
     Use `synth.timing.fast_candidates=false` for the broad search.
   - *Local sizing.* By default, constrained BSYN with virtual data loads
     changes gates on the latest paths before ranking a cover. A round picks
     one gate on each path, the one with the best estimate, at the smallest
     strength that keeps 60% of that gain. The incremental timer checks the
     changes of a round together, including the cost of changing virtual
     loads. They stay if the worst slack improves, or the deficit inside the
     setup window while the worst slack holds. A set that does not help is
     halved, down to single changes. The first round takes four paths and
     the next one doubles when every change helped, so hundreds of equally
     late paths need few trials. A gate gets two trials. A step between two
     strengths that failed on other gates counts less in the estimates.
     The search ends after 32 paths and trials in a row without a gain. Once
     it has looked at 32 paths it also ends when the clocks are met or the
     latest path has nothing left to try.
     The timer caches stage interpolation by both Liberty tables and the
     exact slew and load. A changed input invalidates a hit. The cache
     stores no arrival times.
     A gate next to a pin that is over a slew, load or fanout limit already
     can change too, as long as no other limit breaks and all changes
     together add at most 1% to the excess, like the final check asks.
     A fresh check can reject the batch, including for a hold regression.
     The winning synthesis export runs the joint driver and tree search,
     including direct nets and retained buffers. Independent off-path stages
     can share an endpoint check when their input and output nets are disjoint.
     The joint pass preserves time for logic and area within the existing
     work limit. If rebuilding wire loads
     worsens WNS, the path trials run once more and give up after four paths
     and trials without a gain. For a rejected batch,
     recheck the proposed identity bypasses away from the worst path
     and then, if needed, independent bypasses outside the timing window.
     The timing work limit includes refused trials. Validation stays mandatory.
   - *Frozen criticality experiment.* See the [BSYN options and counters](../../synth/bsyn/README.md#comparing-sizing-with-frozen-criticality).
     To isolate strength selection, run the fixed-topology benchmark below.
     Each group of 32 equally late outputs shares a virtual input tree.
     The two arguments control the number of outputs and gates per path.
     Each mode starts from the same graph and gets a fresh timing check.

     ```sh
     bazel build -c opt //pass/tmap:frozen_sizer_bench
     ./bazel-bin/pass/tmap/frozen_sizer_bench 4096 4
     ./bazel-bin/pass/tmap/frozen_sizer_bench 4096 48 mesh
     ```

     The optional `mesh` connects two-input gates across lanes and
     shares a control across each word every fourth stage. It uses virtual
     data trees, a 10% cell budget and BSYN's work allowance. The last
     row uses automatic selection. All rows check the graph against
     fresh STA. Compare WNS and TNS as well as elapsed time. Path trials
     do not raise the worst slack of the mesh. A stronger gate on one path
     loads the driver of a neighbour that is just as late.
   - *Incremental BSYN.* A timing-checked [sizing plan](../../synth/bsyn/README.md#reusing-design-sizing)
     restores previous choices on matching definitions. Only changed definitions and
     immediate boundary cells are open to new choices. Timing still includes every occurrence.
   - *Which cells.* A delay sweep visits the `violating()` cells of
     `Critical_targets`, in rank order. There is no second selector and no
     option of its own: `synth.timing.window_percent` says which cells a
     sweep looks at and `synth.timing.max_cell_percent` how many of them it
     may change. The ceiling counts changed cells because the cells that rank
     first can be ones with no faster size: of the equally late bits of a
     shifter or a mux, a cut by rank would stop the sweep before it reaches a
     cell that gains. Every sweep starts from a full evaluation and selects
     again.
   - *Which size.* A local estimate from the timer's arrivals, slews and loads
     ranks the other drive strengths of the cell. The two it expects to be
     fastest are tried as edits of the timer, and one is kept when it gains
     total negative slack without losing worst slack, or the reverse. Positive
     slack is not a gain: the smallest size that meets the path wins.
   - *Which pin.* Before its size, the cell may trade the nets of two inputs
     that read the same way (the function is the same with the two
     exchanged), when one of them is inside the window (the pin score of the
     selection, `Critical_targets::pin_score`; `Engine::criticality` for
     this numeric client). The estimate picks the pair, the timer judges the
     trade by the same rule, and it costs no area. In the graph the two
     drivers change sink pins on the definition cell.
   - *Registers.* They go first in a sweep that is after delay, the ones that
     launch into the window by their scores. A register tries each strength of
     its own function and pin interface on the timer and keeps the best one by
     the same rule. Its larger pins load the logic in front of it hardly more,
     and the gates behind it are then sized for the edges that they get.
   - *Which tree level*. A fanout tree is planned with the times of its own
     region ([pass/synth](../synth/README.md)), and the rest of the design can
     move them. After the pin trade, each critical
     input that reads a tree buffer, or the second inverter of a pair, may
     read the net in front of that cell instead, when the net stays at or
     under `synth.fanout.max`; above a lone inverter the cell takes its
     input-complemented twin (XOR2 <-> XNOR2 on ASAP7) and the inverter
     leaves the path. The timer judges the move by the same rule; one level
     per sweep. A tree cell left without a load is deleted. When every
     endpoint already meets its requirement, the selected cells may still
     move an input up for the worst slack itself: the move costs no area.
   - *Wide data crossings.* The virtual tree chooses a balanced branch
     width for timing. Before expanding the hierarchy, realization can pack
     more loads onto a branch away from the worst path. With a single failing
     clock, nets within 10% of the worst setup deficit keep their timed width.
     Other clock configurations use the absolute slack guard. The effective
     fanout cap, heaviest pin, estimated wire load, and the buffer's Liberty
     capacitance and transition limits bound the expansion. Shared entries
     retain the most restrictive width across their occurrences. Clock and
     reset trees keep their own policies.
   - *Data tree polarity.* During BSYN balanced delay realization, a buffer
     preserves the input phase and an inverter reverses it. The sizer can
     bypass an input buffer on a branch with spare fanout. It can remove an
     inverter feeding local tree cells by complementing **every** child
     together. A buffer becomes an inverter and an inverter becomes a buffer.
     The timer checks the changed rise and fall paths as a single edit.
     Polarity changes stay local. The final sizing pass can bypass an
     identity buffer across colors, including at a region input or output.
     It times all affected instances and keeps the definition ports intact.
     The final audit counts the actual pins on direct crossings. Clock and
     reset distribution keep their separate isolation rules.
   - *How many sweeps.* The window follows the worst path, so each sweep sees
     other cells. Sweeps go on while one gains 0.5% of the total negative slack
     or 0.1% of the critical path delay on the worst, up to 12.
   - *Area.* Two sweeps then give a timed cell outside the window its
     smallest drive strength that preserves the guard band. With multiple
     setup relations the timer checks each launch group, capture clock,
     corner and budget separately, including when two launches reach one
     endpoint. The final BSYN speed sweep can recover area even on a failing
     clock. Its window follows that relation's worst path. Passing checks
     stay passing, checks inside the band keep their slack, and the sweep
     protects worst and total negative slack. Then a buffer outside
     the window whose loads all sit in its own module occurrence and fit on
     the net in front of it under `synth.fanout.max` hands them to that net
     and is deleted, by the same guard and without losing worst slack: a
     tree keeps only the cells the timer needs.
     The timer judges the cells of one logic level together, and up to 256
     buffers that share no net. When it refuses them, the edit goes on
     without the cells that got late.
   - *Final synthesis recovery.* After fanout repair and the last cell search, whole-design
     sizing can downsize data cells and collapse local buffer trees in up
     to two sweeps. The second sweep can shrink a driver whose load changed.
     `synth.timing.window_percent` protects the last part of each setup
     relation's achieved worst delay, even when the clock passes. With the
     default 15% and a 500 ps worst path, a path shorter than 425 ps may
     trade speed for area up to 425 ps. Zero disables this extra recovery.
     Each occurrence must qualify. A trial must keep passing checks passing,
     preserve the slack of late and protected checks and respect fanout and
     electrical limits. Clock and reset trees, mandatory region crossings
     and explicitly instantiated buffers keep their connections. A BSYN
     netlist handed to placement with its trees already built gets the
     same cleanup. Deferred trees and approximate timing relations skip it.
   - *Output drive.* At final sizing BSYN also ranks the strengths of
     buffers driving loaded output ports, including ports outside the
     critical window. The source sees the new input capacitance of each
     candidate. The timer checks the best two estimates and chooses the
     earliest legal output, with no area charge for the final drive.
     When optimizing for speed, a direct connection must match or beat
     the sized buffer at the port. During area recovery a timed output
     with more slack than the worst endpoint can spend the difference.
     If area sweeps are enabled and there is more than a path delay of
     slack, the port and internal readers of the same net can spend that
     excess too. The sizer estimates the path delay as the longest clock
     period minus the current worst slack. The setup guard, fanout and
     electrical limits still apply. Untimed ports compete on arrival.
   - *Hierarchy.* The occurrences of one cell of a module instantiated several
     times change together, judged on all of them. The cell keeps its node and
     its connections; only its type and its `g<n>_<cell>` name change.
   - *When a pass is undone.* A pass that ends with less setup slack than it
     started with leaves the netlist as it was. Once the trees are built, two more
     things undo a pass. One is an electrical limit: more pins beyond one, or an
     excess on the pins already beyond one that grows by more than 1%. A stronger
     cell on a net with too much load adds a little to it, and that alone is no
     reason. The other is a new hold violation, but not one of a few ps: clocks are
     ideal before the clock tree exists, and every short path then misses hold by a
     little and waits for padding. A deficit counts as new when it grows by more
     than 5% of the longest path.
   - *On a placement.* `Unplaced_wire::places` gives the sizer the position of
     each cell. A net is then as long as its pins are apart
     ([the sizing step of the placement](../place/README.md)). Buffer trees that
     the placement keeps virtual follow the drivers and the loads, so a trial of
     another strength is timed with the trees that it leads to. A net without a
     tree gets none when its loads change, as when a buffer goes: the estimate of
     its wire is too slow to tell whether the placement will plan one. A net that
     has a tree is planned again, because more loads need more stages.
   - The mapped-region cache keeps the bodies as mapped. The step runs on
     every `lhd synth`, cache hit or not, and is recorded in the recipe as
     `synth.tmap.size.up=N.down=M`.

A library with no inverter, or with no cell of the 2-input AND class in either
phase, is refused with a `pass.tmap` diagnostic.

## Boundary and target

`synth.delay` (or the SDC-derived budget of fused synthesis) is the
required time of every region output. Without one a region is mapped for its
best delay and not sized. A cone provider call reads the arrival
and slew of every input and the required time and load of every output from its
`Cone_boundary`.

The ABC-only options are not read: `area_relax`, `boundary`,
`boundary_drive`, `boundary_rounds` and `pre`.

## Cache

Regions are cached under `bsyn_cache/tmap`, apart from the regions of
`synth.mapper=abc`, so one workdir can alternate mappers and keep both warm. The key includes `//pass/tmap:tmap_salt`, a hash of the mapper sources
over `//pass/synth:synth_salt`: the first run after a change to this directory
is a full miss. A run with [other options](../../synth/bsyn/README.md#after-another-option) has a cache of its own.

## Physical record

A placed run leaves what it measured at
the mapped roots of every region in
`<workdir>/bsyn_cache/physical_record.json`
(`pass/synth/physical_record.{hpp,cpp}`). Nothing is written without a
user workdir. By default only [generated blocks](../../synth/ware/README.md)
read it, for the port times that the placement measured. The other reader is
behind `pass.bsyn.record_wires` (default false), for the
reason measured below.

- **Cover.** `map` returns, per cell, the subject literal the cell realizes
  (`Map_result::roots`), and `digest(Subject)` names the logic. The backend
  puts both in the region's QoR row (`Region_qor::structure`, `cover`). The
  region cache stores them with the mapped body, so a cache hit reports the
  cover of the body it reuses. `pass.bsyn` writes the covers of the mapping
  it selected to the record.
- **Measure.** After the final placement `lhd synth` times the placed design
  once more (phase `pass.tmap.record`, fast timing engine) and records, for
  every cell `g<i>_<cell>` of a region with a cover: position, output load
  and slew, raw setup slack with the period of its timing relation, the
  length and capacitance of the wire it drives, and the wire length down to
  the cells it feeds when the placement split the net with repair buffers
  (`tree_um`). A register of a body is kept by its name, with the same three
  wire figures. A root is named by the digest
  and the literal, not by the cell. Of several instances of a region the one
  with the least slack is kept. A port bit gets the position of the cell that
  drives it (outputs) or of its driver outside the region (inputs), found
  through the bus plumbing of the mapped body, and its boundary time as the
  timer gave it: the arrival at the pin an input enters by, the required
  time at the cell that drives an output, with slack and period
  (`Physical_record::Port`). One row per timing relation
  holds its period and its worst slack.
- **No stored criticality.** The record holds slack, never a selection.
  `Physical_record::score(root, window_percent)` applies the shared setup window
  to the recorded slack at every use, so a run with another
  `synth.timing.window_percent` reads the same record. The rule is one pair
  of functions, `pass/timing/window.hpp`, that the timing engine calls too.
  With `synth.timing.targets=true`, tmap protects matching subject literals during cover recovery.
- **Recorded sizing loads** (`pass.bsyn.record_wires=true`). When a region is
  mapped in the structure the record measured,
  the wire capacitance of each root loads the cell that realizes that
  literal, in the region sizing and in the region timing
  (`Map_options::wire_ff`). A cell with no measured root, and every cell of
  another structure of the region, drives the mean wire of the region
  (`wire_default_ff`). BSYN compares two mappings of a design by
  mapped cost, so both must carry wire: with wire on the measured one only,
  it lost the comparison for that reason alone. The shared-selector opt-in additionally applies measured capacitance and Elmore delay in the cover rounds. For single-period records, each output receives its measured arrival plus the recorded slack divided by the number of measured region occurrences.
- **Join.** Placed cells are matched to region cells through the hierarchy
  of the mapped design (instance path plus cell name). A cell the placement
  added is not a region cell, whatever its name. A register is told from a
  cell of the cover by its cell type: an unnamed one is `g<k>_<cell>` too.

A region with a cached body is not mapped again, so even with the label the
record is read only when the mapped cache misses: a new binary, another
target or mapper option, a cleared cache. With the source and the options unchanged, `lhd synth`
restores the completed placement, whatever the mapping did, and the record
stays byte for byte. The trigger that maps a region again because of what
was measured is not written (see Not yet).

### What the record shows, and what it does not (2026-12-05)

**Vehicle.** picorv32 placed with the full sky130hd library and LEF of
OpenROAD-flow-scripts, `synth.timing.targets=true`, utilization 0.30, a
5 ns clock so that it violates: 11 k placed cells, 54 regions of 64
instances, 8,456 roots, 1,601 registers, about 1,080 of 1,662 port bits
(1,052 of them on a timed path), harvest 65 ms, 45 s a run. A run in a fresh
workdir repeats to the digit, so the noise is taken from eight placement
seeds (`synth.place.gp_seed` 0, 2 to 8). Each pair is a cold run and a run
in a fresh workdir that holds only the record of that cold run.

The sky130hd file under `inou/lefdef/tests/data` is not a vehicle for this:
it has one drive strength per cell, and picorv32 maps to 26.5 k cells with
it.

| 5 ns, mean of 8 seeds | WNS (ns) | TNS (ns) | HPWL (mm) | cells |
|---|---|---|---|---|
| cold | -1.12 | -106 | 400 | 11,029 |
| sized with the recorded wires | -1.33 | -138 | 442 | 11,344 |
| seeds where the second is worse | 7 of 8 | 7 of 8 | 8 of 8 | 7 of 8 |

- **The record is stable.** Between two seeds of the same netlist the wire
  down to the cells a root feeds (`tree_um`) correlates 0.96 to 0.98, the
  first segment 0.68 to 0.87, the slack 0.88 to 0.96, and four fifths of the
  5% longest trees are the same roots. What one placement measured does
  describe the next.
- **The wire reader is off by default: sized with the record, the design
  places worse.** Before placement it is ahead (the design sizing ends at a
  total negative slack of -97 to -112 ns, against -117 ns cold). After
  placement it is behind in the table above.
- **Why: the placement amplifies a small difference.** The two netlists
  differ in the drive strength of a few hundred cells and 0.5% of area. In
  the main global placement they are within 1% of each other at iteration
  900 (seed 4: 3.50e8 against 3.53e8 dbu of half-perimeter). From there the
  routability inflation feeds itself: at the iteration cap of 1,500 the
  half-perimeter is 1.46e9 cold and 2.43e9 with the record, the inflated
  area 1.09 and 1.33 times, and the last iteration is the one kept. The
  routing residual right after it is worse with the record in 8 of 8 seeds
  (seed 8: 529 against 87,140). With `synth.place.routability=false` the
  two are level on three seeds (cold WNS -1.32 ns and HPWL 417 mm, with the
  record -1.38 ns and 412 mm): no loss, and no gain either. This is a property of the
  placement, not of the mapping, and it bounds what any mapper comparison on
  this vehicle can show.
- **Tried and taken out: boundary times as mapping constraints.** With the
  shared timing policy on, a region was mapped against the arrival of its
  inputs and the required time of its outputs as recorded, with a guard of
  the window's share of the period. Before placement, where the placement
  cannot amplify anything, the design sizing ended at a total negative slack
  of -299, -183 and -84 ns on three seeds against -117 ns cold; after
  placement it was worse in two of three (mean WNS -1.69 ns). Every region
  maps at once against the boundary of the previous netlist, so both sides
  of a port spend the same slack, and those cover rounds had no wire, so a
  time measured with wires looks like slack to them. The current reader includes both the wire delay and the per-region share of slack.
- **Tried and taken out: measured wires in the design sizing.** On the test
  library, timing `pass.tmap.size` on the measured wire of each recorded
  cell read -1.8 ns, and on the whole buffer tree as one lumped wire
  -117 ns, where the fanout estimate reads -2.5 ns and the placement
  -7.2 ns. A net the placement split needs a delay that grows with its
  length, not a lumped RC; `tree_um` is recorded for that.
- **Coverage** (test library run). The nets the recorded cells drive held
  474 mm of wire (373 mm behind roots, 101 mm behind registers), and 986 mm
  with the nets of the cells the placement added behind them, against a
  placed half-perimeter of 897 mm.

## Measured (2026-12-05)

These numbers predate BSYN: the mapper covered the logic of an earlier
register-rooted flow, with the lhdsuite SDC of each core. Read them for the
effect of a step, not for the quality of the current flow.

- Region sizing buys 6 to 11% of the worst path for 1.5 to 2.8% of the area.
- Design sizing (item 9) with `synth.timing.targets=true`. Area
  is all cells of the design here, registers included; time is the phase
  `pass.tmap.size`.

  | Design | Design sizing | Area | Worst path (ps) | WNS (ps) | TNS (ps) | Cells up / down / pin swaps | Time (ms) |
  |---|---|---|---|---|---|---|---|
  | picorv32 | off | 880.7 | 660 | +326 | 0 | | |
  | picorv32 | on | 864.0 | 738 | +250 | 0 | 0 / 402 / 0 | 413 |
  | ibex | off | 2,336.8 | 1,342 | −471 | −140,545 | | |
  | ibex | sizes only | 2,331.0 | 1,214 | −364 | −71,839 | 56 / 422 | 2,582 |
  | ibex | on | 2,332.3 | 1,179 | −330 | −46,417 | 81 / 427 / 118 | 4,888 |
  | dino | off | 2,171.4 | 707 | +281 | 0 | | |
  | dino | on | 2,145.5 | 778 | +208 | 0 | 0 / 1,252 / 0 | 807 |
  | minion | off | 59,713.6 | 1,463 | −608 | −2,743,200 | | |
  | minion | sizes only | 59,083.5 | 1,375 | −493 | −2,050,651 | 851 / 12,012 | 34,855 |
  | minion | on | 59,080.9 | 1,362 | −484 | −1,985,080 | 850 / 12,015 / 1,333 | 48,869 |

  "Sizes only" is the pass before it traded pins. ibex and minion miss their
  clock: 12.1% and 6.9% off the worst path, 67% and
  28% off the total negative slack, for 0.2% and 1.1% less area. picorv32 and
  dino meet theirs: nothing is selected, and the cells with slack beyond the
  guard band give it back for 1.9% and 1.2% of the area, which is all the
  region sizing had added on those two.
- Two fixes in `pass/timing` came out of this work and moved the timing
  columns above. (1) A bit a native memory samples is an endpoint inside the
  design, not a primary output: it no longer gets `synth.io_load` (16
  inverter inputs each). One net of dino into 33 register-file bits carried
  364 fF; before the fix dino read 1,703 ps (native) and 2,127 ps (abc), and
  minion 2,004 and 2,724 ps. (2) The hierarchical binding gave the gates of
  two unnamed region wrappers one name; a shared name now keeps its wrapper
  scope, as in a flattened copy. (3) Two inputs of a cell could not trade
  nets in the timer: its order puts a sink right behind its own driver, so
  the other input can come before the net it would join.
  `Engine::set_net` now moves such a pin behind its new driver when all it
  reaches in its cell comes later, and `Netlist::commit_edits` puts the
  pins of a netlist with kept edits in order again.
- The delay sweeps of design sizing are not capped at three because the
  window follows the worst path. Measured on dino while the phantom load of
  (1) left it 717 ps short: WNS −594, −550, −527, −499, −167, −154, −153,
  −153 ps after sweeps 1 to 8.
- The area rounds matter: with delay-only mapping picorv32 is 1,130.2 in area
  at the same delay.
- `lhd lec` proves the mapped netlists of the 8-bit ALU of the smoke test and
  of the dino ALU and control at `formal.effort=proof`, the last two also
  sized under `synth.delay=100` (a quarter of the ALU cells are then x2 or
  larger). Whole dino ends in `timeout-budget`.
- Tried and not kept: a load term in the delay of the cover rounds, from the
  fanout of the subject graph (step 3 without calibrated weights). It made ibex
  and dino slower and 4 to 7% larger.
- Tried and not kept (design numbers from before timer fix (1)): timing the
  rise and the fall of every signal apart in
  the region timer and the sizing, instead of the worst table of an arc. It
  was under 1% better on picorv32, ibex and dino (654, 1,340 and 1,699 ps) and
  10% worse on minion (2,215 ps, TNS −7.67 against −6.04 µs). Against the
  design STA of the dino ALU (376 ps) it read 356 ps: as far off as the worst
  table, on the other side.

### Fanout cost and peephole (2026-12-10)

The fanout cost (`synth.tmap_fanout_cost`) was removed the same day. Placed it looked good (picorv32 WNS better on
8 of 8 gp_seeds), but routed it was worse: picorv32 5 ns WNS -0.43 to -1.44 ns on 8 of 8 seeds, ibex 5 ns WNS worse on
3 of 4 and TNS on 4 of 4. The rows below are kept as the record.

The peephole is on by default since 2026-12-11 (owner). On top of the SAT sweep it was mixed: routed picorv32 5 ns
WNS better on 6 of 8 seeds (mean +222 ps, area -0.6%), sha3 7 ns placed better on 3 of 4, routed ibex 5 ns worse on
4 of 4 (-73 to -621 ps, area -2%).

picorv32, full sky130hd, `synth.timing.targets=true`, `synth.covers=false`, synthesis only, one run per clock
period (a fresh workdir repeats to the digit). Cells are the mapped cells; WNS (ps) and TNS (ns) are the design
sizing line after sizing, area the design area after sizing.

| period (ns) | 3 | 3.5 | 4 | 4.5 | 5 |
|---|---|---|---|---|---|
| off: cells / WNS / TNS | 11382 / -1863 / -875 | 11381 / -1332 / -211 | 11390 / -794 / -29.1 | 11395 / -324 / -5.3 | 10242 / +105 / 0 |
| fanout cost | 11310 / -1737 / -1052 | 11309 / -1239 / -356 | 11312 / -750 / -23.0 | 11312 / -233 / -3.1 | 10159 / +112 / 0 |
| peephole | 10851 / -1713 / -849 | 10849 / -1213 / -182 | 10854 / -709 / -21.0 | 10863 / -199 / -2.5 | 10221 / +96 / 0 |
| both | 10799 / -1619 / -978 | 10797 / -1157 / -302 | 10797 / -649 / -16.1 | 10802 / -144 / -0.9 | 10157 / +113 / 0 |

- Peephole: 4.7% fewer cells, area after sizing 0.1% to 0.9% lower at every period, WNS and TNS after sizing
  better at every violating period; the WNS before sizing is within 25 ps of off. Mapping time unchanged
  (0.70 to 0.77 s of region mapping, off and on).
- Fanout cost: WNS better at every period (before sizing too, by 190 to 240 ps), TNS worse at 3 and 3.5 ns,
  area +0.2%.
- Placed (5 ns, `synth.place.io_resynth=0`, seeds 0, 2, 3, 4): mean WNS / TNS / HPWL is -2.00 ns / -222 ns /
  359 mm off, -1.99 / -238 / 375 with the peephole (TNS worse on 3 of 4 seeds, HPWL on 4 of 4) and -2.67 / -359 /
  391 with both (worse on 4 of 4). Before placement the gain is real; after placement it is not shown.
- Tried and left out: pricing a cell and its inverter together in the exact round (RustSys `exact_pair`) made
  the WNS before sizing about 270 ps worse at every period for 0.07% of area; a guard band of 5% made it 300 ps
  worse (10% and 20% read the same); cones that may not duplicate a cell were never later before sizing but
  worse after it and after placement.

## Not yet

- The other moves of step 6: cloning or buffering an overloaded driver, and
  the peephole on the whole design (it rewrites one region at a time, so its
  slack is the region's, and the inverters of the synthesis fanout trees and
  of design sizing are never seen). An inverter on a register output is not
  absorbed into a QN pin (their function is chosen in `pass/synth`). Design
  sizing changes drive strengths, input pins and levels of a fanout tree.
- Depth. After design sizing no stage of the worst paths is overloaded:
  minion's is 70 cells for 1,362 ps and ibex's 64 cells for 1,179 ps, the two
  registers included. A larger cell does not shorten them; a delay-oriented structure does (choices, step
  4, and the cone rewrite of step 7).
- Most of the cone rewrite of step 7. What exists: with
  `synth.timing.targets=true` the fanout-free cones of the failing targets
  are mapped again by `map_cone`, tried on the incremental timer and
  committed after the final placement (`global_router.resynth`,
  `pass/place/resynthesize.cpp`). A cone has two candidates: the delay
  mapping (`native`) and, when that is not kept, the mapping with area
  recovery (`native.area`). On picorv32 (8 seeds) that is 28 ps of WNS and
  2.5% of TNS, never worse. 30% of the cones need area the placement has
  already spent. There are no decomposition tables and no ranked candidates
  yet.
- A fanout tree across more regions than the cap. `design_fanout.{hpp,cpp}`
  (`bound_design_fanout`, a step of a synthesis-only `lhd synth`) gives each
  region entry of a crossing net one buffer and a balanced tree under it: for
  a net over `max_fanout`, and for a net under it whose real driver is too
  weak for what it carries (the region of the loads cannot see that driver).
  A color without a module of its own has no input port, so all its loads of
  one driver bit share an entry, even when each reads it through an extract.
  A bit that leaves the module and comes back through a port is another input.
  If the region entries alone exceed the cap, a tree at the driver
  distributes those entries. On slow paths a stage can get fewer loads than the
  cap allows (`wire_window`, `tree_widths.{hpp,cpp}`). Primary inputs have one budget per bit across
  all occurrences. Wiring nodes can split a bus without buffering cold lanes.
  Primary clocks stay whole until CTS. Early realization checks derived clock nets across
  regions, using buffers only. Reset has a separate limit (`synth.fanout.reset_max`, default 32).
  When the library's inverter drives a stage of data loads
  faster than its buffer, two levels of such a tree are a pair of inverter
  levels and only a level left over is a buffer; every load stays behind an
  even number of inverters.
- Design sizing through `Region_backend::refine`. It is a step of
  `lhd synth` instead, where the SDC and the wire estimate are; `refine`
  still returns 0. Macros are not sized.
- The load-slew delay model of the cover rounds (step 3).
- General multi-output cuts, including full and half adders. The paired-cell pass handles the cases listed in 6c.
- One pin assignment per function, input order and negation in the cover
  rounds. The pin swap of the sizing moves the latest input afterwards.
- The rest of step 5. The record is written after the final placement only
  (not after the floorplan and macro stages, and not in the flow-step
  entries). The cover rounds use no position: no wire RC from position, no
  wirelength or congestion round. A region whose logic changed does not use
  its recorded ports. Port bits behind a register or a memory of the region
  are not found (picorv32: 971 of 1,639 bits are). The timing identity of the record is the string
  `fast`, not a salt of `pass/timing`.
- On a native cover, an explicit positive `synth.place.io_resynth` requests
  one placed-boundary round before buffer realization. Its percentage
  selects a failing color and sets the timing headroom. The two native
  trials use measured input arrivals and output requirements. Inspect
  `place/io_resynth.json` for the threshold and decisions. This path
  keeps no ABC boundary cache. The independent `synth.place.color_resynth`
  step also supports native area and delay trials. `native_proof.cpp` checks
  their combinational boundaries with CaDiCaL. A mismatch or an exhausted
  SAT budget keeps the original color.

## Guarded cut trials

`pass.bsyn.cut_limit` sets the native priority cut budget per node (1–64, default 12).
The direct fanin cut, retained choices and grouped matches have separate slots. Changing the
budget can change which phases and shared terms survive area recovery. Fewer cuts do not
always mean fewer buffers. Compare the actual cell mix after tree realization and sizing.

Run [guarded_cuts.py](guarded_cuts.py) from the repository root with a fresh directory and
the usual synthesis-only inputs after `--`. The first budget is the baseline.

```bash
python3 pass/tmap/guarded_cuts.py --workdir trials --protect 5 --cuts 12 7 10 -- \
  design.v --top top --set synth.liberty=cells.lib --set synth.sdc=top.sdc --set synth.fanout.max=12
```

Each budget runs a complete BSYN synthesis with realized buffers and a fanout audit.
Use `--set synth.covers=false` after `--` to hold the cover recipe fixed. The script counts
buffer and inverter instances by library function. It selects the lowest combined count
that improves on the baseline without increasing area or degrading setup WNS or TNS.
It checks the worst setup slack at every baseline endpoint in the requested percentage
(rounded up, including ties) and every rank in the same worst-slack range. The second
check catches new critical paths. Coverage must match, and the audit must resolve all
loads and meet the caps. Untimed endpoints are excluded from ranking.

`trials/selection.json` records the selected budget and rejected trials. Read the netlist
at `trials/<selected>/net.v`. The comparison protects mapped setup slack per endpoint.
It does not guarantee identical paths, hold slack, placed timing or equivalence.

## Checking fanout

Use `--set synth.fanout.audit=true` with `--workdir W`. For example,
`--set synth.fanout.max=12 --set synth.fanout.reset_max=8` limits
data drivers to 12 loads and reset drivers to eight. A zero reset
setting inherits the data limit.

The independent clock limit is `synth.fanout.clock_max=24` (range 2–30).
A synthesis-only export realizes the data, reset and gated-clock branches by default.
`synth.clock.icg_fanout=auto` inherits the clock limit for every stage downstream
of an ICG or another derived clock. Zero disables that early tree and a numeric
override of at least two forces it. A synthesis-only run leaves the primary clock
ideal by default. `synth.place.virtual_clock_buffers.realize=true` builds its tree
at the final handoff. A numeric `synth.clock.icg_input_min` also enables mapper
buffering at that register-count threshold (zero always).
In synthesis alone, `synth.place.virtual_clock_buffers.realize=auto` resolves
to `false`. Both keep the primary clock ideal and leave the gated limit unchanged.
With placement, `auto` resolves to `true`. A late PCRS tree leaves gated sinks
together until placement. PCRS then applies the clock limit to sources
and, by inheritance, to leaves and trunks. See [PCRS](../place/pcrs/README.md).

- `W/synth/fanout.json` lists drivers, immediate pin loads, color,
  effective limit, origin, deferred trees and timing when available.
  `buffers` and `inverters` count instances. Timed audits include `setup_endpoints`
  with pin names and `slack_ps` (null for untimed endpoints).
  Check `checked.over` and `unresolved` separately.
- The `synth.fanout.deferred` recipe record splits the virtual buffer
  count into `data`, `reset` and `clock`. At a synthesis-only export,
  data can be fully realized while an ideal clock still carries a
  projected buffer count. During routing this record describes the
  synthesis checkpoint. A separate netlist export leaves it unchanged.
- `W/synth/place/fanout.json` counts physical contacts by LEF and DEF
  direction. Placement alone can still have virtual trees. To inspect
  realized branches before detail, enable placement and routing and
  stop with `--until global_router`. This report counts PCRS reset
  stages even when their paths participate in normal timing and checks clock loads once PCRS installs the tree. Before
  cloning a gate, placement checks the budget on each input driver.
- `W/synth/place/fanout_routed.json` recounts the routed connections.
  Both physical reports count all excess pin loads. When
  `data_trees_held` is true, `deferred` counts over-limit data nets
  awaiting realization. These still contribute to `over` and `excess`.
  A reset overload or a routed overload always has status `over`.
  The fanout check `passes` only if `over` and `unresolved` are both zero.
  A clean fanout report says nothing about routing completion.

## Fanout measurements

On RocketTile with SRAM at seed 1000, allowing nearby forks reduced
three tag-array roots from 168, 673 and 337 loads to 2, 6 and 10.
All 42,525 global-router DEF nets passed the audit at cap 12 with the
clock policy separate. The repair added 241 cells and 2.1% HPWL.
The real-capacity global route connected every net with zero overflow.

On the ASAP7 PicoRV32 SRAM fixture through the global router, all eight
seed pairs met the 12/8 data/reset limits. Wire price 20 reduced HPWL
on seven seeds (median paired reduction 4.91%) and improved setup WNS
on eight (median gain 11.27 ps). Neither arm met the 500 ps clock.
Each arm had two seeds with negative hold slack. Median elapsed time
was 29.45 s at zero and 27.36 s at 20 with some concurrent build load.
These are pre-route measurements.

The PicoRV32 sweep
used fresh workdirs, a 500 ps clock and a reset limit of eight on ASAP7.
At a data cap of 12, ABC synthesis
and mapping produced 6,797 cells and +13.56 ps WNS in 7.28 s (468 MiB).
All compared flows met all six caps. The earlier cap-four wire-price
trial reduced net count and lost slack. Keep the price selectable until
matched routed timing and density results are available. On the small
Sky130 adder, all eight paired GP seeds produced identical routed DEFs
at prices 0 and 20. The first PicoRV32 trials hit the 240 s cutoff in
detailed routing. With the cutoff removed, both default-GP-seed runs
passed the post-route fanout check but left 73 and 71 nets open.
Routing search consumed 180.8 and 218.5 CPU seconds. Both timing
reports include estimated RC on the missing connections.

## Tests

```
bazel test -c opt --config=all //pass/tmap:all //pass/synth:physical_record_test \
  //lhd/tests:lhd_tmap_native_smoke //lhd/tests:lhd_tmap_record_smoke \
  //lhd/tests:lhd_tmap_resynth_smoke
```

`mapper_test` checks every cover against bit-parallel simulation of its
subject graph, over random graphs and three option sets. `sizer_test` checks
each move on hand-built netlists over a small timed library.
`peephole_test` checks each rewrite on a hand-built netlist (a cone to one
cell, a cone to two, a shared input inverter, an output inverter and its
root), that a critical cone is not made slower, and over random covers that
the netlist stays equivalent and never grows.
`design_sizer_test` builds mapped graphs and checks the delay move, the area
move and its guard band, the occurrences of a repeated module, that
nothing is sized without a policy, an input moved above its tree buffer, a
buffer dissolved outside the window (and kept when its loads pass the cap),
and an inverter absorbed by an XOR2 that becomes an XNOR2. `mapper_test` also simulates every cell
against the literal its cover names. `physical_record_test` checks the shard
round trip, the harvest on a hand-built placement (two instances of a region,
a register and an added buffer under mapped names, a second timing relation),
a net the placement split with a buffer, the port bits of a body with bus
plumbing, and the window score.
`tmap_provider_test` links no ABC; it checks that a cache hit reports the
cover and that a region mapped beside a record takes its wires.
`lhd_tmap_record_smoke` places an ALU and checks the record (roots,
registers by name, the timing relation), the restore, and a remap beside the
record (proven with `lhd lec`).
`lhd_tmap_resynth_smoke` places an ALU that misses its clock with the shared
targets on and checks the planned cones: every root accounted for, a cone
kept by the plan spliced and confirmed (or left out when the evaluation
refuses it), the candidate of each kept cone, and the netlist proven with
`lhd lec`. It adds seven sky130 cells to the fixture library
(`lhd/tests/sky130hd_comb7.*.part`), because the fixture's own cells never
give a second structure. The native
smoke test maps an ALU with `sky130hd.lib` and proves it with `lhd lec`,
also after design sizing over a copy of the library with two drive strengths.
The dino ALU (3,587 cells, asap7) is `proven-full` after design sizing under
a 100 ps clock (14 cells up, 54 pin swaps) and a 700 ps clock (163 cells
down, measured before the pin swap, which moves nothing on a met clock).

## References

The method follows emap (A. Tempia Calvino, G. De Micheli, *Technology Mapping
Using Multi-Output Library Cells*, ICCAD 2023, and mockturtle's `emap.hpp`)
and the area-flow and exact-area rounds of ABC's mappers. Neither code is
used. See `docs/acknowledgement.html`.
