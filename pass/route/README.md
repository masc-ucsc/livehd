# Detailed routing

The integrated flow runs with `lhd synth --set synth.place=true --set synth.route=true`.
Use `lhd route` to replay a particular DEF. Preserve the LEFs, layer range,
timing inputs and global guides when comparing routing strategies.

When routing a worker, a hard cutout reserves neighboring tracks on
every layer. If a supply crosses that cutout, a merged track interval
can have a physical wire end on one side and a virtual boundary on
the other. Both sides limit the available track length. Only physical
ends impose corner spacing on the neighboring track. Replaying a DEF
with adopted wires preserves its rectangular placement blockages.

## Macro halo reserves

With GCell repair enabled, `gcell.hints` carries the global placement budget
in `site_capacity`. When placement reserves exclude physical sites, the
optional `dr_site_capacity` gives the total supply after releasing them.
Only signal DR uses this second budget. The initial cell charges still come
from the global plan, which already puts some of its repeaters into the halos.
A transfer checks both sites and pins. Overlapping halos, fixed cells, row gaps
and hard blockages never add duplicate sites. The guide's routing edge
capacities still apply. A plan that needed the halos for all cells says
`open_margins` and has their sites in `site_capacity`. The halos are then
ordinary room when the cells get their legal sites.

In `route/stats.json`, `gcell_reserve_sites` counts additional sites across
`gcell_reserve_tiles` tiles. `gcell_reserve_transfers` counts moves that
borrowed the extra capacity, including moves later undone. The final
`q_gcell_reserve_sites_used` counts site charges above the global budget
up to the released capacity in each tile. These are tile-level accounting
figures. Check the DEF for individual cell footprints.

## Checking a result

Use `--result-json` and inspect `qor.place.route.complete` after a successful
integrated run. The process can exit successfully with an incomplete DEF.
Under `<workdir>/synth/route/`, check these files in order.

1. `unroutable.json` records a failed global gate. For an accepted guide,
   inspect `guide.json` for overflow and unrouted nets. A nonzero residual
   can include local pressure even when global overflow is zero.
2. `feedback.tsv` gives the failed pin, access layers, failure reason and
   search work for each net. Filter on the final status since a routed net
   can retain a reason from a previous attempt.
3. `findings.tsv` records missing wires (`no-wires`), disconnected wires
   (`open`), and placement or geometry violations in the written DEF.
   `inou/lefdef/README.md` lists the LEF58 rules with the names of their
   findings. Inspect the final recheck after any hold or sizing repair. The
   initial search counters in `stats.json` precede those repairs.
4. `rc_fallback.tsv` lists nets where timing used a placement estimate.
   Check setup, hold, clock gating and asynchronous paths separately on
   the delivered design. A same-edge minimum period can miss a limiting
   opposite-edge path.

## Pin access and recovery

The synthesis flow reserves compatible escapes for pins sharing routing
tracks when a cell takes its site. Use `--set synth.dr.access_patterns=false`
to disable the extra reservations. Standalone routing enables this behavior
with `--set route.access_patterns=true` (off by default).
Technologies with wide landing pads or single-track pins can already
require reservations. Compare completed routes at the same placement,
including the cost in search expansions, routed timing and wire length.
The router also tracks the ends of fixed macro pins separately from
merged obstacles. A wire on the next track may need to extend past an
exposed corner even if the pin has no connected net.

The separate clock stage leaves its wires fixed while signal cells can
still move. With `synth.dr.pin_guard` enabled, the clock search charges
for via clearance around fixed data pins and for each new landing that
an extension covers. To keep longer wires from blocking a row of future
pin sites, the lowest access layer also pays the cost of a round trip to
the next parallel layer per row height of wire. Short branches, stacks
without a parallel alternative and explicit layer prices keep their
normal wire cost.

On wide pads a legal via can still have no path to the next layer. The
router retries covered pin edges and can reroute a single blocking signal
along with the trapped net. The two-net repair must reconnect both nets.
The router infers continuous rails from cells one placement row high.
Supply shapes outside those rails occupy only the cell's own location.

If no wire or fully covered via reaches a rectangular row pin on routed
metal, the via pad can extend the end of that pin. The cut must fit on the
pin, the joined bar must pass the metal rules and the pad must clear fixed
metal and neighboring tracks. Wire tracks stay on the specified grid.

