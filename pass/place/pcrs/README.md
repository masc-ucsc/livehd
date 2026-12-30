# pass.pcrs — power, clock, reset and scan-chain networks

Full placement can build a physical clock tree with `--set synth.clock.tree=true`.
Reset distribution has its own switch, `synth.place.pcrs`, which defaults to on.
On a supported technology, full native CTS also builds the technology’s default VDD/VSS
grid and inserts handoff taps. `synth.place.pg=off` selects an external grid. Without native
CTS, `synth.place.pg=auto` enables the same grid independently. A positional JSON file
can tune the grid for a design. The DEF export includes `power_grid.json` with the
effective dimensions and supply pin names.
See the [placement settings](../README.md#native-power-grid).

LiveHD records each clock net by its driver pin so final DEF export preserves `USE CLOCK` through net renaming.
PCRS prefers dedicated clock buffers among the masters that pass the cell allowlist, usage, row, pin-access
and timing checks. The clock designation comes from [Liberty or LEF](../../synth/README.md).
If no dedicated buffer passes, ordinary buffers remain available, followed by inverter pairs.
After a source edit, running `lhd synth` again in the same workdir can retain clock-buffer names from the previous
physical generation. PCRS matches the clock source pin, then matches branch members from leaves to root. It
recomputes connectivity, placement and electrical sizing for the edited graph. The cache checks the technology,
options and saved handoff before supplying the previous identities.
A distribution with `root_buffer: null` drives its `retained_sinks` or `gate_leaf_sinks` directly. The manifest records their predicted wire delay from the source pin in `estimated_direct_sink_arrivals_ps` when the fitted topology survives gate cloning.

With `synth.clock.tree.source_fork=true`, a characterized clock source can drive several top-level buffer inputs directly. PCRS compares the modeled source delay at the combined pin and wire load with the fastest legal two-stage path through a shared root. It prices each root driver together with its input load on the existing source. A branched root inside a placement home uses the same comparison as a chunk entry. Direct drive must meet source fanout, capacitance and receiver slew limits. The report names all directly driven buffer instances in `root_buffers` when there are several.

### Chunk clock entries

With an accepted multi-chunk floorplan, each clock leaf belongs to one home. PCRS uses the floorplan's color or macro assignment even when sink positions overlap. Ports and cells added after planning can use the nearest accepted region. The clock tree connects one entry per receiving home of each buffered distribution. A clock generated and consumed in the same home can use its existing output pin as the entry. The clock and latch pins of a discrete gate assigned to different homes keep their original common clock connection.

`lhd synth chunk clocks --workdir W` lists the entries in the saved tree. Add a chunk ID such as `0:1` to inspect its pins and estimated arrival from each physical clock source in ps. `--report DIR/pcrs_clock.json` selects an exported snapshot. For extracted timing, pass `--routed PATH` with the TSV of early and late rising and falling clock arrivals at each chunk entry. Those absolute times include the clock waveform edge. An unavailable edge has a null value. The CLI verifies the clock report digest before combining the two measurements.

For a primary clock port without an SDC driving cell, `source_fork=true` can connect chunk entries directly when the modeled load fits within the original clock net's pin and wire capacitance. For a buffered entry going into one remote home, PCRS evaluates the source and entry delays together when choosing its drive strength.

With native clock synthesis enabled, `synth.clock.tree.leaf_pull=C` pulls the flops of each clock leaf toward one point during final cell GP. The default is zero. Each checkpoint groups movable flops by clock driver, requested arrival and accepted chunk using the hard clock planner's electrical limits, fanout and radius, and forms one generated centroid per leaf group (id `pcrs:N`, N the lowest member node). A movable integrated gate, or a discrete gate whose stored enable matches its clock phase, is a member of every leaf it drives, and counts once over them: its area share in each leaf is one over the number of leaves. A flop on a critical data path counts for less of its area (one over its data criticality), so the leaf does not drag it from the data. C is the pull in inverse microns, the unit of a centroid's `strength` (see the centroid section of `pass/place/README.md`); the pull is ramped with the GP schedule. The centroids stay out of the physical netlist, HPWL, routing and timing. `pcrs_clock_clusters.jsonl` records, per checkpoint, the leaf groups, their member flops, the gate members, the authored centroids, the cohesion groups installed, the infeasible domains and the leaf star wirelength in micrometres. A flop that an authored centroid owns is left out of the generated group, and a generated group that a GUI edit adopted (`centroid_edit op=adopt`) is an authored centroid from then on. Timing rounds that already have a physical tree trace through PCRS distribution buffers to find each original gate or source. This lets a timing round regroup members across its previous leaves. After the last tree build, final legalization can run further GP steps to relieve routing congestion. These steps use the installed leaf memberships. The iteration-zero record in the final stage has `installed_leaves=true`. The clock manifest records final member distances at the exported pin positions under `final_placement` for each leaf. Each buffer of the tree also records the pose the planner gave it (`planned_x_dbu`, `planned_y_dbu`) and, after final placement, how far it moved from it (`moved_um`); `buffer_displacement` at the top of the manifest gives the number of buffers moved and the total and maximum distance in micrometres.

With physical clock synthesis enabled, `synth.clock.tree.gate_merge_trials=2` times both survivor choices for the first
nearby pair of identical integrated clock gates. Candidates come from the four closest eligible neighbours in the placement plane. Larger budgets consider more choices. Each pair must share the same
clock, enable and test-enable nets and drive private flop clocks. The default trial budget is zero.
PCRS compares both survivor choices for each pair in distance order. Each accepted merge becomes the starting layout for the next pair.
It compares complete buffered layouts using estimated RC, checks the
removed gate's timing obligations at the survivor, and rejects a new setup or hold failure or any worsening of an existing violation.
Supply a JSON object mapping physical clock-net names to activity fractions in [0, 1] with `synth.clock.tree.gate_activity=FILE`. With activity, PCRS ranks survivors by the normalized gain in area, switched clock capacitance and gating-check slack. Unspecified gated nets use activity 0.5 and ungated nets use 1. Without measured activity, PCRS still checks the cost and breaks ties in favour of saved area. Clock-arrival limits are measured from the original tree across all merges.
`pcrs_clock.json` records the baseline, each survivor, saved area, timing and decision.

### Clock trial timing

`synth.clock.tree.rcx=true` uses [placement RCX](../README.md) to evaluate
clock schedules and gated leaf edits and to predict BSYN control loads.
Timed SPEF exports also enable this model. The default without an export
is false. The model reuses the parent frame’s track capacities and prices
signal wires from each trial’s pin positions and nearby parallel demand.
Clock nets keep their calibrated branch and nondefault routing rules.

Trials mostly differ in the clock tree alone. A net keeps its wire from
one trial to the next while its pins, their places and its wire model
stay the same. With the placement RCX the signal nets load each other,
so they keep their wires only when none of them changed. Each trial
builds the timing graph and all arrivals anew, because any change of the
tree moves the clock arrivals. With
`synth.clock.tree.incremental_trials=false` nothing is kept, neither the
wires nor the plans of the branches, and the trees are the same.

With `synth.clock.tree.window_split`, `schedule` or `window_hold_loss` a
second search tries longer waits. If `lhd.jobs` allows more than one
thread, it runs beside the first one, with a timing session and planning
sessions of its own. The trees and the report do not depend on the number of
threads. Where the first search meets the period, the second one stops
and leaves nothing in the report.

In `pcrs_clock.json`, `useful_skew.incremental_trials` counts the timed
trees that kept wires and `full_evaluations` the others.
`useful_skew.placement_rcx` reports whether a grid
was available. `rcx_fallback_nets_total` counts signal nets that kept
nominal capacitance because their Steiner geometry could not be recovered,
summed over the timed trees. The preview reports the RC identity in
`clock_rc`. Final acceptance uses the delivered route. The
[`clock-fallback --set synth.dr.spef=winner.spef` search](../../../lhd/README.md) rejects incomplete
extraction and saves a separate detailed SPEF for each routed trial.

With a physical PCRS tree and timed RCX, post-route hold repair and
cell sizing extract the whole trial DEF before scoring an edit. Moving
one wire can change the coupling on a neighbour that kept its metal.
The timer starts fresh switching windows on those pairs when signal
integrity analysis is enabled. A missing tree or new fallback rejects
the edit. A pre-existing metal loop is allowed only when the trial
preserves its extracted tree and coupling. A rejected trial restores
the previous pin accesses and coupling state. The accepted DEF is
extracted again for handoff.
`route/post_hold.json` and `route/post_size.json` record the extraction
identity as `trial_rc` for each timed attempt. Compare the last accepted
edit with `timing.json` under `designs[0].parasitics.identity`. Final
sizing can follow hold repair. Check the final slacks even when an
earlier round met the requested hold target.

### Gated leaves

With `synth.clock.tree.gated_leaves=N`, placement prediction and PCRS both partition
private flop loads with the characterized CK-to-GCLK drive of the existing
integrated gate. The default budget is zero. Enable physical clock synthesis and
clock balancing. Placement uses the prediction when leaf pull is active. The
planner separates chunk homes and arrival targets, checks fanout, capacitance,
slew and radius, and skips coupled forks, macros and explicit leaf schedules.

PCRS considers up to N movable gates. A single group that fits at its
current site can use the existing gate as its direct driver. The trial fits eligible siblings on
the same parent together. A parent sees each gate's CK load and the range
of arrival times downstream. The trial preserves the selected
balance policy, including a decision to leave padding out. Timing checks
compare the complete tree against the incumbent, including enable and
test endpoints. Each gate edit compares rising and falling data
transitions separately in every active timing view. A setup violation
cannot grow or move to a previously passing transition. Hold protects
the smaller of the previous slack and the requested margin on each
transition. A new control must meet the full margin. A merged gate
inherits the checks of each donor. When one of these bounds rejects
an edit, `limiting_pin` includes the corner and edge as well as the
reference, trial and required slacks. The gated leaf search also checks propagated clock
pulse widths at every sink and corner. A missing model gives
`missing_pulse_check` and a short or collapsed phase gives `pulse_width`.
The trial's `pulse_checks` reports the limiting pin, corner, phase and
slack plus counts of checks and unspecified phases. See the
[fast timing audit](../../timing/README.md#gate-control-deadlines)
for the post-route check.
A rejected trial restores the original buffered distributions.
The `planned_gate_leaf` operation in `pcrs_clock.json` lists the participating
gates and reports cost once per parent.

For multiple groups, PCRS tries moving the farthest one to a local copy.
Use `synth.clock.tree.gate_copies=K` with a positive gated leaf budget to
try up to K groups per donor (default one). The nearest group stays with
the donor. PCRS tries the rest in order of decreasing Manhattan distance
to the donor. Membership uses physical graph pin IDs so moving one group
cannot change which flops the next group contains. A rejected move leaves
earlier accepted copies in place. Each new trial includes their sites,
fanout, clock loads, control nets and timing checks.
It compares free sites near the flops and toward the enable driver for
the original gate and permitted, functionally equivalent sizes. The
residual group can use the original gate directly. Larger residual
subtrees get fresh buffers. PCRS refits the parent with all CK loads,
routes the copied controls as data and rechecks all timing endpoints.
New controls must meet setup and the hold reserve. The CK displacement
limit uses the donor's original arrival. The cost includes the copy's
area, its clock loads at the donor's activity and a conservative control
load estimate from the pin capacitances and added bounding-box wire.
A timing improvement with neither worst slack regressing can also
justify a copy. Among surviving sites PCRS ranks setup, hold and cost
in that order. The no-resynthesis policy disables copying.

The report lists locations, loads, limiting pins and decisions under
`gate_partition_trials`. The new network names its donor in
`partitioned_from` and lists the exact flop pins in `gate_leaf_sinks`.
The graph receives only the selected copies. A rejected trial restores
the source and parent groups before the next trial.

With `synth.clock.tree.gate_leaf_trials=1`, PCRS also tries using an integrated gate as the leaf driver for a group
of six flops up to the clock source limit. The existing gate drives the clock pins directly when its characterized fanout, capacitance and
slew permit the load and propagated timing passes the same endpoint and arrival checks. Trials run after gate merging.
`gate_leaf_trials` in the report shows the decision and area saved by each trial, and `gate_leaf_sinks` lists the
flop pins driven by each accepted gate. The default trial budget is zero.

With `synth.clock.tree.gate_raise_trials=N`, PCRS considers connecting a shared gate directly to the source when it is the only consumer of its parent distribution tree. It replans the downstream tree and verifies the gate and all sink timings. The report records the decision under `gate_leaf_trials` with operation `raise_gate`. The default trial budget is zero.

With `synth.clock.tree.gate_clone_trials=N`, PCRS times up to N local gate copies after leaf scheduling and before hold repair. The default is zero. A copy shares the original enable and test nets and directly drives one existing leaf of 6–30 flops. PCRS first connects each copy to the original gate's clock net. If a timed copy fails the hold, arrival or electrical checks and budget remains, it can try the input of the PCRS identity buffer driving that gate. The report records that input as `clock_tap`. The other flop groups keep their buffer assignments. PCRS checks the original gate master first. If its drive or legal site is insufficient, it tries pin-compatible gate masters in increasing physical area. Substitution requires matching Liberty latch or state-table behavior, output functions and gate style. The no-sizing policy restricts a copy to its original master. PCRS checks propagated timing at the old and new gate controls, endpoint slack and electrical limits. The clock-arrival bound applies to the new gate input as well as the flop clocks. The `gate_clone_trials` report records the tested leaf, decision, site, area change and timing. An arrival or hold rejection also records the limiting pin, its measured value and its bound.

## Clock

When a local gate copy meets electrical limits but fails propagated timing, the remaining clone trial budget can try other pin- and function-equivalent drive strengths at that site. Each size is legalized and timed with its actual input loading. A setup rejection records the endpoint with the greatest loss beyond its allowed slack.

To debug the final clock build without rerunning placement, `lhd pcrs-replay DEF OUT_DIR [--clock-port PORT]... synth ARGS...` runs only that build on a placed DEF, with the placement options the `lhd synth` arguments give (the same command line, from `synth` on). Use the DEF the flow wrote just before `final_plan.clock_tree`: `place/out.def` of a run that failed there, else the newest `out.def` under `place/` older than that step's log. The graph comes from the DEF connectivity. The clock ports are the `--clock-port` names, else the DEF pins with `USE CLOCK`, else the ports of the SDC's `create_clock`. The command writes `pcrs_clock.json` and `pcrs_clock.def` to OUT_DIR and exits 7 when the build fails.

Run `lhd synth design.v --top TOP --workdir W --set synth.liberty=LIB --set synth.clock.report=true` to inspect the mapped clock structure before placement. The report is `W/synth/pcrs_clock_structure.json`. It also follows `--emit-dir report:DIR`. Timing and placement can both be disabled.

The report traces each Liberty state clock pin through buffers, inversions and integrated gates to its structural root. A primary input or the output of unrecognized clock logic starts a domain, so one SDC clock can have several structural roots. For a logic root, the report gives the driver master and the signal connected to each input. A domain lists flop, latch and memory clock pin counts, both flop edges and maximum gate depth. Functions group gate clones by their parent function, clock polarity, gate style, enable and test control. Enables driven by the same positive conjunction of up to six signals can share a group. A flop is counted in the function of its last gate. Each function lists the mapped clock inputs in `flop_pins_by_gate`, keyed by that last gate’s output pin. This preserves the sink identities of individual clones even when their enable functions match. The below-six and above-thirty fractions use all mapped flop clock pins as their denominator. Constant clock sources, incomplete bindings and native memories are counted separately.

The opt-in census also lists `mapped_state` before placement. Each mapped flop, latch or integrated gate carries its cell and instance name, its region and occurrence when present, and a list of input pins. Each input records its driver or constant when resolved. The optional `region_outputs` list runs from the consumer back through the wiring to the driver. It records the actual port and bit even when several ports alias one driver. An ambiguous path through multiple aliases is marked `ambiguous` and disqualifies the fallback trial. The timing binder collects these paths only when the caller requests them.

The `state_outputs` array identifies each top-level output port driven directly by a flop and its mapped driver pin. A buffered or inverted connection cannot establish this identity. The clock fallback driver checks the same connection in the preview or routed netlist before matching a renamed register across trials.

The gate census traces discrete gates through clock buffers and inverters. It distinguishes a transparent enable latch from a flip-flop that samples on the edge entering the inactive clock phase. The gate and its storage clock must trace to the same source. The `_edge_enable` style records a sampled enable, and `_low_enable` records active-low data. Physical planning preserves the actual clock pins and the native timer retains flip-flop data timing. An opposite-edge enable flop launches a half-cycle data path. Its clock arm and the gate’s clock arm can each receive repeaters to meet electrical limits. A transparent latch and its gate retain the phase links from their common fork.

Feedback in `items` is ordered by the affected pins' Liberty capacitance in fF. For mixed edges the cost covers the less common edge. The report lists the integrated gate masters allowed by the mapper and counts library entries marked `dont_use`. A gating recommendation gives the gate output, and a pair differing by one positive AND term in the same module occurrence also gives the related gate. Each item includes the source location if the mapped gate or an affected sink carries one. Missing capacitance and missing source records are explicit. Capacitance is the sum of the available pin loads at the synthesis corner. Switching activity and interconnect are outside this estimate.

After placement optimization and before final legalization, PCRS groups the clock sinks by position, pin load and slew limit. A hard macro has its own leaf. PCRS selects identity buffers from the physical cell library and checks the source wire as well as the inserted stages. A primary clock port uses its SDC input transition or driving cell when supplied. Clock gates and inverters keep their functions and drive separate subtrees. A source wire that exceeds the modeled limits can receive repeaters. The planner and propagated placement timing use the platform’s clock wire resistance and capacitance when provided. An explicit resistance and capacitance override applies to both clock and signal wires.

PCRS recognizes discrete clock gates when a latch and an AND or OR gate share the clock phase required for gating. It follows existing inverters and buffers to the last common clock net. Both pins at that fork stay on one clock-tree leaf. The connections from the fork through the existing phase logic to the gate and latch are preserved. PCRS can move a placed buffer or inverter on a private, unrouted phase path to a free compatible row site closer to the latch or gate it drives. Shared phase drivers keep their placement. This also applies when one gated clock feeds another gate. In `pcrs_clock.json`, `discrete_clock_gates` lists the matched gate, latch, and fork pins. `relocated_phase_cells` names the instances that moved. A network’s `retained_sinks` lists pins still driven directly by its source. A network serving only retained sinks has an empty `branches` array and a null `root_buffer`. A retained pin farther than `synth.clock.tree.retained_reach_tracks` (250 um) from the source joins the tree as an ordinary sink. So do the farthest retained pins, one at a time, when the source cannot drive the rest within its slew and load limits together with one buffer input beside it, which the tree needs. Without this, no repeater chain could start at a weak source such as a synthesis BUFx2 with fork pins on several sides.

When a private phase cell moves, PCRS first groups sinks at their original positions. It moves the fork pins into the region of a stationary member, then checks loads, slew and wire lengths at the new positions. This keeps a small gate edit from splitting otherwise unrelated launch and capture flops. If the resulting tree is electrically infeasible, PCRS repartitions the domain. The network report records which tree used the original regions in `used_previous_leaf_regions`.

A long source wire feeding or leaving a clock gate may require a series of repeaters shared by all downstream branches. Among legal chains of the same minimum depth, PCRS compares delay at the actual wire lengths, including the new load on the existing source. Equal-delay candidates use the smaller area. On independently buffered inputs to a discrete gate, the balance trial evaluates the faster feeder chain against the nominal tree. The report identifies the selected networks with `minimize_source_latency`.

With `synth.clock.tree.balance=true`, PCRS also tests the drive strength of the first two stages when a source repeater feeds a common trunk. (A trunk that grows from the source outward has no such pair: its stages get their drive as it grows. This trial is for trees that are joined from the leaves up.) It evaluates their combined delay at the actual wire lengths, including the extra load on the source. Each stage can use an equal-area driver or the next larger footprint. If full balancing fails its timing guards and a primary clock has a shared pair, PCRS keeps the nominal topology and tries sizing both stages, then the first stage alone if needed. Each trial must improve a setup or hold violation and preserve endpoint floors and electrical limits. The clock offset budget for all subsequent edits starts at the original nominal tree. The clock manifest records each attempted stage count, timing and limiting pin under `useful_skew.source_drive_trials`.

At each leaf PCRS tries the next buffer with lower estimated stage delay and equal or better slew at the actual load, up to `synth.clock.tree.leaf_drive_steps` steps (default 4). The smallest legal buffer would make the leaves with the most load arrive last, and the paths they launch slow. Parent loads and source-wire limits are recomputed. If the source or trunk cannot support the trial, PCRS retries with fewer steps. Zero keeps the smallest buffer. It is also the default with `gated_leaves`, `gate_leaf_trials` and `gate_raise_trials`, where clock gates drive the leaves. The JSON records the requested count and the achieved count at each leaf.

To schedule individual leaves, pass `--set synth.clock.tree.leaf_schedule=FILE`. The JSON object maps a physical sink pin from a leaf's `children` list to an absolute drive step. For example, `{"launch_reg:CK": 2, "capture_reg:CK": 0}` strengthens the launch leaf and slows the capture leaf relative to a default step of one. An object can also delay a pin: `{"capture_reg:CK": {"steps": 1, "delay_ps": 40}}` gives it a leaf of its own that is 40 ps later. Without `steps` this leaf has the smallest buffer. PCRS applies the schedule after grouping and rebuilds the trunk using the resulting loads. With balancing enabled, different requests on one physical leaf split its members by drive. The nominal reference honors the same requests. With balancing disabled, conflicting requests on one leaf fail. Unknown pins, incompatible requests within one discrete gate fork, and unavailable drive steps fail before clock cells are inserted. Evaluate setup and hold across the whole design when selecting a schedule.

Set `synth.clock.tree.skew_rounds=N` to select leaf sizes using propagated setup and hold timing. For a failing setup path, the search tries earlier launch and later capture. For a failing hold or removal check, it tries later launch and earlier capture. Each round tests the proposed leaf changes individually and together using placement Steiner RC. If speeding up the worst hold path’s capture leaf improves hold but pushes sibling capture endpoints below their floors, the scheduler retries those leaves together. They must share the same immediate clock driver. Each affected leaf moves one drive step and the entire trial is timed again. When a hold improvement costs setup, the search also evaluates adjacent drive sizes on the limiting setup path together with that hold edit. A hold repair can spend positive setup slack while keeping every endpoint that already fails setup from getting worse. The search preserves endpoint coverage, hold bounds, setup TNS and electrical violation counts. It prefers a reduction in hold violations when both kinds of check fail. Manually scheduled leaves stay fixed. Zero rounds (the default) skips the search. The `useful_skew` report records which endpoint and check motivated each trial and the timing of the accepted layout.

Automatic scheduling limits each sink’s change in propagated arrival to `synth.clock.tree.skew_period_fraction` times its own clock period (default 0.05). It compares early and late rise and fall arrivals at every timed corner with the tree at the start of the search, including any user-supplied leaf sizes and accepted arrival windows. Set `synth.clock.tree.skew_hold_margin_percent` to protect a positive hold reserve at every endpoint (default `auto`). The automatic reserve is the fastest legal buffer stage in the clock planning library, measured at the planner’s reference input slew with one copy of its own input as the load and zero wire length. The slower transition sets each stage’s delay. If no positive-delay stage fits, the reserve is zero. A pin already below that reserve must retain its previous slack or improve. The report names the pin with the largest rejected arrival shift or hold shortfall and gives the measured values in ps. Its trial list records the launch and endpoint, leaf edits, timing, and selection or rejection reason for each alternative.

Set `synth.clock.tree.hold_area_inverters` to a positive buffer area budget to repair residual hold after leaf scheduling. PCRS ranks each signal net and eligible identity buffer by estimated hold TNS recovered per square micron. It sums the recoverable slack of failing loads sharing that net, caps the credit at each load’s deficit, and uses the faster characterized rise/fall delay at the combined pin load. It retains two masters per net and shortlists six candidates overall. It first times up to four distinct nets together at free compatible sites. Each edited net must recover hold slack at its own endpoints. If the combined edit fails, PCRS retries the shortlisted candidates individually and spaces out further batch trials while rejections persist. An area budget can therefore fund shared reset-removal repairs and dedicated delay cells on individual data paths. It reconnects only failing loads on that net, including asynchronous reset checks, and retimes the entire layout before accepting each insertion. Acceptance preserves existing setup violations, passing setup checks, endpoint hold margins, clock-arrival bounds, and electrical violation counts. The default budget is zero. The `hold_repair` object under `useful_skew` records the selected timing, added area, each buffer’s site and loads, and why repair stopped. All area values are square microns.

After clock construction, timing uses the design’s SDC exceptions and includes data and reset recovery/removal checks on the physical tree. The temporary control-net cuts used for pre-CTS placement end at that handoff.

The graph and the DEF passed to final legalization contain the same clock connections. The exported DEF marks these nets with `USE CLOCK`. The adjacent `pcrs_clock.json` records the root, branch membership, source wire length, load, estimated slew and repeater count. These estimates use the planned buffer positions. Use the emitted `pcrs_clock.sdc` for propagated timing on the physical result.

Balancing (`synth.clock.tree.balance`) inserts physical clock buffers on early arms. The planner propagates downstream insertion through integrated and recognized discrete clock gates and characterized clock buffers and inverters. A retained phase pin contributes its downstream delay even when it remains on the existing clock source. A `synth.clock.tree.arrival_targets` JSON object can assign a pin an internal `insertion_ps` and a relative `wanted_ps`. Setting only `wanted_ps` preserves the internal delay from Liberty. Set `insertion_ps` to zero to override it explicitly. Within each chunk the balanced planner groups ordinary pins by downstream plus internal delay minus the requested arrival. The requested range within an ordinary group is at most half the shortest characterized buffer stage. When multiple arrival bands compete in a chunk, ordinary pins can share a leaf only when their modeled pin-to-pin wire-delay spread also fits that window. A coupled phase fork retains one leaf. Leaf fitting still enforces electrical and geometric limits. Explicitly isolated sinks keep dedicated leaves. Different explicit drive requests on a shared balanced leaf split only that leaf. Pins in the same discrete gate fork must request compatible drives. The provisional placement anchors use the same arrival groups. The reported target skew measures the spread of effective arrivals across buffered and retained pins, including downstream and internal insertion and each pin’s requested arrival offset. The scheduler checks a balanced candidate against the nominal tree and keeps the nominal tree when an endpoint, electrical or offset bound fails. If the nominal timing check is unsupported, `verified` skips the balanced trial. The clock manifest lists the SDC, clock-phase or gate-check reason under `useful_skew.unsupported_checks`.

`synth.fanout.clock_max` (default 24, range 2–30) limits the clock source, including each ICG output.
Retained pins and the root buffer input share that budget. PCRS moves excess retained pins into the tree,
respecting tighter Liberty limits. The leaf limit `synth.clock.tree.leaf_fanout=auto` inherits the clock cap.
An explicit value from 2 to 30 sets the leaf size independently. Trunks inherit the leaf limit unless
`synth.clock.tree.trunk_fanout` tightens it. Set `synth.clock.tree.leaf_radius_tracks` to bound the leaf radius
(default 0, unlimited).

Set `synth.clock.tree.max_slew_percent` to bound the estimated transition each planned stage delivers to its loads. At the default of 0 the only bound is the library's `max_transition`, and the planner picks the smallest buffer that meets it, so long trunk stages can run at that limit. A target makes the planner use a stronger buffer or split the group. The existing clock source keeps its library limit. A target that no buffer can meet on a single load fails the build with the usual "no legal clock driver" message.

### Wire model, drive and balance defaults

- **Clock wire RC.** `synth.clock.tree.layers=auto` uses the two highest layers characterized by `set_layer_rc`, averaged by direction. An explicit layer range or comma-separated list selects other layers. An empty value uses the platform clock wire. With a `synth.route.timing_coupling` profile, the planner estimates adjacent-track occupancy from the summed horizontal and vertical spans of placed nets divided by available track length in each direction. This is a die-wide average. Only the per-neighbor capacitance varies with occupancy and wire spacing. Without placed pins, the nominal layer capacitance supplies the reference load within the profile’s ground-to-fully-coupled range. With ordinary wire geometry and no profile, the planner uses the nominal layer value. For wider track spacing, independent LEF area and fringe values can supply the fixed part of the load. The 10% discount is a fallback for an undifferentiated layer table with insufficient geometry or characterization. For a DEF with assigned nondefault rules, the Steiner estimate uses each clock net’s own width, spacing and LEF capacitance where supplied. The placement timer and `tools/clock_timing_report --clock-layers` share this model. Pass the same profile to the report with `--timing-coupling`.
- **Trunk drivers.** `synth.clock.tree.trunk_drive_steps` (default `all`) gives each stage above the leaves the fastest legal driver at its load, as `leaf_drive_steps` does for leaves. A trunk stage is few cells and every sink below it shares its delay.
- **Trunk.** Without balancing the arrivals do not have to match, so the trunk grows from the source outward (`clock_ways`): each leaf gets a short way from the source and shares it with the others as far as that costs little (at most about a tenth) of its own length. What stands near the source then has its clock early, however far the other leaves are. Stages stand where the clock arrives sooner with them, counting the load that each one is for the stage before it. A balanced tree is joined from the leaves up instead, always the closest subtrees, with the fork in the middle between them. That is also what happens when a leaf has no such way. `outward_trunk` in `pcrs_clock.json` tells which of the two a network got.
- **Fast trunk.** With `synth.clock.tree.fast_trunk=true` (the default) the stages on these ways, their drivers and the drivers of the leaves are chosen together (`clock_trunk`): for the least sum of the arrivals at all clock pins, plus a price on the area of the buffers. A slow edge counts with the delay that it adds behind each input, so a weak driver on a long wire does not look cheap. A clock gate counts as much as the pins behind it. A branch, or several of them together, get a small stage of their own where the pins behind the other branches gain more from it than they lose, and a leaf gets a larger driver (up to `leaf_drive_steps`) only where that pays. A leaf whose pins stand far apart is cut in two where one more stage with a leaf on each side costs less than the one leaf; a discrete gate fork stays whole. The method is van Ginneken's buffer insertion on the tree of ways. The price comes from the library alone: a buffer of the smallest size has to bring one clock pin four delays of a repeater stage. Waits of the arrival windows do not move this trunk either.
- **Sizes of the clock gates.** With `synth.clock.tree.gate_sizes=true` as well (default false) the fast trunk also chooses the cell of the netlist that drives it: a clock gate (integrated or discrete), an inverter or a buffer that stays. Synthesis chose their size for nets without a tree, so nearly all have the smallest one, and every pin behind one waits for it. Such a cell can take each size that gate sizing may use in its place: the same function on the same pins. Its area costs as much as that of a buffer, and a larger input costs what all the pins that share its driver in the network in front lose. The cells next to the pins choose first, and at most three rounds follow each other, because a larger input changes the network in front. A cell that is strong enough for the pins of its only leaf drives them without a buffer; a leaf that waits longer than half of what this buffer costs keeps it, as a part of the wait. A cell that the design instantiated, a fixed one and one that a constraint names keep their size, as all do with `synth.place.policy.no_sizing=true`, and `source_upsize` has nothing to do then. In `pcrs_clock.json` a network whose driver got another size has the master before that as `netlist_master`, and one without buffers lists its pins as `gate_leaf_sinks`. The searches for clock gates below (`gate_merge_trials`, `gate_clone_trials`, `gate_raise_trials`, `gate_leaf_trials`, `gated_leaves`) choose the gates themselves and cannot be combined with it.
- **Leaf fill.** A group above the fanout limit is cut into whole groups' worth, so leaves fill to `leaf_fanout`.
- **Balance.** Subtrees whose sinks arrive at different times are kept apart until each band is one root. The band roots are joined last and the early ones are padded once with a chain of stages. Gaps below half of `skew_period_fraction` times the clock period are left alone. The value of `synth.clock.tree.balance` is `auto` (the default: balance where no timing check can score the tree, and with wanted arrivals or `gated_leaves`; elsewhere the arrival windows below shape it), `true` (a balanced tree is kept when timing accepts it, or when no timing check can score it: a gate without a gating check, a register behind a clock inverter; `useful_skew.balance_decision` says `accepted_unverified`), `verified` (only when timing accepts it) or `false`.
- **Balance padding bound.** `synth.clock.tree.pad_limit_percent` (default `off`) is the most delay balancing adds to one arm: `off` pads every early arm up to the latest one, `auto` is `skew_period_fraction` of the shortest clock period, `5%` is that share of it, a plain number is a bound in ps. Padding every arm to the slowest gated branch also increases insertion delay on IO paths.
- **Buffers from synthesis.** Plain buffers that synthesis left between a clock source and its sinks each root a tree of their own, with its own insertion delay. With `synth.clock.tree.bypass_buffers` (default true) they go before the tree is planned, and their loads join the net that drove them. A buffer that the design instantiated, one that a constraint names and one in front of a port stay.
- **Weak sources.** `synth.clock.tree.source_buffer` (default true): when the existing driver of a domain (a discrete or integrated gate, a small buffer from logic synthesis) would charge the wire to the root, or the first stretch of a repeater chain, PCRS compares that with a buffer beside the source and keeps the faster one, from the source pin to the input of the original root. An ideal port has no drive resistance and keeps its wire. With it, a repeater chain of a given depth is chosen by its delay at the wire lengths it will see, not by area.
- **Gate enables.** `synth.clock.tree.enable_with_gate` (default true): the enable latch or opposite-edge enable flop of a discrete gate is timed against the gate's own clock pin by the gating check, so for balancing its fork pin takes the gate pin's downstream insertion and is not padded to the flops below the gate.
- **Tree nets in placement.** `synth.clock.tree.nets` (default true): the nets of the installed tree keep their placement edges in the global placement rounds after the final tree (the global-route rounds of final legalization), as the reset tree's do. Without them its buffers move with the density alone while their loads move with the data.
- **Scoring designs with opposite-edge clocks.** The fast timer times every sequential pin on the rising edge of its domain and flags any pin reached through an odd number of inversions (`unsupported_clock_phase`); a trial with that flag is not scored, so `balance=true` kept the balanced tree unverified. `synth.clock.tree.score_half_cycle` (default false) scores the trial without those endpoints and every endpoint their outputs reach, and lists their count as `useful_skew.half_cycle_endpoints`. A query in the SDC that matches nothing now counts as unsupported only when the command that takes it has an effect: `set_ideal_network [get_nets x]` on a net synthesis removed is ignored, as OpenSTA only warns.
- **Arrival windows.** `synth.clock.tree.windows` (default true): the slowest paths limit the period, not the skew. So the tree stays as fast as it can be, and only a leaf that captures a failing path waits: until this path meets its margin, or until the paths that the leaf launches are as late as it is. Those then pass the rest on to the next leaves (`balance_leaf_slacks`). Where the clock stays out of reach, only the paths slower than 90% of the period in reach wait, per clock and apart for the paths of ports: delaying the others costs buffers and hold slack for a period that the design does not get. A leaf behind a clock gate moves with the leaf that drives the gate. No leaf waits longer than the spread of the arrivals, which is what balancing would add, and no padding is planned that makes a hold path worse than the worst one; the next three items loosen both limits. Timing shows one path per endpoint, and padding uncovers others, so up to eight rounds solve again for all paths seen so far. A round also adds what the padding stages of the last one kept back of the arrivals. It is kept when the worst setup slack gains more than the worst hold slack loses (the built tree misses its plan by a few ps), or when both stay and the sum over the setup endpoints improves. The report has the result in `useful_skew.window_decision`, `unbalanced_setup_ps` (before) and `window_setup_ps` (after). Not tried when timing accepted a balanced tree.
- **Divided leaves.** `synth.clock.tree.window_split` (default true, and part of `synth.clock.tree.schedule`): a leaf that limits the period is divided in two when some of its pins capture slow paths and others launch them, so that the first ones can wait without the others. Where no such division pays, the pins that launch the slow paths get a leaf of their own, and so do the clock gates in front of them: padding can only make a pin later, and a leaf with less load gets the clock earlier. A trunk chosen with `fast_trunk` saves its buffers where it has few pins, so in it these pins also count as much as a whole leaf each, with or without other pins in their leaf.
- **Longer waits.** With `window_split` or `window_hold_loss` a second search runs in which a leaf may wait up to the period that the slowest path needs, and the better of the two trees stays.
- **Hold slack for setup.** `synth.clock.tree.window_hold_loss` defaults to 0.2. The padding plan can spend up to 20% of the shortest clock period below the original worst hold slack. The post-route hold repair may leave violations. Set it to 0 to protect the original worst hold slack. `auto` starts with a share of 0.2 and doubles it while a tree costs less by it, which is (cell area + estimated repair area) x the square of the period it reaches. The repair is priced at 40% of the area that a chain of the cheapest data buffer would take for the failing hold slack of every endpoint, since one buffer often repairs several of them. Shares that would not change the waits are not tried.
- **Padding.** The buffers that delay one leaf stand in a line and in their order, out from the leaf towards the source and back between them, four buffer widths apart. On one spot the legalizer would put them in any order, with their wires over each other's pins. The last one is back at the leaf, where the stage above expects it, and none loads the tree more than the leaf did. So the other leaves keep their arrivals.
- **Balance bounds.** `synth.clock.tree.balance_bounds` (default `all`): a timed balanced tree was judged by the useful-skew bounds too, so a sink whose arrival moved more than `skew_period_fraction` of the period (5%) rejected it as `clock_offset` even when setup improves. `hold` drops the arrival bound and keeps the per-pin hold margin and the hold TNS test; `setup` drops the hold tests too and leaves hold to the post-route hold repair.
- **Gate intervals.** A gate passes the earliest as well as the latest arrival of its own subtree to the domain above.
- **Common wait.** With `synth.clock.tree.window_hold_loss` above 0 all leaves of a net may wait, such as when the paths from the input ports are the slowest ones. What they have in common stands once, ahead of the trunk (`Clock_limits::common_delay_at_root`), and only the rest at each leaf.
- **Sites.** A group that cannot be legal at the middle of its bounding box tries the coordinate medians, the load-weighted centre and, for a group of up to six, each pin's site.
- **Macros.** No stage is planned on a macro, or outside the core. Legalization would move it to one side or the other, and the clock would cross the macro again at the next stage. The margins of a macro count as part of it where the legalizer keeps them free of all cells (`synth.place.legalize=true` without a detailed route). The channel between two macros can have room for little more than one buffer. It is a way of the clock as well, with the buffers that are narrow enough. The ways of the trunk go around a macro, or straight over it where the bare wire arrives sooner and a buffer with room at its start can drive it. In a tree that is joined from the leaves up, the repeaters of two far subtrees and their fork stand on a shortest way between the subtrees that has a place for each of them (`way_sites`), so both arms stay equally long. Where macros cover all these ways, a stage steps aside and its wires get longer. If a buffer does not reach then, the stages stay on the straight line. A stage whose buffer reaches all its children only from a place on the macro is split into two.

### Viewing the tree

Under `lhd synth --gui`, the page's **clock tree** layer draws the built tree on the placement: stages coloured by depth, endpoints by estimated arrival or leaf slew, or a grid of local skew. The agent socket's `clock` command reports the same data and `clock_edit` stages leaf drives, wanted arrivals and the scalar options above before restarting the flow with them. `screenshot layers=...,clock` draws the tree without a browser. See the [agent socket guide](../../../.agents/skills/livehd/agent_socket.md#the-clock-tree).

 To measure technology-specific clock RC, use the routed DEF, SPEF and manifest from the same run:

```sh
bazel run //tools:clock_rc_fit -- --profile fit.json routed.def routed.spef pcrs_clock.json cells.lib setRC.tcl tech.lef cells.lef
```

The tool emits the predicted and extracted wire-only capacitance and summed resistance of every native branch as TSV. The profile scales the platform RC by the ratio of extracted to predicted totals, separately for leaves and trunks. Pass the profile as `synth.clock.tree.rc_fit=fit.json` to size the tree and evaluate scheduling trials. The existing source uses the platform RC.

Each buffered leaf reports its planned star wirelength in µm when its membership is unchanged by gate edits. After final legalization, the handoff records `final_placement` on each leaf and on gates that directly serve a leaf. Its center is the midpoint of the final member-pin bounding box. `star_wire_um` sums the Manhattan distances to that center and `max_member_distance_um` gives the farthest member.

Each leaf lists a nominal arrival time for each child pin in the same order as `children`. Times start at the source output pin. The planner uses the placement timer’s driver-rooted Steiner network with horizontal and vertical clock-layer RC, distributed wire and pin capacitance, and per-pin Elmore delay. Each buffer sees its own output net’s total capacitance. The network's `estimated_insertion` reports the earliest and latest arrival, their difference, and the largest arrival difference between children of one leaf.

## Reset

A reset network is one reset signal and everything it reaches through identity buffers and inverters. Its roots are the
drivers carrying the synthesis reset role and the drivers of asynchronous clear/preset pins; each root is walked up to the
top of its chain (graph input, design flop, any other driver). The synthesis role comes from a flop's `reset_pin`, so a
synchronous reset is a network only when the frontend recognized it as one (for Verilog, `inou/slang/README.md`: the
`if (rst) ... else` form, independent reset conditionals, and an else-less reset conditional no later statement overrides);
a reset left as plain mux logic is ordinary data to this pass. The pass **rebuilds the distribution from its sinks every
call**: the previous buffers, inverters and pass flops are stripped, the loads are grouped, and a new tree is minted.

* **One balanced tree per (reset root, clock domain).** A sink's domain is the root clock of the flop it is (an async reset
  pin) or of the flops its reset logic feeds (the D pins within four cells, majority). The root clock is found through
  integrated clock gates and identity buffers, so a gated flop uses the ungated clock and the reset still arrives while
  the clock is stopped. Reset crossing domains is a clock-domain-crossing problem and is not synchronised here.
* **N flop levels, same N for every sink of a domain** (`synth.place.pcrs.reset_pipeline`, default true; false = 0 levels). The domain's reset is delayed exactly N cycles everywhere, so the
  design behaves as before after a longer reset. N is a timing choice (0 is a plain buffer tree). Both polarities of a
  domain share N; an inverter in front of the tree (or the parity of an inverting-Q flop family) keeps each sink's
  polarity. Asynchronous reset pins are served the same way: the reset is registered to the clock edge.
* **Fanout.** Each reset tree driver is limited by `synth.fanout.reset_max` (default 32). Zero inherits `synth.fanout.max`. Level sizes follow
  from the sink count: `ceil(sinks/f)` leaf flops, `ceil(that/f)` above, and a buffer tree in front of level 1 if needed.
  Sinks cluster by placement when positions are known (recursive bisection), else by instance name (source hierarchy):
  the placer passes the positions of the placement a call starts from, and the first such call rebuilds every tree
  once (`Options::regroup`) so a tree made before placement does not keep its name-order groups. The root serves
  every clock domain of its network; when the domains together put more than the cap on it (many small gated-clock
  domains), its loads go behind one buffer tree. A graph output behind a buffer returns to the root undelayed. A graph output behind an inverting chain is served by one inverter from the root, so the block's interface keeps the undelayed reset in its own polarity and the loads behind the chain still become tree sinks (a chain with such an output used to stay one opaque sink, however many pins hung behind it). A buffer or inverter that still stays a plain sink with more than `fanout` loads behind it is listed under `opaque_sinks` in the PCRS QoR block, with the loads behind it and what stopped the strip.
* **Urgent loads.** A leaf flop with many loads launches late, and the logic behind each of them starts with that delay. The
  sizing of the placement (`regroup_resets`) says which loads hold the clock back (`Options::urgent`). Those share their flop
  with at most an eighth of the cap, all of them urgent too, and the flop goes to the middle of its loads.
* **Cells.** The plain posedge flop, identity buffer and inverter families of the Liberty that the LEF can place. A
  cell is the smallest of its family that the pins and the wire it drives leave at half its capacitance limit
  (`Options::wire_ff_per_unit` and the positions give the wire; before a placement only the pins count), and the
  root gets one sized buffer when its load is more than the smallest buffer would carry. Names are
  `<hierarchy>.__pcrs_rst{f<level>|b<level>|i<level>|r0}_<id>`, where `<id>` is derived from what the cell drives:
  every placement stage derives the trees again and finds a cell's place from the stage before by its name, so
  the same loads must give the same name and other loads another (the master may differ by a size; the netlist's
  wins). Generated cells use the load's logical hierarchy. The hash includes the physical sink names, so loads
  in different anonymous placement regions stay distinct when the clock pins pass through legalization.
  Flops carry the node attribute `pcrs_stage` (low 16 bits the level,
  bit 16 = inverted Q).

### Depth

`Depth_state` holds the wanted depth per domain (`root@clock`), shared by every placement call of a flow
(`Options::pcrs_depth`). The default policy keeps the depth already in the graph and starts a new domain flat when one
driver can serve it, with one flop level otherwise. A network whose domains all keep their depth is not touched, so its
cells keep their names and placement.

* `retarget_for_wns`: when a cell of a domain is on the worst setup path, add one level to that domain (one domain per
  call). TNS is never consulted: the clock goal may be unreachable.
* `retarget_shrink`: at the last timing round, take one level from a domain whose flop D/Q pins have slack beyond their
  longest hop arrival (merging two hops costs about one more hop).

`timing_place` applies both before each warm round; the round's placement then rebuilds from the new depth.

### Placement and timing

With pcrs on (`Prects_library::reset_is_data`) a reset is ordinary data: it is placed, timed and repaired like any net,
and only clock networks stay excluded. pcrs decides the structure (flop levels, groups) and sizes each cell for its
load; repair then works on the tree like on any data net, splitting the long nets and resizing on real RC and slack. A pcrs rebuild of a network strips whatever repair added to it. `qor.place.pcrs` reports `networks`, `sinks`, `flops_added`/`buffers_added`/`removed` (this call), `flops` (in the
placed netlist), `max_depth` and per-domain `depth`/`sinks`/`flops`/`buffers`/`kept`. Post-placement simulation must hold
reset for at least `max_depth + 1` cycles.

### Formal

`bypass_stages()` replaces every tagged flop by a wire (a `Not` for an inverting Q) when `lhd lec` loads an `lg:` side, so
LEC compares the design as if the tree had no stages whatever depth timing chose. The `lg:` directory on disk is not
changed. A placed netlist written as Verilog loses the tag and is not bypassed.

### Not handled (yet)

Domino storage reset pins (`synth.place.reset_pins`) keep the legacy tree. Loads that are not placeable library cells
(graph outputs, macros) keep their direct connection to the root. Depth changes happen between timing rounds, not inside a
GP checkpoint.
