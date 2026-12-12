# Detailed routing

The integrated flow runs with `lhd synth --set synth.place=true --set synth.route=true`.
Use `lhd route` to replay a particular DEF. Preserve the LEFs, layer range,
timing inputs and global guides when comparing routing strategies.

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
   Inspect the final recheck after any hold or sizing repair. The initial
   search counters in `stats.json` precede those repairs.
4. `rc_fallback.tsv` lists nets where timing used a placement estimate.
   Check setup, hold, clock gating and asynchronous paths separately on
   the delivered design. A same-edge minimum period can miss a limiting
   opposite-edge path.

## Pin access and recovery

For failures concentrated at cell inputs sharing routing tracks, try
`--set synth.route.access_patterns=true` or the standalone equivalent
`--set route.access_patterns=true`. This reserves compatible escapes for
the pins of a cell as it takes its site. The option defaults to false.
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

The optional `synth.route.verify_repair` rounds can reroute disconnected
signal wires and signals named in geometry findings. A round must reduce
the total finding count, preserve existing connections and avoid increasing
the geometry count. A rejected round restores the DEF and findings report.
