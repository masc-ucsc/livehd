# Detailed routing

The integrated flow runs with `lhd synth --set synth.place=true --set synth.route=true`.
Use `lhd route` to replay a particular DEF. Preserve the LEFs, layer range,
timing inputs and global guides when comparing routing strategies.

## Macro halo reserves

With GCell repair enabled, `gcell.hints` carries the global placement budget
in `site_capacity`. When placement reserves exclude physical sites, the
optional `dr_site_capacity` gives the total supply after releasing them.
Only signal DR uses this second budget. The initial cell charges still come
from the global plan, which already puts some of its repeaters into the outer
part of the halos. A transfer checks both sites and pins. Overlapping
halos, fixed cells, row gaps and hard blockages never add duplicate sites.
The guide's routing edge capacities still apply.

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

On wide pads a legal via can still have no path to the next layer. The
router retries covered pin edges and can reroute a single blocking signal
along with the trapped net. The two-net repair must reconnect both nets.
Only the part of a supply pin covered by a row rail is represented by the
row. Other supply shapes occupy the cell's own location.

For a standalone recovery run on an already routed DEF, use
`--set route.recovery_only=true --set route.adopt=true`. Adopted wires
initially keep their endpoint cells at the input sites. A subsequent
repair can move a cell after ripping its incident routes. Check the
resulting DEF for opens as well as missing nets.

The synthesis flow runs up to three verification repair rounds by default.
Set `synth.dr.verify_repair=0` to disable them. They can reroute disconnected
signal wires and signals named in geometry findings. A round must reduce
the total finding count, preserve existing connections and avoid increasing
the geometry count. A rejected round restores the DEF and findings report.

## Replaying placement and clock routing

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
least together. The rows of a foreign site, the wrong orientation and the closed part of the macro
margins are left out. `--set synth.dr.sites_first=false` lets a cell take its
site when a net first needs it. Full rows then leave the last cells no room near
their nets, and more nets stay open.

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