For a standalone recovery run on an already routed DEF, use
`--set route.recovery_only=true --set route.adopt=true`. Adopted wires
initially keep their endpoint cells at the input sites. A subsequent
repair can move a cell after ripping its incident routes. Check the
resulting DEF for opens as well as missing nets.
With `short_search` enabled in recovery, the router checks `post_atomic_stop`
before each queued repair in a plain rip-up pass. This lets it restore the
best routing even if the last open net starts a long chain of displacements.

A failed net can also go through the wires of others. The synthesis flow does
this by default (`--set synth.dr.partial_ripup=false` turns it off), standalone
routing with `--set route.partial_ripup=true`. Repair passes try this before
the older repairs. Its search counts against `synth.dr.recover_expand`,
`synth.dr.recover_total` and `synth.dr.work_limit`, and `synth.dr.detour_max`
holds for its paths too. Either every net a repair touched ends connected, or
all metal goes back to where it was. There are three steps:

1. **Local.** A crossed net loses only the metal in the way. The rest of it
   stays, and short searches join its parts again, crossing other nets in turn
   where no free way is left. A place that was taken gets dearer each time.
2. **In the global route.** A tile edge with no track left stops nets that the
   local step cannot help. A few routed nets of each full edge give up their
   tracks in the plan, 2 tiles around at first, then 4 and 8. They and the
   failed net take new tracks there together (`Route_ledger::spread`). An edge
   costs more the fuller it is, and no path may grow by more than a quarter
   plus two tiles. The nets that moved then route again inside their new paths.
   Where that fails, they cross others as in the first step. While the plan has
   no room, no metal is ripped. A net that the plan refused starts with this
   step. Other nets come here when the first step fails.
3. **Beyond the global route.** After the passes, a net that is still open may
   take more tracks of a tile edge than the plan has. A net that only the plan
   refused gets this one search even when the repairs have spent theirs.

The tracks of a tile edge are an estimate, and legal wires often fit beyond it.
So the first step may exceed it too. The ledger always records the wires as they
are. In `route/stats.json`, `partial_tried` and `partial_kept` count the local
repairs, `plan_tried`, `plan_kept` and `plan_nets_moved` those in the global
route, and `partial_over_plan` the nets of the last step.

Detailed routing was restarted from the same state with the option off and on
(2026-12-29, HighTide blocks, `sized` library of lhdfake2n). Setup WNS comes
from the final report, without the hold repair after routing. Six tiles visited
in the global route count as one expansion, which takes about as long.

| Block | Open nets, off / on | Search, off / on (million expansions) | Setup WNS, off / on (ps) |
|---|---:|---:|---:|
| sha3, 60% full, seed 1000 | 1 / 0 | 266 / 191 | −13.2 / −13.7 |
| sha3, 60% full, seed 1001 | 33 / 0 | 534 / 254 | +20.3 / +9.2 |
| sha3, 60% full, seed 1002 | 2 / 0 | 396 / 231 | −20.4 / −9.6 |
| sha3, 66% full | 78 / 0 | 664 / 377 | −106.2 / −106.6 |
| sha3, 68% full, seed 1000 | 115 / 0 | 728 / 588 | −160.8 / −160.8 |
| sha3, 68% full, seed 1001 | 149 / 0 | 745 / 558 | −171.5 / −144.4 |
| sha3, 68% full, seed 1002 | 131 / 0 | 682 / 424 | −15.6 / −15.6 |
| sha3, 70% full, seed 1000 | 593 / 200 | 871 / 1187 | +31.8 / −42.4 |
| sha3, 70% full, seed 1001 | 655 / 235 | 810 / 1366 | +3.8 / −20.6 |
| litepci | 3 / 0 | 1423 / 1272 | −1651.1 / −1651.1 |
| cnn | 12 / 0 | 1824 / 1394 | −1121.0 / −1121.0 |

liteeth, litedram and nvdla_m close either way, with the same search. The 68%
and 70% cores were forced past the global route's gate, which refuses them.
OpenROAD's `check_drc` found no violation in any of these layouts with the
option on. An open net also stops the hold repair after routing, so closing the
last nets lets that step run.

