# Backward synthesis

BSYN is the default mapper for the fused `lhd synth` flow.
The first mapped hierarchy supplies legal implementations,
the boundary loads and the paths to improve. The native mapper builds the balanced seed.
Backward search runs with fast timing and an SDC. Without an SDC or with
timing disabled the default flow stops at the mapped seed. `synth.mapper=abc`
selects ABC instead.

```sh
lhd synth design.sv --top top --workdir W --stats \
  --set synth.mapper=bsyn --set synth.liberty=cells.lib --set synth.sdc=design.sdc \
  --set synth.fanout.audit=true
```

## Color boundaries

BSYN maps the regions of the [synthesis partition](../../pass/color/README.md),
the same for every mapper. Constant and unread bits do not cross a region, and
a region reads one signal once (`synth.boundary_bits`). The cone rounds below
work across region boundaries once the mapped timing is known.

## Direct seed options

`lhd pass bsyn` accepts these options via `--set` or a `[pass.bsyn]` table in TOML.

| Option | Default | Purpose |
| --- | --- | --- |
| `pass.bsyn.topology` | `rewritten` | `rewritten`: every cone also offers its rewritten AND-only form to the cover, and a region may use that form alone. `mixed`: a weaker optimizer builds that form, and it is never used alone. `xag`: the AND/XOR graph alone. |
| `pass.bsyn.prefix` | `true` | Build a shared prefix network for eligible chains. |
| `pass.bsyn.sharing_fanout` | `16` | Readers from which a shared cone maps as its own boundary. `0` disables. |
| `pass.bsyn.cut_limit` | `12` | Priority cuts retained per node. |

`synth.backsynth.seed` and `synth.backsynth.prove` control seed selection and proof.

## One graph with two topologies

BSYN maps each region on a graph that holds both an AND/XOR structure and an
AND-only one. `--set pass.bsyn.topology=xag` keeps the original seed alone.

The AIG starts from the optimized seed. Each XOR becomes two products
and their OR, represented by ANDs and complemented edges.
[`rewrite_ands`](../xag/and_rewrite.hpp) then removes gates: it replaces
four-input cuts with the best structure of a complete table and factors
larger cones again. A final balance exposes the result to cut enumeration.
Rewriting cannot introduce XOR nodes in this branch. The cover
still has access to the full cell library, including XOR gates.

The original structure can hide a saving, so every region is also mapped from
the rewritten ANDs alone. It keeps the smaller result when both meet the budget
of the region, and the one with the smaller area × delay² otherwise. The rewriter
only counts gates, so an output can end deeper. A region that is remapped for
the critical paths therefore also tries a rewrite that makes no output deeper.
A chain that computes nothing would hide that limit: the outputs behind it look
deep, and the rest of their logic could become as deep. Such chains go first, in
rounds that let no gate get deeper.

`--set pass.bsyn.topology=mixed` maps each region once, with a weaker optimizer
for the AND-only structure: it sweeps equivalent functions, balances logic and
mux chains, rewrites cuts and tries resubstitution with up to two new ANDs.

The optimized AIG is rebuilt on
top of the XAG one node at a time. An operand already proven equal to
an XAG node is that node, so structural hashing shares all the two
have in common and only the logic that differs is added. A new node is
compared with the XAG nodes that have the same random simulation
patterns. Two local proofs are tried: equal truth tables over a small
cut where the new structure starts, and equal operand sets for AND
trees that differ in association only. An equality neither proof shows
is missed, and that node stays logic of its own.

A proven node is a mapping choice of the XAG node. All readers read
one node, and its cut enumeration also offers the cuts of the other
structure. The cover can then change structure at any internal
function, not once per region. A choice that would read its own
function is dropped. The three ANDs of an XOR are no choice next to
the XOR node. An alternative outside the cover keeps its area-flow
price in the exact area rounds, so mapping both costs little more than
mapping one structure.

A node with alternatives keeps the cut limit once per structure. Its
own cuts and the imported ones would otherwise compete for one limit,
and the node would keep fewer cuts of either structure than a graph
holding that structure alone.

When a critical cone is mapped again with its late inputs, each late
output keeps the time it reached, in every topology. The input times
make the time of an output the one the design sees, so a miss is that
output's own. The first mapping has no input times and relaxes every
output by the worst miss of the region, which lets area recovery slow
each of them down to the latest one.

Use `-d backseed-mixed` to see the choices, the proven nodes, the
candidates and the node counts per region. `-d backseed-time` reports
the seed, optimization and mapping time of each region for any
topology. These are structures before gate sizing or placed wire
delay. The later backward search still operates as usual.

To isolate the first cover from subsequent
architecture trials and backward search, add
`--set synth.covers=false --set synth.backsynth.replay=off --set synth.backsynth.search=off`.
The emitted design still goes through normal electrical handling and
sizing. The per-region diagnostics describe the earlier mapping.

## Choosing an architecture

While the clock is missed, the cover search also maps the logic as elaborated, without
restructuring, as a `native` candidate. It competes
after the local trials and before generated arithmetic, within the same
timer budget and with the same trees as the other candidates. Explicit seed
selection suppresses this extra trial.

ABC and BSYN take the same architecture options. Leave the
choice at `auto` to let each flow choose, or pin a family for a comparison.

| Option | Explicit implementations | BSYN automatic policy |
| --- | --- | --- |
| `synth.adder` | `rca`, `cska`, `cla`, `prefix`, `brent`, `sklansky` | Start with Brent–Kung for sums from 8 bits with a delay budget (16 otherwise), comparisons from 8 bits and product carries. Use ripple below the thresholds. Try ripple with time to spare and prefix on a timing miss. |
| `synth.multiplier` | `array`, `tree`, `csa`, `tdm`, `dadda` | Dadda. |
| `synth.barrel` | `log`, `reverse` | Start with log and offer reverse for variable shifts. |
| `synth.memory` | `flops`, `macro`, `sram`, `sram_fit` | Shared preprocessing uses port eligibility, size and placement mode. Set `synth.memory.max_bits` for the threshold. |

With an SDC, automatic [ware](../ware/README.md) selection times the mapped
logic around each provisional block. A late block gets its measured input
arrival to output requirement interval, including when `synth.delay` is
explicit or placement follows synthesis. The assembled design verifies the
result. A fixed ware plan or source delay retains its own budget. On an
explicit-delay miss with an automatic sum and no variable product, BSYN
also offers Brent–Kung and Sklansky. Disabling covers keeps local pricing.

The memory choice precedes seed construction. There is no timing retry
between flops and SRAM. ABC keeps its own search policy,
including arithmetic option tuning with `synth.tune=on`. A fixed family
disables the corresponding automatic trial. Color and source policies
still apply when generating the individual operations.

## Selection and verification