Whole runs of sha3 from the source, where LiveHD also picks the core:

| Clock | Option | Core filled | Die (µm²) | Setup WNS (ps) |
|---|---|---:|---:|---:|
| 450 ps | off | 45.6% | 1949 | +141.0 |
| 450 ps | on | 52.5% | 1706 | +83.1 |
| 330 ps | off | 55.9% | 1967 | +4.5 |
| 330 ps | on | 52.5% | 2148 | +18.9 |

All four route completely and meet the clock. At 450 ps a core of 57.7% also
closes (1544 µm², +3.6 ps) when that utilization is set. The search comes to it
last, with another netlist, and leaves one net open there.

The last run ends with a larger die because of the core search. With the option
on, a core of 66% routes for the first time, but it misses the clock by 106 ps.
Only routability moves the bounds of the search, so it goes on with denser cores
and never tries the one at 56%.

What was tried and dropped, on the same cores:

- **Local repairs held to the plan.** They were undone when a tile edge ended
  with more nets than tracks, and more than before. The four cores of 66% and
  68% then kept 67 to 137 open nets.
- **No bound on the length of the new paths.** One net of a buffer tree went the
  long way round, 94 µm instead of 45, and TNS went from −1241 to −9373 ps.
- **Moving the nets with the most slack.** One 68% core kept an open net.
- **Four times the price to cut one of the tightest 10% of the nets.** WNS moved
  by −2.3 to +10.5 ps on the sha3 seeds and by 1.1 ps or less on the other
  blocks, but cnn kept an open net and its repairs took 181 s.
- **Twice the search for repairs.** With `synth.dr.recover_expansion_ratio=4`
  two sha3 cores at 450 ps, 59% and 61% full, kept 5 and 54 open nets instead of
  8 and 60, for 37% and 56% more search. The global route's gate refuses both.
- **Repeating the last step until the search is spent.** It closed the one open
  net of the 57.7% core above, but none of the 5 at 59% with twice the search.
  With the default, that core and both at 61% had no search left for it.

The repairs do not look at timing, except that nets with negative slack are the
last to move. A repaired net on a tight path can end with a poorer tree or on
thinner layers: seed 1001 at 60% lost 11 ps. A net without wires is timed with
its placement estimate, so a run with many open nets reports a better WNS than
its layout would have.

`lhd_route_legal_verdict_smoke_detail` turns the option off. It needs an open
net at 79% full, and the option closes it.

Signal routing, final sizing and hold repair share the search weight
`synth.dr.hweight` (1.05). Increasing it favors shorter estimated distance
to the target and can change which tracks are available to later nets.
The default `synth.dr.short_search=true` estimates the remaining horizontal
and vertical distances at their respective layer prices. Its first search
uses a distance-based expansion limit even at high heuristic weights.
The default `synth.dr.budget_retry_mult=4` gives retries four times that
limit. Local reroutes use the same multiplier as the main search.
To reproduce the earlier synthesis search, set `synth.dr.short_search=false`
and `synth.dr.budget_retry_mult=10`.

The search queue stores a stable index into the current search alongside
the state key. Rehashing preserves the index, so both wire and via moves
can use the stored track and layer directly. A move back to the exact
predecessor cannot improve its cost. A different run length at that
location can still admit a via and stays eligible.

The synthesis flow runs up to three verification repair rounds by default.
Set `synth.dr.verify_repair=0` to disable them. They can reroute disconnected
signal wires and signals named in geometry findings. If the only findings
are a small number of unwired signals, the first round can retry them
outside the global guides on the settled placement. A round that
reconnects signals can retry the remaining ones within the same work
and recovery budgets. A round without improvement stops the search.
This needs partial rip-up, uses the remaining search budget and skips
partial routes and pin-window handoffs. Clocks stay on their original
tracks. When several branches of a signal are still open, recovery first
looks for free paths to branches connected later in the search. It can
then cross a previously routed signal and reconnect the parts on either
side. For adopted wires the router matches pin access to both the wire
and its landing via. It reconnects pins without a matching contact and
keeps fixed wires out of this search.
With short search enabled, the first retry uses an unweighted distance
bound. Further retries use the requested search weight. During the main
route and recovery, a repair window with settled sites can save just
the affected metal, pin escapes and global reservations. A failed
window also restores earlier capacity rejections and removes new ones
from the failure report. Windows involving site changes, extra spacing,
clocks or search history still save the complete router state.
A round must reduce the total finding count, preserve existing connections and avoid increasing
the geometry count. A rejected round restores the DEF and findings report.
When recovering an existing DEF with `route.adopt=true`, the writer keeps
the original paths of untouched nets. Rebuilding these paths from track
occupancy can lose pin contacts or combine metal from different nets.

## Replaying placement and clock routing

Keep the complete ordered LEF list, including any policy LEF that sets
the signal layer range. Omitting it can let a standalone repair use
layers reserved for other purposes. When extraction updates pin slacks
at global route, `lhd synth -d route-priorities` writes the priorities
handed to the detailed router in `synth/route/route_timing.tsv`.
Pass this file as `timing:` to `lhd route`. The placement checkpoint
keeps its earlier values in `synth/place/route_timing.tsv`.

For a placed DEF, give the standalone planner the same signal range as
detailed routing. For example, run
`legroute_plan_tool placed.def 1 --layers M2:M7 tech.lef cells.lef`
and pass `--set route.layers=M2:M7` to `lhd route`. The planner accepts
the original positional arguments when the layer option is omitted.
To start DR at the sites of an already legal placement, use
`--set route.prelegal=false`. Pin access and recovery can still move cells.
Compare the final DEF with the input to measure displacement.

`lhd synth` does this by itself. `legalize_frame` gives every cell a legal site
before the guides and the first wire (`row_seats.hpp`), and the router starts
from there. The rows are packed one cell at a time from left to right. A cell
goes to the row where it moves the least itself. The cells already in that row
make room for it, and each group of cells that abut stands where its cells move
least together. Rows of a foreign site or the wrong orientation are left out. So
are the macro margins, except for repeaters and the cells of the clock tree, unless
the global route was short of room. `--set synth.dr.sites_first=false` lets a cell
take its site when a net first needs it. Full rows then leave the last cells no
room near their nets, and more nets stay open.

A nonzero `--set route.clock_trunk_discount=0.35` gives the largest
discount to the fastest upper layer for each direction. Other layers
that improve delay get a smaller discount based on estimated wire
and via delay. The integrated setting is
`--set synth.clock.route_trunk_discount=0.35`. The default discount is zero.

For additional clock separation, try `--set route.clock_trunk_spacing=true`
or `--set synth.clock.route_trunk_spacing=true`. After routing a sufficiently
long clock net, DR reserves available neighboring tracks alongside runs of
at least eight pitches, starting two layers above the first signal layer.
Explicit net spacing rules take precedence. This option defaults to false.
Check extracted hold as well as setup because changes to skew can hurt hold.

## Reducing coupling

During detailed routing, `lhd synth` gives second priority to steps on
either track beside a parallel run of at least eight pitches. This
applies to clock wires and signals in the `synth.timing.window_percent`
setup window (15% by default). The clock router spaces trunks from each
other. The signal router also accounts for the clock metal in the frame.
Use `--set synth.dr.soft_spacing=false` to disable this preference.

The first search for a connection defers those steps until it runs out
of first choices, the estimated detour costs more than a layer change
and back, or it reaches the last quarter of its expansion budget.
Both priorities share the search state and budget.
Pin access, explicit spacing rules and hard reservations still apply.
When a search encounters a second choice and succeeds, the router counts
it in `soft_spacing_clear` if it finished before releasing the deferred
steps and in `soft_spacing_fallbacks` otherwise.

After final sizing, the default flow repairs coupling when setup slack is
negative and the design has routed extraction and a physical clock tree.
It protects paths within 5% of the worst path delay. The router tries each
less critical signal neighbor once, keeping the parallel section clear
while it searches. Failed searches restore the original route. A batch
must pass verification, preserve comparable extraction and improve setup
timing without increasing the required period or adding hold failures. The
clock tree stays fixed.

Use `--set synth.dr.coupling_window_percent=0` to disable this repair.
When there are candidates, `route/coupling_repair.json` records attempts,
rerouted nets, the acceptance decision and slack.