* `backseed.cpp` retains the ordered PI, Q, PO and D interfaces, with state
  and clock semantics from the mapped blast. The direct path balances the
  entire root vector once. A shared node is a boundary of that balance. A
  chain of one operation that is read at every stage (a fixed-priority
  grant) is a prefix computation, so the balance builds it as one prefix
  network shared by all its stages. No gate is copied, and a stage takes
  the network's value only where that is shallower than the chain. A chain
  qualifies with at least eight stages, as a sum does, and only while it
  is the deepest operand of each stage. A network that leaves the last
  stage deeper than two thirds of the chain is dropped: wide cells already
  pack several stages of a chain, so a smaller gain in levels is none once
  mapped. The topology is the adder
  architecture: Brent-Kung for automatic and `brent`, Kogge-Stone for
  `prefix`, Sklansky for `sklansky`, and the chain as written for the
  ripple kinds. `pass.bsyn.prefix=false` keeps every chain as
  written. The other shared nodes stay boundaries: a direct seed copies no
  gate. See [Copies](#copies). An XAG value, a subject literal and a particular
  physical producer are distinct. The reverse translation includes expanded
  XORs and inner cells introduced by the native peephole pass.
* `backrequest.cpp` builds a bounded set of actual cells for a truth table
  and ordered support. It checks ordinary functions over 64 bits and grouped
  functions over up to 512 rows. Two-output cells use one pin permutation.
  Internal divisors are functions of the same leaves. A function with no
  cell of its own can take a cell with a pin pair on one operand and its
  complement (a select on an AO22 in a library with no mux). That operand
  must be a value at hand. The complement is one inverter, and the cell
  keeps the pin order of its match. At the request itself, a select on any
  operand between arms of at most three inputs builds both arms in parallel.
* `backsynth.cpp` traces actual setup endpoints including launch groups and
  limiting transitions. It checks drive strengths along the worst failing
  path before recursive search. Four consecutive AO21 or OA21 stages can
  precompute their response to a late input. Sibling branches can form a
  single seven- to nine-input cut. A window can retain a shared value, split
  readers or duplicate a full buffer or inverter when adding a reader.
  When a driver exceeds its fanout cap, the split sizes include the cap
  itself and the excess above it. The excess counts fixed sinks outside
  the editable occurrence. This lets a cut remove a tree stage even when
  an even split would leave both drivers overloaded.
  A definition change affects all its occurrences.
* The scheduler tries up to 24 candidates per round plus both orientations
  of one upstream request. One slot can test a group of up to 16 unary
  drivers together, so tied endpoints can improve in the same trial.
  A passing endpoint joins only when its driver exceeds an electrical limit.
  Each installed change counts toward commits.
* Equal bits of a bus are equally late. A proposal for one of them leaves the
  worst slack where the others hold it, so a lone edit that adds area is
  refused. For each of the first 24 proposals the scheduler looks, among the
  128 worst endpoints, for those as late as the proposal can make its own. From
  each it walks back through the pins the traced path used and takes the cells
  that stand to that root as the cone stands to its own: the same functions on
  the same pins. A member is an ordinary edit: its own window, the same
  request truths, the plan verified again. Up to 64 members install in one
  trial and commit or fail together. `tied` counts the members after the
  first. Members may share an inner cell of the cone in the same position
  (one select complement). A new inner cell that reads only nets the
  members have in common is built once and read by up to `synth.fanout.max`
  of them (16 when unlimited). Every member builds its own root. If the group
  fails to install or loses the timing comparison, the scheduler tries the
  lead alone within the remaining timer budget. A proposal an earlier one
  already carries as a member waits behind the others. Tying spends its
  own 200,000 credits per round, reported as `tie_work` separately from the window search. The shortlist gives
  another root a turn after two proposals for one root.
* [Cross-color edits](#cross-color-edits) can move a two-cell cut into
  the consuming color. `backedit.cpp` checks the live cone again and
  installs on a private copy.
  Only cells whose last reader has gone can disappear. The normal fanout
  trees and sizing precede these trials. All readers, setup and hold floors,
  modeled tree loads, loops and timing coverage participate in full timing.
  A journal times eligible single-occurrence splits to rank them. A net that
  is or would become a virtual tree, placed wires and multiple corners use
  rebuilds.
* For growth, require a worst-slack improvement and nondecreasing TNS.
  Once the design meets setup, slack is no longer worth any area: with
  one clock, an edit that grows the design must also lower
  area × delay^C, where delay is the period minus the worst slack and C
  is `delay_exponent` (2 in `auto` mode). With C = 0 a design that
  meets setup does not grow, and with `inf` slack alone decides.
  Re-evaluate the seed and incumbent at the proposed spacing. A passing
  endpoint must stay passing. By default a failing endpoint keeps the lower of its
  original and stretched slacks against each reference. At equivalent
  timing prefer less master area. The area scale excludes macros.
  Pin slew, capacitance and constrained fanout excess remain diagnostics.
  The window and replay acceptance checks use the resulting
  timing. Physical nets outside the virtual model retain their fanout caps.
  Rebind the winner and retrace. Reapply the sequence on the original
  hierarchy, regenerate timing-only SRAM models on a copy and check
  publication. No partial trial is emitted.

## Options

All names below use the `synth.backsynth.` prefix. `synth.mapper=bsyn` selects
`seed=balanced`, `virtual_buffers=auto`, `cone_target=0.8` and `aim=reachable` by default.
In a full flow with an SDC and fast timing it also selects `search=upstream`.
Otherwise search defaults to `off`.

| Option | Meaning |
| --- | --- |
| `seed` | `balanced`: associative balance and shared prefix chains. `clean`: also the SAT sweep, four-input rewriting, per-chain mux balance and resubstitution. `native`: the logic as elaborated, with the configured peephole pass. |
| `virtual_buffers` | `auto` times and prices virtual data trees through mapping. A synthesis-only run builds them at export. With the all-data repeater model, placement carries them to the stable global route. `true` explicitly requests the model. `false` disables it. |
| `cone_target` | Defaults to `0.8`: remap the critical regions against the times the design gives them, with this fraction of the longest clock period as the target, and repeat while it pays. A requested clock [within reach](#a-clock-out-of-reach) takes `synth.timing.window_percent` off the period instead when that is less. `0` maps them once against their ordinary budgets. |
| `aim` | `reachable` by default: while a requested clock is out of reach, the search works towards one that the design can reach, see [below](#a-clock-out-of-reach). `requested` always works towards the clock of the SDC. |
| `search` | `off` emits just the seed. `check` proves the seed and checks no-edit timing. `upstream` runs the backward search. |
| `prove` | `true` also requires a SAT proof for each mapped seed against the corresponding blast. A timeout fails this check. All installed edits always require exact cut truth. |
| `calls`, `rounds`, `work` | 110 timer calls, 4 rounds and 4,000,000 Boolean search credits by default. Calls include cover comparisons, timing controls, journal trials and reserved publication checks. |
| `cell_work` | Defaults to 4000000. Zero turns it off. A positive budget enables extra rounds on the final unplaced netlist. Each traced path selects the form, pin order and drive strength of all its stages together, on windows that take in the cells beside the path, and the rounds repeat until no path gains. Beside the slowest paths, every cell of the design gets a turn to give back speed it does not need. A buffer is a stage as any other: a stronger gate in front of it can take over its readers. The first round looks at the cells with [two outputs](#cells-with-two-outputs) instead, and another one does when the paths have gained slack since. The budget is a ceiling on the paths looked at, with one credit per window; no candidate is dropped by rank. See [cell selection and testing](cell_choices.md). |
| `cell_batches` | Defaults to 32, range 0 to 64. Each area batch targets the cell count divided by this number, with a minimum target of 256 chains. Smaller positive values let more local changes share a full timing check. Zero skips the area sweeps and keeps critical-path and paired-cell selection. |
| `cell_inputs` | Defaults to 9, from 6. Inputs of the largest window of the cell rounds. |
| `cell_gates` | Defaults to 9, from 2. Gates that a window of the cell rounds may replace, and that its new form may use. |
| `cell_trade` | Defaults to true. Lets the cell rounds exchange area and delay where area × delay^`delay_exponent` falls. The other endpoints then keep the slack of `critical_band_percent`. With `false` none of the late ones may lose any. |
| `clock_priority` | Default `false`. Offer the first path slot to the worst failing checked gate control. Keep the same path count and work and timing budgets. |
| `predict_clock` | Default `false`. Reserve the predicted clock branch delay on ideal-clock gate checks during BSYN timing. A gate with more registers than `synth.fanout.clock_max` gets a tree, and is timed with it. See [gate controls](#gate-controls). |
| `max_area` | Optional hard Liberty area limit on accepted edits. Zero disables it. |
| `strict` | Protect unstretched failing setup slacks. |
| `delay_exponent` | Rank whole covers that miss timing by area × delay^C. The default `2` gives extra weight to delay. Use `0` for area, `1` for area-delay product, or `inf` for timing first. Covers that both close timing compare by area, since slack past the constraint buys nothing. Only `inf` keeps ranking them by slack. The optional `auto` mode uses C = 2 for close failing alternatives and timing priority for the rest. |
| `critical_band_percent` | Protect 5% of each endpoint’s setup budget above WNS by default (range 0–100). Allow trades beyond the band when both WNS and TNS improve. A smaller cover may also cost each path this share of the failing delay, when [area and delay together](#trading-slack-outside-the-critical-band) gain. Zero disables these trades. `strict=true` takes precedence. |
| `critical_band_passing` | `true` by default: an endpoint that meets its requirement may trade slack by the same band, under the same conditions. With `false` no passing endpoint becomes late. |
| `price_copies` | Defaults to `true`. Charge each reader split for its area and rank by what is left. See [Copies](#copies). With `false`, rank without the area charge when a full rebuild confirms the journal estimate. |
| `tie` | `true` by default: offer a proposal in front of every endpoint as late as its own, in one transaction. `false` times every proposal alone. |
| `quadratic_percent` | Quadratic share of unplaced wire delay, 40 by default. A length ratio s scales wire C by s and delay by s × (1 + 0.4 × (s − 1)). |
| `def` | Optional prior placement DEF with `synth.lef`. Use matching pin positions and 15 inverse-fanout-weighted sweeps for missing cells. Estimate displacement along each axis from changes in local area. |
| `replay` | `auto` (default) selects `adaptive` for incremental BSYN searches. `off` skips replay. `only` tries cached edits without searching. `recover` retries a failed replay without one changed color at a time. `resume` also allows new edits. `adaptive` shortens that search after a stable replay. |

## Gate controls

With `--set synth.clock.report=true`, read `qor.bsyn.clock_controls` in
`--result-json`. Each integrated clock gate (ICG) control or recognized gating
storage data pin has a seed and selected snapshot. The reported kind is
`icg`, `latch` or `sampled` for an edge-triggered enable. The clock name
identifies the source phase and the edge describes the local Liberty check.
For example, a rising-edge flop behind an inverter can have clock
`clk/fall` and setup edge `rise`. Missing checks stay visible.
Rank is one plus the number of strictly worse finite setup endpoints. Depth
counts combinational drivers on the measured path. Crossings count changes
of hierarchy context. Fanout counts sinks of the control net. The minimum
record gives the early data transition and capture edge. Times are in ps.

A visit means the scheduler reached the path. An eligible visit found a
driver in an editable region. Limited visits hit a work or window limit.
Trials count measured proposals rooted on the current path, including
shared drivers edited for another reader. A trial can affect several
controls. Rejections count failed comparisons and acceptances count
installed winning transactions. Cached edits appear under `replayed`.

BSYN ranks timed enables with data endpoints by setup slack. For a long
sequence of conditional assignments, the cover search can
try a priority tree in the `clean` seed before the mapped window search.
The tree preserves the last matching assignment even when several requests
are true. This works with `clock_balance` off. The control report's `seed`
already includes cover selection. Compare `qor.bsyn.baseline` with
`qor.bsyn.seed` for the design-wide effect. To inspect the serial path, use
`--set synth.covers=false --set compile.aegraph.rules_disable=mux_priority_tree --set pass.bsyn.topology=xag`.
This disables early balancing in both LNAST and LGraph and keeps the AIG
alternative from rebalancing the chain during mapping. The clock-fallback
driver also accepts `pass.bsyn.topology` for its synthesis trials.

Either clock option requires a consistent closing edge and clock pin, setup
and hold tables for both transitions, and finite setup and hold slack on
every variable gate control. Both checks must match the closing edge of
a gating latch or the sampling edge of a gating flop. On integrated gates
the closing edge must also match the Liberty latch style. A control with
setup or hold tables borrowed from the reference view reports
`borrowed_arc` for that check. An incomplete check or a borrowed active
timing arc disables backward window
search and replay with `budget_reason=incomplete_clock_checks`. The same
rule applies if the Liberty models disagree on a cell used by the mapped
seed. The clock report records the cell and conflicting property in
`model_conflict`, even if later physical optimization removes the cell.
Trials that introduce conflicting cells increase the unsupported count.
These checks start on the mapped seed after cover selection. Changing either option
selects a separate edit cache. The ordinary standalone timing report
continues to use the design's clock constraints.

## Trading slack outside the critical band

Whole-cover ranking reuses measured setup slack and area including
virtual trees. For a single clock, delay is the period minus worst
setup slack. The exponent ranks covers that miss timing. Two covers that
both close timing compare by area for every finite exponent, because
slack past the constraint buys nothing, and weighting their delay would
only spend area.
In `auto` mode, delay weighting applies only with an active timing
window and delays within the critical band of the faster alternative.
Otherwise failing covers compete on timing. A cheaper alternative may
cost each path up to one critical band of the original failing delay. A
path with more slack than that has to stay on time, and with
`critical_band_passing=false` every path that is on time does. Total
negative slack has no limit of its own.
The slowest path and the mean slack of all failing endpoints are priced
together against the area, as in the cell rounds. Where clocks or ports
have [aims of their own](#a-clock-out-of-reach), the setup budget of the
limiting check gives the price of one ps. The allowance requires no
increase in electrical violations. Hold and coverage checks still apply.
Strict mode disables the allowance. Rounds of critical cones that work
for the requested clock keep timing priority, so that one edit can expose
the next limiting path. With an aim, which follows every gain, they may
trade like the other covers. Ranking adds no timer passes per local edit.

A cover that beats both the first mapping and the leading cover in worst
slack, total slack and area including repairs may get by with later
endpoints in every round: each one that already fails may lose one critical
band of its own setup budget. The number of electrical violations cannot
increase, and the hold, coverage, fanout and area limits still apply.

The edits that follow are compared with the endpoints of the first cover.
No single edit brings back what a cover gave away in one of these two
trades, so after a trade they are compared with the leading cover.

Covers are compared endpoint by endpoint, by name. A clock gate made of
logic is cells of a region, and every mapping numbers those again. The
check in such a gate is therefore called after the first register that it
clocks (`Timer::each_endpoint`), and gates in front of the same registers
count as one check, the tightest. Coverage also compares the number of
combinational loops (`Netlist::loops`). The timer opens each of them, and
how many pins that takes depends on the cells of the loop. More cuts in
the same loops are no loss.

By default, `synth.backsynth.critical_band_percent=5` uses each reference
endpoint's setup budget for the limiting transition and launch group.
The timer includes the launch-to-capture edge relation and any explicit
path budget. With no finite positive budget the ordinary guard applies.

For each reference separately, freeze the band edge at
`WNS + setup_budget × percent / 100`. An already late endpoint above
that edge may trade slack down to the edge if both WNS and TNS improve.
For example, with 5% and −100 ps WNS, the edge is −60 ps for an 800 ps
budget and −80 ps for a half cycle of 400 ps. A passing endpoint has the same
edge: one endpoint with little slack must not refuse a cover that is far better
for the design. With `critical_band_passing=false` no passing endpoint can
become late. Use `--set synth.backsynth.critical_band_percent=0` to disable the trade. Strict mode takes precedence.

Hold has its own floor. With ideal clocks every short path misses hold by
a few ps, whatever drives it, and a later stage pads all of them. A sizing
pass that makes the design faster nearly always moves one of these paths
by a small fraction of a ps. An edit may therefore bring an endpoint down
to the worst hold slack the reference already has, or to zero, less the
band percentage of the longest path. A deeper violation is of another
kind, like one against a clock with skew, and refuses the edit. Sizing the
realized fanout trees follows the same rule. Strict mode keeps each
endpoint at its own hold slack.

A stuck path must not hold up the others. The slowest endpoint can have
no edit left that helps it, while every edit of the paths around it adds
a load to a net that they start from too. In a cell round a failing
endpoint may therefore lose 0.05% of the longest delay when the total
slack gains and the area is worth it. The worst slack stays within that
distance of the best one that the design has had, so many edits together
cost no more than one. The backward search and strict mode have no such
allowance.

The existing spacing allowance remains independent. Coverage,
fanout and explicit area checks still apply. The comparison uses the
original design and the current winner. It grants no credit for presumed
RC improvement. See the [comparison](critical_band_asap7.md) for
the earlier fixed-width study and the percentage reruns.

## Copies

Logic is copied in one place, the window search, as one timed transaction per
copy. There is no limit on the number of copies. A copy has to earn its area.

One spacing control before the first round times the unchanged design spread
over 1% more area. The worst slack it loses, per unit of relative area, is the
exchange rate of that design and target. It needs no tuning for the design
size, as a cell is a smaller share of a larger design.

Each round journals up to 64 reader splits at fixed spacing and charges each
one its own area at that rate. A split that then does not improve the worst
slack is dropped before it takes a trial. The others are tried in the order of
what they leave. The rate only filters and orders: each trial is still timed
and accepted as any other edit. These journal timings are not timer calls of
the budget. A split the journal cannot time keeps its structural order.
`--stats` prints the rate (`area_price`, ps for the whole area) and the
splits dropped (`priced_out`).

## Virtual data trees

Leave `synth.backsynth.virtual_buffers` and `synth.place.virtual_data_buffers.realize`
at `auto`. With fast timing, post-mapping fanout trees and a cap of at least two,
BSYN times each wide net as a tree while the graph keeps its direct connections.
The model uses buffers from Liberty. A placement with the all-data repeater
model carries those loads to the global route. The chosen route must pass its
capacity check before the tree is built. A routed run without that check builds
the trees after global placement. A placement that stops earlier keeps
the virtual loads. When it writes a netlist or DEF with nets over the cap, the
warning `virtual-trees-delivered` counts them and names what builds their
trees. With or without an SDC, `--emit-dir synth-lg:DIR` builds a
separate synthesis copy at output time. Its buffers use the synthesis RC
estimate. The copy and its sizing never feed back into the placement seed,
the search journal or routing. Even an explicit request for early realization
leaves the routing graph virtual until the placement builds the trees.

A synthesis-only run builds the trees after the final cell rounds, so its netlist has no net
over `synth.fanout.max`. Each tree follows the plan it was timed with: the buffer
strength, the loads per stage, the urgent loads that stay on the driver and a stage
that shields a weak driver. That also holds below the cap, where long wires can ask
for several branches: one buffer in front of all loads would be another tree. The
loads of a net in one color are behind one cell of that color, so the driver sees
one load per reading color. Slots left on a stage go to the most urgent loads.

Before realization, whole-design sizing checks whether an electrically
overloaded driver can replace its virtual stage with a different drive
strength. The timer replans both the output and the nets feeding the new
cell across all occurrences of the definition. Direct drive must reduce
the total buffer count, fit the saved area, preserve setup and pass the
electrical checks. Required color isolation remains in place.

A single receiving region with two complete stages on every data
path can use two inverter levels. The timer compares characterized
strengths, reverses the edge at the first stage and counts both
levels. No intermediate inverted tap may feed a reader. On repeated
two-product mux gates, the planner favors equal power-of-two groups
when they fit the fanout limit. The pattern is a load hint only and
does not assume that the selects are mutually exclusive.

For a wide net with a fanout limit of F, each additional buffer adds
F−1 slots. For N loads a flat tree needs at least
`ceil((N−F)/(F−1))` additional buffers. BSYN compares that packed tree
with a balanced tree and evaluates characterized strengths and optional
driver isolation. It charges the full area of each cell. Saving a fraction
of the fastest tree's area allows up to that fraction of a 20% delay
premium on tight paths. For example, halving the area allows at most 10%
more estimated delay without increasing the buffer count. After the first
timing pass, a wide net can spend the slack above 20% of the longest
period to reduce its buffer count. Among the legal plans using the fewest
buffers, the timer prefers the fastest. This can select one larger cell
even when several small cells would use less total area. A changed tree
triggers a second setup pass. Packed trees give the most urgent loads the
shallowest free slots.

For a source cut by the timing constraints, BSYN chooses the lowest-area
legal tree, breaking ties by delay. The reset role follows buffers and
inverters across region boundaries. On a timed reset, the default planner
can switch to the smallest legal tree if its extra delay fits the slack
above the 20% guard, even for a mandatory entry below the fanout cap.
Tagging a reset does not create a false path or change the clock policy.

A required receiver entry is an extra stage. Weighted hierarchy ports,
deadline ordering, shared entries and long-wire repeaters can constrain
the topology. The flat count is a lower bound in those cases.

For the direct balanced seed with a delay objective, a load below the cap can
still dominate a path. BSYN looks at the drivers within
`synth.timing.window_percent` (capped at 20%) of the time the worst path
takes, so an unreachable period does not shrink the window. It compares the
direct delay of a data driver with the delay through each available buffer
strength. A heavy load with slack to spare, such as an output port, can move
behind the buffer alone. The urgent loads then stay on the driver.
It uses the Liberty arcs for combinational outputs and register launches,
including the transition at the buffer input. The estimated saving must exceed
0.01% of the critical path delay (the budget of the worst path minus its setup
slack). This optional step requires single-corner timing,
design sizing and a nonzero critical window and cell budget. The
savings of the drivers on the worst path set how far that path can improve.
A driver with more slack than that keeps its loads, and so does every
driver when none is on the worst path. The design would get no faster and
the cells would be area alone.

A hierarchy can force a different grouping of loads from the virtual plan.
With design sizing enabled, realization first sizes the new stages and their
drivers on the actual loads, including paths outside the critical window.
The area sweep also tries every buffer whose loads fit on the net in front of
it, primary inputs included. One on an urgent path goes only when no endpoint
loses setup. It tries removing a data buffer and changing its driver strength together,
including when the driver and sinks belong to different colors. Removing
an identity buffer reconnects its local edges without changing the region
ports. Cached regions therefore keep their interfaces. For a shared
definition fed by different drivers, the bypass must work at every
driver's existing strength.
For a register or macro driving another buffer or inverter stage,
retain the isolating buffer because later sizing can increase that load.
The combined load must fit the fanout, capacitance and transition limits
in every occurrence, including the changed load on the driver's inputs.
The final fanout check counts every direct load across regions and keeps
clock and reset isolation. A relaxed timing target still requires
electrical protection. The final timing check includes hold.

For the direct balanced delay objective, existing data buffers and inverters
also participate in realization. A critical branch can use a spare slot on
a primary input. When every child can absorb an inversion, the sizer tries
removing the shared inverter and selecting the opposite polarity for each
child. For example, an inverter feeding two buffers can become two parallel
inverters. The first trial uses the smallest compatible strength within 20%
of the fastest delay for that load, sharing the removed cell's area among
the children. On a primary input the first trial divides the original
driver's input capacitance among the children, allowing each child at
least its old pin capacitance. If that trial fails, a second can use the
larger of the two original pins on each branch. Later delay sweeps respect
the accepted pin load. A direct logic load or output on the fork prevents
this rewrite. The timer checks the whole change before accepting it.

Outside [relaxed setup](#relaxed-setup), one critical-window sweep follows with
[local sizing](#local-sizing-and-clock-requests), and up to four without it.
A design that passes with `synth.timing.window_percent` of its period
to spare by now recovers area instead, down to that window. When an output
buffer can go only by spending some of that port's spare slack, the bypass
must preserve the worst loaded setup slack, including on side paths.
Untimed outputs still have to preserve their loaded arrival. For the direct
balanced delay objective, when all endpoints pass by less than that,
removing a branch must preserve each affected endpoint's margin up to its
setup budget. The sizer can still improve worst slack by changing drive
strengths. If the ordinary window is empty, it ranks drivers relative to
the worst passing slack, subject to `synth.timing.max_cell_percent`
(a nonzero percentage admits at least one cell, however few the design
has). A
change can improve one of several tied outputs if it reduces the total
delay excess in that window while preserving worst slack.

For a shared driver with up to 32 sinks, the speed sweep can downsize
sibling data buffers and inverters together. It tries roughly half the
input capacitance, then the smallest available capacitance, keeping
each branch's polarity. The timer measures the reduced driver load and
the slower branches in one trial. A group must fit the remaining cell
budget and improve worst or total negative slack without degrading the
other. Clock and reset trees are excluded. After a successful group edit
without local sizing the delay sweep stops at 192 visits if area recovery
is enabled, leaving up to 64 of the 256 visits for area.

The balanced speed run then makes one area sweep. A design that meets its
clock gives up the slack beyond the window. One that fails can use the remaining
post-realization budget. For each exact setup relation separately,
the cutoff is its worst path delay times
`1 - synth.timing.window_percent / 100`. With the default 15% window
and a 500 ps worst path, paths shorter than 425 ps can give up speed
even if the target is 1 ps. A shared cell must qualify at every occurrence.
The timer checks every affected endpoint after each trial. Passing endpoints
stay passing, and late endpoints can lose slack only outside the protected
window. Worst slack cannot decrease during recovery, and total negative
slack must stay at least as good as before final sizing. A shared
endpoint keeps a separate guard for each launch group and corner.
Approximate setup relations still skip relative recovery.

After fanout repair, BSYN runs with realized data trees and
`synth.timing.local_sizing=false` can also
[downsize and collapse local data trees](../../pass/tmap/README.md)
against the achieved delay of each setup relation. This final pass uses
the same percentage even when the clock passes, keeps late checks from
losing slack, and leaves the special output drive policy below intact.

Final sizing checks the last buffer on each loaded data output even
outside that window. It ranks drive strengths by delay at the terminal
load, accounting for the extra input capacitance seen by the source.
The best two estimates compete on timed output delay without an area
penalty. Electrical limits and setup checks still apply.

If the virtual plan already missed timing, these sweeps visit at most
256 cells without local sizing. With it only the work budget limits them.
Strict, area-capped, check-only and search-off runs skip the
post-realization sizing step. The BSYN selection report describes the virtual
design. The final STA report describes the emitted netlist.
`--stats` prints `synth.fanout.realized` with the cells built beside the estimate.
A net below the cap gets the branches it was timed with for its long wire as well,
whether an input port or a cell drives it.
Without local sizing the trees can take [more rounds](#a-clock-out-of-reach)
when they reach an intermediate aim.
Set `synth.place.virtual_data_buffers.realize=false` to write the netlist with virtual
trees.

Explicit mapper-built or synthesis-only realized trees take precedence over
the implicit default.

* The native mapper keeps the fanout hint for cost estimation. It skips
  regional data tree construction. The assembled design supplies the
  actual consumers across colors, including primary inputs, and the
  driver region's fanout limit. Resets use their own limit. Clocks
  continue through the clock flow.
* All candidates keep data trees virtual, including cleaned seeds and
  generated WARE blocks. WARE prices input isolation in a private model.
  The assembled graph exposes the consumers of each input bit to the timer.
  A primary input shared by generated cells can have a virtual entry even
  below the fanout cap. Inverters used to implement logic remain real cells.
* Before global timing, native mapping and WARE budget the balanced
  branches and possible root isolation at the largest eligible buffer
  area. This applies even with `synth.tmap_wire_cost=0`. The assembled
  design score uses the timer's planned counts and selected strengths
  in place of that estimate. When a shared definition needs an entry or
  a driver shield, the timer charges all its occurrences. A broadcast
  feeding shared receiver entries can therefore include two stages even
  below the cap. Reported mapped cell area excludes virtual stages.
* The fast timer decides which nets need buffering from fanout, load,
  estimated slew and long wire delay. It selects a characterized buffer
  strength, considers shielding the source, and times each sink through
  the estimated stages and its wire share. Global placement and the
  selected global route can change the number, location and strength of
  the eventual buffers.
* `synth.fanout.deadline` says which sinks of a tree stay on the driver
  and see none of its levels. With `auto` the most urgent sinks stay
  there, next to the first branches or to one buffer that carries all the
  others. After a first pass over balanced trees, each tree with a late
  sink takes the number of kept sinks that gives the best worst slack,
  then the best total. A net on the critical paths that needs no tree may
  get that one buffer too, when it buys at least a thousandth of the
  longest path. Faster trees leave other nets on those paths, so the timer
  looks for such nets again, in up to six more passes. Synthesis, the
  netlist it writes and every timer of the placement use this order, and
  the global-route plan builds it. The wire
  of a stage goes with the number of loads it drives before the placement,
  and with the part of the net's area they cover after it. A color
  crossing gets no stage of its own. `true` fills only the slots that the
  first branches of a synthesized tree leave on the driver, and only where
  no passing sink is predicted to fail. `false` times every sink behind
  all the levels of a balanced tree in both steps. With these two a color
  crossing has an entry in the netlist of synthesis, which no sink of the
  other color bypasses. Keep the timing and the construction on one model: a
  mapping that was chosen for trees that nobody builds has its strengths
  and its critical paths in the wrong places.
* BSYN charges the estimated stages to its area limit and spacing proxy.
  If their area changes in a window, one extra timing evaluation corrects
  spacing using the new estimate. A full rebind replans the virtual nets
  before accepting edits or publishing. A virtual net's original reader
  count is recorded in `synth/fanout.json` with `virtual=true`. This audit
  describes the mapped graph before SRAM timing models are added. Use
  the STA report for the complete timing model's tree count.
* In `qor.bsyn.seed` and `selected`, `cell_area` includes `virtual_area`.
  The unplaced final STA report counts only emitted cells in `area` and
  `cells`. With trees kept virtual, add `virtual_buffers.estimated_area` and
  `virtual_buffers.estimated_buffers` once for the projected totals.
  A placed report with `virtual_buffers.estimate=true` still has
  outstanding physical realization.

See the [BOOM measurements](virtual_buffers_asap7.md) and the
[standalone handoff test](virtual_buffer_smoke.py).

## Seed alternatives

For unplaced backward search, the first mapped and sized design sets the
reference area for the whole run. That area includes the estimated virtual
buffers and excludes macros. If its WNS is negative, `synth.covers` evaluates
alternative mappings with the same BSYN timer at any design size. No
alternative flattens the design. The call budget bounds BSYN timing evaluations only. Set `synth.covers=false` to
skip these alternatives while retaining local backward edits.

Three rules keep the list short. A follow-up that would remap the critical cones with the forms an earlier
one already used is not run again. `native` is left out when the design goes on from regions that join the colors of the slow
paths: it keeps the colors apart and does not catch up. In a design with at least 16 regions, when fewer than a tenth of them hold critical paths and
a remapping of those cones is kept, the whole-design alternatives (`native` and the first `ware` round) are left out: they
rebuild every region to repair a few. Asking for a ware option by name still runs it. `--stats` reports both as
`selection already tried` and `skipped, few regions are critical`.

For each refused whole-design mapping, `--stats` gives the reason alongside the area and period ratios.
For instance, a faster mapping may leave more pins untimed. The log gives both coverage counts.
Joining regions can give a generated memory a different instance name. Before timing that mapping,
the search adds the new SRAM model to the setup and hold libraries and retains the original model
for comparisons against the starting design.

After a critical cone remap wins, BSYN checks which arithmetic regions are now on failing paths.
When the fraction of critical regions rules out the global ware trial, a focused trial can still try
the fastest generated implementation in those regions. Other arithmetic keeps its mapped logic.
The same timing budget and acceptance checks apply.

A cover 20% larger than the
reference pays 1.20× wire capacitance and 1.296× wire delay at the default
quadratic share. If it wins, the next edit and replay still use the original
area. The selected cover never resets the scale.

### Relaxed setup

For the default direct balanced search, BSYN optimizes for area when the sized design meets every clock with the
[timing window](#choosing-regions-with-the-baseline-timer) of the longest period to spare, clock-gate checks included.
More speed is worth nothing there, and the window stays as the margin for the wires that a placement brings.
Look for `synth.backsynth.objective=area` in the result recipe. This requires unplaced synthesis, design sizing and a cover
timing budget. Explicit round counts, replay-only and resume modes, pinned diagnostic seeds and placed searches keep
their requested behavior.

No whole-design cover competes for area. Each region finds its own small form against the
[time the design leaves it](#time-to-spare). BSYN then skips delay windows and keeps adaptive replay separate from delay
journals. Relaxed nets can take minimum trees. Sizing slows paths down until only the window is left, inside the window
too, within the slack guard, the electrical checks and the fanout limits. It switches to that mode as soon as a design has
the window to spare, also when it only gets there after its trees are built. Mandatory entry buffers restored at handoff
can be downsized without further rewiring. Use final STA for realized area and setup.

A multiplier has one row for each bit of a factor, so every mapper drops the bits
that only repeat the sign or are zero, and builds the columns that someone reads.
SystemVerilog writes such factors when it extends the operands of an expression to
its width. `getmask_short_factors` ([rewriter](../../pass/aegraph/README.md)) shortens
them in the graph, where generated multipliers read their widths. The lowering does it
again for the bits of one region. A sum that is the only reader of a product adds the
two rows of the Dadda tree itself, and the product needs no carry chain.

Automatic direct mapping also recognizes the zero test of an unsigned
product's complete upper slice. An upper partial product or a carry
across the slice boundary suffices to prove overflow. The circuit keeps
the lower columns and shares ORs of the high operand bits. This applies
to both objectives. Signed or truncated products, exported or shared
intermediate values, and explicit multiplier choices keep the regular
arithmetic flow. Explicit architecture settings remain in force.

### Choosing regions with the baseline timer

For a partitioned direct BSYN seed, `synth.covers=auto` follows the worst
setup trace at each selected failing endpoint. With unplaced balanced BSYN
and design sizing, the assembled baseline sets the matching window for
both remapping and cleanup. Each launch group, capture clock, corner and
setup budget gets its own worst delay. For a 500 ps worst delay against
a 1 ps target, the default `synth.timing.window_percent=15` selects paths
at or above 425 ps. With `--set synth.timing.window_percent=10` the cutoff
is 450 ps, and with 20 it is 400 ps. The next round measures the window again.

The backward cut search still visits shared logic on shorter paths.
Inside the window it can keep six matches, speculate on late inputs and
try duplication. Outside it keeps two matches, reserving room for the
cheapest implementation in ordinary cuts. A shared root uses its tightest
slack and the most conservative cutoff across setup relations.
The initial regional mapping runs before these measurements are available.

Setting the window or cell budget to zero disables this selection.
When the window is disabled or timing is approximate, the first cone
trial uses `synth.backsynth.critical_band_percent` of the setup budget
above WNS and cleanup can visit all failing endpoints. That separate
option still governs slack trades when accepting edits. All occurrences
of a shared definition vote for the same change. A trace through any one
occurrence can select it. The unit of remapping is a region, so other logic
in that region can also change. There is no claim of optimality inside a color.

### A clock out of reach

A clock that no netlist of the design can meet, such as the 1 ps period that asks for the best frequency, makes nearly
every path fail. Every region is then mapped and sized for speed, although only the slowest paths decide the clock. With
`aim=reachable`, the default, the search works towards a period that the design can reach:

1. The first mapping is made for the requested clock. `Synth_timing::clock_reach` finds the shortest period it passes.
   The clock is out of reach when the request is below `cone_target` of that period, which becomes the first aim.
2. The whole design is mapped again for the aim. Each region keeps the form it chose, and gets the arrivals and required
   times measured on the first mapping (`Cover_search::whole_design`). Regions off the slow paths come out small. The
   second mapping stays when it has the lower area × delay², with the shortest period it passes as the delay. One slow or
   large region must not hide what the others gain, so the two mappings are also compared region by region
   (`Cover_search::compare`). For a given period, each region takes the smaller of its two forms among those whose paths
   are in time. The period with the lowest area × delay² counts. When such a mix promises at least 1% more than either
   mapping, the regions that were better before go back to the request they had (`Cover_search::keep_lead`), and the design
   is mapped once more under the name `<mapping>_mixed`. The other regions come from the cache. The best of the three
   stays. The same holds for the mappings below.
3. The covers, the backward search and the sizing work against the aim. After each one the aim moves to
   `synth.timing.window_percent` below the shortest period the design passes by then, and never below the request.
   Covers compete by area × delay². The backward search and the final cell rounds go on where they meet their aim: it
   moves by the same step below what they have reached, and they time the design again for it. So the first aim may be far
   off. A tight one from the start would make too many paths late to tell which of them matter.
4. With `synth.timing.local_sizing=false` the aim also moves with the [fanout trees](#virtual-data-trees). They can gain
   far more than one step, for example with a buffer that takes a heavy port off a slow register. The design then meets
   its aim before the next paths had a turn. So the trees are built and sized again for the next aim while the last one is
   met. A round stays when it lowers area × delay². The first one that does not is dropped and ends the rounds. `--stats`
   prints each of them, and the recipe step `synth.fanout.next_paths` counts those that stayed.
   [Local sizing](#local-sizing-and-clock-requests), the default, builds and sizes the trees once, for the requested clock.

Paths that touch a primary data port get an aim of their own where they are slower than the register paths of their capture
clock. It appears with a `[ports]` suffix in the search log and the saved periods. Where they are faster they do not set
the clock, and share the aim of the register paths: a tighter one would only cost area.
Groups within reach keep their requested period. Fixed delay exceptions and hold checks keep their SDC values.
Every step that times the netlist, from the first sizing to the final setup report, uses the generated SRAM models.
Use the final `group=` lines for the measured limits.
Rounds that map the critical regions keep
the requests of the other regions (`Cone_plan::rest`). The aim is rounded to about 2%, so a small edit finds the cached
regions of an incremental run. `--stats` prints every move, `works_towards_ps` in `qor.bsyn` names the clocks behind its slacks,
and the final timing always uses the SDC. `cone_target=0` and `aim=requested` keep the requested clock.

### Time to spare

The first mapping gives every region the same share of the clock (`synth.delay_frac`), because nothing is measured yet. When
the mapped design meets its clocks, it is mapped once more against its own times (`Cover_search::spare_time`):

- Each output may get later by 90% of the slack it has on the whole design. The rest stays, because other regions of the
  path can ask for the same time.
- A region that would be smaller with more time tries its forms against those limits. The others keep their form.
- Colors [join](#one-region-for-several-colors) where there is time to spare.

The new mapping has to be smaller and still meet the clocks. Up to 1% too late also counts, since the steps after it gain
more than that, but then the area it saves has to outweigh the delay squared.

### One region for several colors

Colors keep an edit local, run in parallel and bound the memory of one mapper run. They also fix what that run sees. A path
that crosses several colors is mapped in pieces, no piece can move logic into the next one, and logic that two colors need
is built twice. So the first mapping uses the colors, and the next one joins some of them, up to `synth.backsynth.join`
subject nodes in one group (0 turns it off):

- **Along slow paths.** When the leading mapping misses its clocks, `Cover_search::join_critical` takes every net that crosses
  from the logic of one color to that of another within `synth.timing.window_percent` of the slowest path, and merges the two
  colors, least slack first. The worst path of an endpoint is not enough to tell which colors belong together. A color beside
  that path can be almost as slow, and its border would set the clock once the rest of the path is fast. The target of the
  group is a share of the period, as for the regions below.
- **To save area.** `Cover_search::join_spare` joins the colors with the most bits in common, over their size
  ([`color_groups.hpp`](color_groups.hpp)). Colors that read the same signals or the logic of each other need parts of the
  same functions. The outputs of such a group may use half of the slack they have. When the design misses its clocks, only
  colors that no slow path runs through join this way: every path through them is at least one timing window shorter than
  the slowest one. When it meets them, all colors do, also those on a path with little slack: a border there costs area too.

The next mapping cuts the source with these colors merged (`Cone_plan::groups`):

- Every node still belongs to one region, so no logic is copied, and a group is mapped like any other region.
- The regions outside the groups keep their requests, and so their cells.
- The name of a port depends on the logic around it, so the times measured at the ports go by the source pin that drives
  them. An output waits only for its readers outside the group. A bit that a member hands on without a cell of its own has
  the times of the logic behind it (`synth::passed_bits`).
- A register can read its input before the period ends, for example on the other edge of the clock. While its driver is in
  another region, that time is the required time of an output. Joined, only the design knows it, and the mapper would give the
  register the whole period. So each region and group names such registers and their times (`Cone_group::registers`).
- A memory in the region stays a box. The time its outputs come and the time its inputs are needed count like those at the
  ports.

The new mapping stays when it has the lower area × delay², or as described above when the clocks are met. `--stats` prints
the colors of every group. [After an edit](#after-an-rtl-edit) a group is one unit too, so a larger limit
saves area and makes an edit map more logic again.

### Remapping the critical regions

The colors fix what one mapper run sees, so the regions of a path have to agree on who is fast and who is small.
`cones_due` does it with times measured on the whole design (`Cover_search::clocked`). Each failing region gets:

- the arrival of every late input and the required time of every timed output, both from the clock edge. The registers of
  the region take the clock-to-output delay and the setup time of the library's register out of the period. The ones that
  read their input before its end get that time instead. Each launch
  group and transition contributes a deadline based on its own arrival. An output gets half the time it has to spare,
  because another region on its path may ask for the same time. The tightest deadline wins.
- a target below the longest period the design works towards (`Cover_search::path_share`). For a clock out of reach that is
  `synth.backsynth.cone_target` of the period, 20% less: a slow path that stays in the way of the others has to gain as much
  as it can. For a requested clock within reach it is `synth.timing.window_percent` less, 15% by default. The path only has to pass, and
  speed beyond the window costs area that the last sizing does not get back;
- a price: the area one ps is worth to the design under area × delay², divided by the number of places where the region
  stands. The design pays for every copy, and gains the time once.

The region then maps its forms one knob at a time from the best so far (`Region_driver::map_region`). With time to spare it
tries the smaller ones: ripple carries, a compact form that gives up depth to share reductions, and its own form with more
time. While an output is late it tries the faster ones: prefix and Sklansky carries, a shallow form of the rewritten logic
and a late input split to the last select. In both cases it tries cleanup, reversed shifter stages, word selects from a shared
decoder, shared word logic (below) and the rewritten logic. They all see the same times, so they compare inside the region, by
area plus the price of the miss, and only the best one costs a timing of the design. The miss counts every net with the best
buffer behind its driver. Sizing relieves a net with many readers later on, but it cannot shorten a long chain of cells, and at the loads of
the mapping the one would hide the other. A form that ends in a subject already mapped is not mapped
again. Source, region and command-line pins still apply. `-d region-forms` lists every form that is mapped.

After a win the design is timed again and `cones_due2`, `cones_due3`, ... follow. A round changes only the regions that fail
now. The others keep the request they were mapped for, and so their cells. A region mapped before keeps its form. When a
round loses, one smaller step is taken from the cover before it, with the regions of the worst paths alone. The rounds
end when one removes less than 2% of the violation, or after six.

Regions that share no color with the critical paths are never remapped. A design with one region has the same rounds after
its whole-design covers.

With `cone_target=0` the older single trial runs: it combines prefix carries, reversed shifts and cleanup on those paths
against the ordinary budgets, and `cones_late` can retry regions with measured late inputs. For each output or next-state
root it examines a cut of at most eight inputs and 32 internal nodes, computes both Shannon cofactors of a late input in
the shared XAG and uses that input as the final select. The first win ends that search.

Register-file generation requires a lowered array. Meeting timing still permits the existing area
recovery search. See the [PicoRV32 and operator measurements](cone_selection.md).

### Logic a word shares

`backfactor.cpp` looks for logic the bits of a word repeat. An arbiter gates each request with the same mask bit and sums
over a growing range: every output then builds its own tree. Two rewrites expose what they share. `split_repeated` turns
a cone that reads one signal many times into a mux of two simpler cones. `share_operands` gives trees that read
overlapping sets the pairs they have in common, so growing ranges end as one chain, which the balance builds as a prefix
network. Sharing costs depth, so the result is one more form: a region maps it when it saves at least 1/32 of its
nodes and keeps the cheaper of the two mappings.

The compact form shares in more places, because it may get deeper. It reuses an AND or XOR reduction across outputs that
differ by one operand. In a bank of at least three equal-width AND masks with six or more operands it groups repeated
adjacent pairs in sorted input order, the most frequent pair first. In a bank of masked muxes, a common enable and select
form two shared controls that qualify the data arms before they merge. Conditional updates that hold a bit when disabled
share their set and clear terms across the bits.

With an incremental workdir, unaffected regions come from the independent
baseline cache after the usual structural and binding checks. Each trial
owns its changed regions and sizing journal. The first trial can replay the
baseline sizes on unchanged cells. The driver still prepares and stitches
the hierarchy, checks shared loads, and times the assembled result. Selection
uses measured slack and area with global wire scaling. A cold region outside
the request is a heuristic choice for reuse, not a proven area minimum.

Use `synth.covers=full` for the original whole-design recipe comparison.
This is also the fallback for an indivisible design or a worst path with
no usable region binding. The [region regression](cone_selection_smoke.py)
changes the late inputs without changing the RTL to test a warm decision.

An incremental run maps the base and the last winner only. `synth/cover_choice.json`
in the workdir records the covers that lost and what each of them reached, with the delay of the
winner. When the winner gets more than 0.5% slower than that, the covers whose recorded result would beat it
now are tried again. All of them are when the regions that changed since the search hold more than a quarter of the logic, or when
a constraint changes. [Other options](#after-another-option) have a file of their own. Remove the file to force a search.

The same holds for the forms of a region. Its cache row has the choices it had and the form that won. When the logic of
the region changes and its size stays within 10%, the mapper builds that form alone. An edit often renames a region, because
the name goes by its registers and the logic behind its outputs. A region without a row under its name follows the row
that lost its region and shares at least half of the ports.

### Cells with two outputs

A half or full adder gives two functions of the same nets. In a mapped netlist neither has to be a single gate: a carry is
often a few gates beside its sum, or its complement. The search grows small cones back from a gate, through inverters
and reconvergent gates, down to as many nets as the master has inputs, and pairs two cones that end on the same nets. An
output the design needs inverted gets an inverter behind the master, and so does an input that both functions read
inverted. A difference needs that: its borrow is the majority of one operand, the complement of the other one and the
borrow before. Among bindings with the fewest inverters, the
timer compares pin orders and inverter strengths. Logically interchangeable pins can have different delays.
The window search also checks neighboring gates that share only some of their inputs when a master supports that
wiring. The first cell round looks across the whole design for pairs that save area, including those away from late paths.
A paired master is slower than the gates it replaces, so a path that is late or has just enough time refuses it. After each
sweep over the cells, and when no path gains anything more, the pairs have another round if the paths have more slack than
in the last one.

The two functions must end in one region for this. A region of plain logic without colors on its gates keeps its parts
together, also when they share no more than their inputs. One that holds registers or mapped cells is still split.

A batch of picks that breaks a fanout rule loses only the picks that built a cell on the nets the check names. When no
cell there is new, the search looks for the pick by halves.

### Dead gates and constants

The mapper sees one region at a time. The function it finds for a region can do without a signal that another region
computes, and a generated operator computes all bits of its result. [`dead_gates.cpp`](../../pass/tmap/dead_gates.cpp)
removes the cells that no output or memory of the design depends on: after every mapping, so that all of them
compare without such cells, and at the end. A port that loses its driver this way reads as zero, and nobody looks at it.
Registers and clock gates go too, with the logic in front of them, unless `synth.state_sweep` is off.

The same step folds constants over the whole design. A region does not know that every instance of its module ties an
input, or that the gates of another region found out that a signal never changes. A gate that reads a constant, or one net
on two pins, becomes the smallest library cell with what is left of its function (by the Liberty functions), or a constant
for its readers. The new cell is not larger, not slower at any load the old one could drive, and its limits are not
tighter; without such a cell the gate stays. Only what is constant in all occurrences of a gate counts.

Macros, the instances of the source and the functions of the gates in front of a clock pin stay as they are. A design with an
instance the timer has no model for keeps all its cells. An incremental run reuses the netlists as they were before this
step and then repeats the step on the whole design: a gate that an edit needs again is still there, and what the edit makes
constant goes.

### Whole-design control

Independent whole-design recipes can map and size concurrently for
unplaced direct BSYN seeds. The job manager admits workers
within `lhd.jobs` and the available memory. Each worker owns its input
hierarchy, trial netlist and cache. The coordinator
reserves timer calls for the earlier trials, including a possible virtual
tree correction and spacing control. It scores in recipe order. A winner
can move the [aim](#a-clock-out-of-reach) that the others of its group were
mapped for. They are mapped again then, from the caches that the run found, so
the result is that of one cover after the other, whatever fits at once. Ware plans
depend on the incumbent, so they follow this group. Depth recovery,
explicit DEF feedback and pair packing keep their own paths.

BSYN reserves memory for a whole group before starting any workers. The
estimate is one measured baseline peak per worker, plus the current process
footprint and outstanding reservations. The group must fit the shared
`lhd.ram_budget_gb` target (8 GiB by default, 0 disables that target),
the current `lhd.ram_max_gb` allowance and the job manager's half-RAM cap.
It must also leave 10% of host RAM available. If fewer than two trials fit,
the coordinator runs the next recipe serially. It scores each group and
releases losers before admitting another group. Checks at graph copies,
sizing and timing boundaries can cancel a group and retry serially if the
estimate was low. Memory can grow between checks. The soft target limits
concurrency and does not reject a design. `--stats` reports group widths.

The selected graph is the one measured before SRAM timing substitution.
The coordinator publishes it with its seed bindings, mapping report, color
index and sizing results. A cold winner's report now shows its original
cache misses.

In `--bench`, `pass.tmap.covers` records elapsed time for concurrent work.
The trace shows the individual recipes and their nested operations as
worker slices. Their durations overlap. The serial comparisons appear
under `pass.tmap.backcover` and copying a winning alternative under
`pass.tmap.publish_cover`. The sizing counters include all workers.

Each alternative must preserve setup and hold floors, endpoint coverage,
physical fanout limits and TNS against the first cover. Area growth must
improve WNS. Among eligible covers, prefer better WNS, then better TNS,
then lower area. A new setup failure can reject a large WNS gain. Use
`--stats` to see each trial and the first blocking endpoint. BSYN checks
the winning graph again at publication, then spends the remaining calls on
that graph alone. The comparison reserves room for publication and skips
alternatives if fewer than eight calls are available at entry with virtual
data buffers, or six without them. Ordinary mapping and sizing keep their own budgets.

A run that places its netlist compares the same candidates. Explicit depth
recovery and runs with backward search disabled retain their existing
selection paths.

Every seed maps the blast after its own cleanup. The region driver
honors explicit adder, block size, multiplier, barrel and per-region
settings when building the blast. The following recipes change the seed.

| Cover | Change |
| --- | --- |
| `clean` | `seed=clean` (SAT sweep, per-chain mux balance, resubstitution). Offered for `balanced` only. |
| `sklansky` | Try a Sklansky carry network when a sum feeds a product and the adder is automatic. |
| `prefix` | Try prefix for an automatic carry network when a sum, comparison or product is present. Shared chains follow it (Kogge-Stone). |
| `reverse` | Reverse the stage order of automatic variable shifts. |

The BSYN cleanup trial allows 34% estimated Boolean cost growth for mux
balancing. A priority tree can need one extra group-select OR per
three-AND mux. Each rebuilt chain must get shallower and no output may
get deeper. The cover comparison still checks the mapped design's timing,
endpoint coverage and `synth.backsynth.max_area`.

The window search then starts from the kept seed. A design that meets its
target publishes the seed it asked for. So an explicit `seed=balanced` can
publish the `clean` seed on a failing design: for a single controlled
comparison use `--set synth.covers=false`. No alternative copies shared
logic: fixed-priority chains get a prefix network, and the window search
makes the other copies one at a time.

Tied transactions trade a little area for frequency; seed alternatives help
the designs that miss the target; pin-pair cells mostly save area.

`pass.bsyn.prefix` (on by default) builds the shared-chain prefix
networks; it helps fixed-priority logic such as FIFOs, arbiters and priority
encoders and leaves sums and products unchanged.

## Multipliers

BSYN lowers every unpinned product with Dadda. TDM compresses the
earliest signals of a column first, so on equal arrivals the last compressor of
each column waits for the latest carry of the one before it: the matrix is
shallow at each bit and ripples from bit to bit. On a pipelined multiplier
Dadda met timing where TDM missed it, with less area.
See the [datapath comparison](datapath_asap7.md).

Dadda reduces the partial-product matrix in parallel stages. It uses the
same signed encoding and squaring shortcut as TDM. When an unsigned
product fits at full precision and its sole use is a positive term of a
local sum, the two remaining rows go straight into the sum. This saves
one carry propagation for each such product. Exports, shared products,
signed or narrowed results and source policies retain the product boundary.

## Synthesis work bounds

[SizingCost.lean](SizingCost.lean) models visits to cut pairs and timing
pins. Run `lean -DwarningAsError=true synth/bsyn/SizingCost.lean` from the
repository root. The proofs concern the stated work model. They assume an
ordered timing trace and explicit bounds on the candidate lists and trial
work. They do not verify the C++ implementation or predict wall time.

Let N count nodes, pins, net connections and timing arcs in the expanded
design. Count generated logic, repeated instances and realized buffers in N.
Use a fixed cell library, bounded cell arity and a fixed number of timing
corners, launch groups and synthesis alternatives for these estimates.

| Step | Work to track |
| --- | --- |
| Shared XAG construction | One traversal costs O(N) with expected constant-time hashing. Count each synthesis alternative separately. SAT and rewrite searches need separate budgets. |
| Technology mapping | At a binary node the mapper visits the product of the two input cut counts. With at most K cuts on either side this is at most K² pairs per node. Include trivial, forced and adaptive cuts in K. Truth matching, deduplication and ranking also depend on cut width and candidate count. |
| Fanout and timing | Scanning each net once costs the sum of its fanouts. A forward or backward DAG pass visits O(N) pins and arcs. Charge extra passes, net sorting, tree alternatives and clock analysis separately. |
| Trial sizing | Count the affected pins and arcs for each trial, including retries and commit replays. The edit queue adds up to a logarithmic factor per queued pin. A fixed number of sweeps bounds neither the downstream cone nor the work of an individual edit. |
| Endpoint checks | WNS and TNS refresh dirty 64-endpoint blocks and reduce all block summaries per query. With E endpoints, Q queries read Q × ceil(E/64) summaries. `tns_below` scans E endpoints. Setup protection scans the edit journal since the mark. |
| Realization and cleanup | Charge the traversal of the expanded trees, each local trial and the final whole-design checks. |

The sizer groups related edits when the setup guard allows it. A trial
electrical query advances the forward queue only through the requested
pin. Later queries resume the same queue until another edit. Rollback
discards the remaining work. A changed input arrival with identical slew
and reachability can reuse the arc delay, while the timer still selects
the winning predecessor. Direct changes to loads, cells or active arcs
force normal evaluation.

A chain with a trial at every position can require N(N+1)/2 visits.
Limiting trials per cell alone leaves that quadratic case intact.

### Sizing work budget

`synth.timing.work_per_pin=auto` gives BSYN 1,536 work units per pin in
the expanded timing graph, with a minimum allowance of 64 million units
so smaller designs with deep cones can finish their search. Other mappers
retain unlimited work in auto mode. A positive integer sets the rate
explicitly without the minimum. Use
`--set synth.timing.work_per_pin=0` to reproduce the unlimited search.
The rate is part of the sizing history key.

Each cover gets an independent allowance. Its optional depth feedback
uses the balance. Sizing after tree realization gets a fresh allowance
based on the realized graph. Parallel workers therefore cannot change
each other's search order by finishing early.

* Charge a unit per incremental queue pop, propagation attempt, electrical
  pin probe, endpoint or block summary read and setup journal entry
  inspected. Rejected trials count. A fresh timing evaluation carries
  the previous count forward.
* When area recovery is enabled, stop delay trials at seven eighths of
  the allowance. If the last delay sweep would no longer fit, keep the
  first tenth of the critical cell ceiling in rank order. Among the rest,
  try new cells, successful moves and cheaper retries before previously
  rejected edits costing more than the average visit. Preserve rank
  within each group.
* Stop at edit boundaries. Finish or roll back the last admitted group
  and retain the final timing and electrical acceptance checks. With
  `--stats`, the sizing and realized records show the work, limit and
  whether a cutoff was reached. A delay cutoff can leave unused area
  budget.

For one sequence of admitted groups, the charged work is at most the
allowance plus the largest group. The Lean model proves a linear bound
on that count if the largest group itself costs O(N). Full evaluations,
history replay, candidate construction, queue overhead and the number of
covers need separate accounting. This does not bound elapsed time.

## Sizing large candidate mappings

Constrained BSYN with virtual loads uses [local sizing](#local-sizing-and-clock-requests)
by default. For comparison, set `synth.timing.local_sizing=false` to use
the previous schedule. Its `synth.timing.fast_candidates=auto` bounds work
on competing mappings when design sizing runs with fast STA, an SDC,
post-mapping trees, a data fanout cap of at least two and a setup window.
The crossover is the first design size above the minimum BSYN work allowance
(41,667 bound pins at 1,536 units per pin and a 64 million minimum). Changing
`synth.timing.work_per_pin` changes the budget independently. Set
`synth.timing.fast_candidates=false` to compare with the broad search or
`true` to use the bounded search even on small mappings.

* Keep the current strengths if no endpoint in the window is late. Otherwise,
  choose the worst instance of each editable endpoint driver. Instances
  of one definition share the edit. Every instance contributes to timing.
* For up to 32 paths, use the path trials of
  [local sizing](#local-sizing-and-clock-requests) on the limiting traces.
  For larger windows, try adjacent strengths together with
  [frozen criticality](#comparing-sizing-with-frozen-criticality). Check
  after each sweep. A failed batch can retry once without the changes
  implicated in the regression. Allow at most three batches in total.
* If no batch survives and work remains, use the path trials on the worst
  paths. They end after four paths and trials in a row without a gain with
  virtual data trees, or 32 with trees already built.
  Updated loads, setup, hold and electrical checks can veto changes.

The comparison uses the current buffer model and keeps the existing
realization point, final sizing and timer-call budget. The winning mapping
can change. Compare final STA at the requested period. The `--stats`
record `bounded candidate` reports the number of late endpoints before
grouping and the search used. The selected and other sizing times sum
the time inside the calls, including any overlapping workers.

## Local sizing and clock requests

`synth.timing.local_sizing=auto` selects local sizing with fast timing, an SDC,
post-mapping fanout trees, virtual data loads and a data fanout limit of at
least two. An explicit `fast_candidates` setting selects the comparison
schedule while local sizing is automatic. Explicit `local_sizing=true`
takes precedence. The clock schedule and arrival credits remain opt-in.

```sh
lhd synth design.v --top top --workdir W --stats \
  --set synth.liberty=cells.lib --set synth.sdc=design.sdc \
  --set synth.timing.local_sizing=true --emit-dir synth-lg:delivery
```

With placement in the same invocation, `synth-lg` writes a separate
realized and sized GraphLibrary from the selected synthesis mapping.
The placement input retains its virtual data loads. The slot requires a fresh
mapping and a separate output directory. A synthesis-only run with automatic
realization already has the final graph available to write. When a physical
run stops at `--until pass.bsyn`, the ordinary `lg:` and `verilog:` slots also
use the separate output copy. The reusable `synth/net` stays virtual.
Continuing from that checkpoint leaves the delivered files in place.
A restart that maps again (`--from pass.bsyn` or earlier) writes
`synth-lg` again, and the other two when it stops at the mapping again.

Local sizing changes one gate on each of the latest paths and times these
changes together. The next set is twice as large when all of them helped, and
a set that did not help is halved to find the changes that do. The
[sizer notes](../../pass/tmap/README.md) list the rules and when the search ends.

The setup window takes the endpoints near the worst one of each launch and
capture relation. The timer cannot tell these relations apart exactly when
the early and late arrivals of a clock differ, as with a source latency for
each. Local sizing then compares the endpoints with the same capture clock
and budget, and the candidate line says `window by endpoint`.

The candidate statistics count all sizing trials, including rollbacks.
Changes timed together count as one trial. The `evaluations` are the timings
of the whole design. The first one sets the starting point. The second checks
what the trials changed, and a candidate that kept none of them does without it.
The selected and other mapping times sum elapsed time inside the calls.
They can overlap. The first published mapping supplies a sizing plan to
other covers. A candidate's own validated cache entry takes precedence.
A final cell round needs four timer calls, or seven when virtual loads
can require a second evaluation of the wire estimate. The virtual search
reserves seven when there is also room to compare a cover. Local sizing
reserves its round first. The statistics show calls, work and why each
cell pass stopped.

The BSYN report's `path_schedule` uses the limiting setup and hold traces of
the seed. It reports the optimistic period from loops and port chains,
paths at the limit, and the effect of bounded shifts. The checks can belong
to several clocks. The bound of the period (`free_lower_bound_ps`) needs one
full-cycle period for all of them and is left out otherwise. `period_ps` is
the shortest clock period, and slacks within 0.1% of it count as equal.
Without a setup check the report only gives the reason (`skipped`). If the
bound of the limiting loops and port chains misses the current aim
(`blocks_aim`), the worst of their checks gets the first structural search
of a round. The worst remaining slack orders all the others, because a wide
datapath has more such checks than a round has paths. A different launch can
become critical after a change. Only the timer's actual setup and hold
results decide acceptance.

Two additional switches imply local sizing and are also off by default.

* `synth.backsynth.arrival_credit=true` gives groups of two or more bits on
  one clock net a common request of at most 5% of the period in either
  direction. A second solve checks the tied groups. Port paths, unknown
  hold checks and multiple clocks receive no credit. Requests affect
  search order. The `reserved` array lists the checks that lend setup
  or hold slack. Search and final cell rounds protect the amount used at
  each check. Discretionary area recovery is suppressed. PCRS receives
  the requests.
  Synthesis reports timing without the predicted shifts.
* `synth.backsynth.retime=true` tries a local forward or backward move of
  a two-input XOR or XNOR across two compatible registers. For a forward
  move one Q must feed only the gate. A backward move needs the second
  data input on a sibling register. The other Q stays observable.
  The original register names remain.
  The new state is the gate function of the old pair and the unchanged
  second bit. The proof exhausts the transition relation and checks reset
  and initial values. It rejects unsupported state and shared definitions.
  A kept move needs a fresh timing gain. Its proof is recorded in
  `bsyn.retime`. Pre-move structural choices for that definition are
  discarded. A rebuild proves the move again.

### Comparing sizing with frozen criticality

With `synth.timing.local_sizing=true`, two independent experimental options
accept 1, 2 or 4 sweeps per timing evaluation. Both default to 0. Use them
before lending any slack. The experiment does not support arrival credits.

* `synth.timing.frozen_sweeps` replaces local path trials on each mapping
  with adjacent drive steps on late cells and loads of late drivers.
* `synth.timing.frozen_handoff_sweeps` tries adjacent steps on the realized
  synthesis winner, including area recovery, before joint tree sizing.
  The two steps share the original work budget. A placed run without a
  synthesis netlist to export warns that the option has no effect.

Each sweep visits loads before drivers. It charges input capacitance changes
immediately to the real driver or the last predicted buffer. A cell can change
by one strength per sweep, always in the same direction until STA runs again.
One incremental forward propagation checks the whole batch. If setup fails
or the score fails to improve, the timer rolls it back immediately.
Before keeping any batch, a fresh evaluation rebuilds the wire estimates and
tree predictions and checks every occurrence, including hold and electrical limits.
As in the path trials, an endpoint that fails may lose slack down to the worst one.
A clock may not fail by more than before. When the limit on changed cells ends a
sweep, the next sweep or batch goes on at the first gate that had no turn.
One retry can hold the changed cells on failing paths and their side loads.
At most three batches run, including the retry.

Use `--stats` for visits, moves, reversals, checks, rejections and elapsed
time. The `screened` count covers batches rejected before a fresh evaluation.
The evaluation count includes rebuilding the last good state after a failed
fresh check. It excludes the common initial timing. The per-candidate lines
for worker jobs land in the `pass_tmap_covers` step log.
For a separate diagnostic
run, add `-d frozen-sample` with `--stats`. It times up to eight individual
first steps per sizing call. An agreement means WNS improved, or WNS tied
and the deficit fell at the original window limit. Exclude these diagnostic
runs from speed comparisons.

## Reusing design sizing

See the [Rocket and PicoRV32 measurements](sizing_asap7.md) for sizing
time, search scope, mapped slack and equivalence checks.

Unplaced incremental BSYN saves a sizing plan under each mapping cache's
`sizing/` directory. Each round of a cover has its own plan. A plan records the ordered pin swaps and tree
edits and the final drive strengths for each definition. The build,
Liberty, SDC, load, wire model and sizing settings enter the checksum.
The connection signatures include the resolved virtual fanout limit
on each net, so a change in net role can reopen affected cells even
when the global cap stays fixed.

On the next mapping, the sizer binds and times the current hierarchy.
It checks each saved move on the live pins and legal cell variants.
It searches changed definitions, plus the immediate cells on the other
side of their nets when cross-color search is enabled. Changes to
connections between otherwise reusable definitions also reopen just the
boundary cells. This expansion stops after one edge. All occurrences of
a shared definition still take the same decision. A fully matched plan
needs no sizing sweeps. The timer still recomputes delays on the entire
design. A move beside an edit can fit no longer, for example because its net
has more loads now. The sizer then goes on without it and searches that cell
and the cells on its nets again. If the usual final WNS/TNS check
fails, it discards the trial and the plan and runs the full search. When
that is refused too, no plan is left and the next mapping starts with a
full search.

`--stats` reports full, local and replay-only sizing calls. A full call had
no reusable plan and can still use bounded sizing. Check `bounded candidate`
for the search used and `frozen candidate` for moves timed together.
The trial count covers the path trials and can be zero even when a
frozen batch changes strengths. In the scope line, boundary cells
count both as reused starting points and as cells open to search.
`pass.tmap.size` measures the sizing calls. Sizing plans follow
`lhd.incremental` independently of the later Boolean edit journal.

## Cross-color edits

BSYN considers two adjacent gates on a timed path. For example, an AND in
A and an OR in B can become one AO21 in B. The tracer checks the physical
driver at B's input and walks back through graph ports, concatenations,
constant slices, masked writes and constant shifts. It tracks a single
bit at every step. The walk can ascend to a common parent and descend to
the source, with a 128-step bound. Dynamic indices, implicit extension,
loop ports, additional logic and ambiguous drivers stop the walk.

A private scalar route can carry the first operand in place of the old
value. Packed or shared paths keep their other readers and lanes. BSYN
routes the operands on additional scalar ports as needed. If a producer
can supply all operands from existing scalar input drivers, the parent
can tap them without changing the producer. This works even for a
repeated producer. A child whose interface changes must have a single
site in its parent and no sites elsewhere. A repeated common parent
then applies the same edit to every occurrence. BSYN checks the combined
truth table and retimes all occurrences together before committing.
It does not clone a definition to specialize one instance.

With a named incremental workdir the native mapper saves each color's
**pre-edit** body and Boolean pin bindings under `bsyn_cache/tmap/`. Every rebuild starts
with these independent bodies. Changing A can rename B's generated
boundary ports. B can still hit when the numeric interface, mapping
recipe and exact structural comparison agree. A changed pin layout or
failed comparison forces a miss.

The separate `*.edits` record names the parent, both colors, their
structure fingerprints, the consumer operand, the route through named
ports and bit selections, every modified wrapper and the source's
`read` or `write` role. Replay retraces the connection in a fresh copy
and checks this record before moving any operands. The consumer is always written. A stale crossing is
skipped as a unit, along with later edits that rely on its changed
ports. A read-only source remains eligible for independent replay.
Rebuilding a neighbor never requires undoing a patch in the saved
mapped body. The default search runs again on the assembled seed.

## Clock control balancing

`synth.backsynth.clock_balance=true` gives the worst failing checked gate
the first path slot, as `synth.backsynth.clock_priority=true` does. It also
tries one grouped rewrite in an existing trial slot each round. Both options
default to false. Missing setup or hold coverage blocks this search and replay.

A priority mux on a mapped control path can contain consecutive two-input
NAND stages. A pair maps a late input `x` to `(x & p) | ~b`, with `p` and
`b` the other inputs. A run of pairs can compute the response to zero
and the product of its propagate terms before `x` arrives. Only two gates
then depend directly on the late value. A NOR chain uses the Boolean dual.

BSYN takes up to sixteen disjoint windows along that path, within editable
combinational definitions. Each contains two to four pairs and up to nine
independent leaf inputs. The path must enter through the latest leaf.
The replacement must match every truth table row, including simultaneous
requests. Later rounds can combine adjacent rewritten segments. Consumers
are edited before producers so the journal can check the original input
bindings in the same order. Other readers keep their drivers if needed.
The usual whole-design timing, endpoint, load, area and publication checks
apply. The search may reject a faster gate when unrelated data paths lose
slack. The `clock_balance_trials` and `clock_balance_commits` fields in
`qor.bsyn` count grouped trials and wins in fresh search. Replayed windows
use the existing `replayed` counter.

## Replay and reporting

A named incremental workdir stores dependency-ordered Boolean transactions under
`bsyn_cache/backsynth/`. BSYN and native mapper code, Liberty, top, mapping
recipe and `tie` identify a file. The critical cones a run picked are not part
of that identity: they follow the edit, and the other colors keep their history. Each edit validates the subject, support, live masters,
readers and function. Packed input bits bind to the port declaration and bit index.
Tied edits in one definition share a private copy on replay. If a member fails
validation, BSYN discards that copy and retries the edits individually.
Timing is always checked again. A stale edit and dependent
uses are skipped. The later edits were chosen for the buffer trees as the search
had them, and it puts the [planned trees](../../pass/timing/README.md) in order
again between its batches. The file notes after which edits that changed a tree, and
the replay does it at the same places. This takes a few more timings of the design,
which are no timer calls. By default a failed combined replay restores the seed. Recovery
tests all changed colors in name order until a subset passes or the timer
budget runs out. This includes side loads, upstream drivers and area changes.
Recovery never proposes new edits. For a warm measurement
run the **full** command with `--set synth.backsynth.replay=only`. A bare workdir
rebuild can exit before synthesis.

For incremental BSYN, reuse the same `--workdir` after an RTL edit.
The first run searches normally and saves accepted edits. Later runs
with the same options automatically try adaptive replay if a matching
journal exists. A missing or incompatible journal leaves the full search
budget available.
The automatic policy skips replay for scratch runs, other mappers,
disabled or check-only searches, and zero rounds. To skip only the
BSYN journal on input, set `synth.backsynth.replay=off`. What runs without adaptive replay leave
is [only for runs like them](#after-another-option). To disable reuse
across all stages in a named workdir, set `lhd.incremental=false`.

On reuse,
BSYN installs the journal on the new seed, retimes the result and verifies
it with a fresh bind. A complete, accepted replay qualifies for a shorter
search when all of the following hold.

* The SDC matches the last saved mapping.
* Endpoint names and finite setup, hold and launch-group checks match.
  There are no loop cuts, unclocked endpoints, unresolved sinks or unsupported cells.
* The traced worst setup path has the same clock, instances, masters, pins
  and transitions. Worst slack holds or improves.

The journal records these signatures at the existing publication check.
They affect the budget only. Every edit still passes the ordinary checks.
Stable replay targets a quarter of the calls remaining after replay, with room for
pricing, one trial, spacing checks, retrace and final verification. Work
already spent on covers and replay counts against the same limit. A miss,
partial replay, rejection or timing change keeps the full configured
limit. Neither mode resets work credits. See the
[PicoRV32 and Rocket comparisons](adaptive_asap7.md).

**Incremental scope.** An adaptive run also limits *where* it searches. Every searching run with a
named workdir saves the worst setup slack of each color beside the journal
(`*.regions`). A color that a run left closed keeps the value of its last
search, so small losses of several runs add up until the color opens. On the
next run the search may edit only these open colors:

* colors mapped again (their seed did not come from the mapping cache);
* colors that held a journaled edit that did not replay;
* unchanged colors whose worst slack, after replay, is worse than the saved
  value by more than 1% of the critical path delay and below what the whole design ended with. An edit
  propagates to a neighbor only through timing, and a color that is still
  faster than the design was has nothing to win back. For the cell rounds that
  is also true of a color that still meets the requested clock.

The path walk keeps the worst endpoints whose traced path has a driver in an
open color. A cross-color window needs one open side, so an edit reaches
across a boundary to its unchanged neighbor and stops there. With no open
color the search is skipped and the replayed journal is the result. An edit
that only changes comments therefore costs the replay. A missing sidecar,
a non-adaptive replay mode or `synth.backsynth.scope=false` searches every
color. The journal itself is unchanged: it keeps the edits of the last run
that committed any, so an edit that is reverted later still replays them.

### After another option

The records of a workdir say how its last run went on: the form that won in each region, the sizes, the requests and the edits of
the search, the other mappings and the covers. Under another option that is another search, and a run that went on from it would
not end as in an empty directory. So each set of options has records of its own. `bsyn_cache/policy` is the digest of what
decides, besides the design and its constraints, how a design is mapped and sized: the given options with the content of the files
they name, the top, whether the run places, who builds the buffer trees, and the density of the wire estimate. The options of
placement, clock tree and routing do not count beyond that. Neither do the SDC, `lhd.*`, `synth.backsynth.replay` and what only
reports: `synth.lint.*`, `synth.depth.report`, `synth.fanout.audit` and `synth.clock.audit`.

A run with another digest moves `bsyn_cache` to `bsyn_cache_others`, together with `cover_choice.json`, `ware_plan.json` and the
search report from `synth/` (`switch_records`). It starts as in an empty directory, or from the records that a run with its
options left. The last two others stay. A run without records of its own gets two things from the last run, if it asks for them:

- the journals, without adaptive replay (another `synth.backsynth.replay`, or no search), where `off` only passes them on to later runs;
- what the last placement measured, with `synth.timing.targets`, `synth.backsynth.def` or `pass.bsyn.record_wires`, and for
  [generated blocks](../ware/README.md) in a placed run without a timed comparison of whole designs, such as `synth.covers=false`.

The next run that does not ask starts without them.

What a run without adaptive replay leaves is not how a search goes on. So it works in a copy of the records, and later runs like it go
on there. The next run with adaptive replay, the default, takes the records as they were and drops the copy.

A changed SDC is like an RTL edit. The run searches from the start, but with the sizes and requests that the last one left, and can end
with another netlist than in an empty directory. Compare clock periods in separate directories.

The [regression](option_change_smoke.py) compares a changed option, and the way back, with empty directories.

### After an RTL edit

With a named workdir a color goes through a step again only when its logic changed, or when the edit made it limit the
design. An edit of one color therefore maps that color, and the group it is joined in. The colors and
groups that only read it stay.

The mapping cache compares the original logic of a region with the recorded one, not its name, and the request it was
mapped for. An edit moves the times of the whole design, so a run that asked every region for exactly what it measures
would map all of them. `bsyn_cache/backsynth/requests` (`Cone_record`) therefore keeps what the last run asked for:

- An [aim](#a-clock-out-of-reach) within 5% of its last value stays there.
- A region or group with the same logic keeps its earlier request while no time at its boundary moved by more than
  `synth.timing.window_percent` of its target. A move that asks for less speed, such as an input that comes earlier, may be
  twice as large, because the cells of the last run still do. The limits of target and price are half the window and twice
  the window.
- A group whose regions all have the same logic stays joined while a slow path crosses into, out of or between them. When
  one of them has new logic, the slow crossings of any of them join colors again as in a first run. Elsewhere only the slow
  crossings of a region with new logic do. A group that saves area stays until its paths are less than half a timing window away from the
  slow ones. When one of its regions has new logic, its regions join again as in a first run. The record of a group goes by
  its regions and their ports, because the source pins change with every edit.

The mappings of the whole design before the published one only led to it. The record therefore also names that mapping and
the cover on top of it (`Cone_record::Lead`), with the aims they were made for. The next run maps the design once to name its
regions, neither sized nor timed, and goes straight to that mapping and then that cover. A region with new logic takes the request of the region it
replaces, in the form that won there. The run searches from the start instead when

- the text of the SDC changed,
- the regions with new logic since the last search hold a quarter of the logic of the design (`Region_edits`), or
- the last run ended more than 1% behind the slack that its search recorded, or on a cover of another kind.

A region counts once, however often it is edited. In a design of a few colors every edit is a large part, so only a rerun
without an edit takes the short way.
`--stats` prints `goes on from the last run`, or why it does not. The requests of the mappings that were left out stay in the record.

**The finished netlist.** Sizing, buffers, the search and the cell rounds improve what the mapper left, and after a small edit
most of that still holds. So the run first tries to go on from the netlist that the last one ended with (`Finished::carry`):

- *A color with the same logic comes back as a whole.* The mapper must give it the same netlist, including explicit instances,
  clock and reset roles, published clock drivers and routing exclusions. Each saved body must match its recorded digest.
  An edit of the search across two colors changed both of them, so they come back together. Its wires in the module around them
  are connected again when that module changed (`Cross_wires`). This takes the two colors to read the same nets as before, and
  no other reader on a net that they had for themselves.
- *An edited color keeps the cells that still fit* (`keep_logic`). The workdir has each color as the mapper left it and as the
  run finished it. The nets of the old and the new mapping are paired by the cells around them. The finished cells
  behind a net stay when they compute, from the nearest paired nets, what the new mapping computes from them. All patterns of
  these inputs are compared, so a wrong pair costs a cell and never the function.
- The fanout trees, the sizes on top of them and the [cell rounds](cell_choices.md#after-an-edit) then work on the new cells and
  what is around them. The sizing on virtual trees and the search are left out.

The clocks must meet their targets or finish at most 0.5% slower than the last search. New cells can account for at most a
tenth of the design. If mixing old and new logic puts an edited module more than 0.5% above its estimated area after a full
search, the trial also fails. The statistics count cells in the trial and give the reason for a rejection. On rejection the run
sizes and searches the mapping as above. Only the finished colors come back then, ahead of the fanout trees.

A color goes by one of its registers or outputs, so its name survives an edit of anything else in it (`Partitioner`).

`--stats` counts the requests that stayed (`requests as in the last run`), the colors and cells that came back (`goes on from the
last netlist`) and the colors that are open. Reusing any of them never changes a function, and [a test](edit_smoke.py) proves the
netlists after each kind of edit.

`--stats` and `qor.bsyn` report `call_limit` and `budget_reason` for adaptive
search. A scoped run adds `scope=open/colors` and `reopened`, the open colors
that are unchanged and lost slack (`open_colors`, `colors` and `reopened`
in `qor.bsyn`). A `stable` decision can still use the configured limit if little
budget remains. `calls` reports actual use.

`--stats` prints work, timer calls, rejected trials, commits, replay counts and
the optimization timer's before/after WNS, TNS and standard-cell area.
`-d backseed,backseed-proof,backward-trial` adds individual diagnostics.
For a seed depth trace, set `LHD_TMP_REGION` to a substring of the region name
or form and pass `-d region-depth`. Each stage reports the four deepest
endpoints and any that match `LHD_TMP_PATH`. Set `LHD_TMP_PATH` and pass
`-d cover-path` to trace critical paths during cover comparisons. These
developer traces run only when the corresponding mapping work runs.

With `--result-json`, `qor.bsyn.baseline` describes the first cover,
`qor.bsyn.seed` the input to window search and `qor.bsyn.selected` its
result. Without a cover comparison, baseline and seed coincide. With
local sizing the covers compete with new sizes on their worst paths, so
the baseline has only those, and the seed has the sizes of the whole
design.
`qor.bsyn.cover_calls` is included in `qor.bsyn.calls`. All three scores report setup
and hold slack, standard-cell area, timed endpoints, cuts, unclocked and
unresolved counts, electrical violations, aggregate electrical excess,
virtual trees, estimated buffer counts and area, and excess-fanout net counts. A
missing slack is null. The enclosing object includes calls, trials, commits,
journal checks, replay and exhaustion. `cross_windows` counts cross-color
windows considered during search. `crossed` counts installed crossings,
including replay, and `read_only_sources` counts the subset that left
the producer unchanged.

`boundary.edges` counts distinct driver pairs that change contexts on
the 12 worst timed paths, deduplicated per search round. The disjoint
outcomes are `ineligible`, `limited` (budget), `repeated`, `wiring`, `cut`,
`unbound`, `untimed` and `cross_windows`. The `nested` and `packed`
topology counts overlap. `plans` counts proposed covers. Of those
shortlisted, `invalid` failed installation and `timed` reached the timer.
`ports` counts new declarations in installed edits, including replay.
`seed.wire_cap_ff` and `selected.wire_cap_ff` sum the first corner's
estimated wire capacitance. `boundary.search_wire_delta_ff` sums changes
only on newly won crossing rounds. Use `-d backward-boundary` for the
two gates, port count, slack and wire change of each such round.

These scores describe the backward pass before placement. The per-region
mapping report describes the seed. Standalone STA evaluates the emitted
netlist at its own nominal spacing. Its WNS can differ from the BSYN score,
which includes growth relative to the first cover. Use the same STA settings
on all emitted netlists for comparisons across mappers.

Run `bazel test -c opt --config=all //synth/bsyn:all`. See [measurements and limitations](RESULTS.md)
and the [three-core evaluation](lhdsuite_asap7.md). The measurement pages record experiments on earlier
versions. They compare against USYN, a register-rooted mapper that has since been removed, and name options
that no longer exist (`pass.usyn.*`, `pass.backsynth.*`, `synth.backsynth.generator`, `synth.backsynth.repair`,
the seeds `usyn` and `raw`).
