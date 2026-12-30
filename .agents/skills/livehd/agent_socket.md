# Live floorplan GUI and agent socket

## Connect to the planning stop

Start the usual `lhd synth chunk init` recipe with `--gui`, or open an existing project with `lhd synth chunk update --workdir W --gui`. For socket-only use, add `--gui-no-open`. Once the flow is at the planning stop, issue successive edits in that session. From the repository root, use the same workdir for the client.

```sh
gui() { python3 tools/lhd_gui.py --workdir W "$@"; }
gui wait                      # the planning stop: the chunk flow stops at fp
gui export what=chunks
```

For a live edit, use the workdir client directly. A click or Shift-click supplies the current members.
Use `gui connected kind=color limit=2 add_to_selection=true` to add the two most connected colors.
`gui split home=A new_id=B`, `gui transfer home=A to=B`, `gui fuse home=A other=B` and
`gui reshape home=B aspect=1.5` apply and wait for the planner. Add `apply=false` for a preview.
Finish the plan to switch the same browser tab to placement. Run `gui macro 'ids=["B"]'` for one home.

At the worker stage, `gui selection` returns clicked objects and contacts. `gui find home=B kind=macro match=csr`
lists named memories and their coordinates. `gui edit align=row side=right gap=3000` edits the selected
objects immediately. Add `fix=x|y|xy` for held axes. Use `gui undo` to restore the full previous main state.

```sh
gui trial iterations=100 metric=hpwl keep_if=checkpoint \
  'left={"align":"row","side":"left","gap":3000}' \
  'right={"align":"row","side":"right","gap":3000}'
```

The result includes completed iterations and deltas against the starting checkpoint and an equally advanced
control. Use `keep_if=control` for a comparison against that control. For manual inspection, omit
`keep_if`, then `gui view trial=ID branch=right`, `gui compare trial=ID wait=true` and
`gui keep trial=ID branch=right`. Use `metric=wns` for a packet with constrained nets at export.
Its estimate applies local wire-delay changes to STA seed slacks. Moves preserve the full legal handoff
when accepted, and a stale fork cannot replace an intervening main edit.

Use `gui overview` for the accepted, selected and best comparable assembled pin HPWL and estimated WNS. Run `gui next objective=hpwl|wns|density` to inspect each chunk's priority and reason. Supply `hypothesis="..."` with the trial. A density candidate such as `'sparse={"density":0.72}'` changes that worker's target. An IO candidate such as `'slide={"io":{"net":17,"xy":[1200,2400]}}'` advances every incident chunk and its matched control. Add `stage=final` to fork a finalized handoff. `gui history query=CSR`, `gui finding trial=ID branch=NAME text="..."` and `gui replay trial=ID branch=NAME` use the persistent experiment log.

Use `gui place-design` to finish outstanding chunks locally, validate ownership and assemble their exact positions. The equivalent headless commands are `lhd synth chunk final --workdir W` and `lhd synth chunk assemble --workdir W`. Use `--workers 1` on `chunk init --gui` or `chunk gui` when only one placement worker fits. [Scoring and experiment semantics](../../../pass/place/README.md#live-search-on-isolated-workers)

The client reads the Unix socket path from `W/synth/place/gui_agent.json`. The chunk listing gives physical IDs, boxes in DBU, estimated worker bytes, frame and intent revision. Read members, peers or pins for a selected ID. Each list supports `offset` and `limit`.

```sh
gui export what=chunk_members chunk="$id" offset=0 limit=32
gui export what=chunk_peers chunk="$id"
gui export what=chunk_pins chunk="$id"
```

## Iterate from final placement back to the floorplan

On the local chunk socket, `place-design` runs macro planning for homes with two or more
macro members and then final placement. Use `move-io id=HOME net=N measured=final` to project
the measured pin centroid onto the boundary. The response identifies the homes to recompute.
Use `measured=macro` to take feedback from an earlier stage.

A macro or final `trial` candidate can supply `centroids`, an array of placement hint records.
Use the physical names returned by `scene`. An accepted candidate replaces that home's records.
Absolute positions use die coordinates in microns. Nested and relative references use ids within
the home. A matched control inherits the accepted records.

Run `pcrs clock_port=PORT` on the local socket to measure the assembled final placement with
LegRoute and write a clock checkpoint. The reply includes the revision, routing residual, clock
report and infeasible networks. The live search uses the placement engine’s per-net feedback budget (2,000 queue pops). Set
`legroute_pops=100000` for a deeper search. Trials at the same budget and revision reuse the result.
Use `replan guidance='{"geometry":[{"reshape":"0:0","aspect_ratio":1.25}]}'` to replace
floorplan editing intent. The native producer reuses mapping caches and the coordinator picks up
the resulting packet generation. An empty guidance object clears an unsuccessful floorplan edit.

## Edit the live assignment

In the browser, select a chunk under **Floorplan chunks**. **Physical homes** has member selection, transfer, split and fuse. **Move a physical chunk** has width/height and shape preview. A reshape moves a complete shared edge on the placement grid and adjusts the homes along it. The planner checks space, aspect locks and macro clearances. A chunk occupying the entire core needs a split before it has a shared edge to move.

The socket uses `chunk_edit`. These example operations use A and B as existing chunk IDs, C as a new ID, and ram0 as a member of A. Substitute IDs returned by the live gate. Copy the member's `macro` boolean along with its ID (`false` for a color).

| Edit | Field | Example operation |
|---|---|---|
| Move members into B | `topology` | `{"transfer":"A","to":"B","members":[{"id":"ram0","macro":true}]}` |
| Split members into C | `topology` | `{"split":"A","new_id":"C","members":[{"id":"ram0","macro":true}]}` |
| Join B into A, keeping A | `topology` | `{"fuse":["A","B"]}` |
| Change A's width / height | `geometry` | `{"reshape":"A","aspect_ratio":1.5}` |

Preview is the default. To try a reshape, substitute the actual ID in the operation. Set the shell variables `frame` and `revision` from the same listing's `frame` and `intent_revision`.

```sh
op='{"reshape":"A","aspect_ratio":1.5}'
expect=$(printf '{"frame":%s,"intent":%s}' "$frame" "$revision")
gui chunk_edit field=geometry "op=$op" "expect=$expect"
```

Use the returned `sequence` as `seq`. Poll `gui command_status sequence="$seq"` while the status is `queued`. For a preview, an `applied` receipt means the proposal is ready. Read `gui export what=chunks view=preview` to inspect the boxes, or query `chunk_members` in the preview to check a transfer. To accept, repeat `gui chunk_edit field=geometry "op=$op" "expect=$expect" apply=true` and poll its new sequence. A rejection gives the reason. If the expected revision has changed, read the live plan and preview against the new revision. After a successful apply, connected browsers and agents see the new scene at the same gate. Undo the last operation in the chosen field with `gui chunk_edit field=geometry op=undo apply=true`.

Finish the accepted plan with `gui cmd 'command={"cmd":"finish"}'`. This publishes the worker packets and opens the chunk placement controls. Continue with the [macro and final worker commands](lhd.md#pre-cts-chunk-placement).

## Other placement gates

For a whole-design `lhd synth --gui` session, use `hello`, `state` and `help` to discover phase and capabilities. `selection` reads the user's selection and `describe name=INSTANCE` inspects an object. `screenshot out=FILE.png` captures the displayed placement. Use `export what=floorplan encoding=json_text` at the chunk gate for the plan and its guidance, or `export what=macros` at a macro-pose frame. Preserve the original metadata when saving a replay.

Use the [macro-pose exploration workflow](SKILL.md#explore-macro-poses-in-whole-design-placement) for `macro_scan`, `whatif` and `evaluate`. The separate `macro_move` command can restart whole-design placement to impose a fixed pose. Chunk membership and shape edits use the in-session `chunk_edit` command.

---

# Whole-design placement socket reference

`lhd synth --gui` opens a live placement session. Besides the browser page, it
serves a **local Unix-domain socket (mode 0600)** that an agent or script can
use to inspect, try and apply placement and floorplan edits. The edits it
saves become collaterals: macro poses, placement hints and flags. You do not
need the browser or the token. Only the user who runs `lhd` can open the
socket.

## Start a session

```sh
lhd synth <design files> --top T --workdir W \
  --set synth.place=true --gui --set synth.place.gui.tbreak=macro
```

stderr prints the socket path:

```
lhd synth --gui agent socket (local, mode 0600): /…/lhd-gui-<pid>.sock   (tools/lhd_gui.py --workdir W help)
```

The path and pid are also written to `W/synth/place/gui_agent.json`.
`synth.place.gui.tbreak=macro` stops the flow once, before macro placement,
before anything moves, so you can work on a stable frame (`fp` for the chunked
flow, `final` for a design without macros); `synth.place.gui.break` stops at
every occurrence instead. The process stays up after the flow ends, until it
receives `cmd command={"cmd":"finish"}`.

## Talk to it

`tools/lhd_gui.py` is the client (stdlib only). It finds the socket with
`--workdir W`, `--socket PATH` (the stderr line can be pasted as is) or
`LHD_GUI_SOCKET`:

```sh
tools/lhd_gui.py --workdir W help        # overview: command groups and the loop (about 1 KB)
tools/lhd_gui.py --workdir W help try    # one command or group; help target: how to name objects; help all=true: everything
tools/lhd_gui.py --workdir W state       # brief: frame, phase, gate, finished, WNS/TNS, frequency
tools/lhd_gui.py --workdir W state fields=summary.timing.hold_wns_ps,cps    # any values of the whole record
tools/lhd_gui.py --workdir W hello fields=options     # invocation, files, capabilities, options (large: pick fields)
tools/lhd_gui.py --workdir W continue wait=true        # run to the next breakpoint or the end; reports that stop
tools/lhd_gui.py --workdir W critical n=20
tools/lhd_gui.py --workdir W '{"cmd":"whatif","candidates":[{"cmd":"move","nodes":["ram0"],"dx":[2000],"dy":[0]}]}'
```

Write arguments as `key=value`; a value that parses as JSON is sent as JSON.
To send nested payloads verbatim, give the whole request as a JSON object. The
reply is JSON, and the client exits with status 1 when the reply has
`"ok": false`. Underneath, each call is `POST /agent` with a body
`{"cmd": ..., ...}`.

Keep replies small. Every command takes `fields=a,b.c` (or `name=path`) and
then returns only those values of its reply; paths are dotted, with array
indices, and a name that is not in the reply comes back in `unknown_fields`.
`state` is brief by default, and says where and why the flow stopped; `state
full=true` is the whole record (checkpoints, stages, locations, summary,
`adder_trial.scopes`).

The client adds a few helpers of its own:
- `advance until=LOCATION|finished timeout=S` (600 s by default). A location: `tbreak` there, `continue`, `wait`; if the flow stops somewhere else first, the breakpoint at LOCATION is put back as it was and the reply's `advance` says so. `finished`: continues through every stop until the reason is `finished` or `failed`.
- `macros` prints every macro's pose, size and orientation, plus the core outline (`export what=macros` underneath).
- `screenshot out=FILE` saves a PNG.
- `--retry S` rides out a restart.

From Python, `tools/lhd_gui.py` is importable: `Gui(workdir='W')` has one
method per command (`g.find(where='path', by='src')`, `g.try_(...)`,
`g.advance()`), for an experiment that needs a loop or arithmetic between
calls.

Read `help` first: its `overview` groups the commands and gives the usual
loop. `help topic=COMMAND` (or a group name) documents the arguments and is
the authoritative reference for the running build.

## Name the objects: `where=TARGET`

`find`, `highlight`, `select`, `members`, trial scopes and `try` name
objects the same way. A target is terms joined by `&`; `!` negates one.
(`target=` is taken: it names the session, main or an exploration.)

| Term | Objects |
|---|---|
| `name:RE`, `master:RE`, `any:RE` | by instance name or library cell (RE2) |
| `cells`, `comb`, `regs`, `macros`, `io`, `movable`, `fixed`, `instances` | by class |
| `src:FILE[:LINE]` | every cell synthesized from that source file or line |
| `hier:INSTANCE`, `chunk:ID`, `group:NAME` | by hierarchy, physical chunk or group |
| `sel`, `path` | the page's selection; the worst setup path |
| `cone:INSTANCE[:DEPTH]`, `near:INSTANCE:UM` | by connectivity or distance |
| `box:XL,YL,XH,YH`, `side:north\|south\|east\|west` | by position (um); the nearest die edge |

```sh
tools/lhd_gui.py --workdir W find where=path by=src            # which source lines the worst path crosses
tools/lhd_gui.py --workdir W find where='src:FILE.prp & regs'   # count, names, bbox_um
tools/lhd_gui.py --workdir W highlight where='io & side:south' label=south
```

`find` returns the count, the names (up to `limit`), the bounding box and,
with `by=src|file|hier|master|kind`, the largest groups instead of the names.
`help topic=target` lists the terms of the running build.

## Try: target + action -> fork -> verdict

One call runs an experiment: it forks the accepted frame, applies the action
to the target beside an unchanged control, waits, and returns one verdict.

```sh
tools/lhd_gui.py --workdir W try where=src:FILE.prp:LINE action=adder adder=brent keep_if='wns>=5' hypothesis='shorter carry'
tools/lhd_gui.py --workdir W try where=sel action=move dx_um=2 tier=T2 keep_if='tns>=0, hpwl<=1%'
tools/lhd_gui.py --workdir W keep        # or: drop | view side=a|b (adder)
```

- **Actions** (`help topic=try` lists them with their arguments): `move`
  (`dx_um`/`dy_um` or `to_um`), `adder` (`adder=KIND` on a source line, at
  the finished placement), and `branch`, which takes any edit the trial
  command knows (`moves`, `mesh`, `copy`, `clock`). An unusual request is a
  script that computes a `branch`; a new kind of edit is one row of the action
  table in `pass/place/gui/gui_front.cpp`.
- **Several candidates** share one control:
  `candidates={"east":{"action":"move","dx_um":2},"north":{"action":"move","dy_um":2}}`.
- **Verdict**: `control` and each candidate's `metrics` and `delta`
  (candidate minus control; `wns_ps`, `tns_ps`, `frequency_mhz`, `hpwl_um`,
  `failing`, `area_um2`), `estimator` (the fidelity of the numbers),
  `tool_s`, and `best`.
- **Criteria come first.** `keep_if` is written before the run and applies to
  the delta (`wns>=5`: at least 5 ps better; `hpwl<=1%`: at most 1% of the
  control worse). Each candidate reports `pass` and what it `missed`; a
  metric that was not measured is a miss. `keep` refuses a candidate that
  missed them: only a person, in the page, can accept it anyway.
  `auto=true` lets the criteria decide (keep the best, else drop).
- **Tiers** (placement actions): `T1` (default) times the edit at the new
  coordinates and cannot be kept; `tier=T2` re-places around it within
  `scope`/`budget` and can. `scope`, `budget`, `capture`, `policy` and `set`
  pass through to the trial.
- Every try is journaled with its hypothesis, criteria and verdict in
  `W/synth/place/experiments.jsonl`.

## Command groups (from `help.overview`)

| Group | Commands | Use |
|---|---|---|
| start | `hello`, `state`, `summary`, `help` | What runs, what it can do, where the flow is |
| try | `try`, `keep`, `drop`, `view` | One experiment: target + action, a matched fork, one verdict, the decision |
| inspect | `find`, `members`, `cone`, `describe`, `selection`, `critical`, `geometry`, `maps`, `clusters`, `signature`, `leverage`, `evidence` | Cells, macros, critical paths, congestion maps, channels and dead space |
| paint | `highlight`, `highlight_names`, `select`, `clear_highlight`, `highlights` | Show findings in the page; the user's clicks come back through `selection` |
| edit | `move`, `batch`, `macro_move`, `macro_scan`, `pin`, `unpin`, `relax`, `legalize`, `evaluate`, `command_status`, `cmd` | Change the main placement (DBU); `macro_move` places an already-placed macro (restart); `cmd` reaches any page command (run, area, restart, fork, screenshot, finish, ...) |
| explore | `whatif`, `explore`, `explore_begin`, `explore_wait`, `explorations`, `compare`, `similarity`, `explore_discard`, `score_config` | Test candidates without touching main: tiers T0 (geometry) to T4 (routed); compare at a matched baseline |
| clock | `clock`, `clock_edit` | Inspect the native clock tree and stage decisions for its rebuild |
| centroids | `centroids`, `centroid_edit` | Group cells, flops, memories and macros around a point; edit the records the placement reads |
| collateral | `export`, `intent_preview`, `intent_apply` | Save the result |
| flow | `break`, `tbreak`, `delete`, `continue`, `wait`, `pause`, `info_break` | Stop the flow where you need it (see Run control) |

## Run control

The flow stops at a breakpoint, after `pause`, where a restart hands back
control, and at the end or on a failure. A location is a named place where it
can stop: `fp`, `macro`, `macro_legalize`, `final`, `legalize`, `edit`,
`route`, `post_cts`. `info_break` lists the ones this run can reach, in flow
order, with their breakpoints and how often the flow has reached each.

```sh
gui break location=macro     # stop at every macro placement from now on
gui tbreak location=macro    # stop at the next one only (a later one when the flow is already there)
gui delete location=macro    # disarm; the flow stays where it is
gui continue wait=true       # resume, and reply with the next stop
gui wait                     # the next stop after the one the last continue left
gui pause                    # stop at the flow's next check
gui info_break
```

Every stop has a number. `continue` replies at once with `from_stop`, the stop
it left, and `wait` never returns that stop. A stop reports `stop` (the
location; after `pause`, the phase it paused in), `stop_number`, `epoch` (the
process the numbers belong to), `hit` (how often the flow has reached this
location), `round`, `frame` and `reason`: `breakpoint`, `pause`, `restart`
(where a restart's replay hands control back), `finished` or `failed`. The
brief `state` carries `stop`, `stop_number` and `reason`; `hit` and `round`
come with `wait`, `continue` and `state full=true`. `wait` gives up after
`timeout_ms` (60000 at most) with status `still running`: call it again. A
replay passes every breakpoint before its resume point.

These commands act on `main` unless `target=ID` names an exploration. They
never default to the foreground exploration; while one is open, `main` refuses
to move and the refusal names the exploration, with both ways on: `target=ID`,
or `explore_discard id=ID`. `gp_end` is reached at the end of every global
placement and has no breakpoint of its own yet: it stops only when the flow is
paused or `legalize` is armed. There, `cmd command={"cmd":"run"}` adds
global-placement iterations and stops again.

## Loop

1. Stop where you want to work: `tbreak location=LOCATION`, then
   `continue wait=true` (`info_break` lists this run's locations).
   For one change with a clear target, `try` (above) covers steps 2 to 4.
2. Inspect with `critical`, `geometry`, `maps` and `describe`. Paint what
   you find so the user can see it.
3. Screen candidates cheaply with `whatif` (a batch of moves at one gate,
   rolled back) or `explore tier=T0|T1`. Spend T2–T4 only on the survivors,
   and `compare` each one against the reference. Pass `expect={"frame":N}`
   so that an edit made on a stale frame is rejected rather than applied.
4. Apply the winner with `move` or `batch` (or `macro_move` for placed macros), then `evaluate`. Use
   `command_status` to check that the move was applied and to read its
   resolved poses.
5. Export the collaterals:
   - `export what=macros format=metadata|dbu|def|placereasoner`: macro poses.
     `metadata` produces `livehd.placement.state` records for the design
     bundle beside the RTL.
   - `intent_preview` / `intent_apply` with records, then `export
     what=intent`: `livehd.placement.hints` relationships (alignment, gap,
     pin facing) that can adapt to a different core.
   - `export what=relationships`: the moves you made, written as
     relationships.
   - `export what=flags`: the `--set synth.place.policy.*` values you
     changed, for the clean rerun.

A clean `lhd synth` run, without `--gui`, reads the saved metadata, which
makes the agent's floorplan reproducible. [SKILL.md](SKILL.md) covers how to
compare candidates fairly (same gate, seed, scope and estimator; fidelity
labels).

## Testing changes in the shared viewer

When the user supplies an active viewer or socket, connect to that run first.
Use `state` to record the epoch, phase and baseline metrics. Paint the objects
you are investigating so they are visible to the user. Keep the experiment in
that viewer unless the user asks for a separate run.

- For placement changes, use `try` (or the trial commands underneath it for
  finer control). Use `compare`
  against the baseline at the same gate and apply or discard the trial in
  the viewer. For clock changes, use `clock_edit` and its rebuild workflow.
- For options listed in the viewer's Options panel, submit a `restart` with
  the changes in `set`. Use the checkpoint index when the placement actions
  can be replayed on the new frame.
- For an adder, once the flow has finished (`advance until=finished`, or a stop with reason `finished`):

  ```sh
  tools/lhd_gui.py --workdir W try where=src:FILE:LINE action=adder adder=prefix keep_if='wns>=5'
  tools/lhd_gui.py --workdir W view side=a      # the reference; side=b: the candidate
  tools/lhd_gui.py --workdir W keep             # or drop
  ```

  The verdict carries the measured A/B placement timing; the page shows the
  candidate. `state fields=adder_trial.scopes` lists the adders with their
  source lines and scope IDs (`scope=ID` instead of `where`). The same action
  is under **Options → Adder A/B** in an interactive browser
  (`adder_preview`, `adder_a`, `adder_b`, `adder_apply`, `adder_discard`
  underneath). Keep
  records the accepted DEF and graph at `synth/place/accepted_adder.json`.
  Timing uses placement RC and routing is pending. Shared logic or insufficient
  placement room can prevent a scoped trial. Report that refusal to the user.
  Restart the broader flow only on explicit request.

## Moving macros: what each command can do

To screen a placed-macro move outside the live session, on a finished `lhd.steps=light` workdir, run the [windowed macro move](../../../pass/place/README.md#windowed-macro-move-synthplacewindow) and its matched control. It redoes only the area around the old and new position before rebuilding the clock tree.

| Situation | Command | Cost |
|---|---|---|
| Macro still movable at this gate (`describe` shows `movable: true`, usually at `fp`/`macro`) | `move`, `batch`, `pin` | Applied in place; the solver keeps going |
| Macro already placed (`kind: fixed`, e.g. at `final`/`legalize`/`edit`), or any macro at `post_cts`/after the flow | `move`, `pin` or `macro_move` | Restarts the flow and replays it to the latest gate with the macro held at that pose; the placer moves the rest around it |
| Test a change without touching main | `explore` / `whatif` | T2 runs `budget.iterations` of bounded relaxation on a private copy |

- `move` or `pin` of a placed macro (LEF block or memory proxy) is turned into a `macro_move`; `unpin` releases such a pose (another restart). A command that mixes it with cells is refused: send them separately. `keep` of a `post_cts` trial restarts the flow around the macros it moved.- `macro_move` takes `nodes`, `x`, `y` (DBU, lower-left), one value or one per node.
- It also takes an optional `orientation` (`N`, `S`, `FN`, `FS`, one or one per node). Real LEF macros need the matching `SYMMETRY`.
- `describe` → `allowed_orientations` lists what the solver itself may choose. A fixed node reports only `N` even when `macro_move` can flip it.
- Exploration patches (`move`/`pin`/`unpin`) only accept nodes that are movable at the chosen gate. A placed macro cannot be moved inside a T2 fork today, so use `macro_move` plus a restart for those. Plan geometry experiments at a gate where the macros you want to move are still movable when you can.
- Restarts keep every `macro_move` pose because the poses are replayed from the action trace. The exception is `cmd command={"cmd":"restart","checkpoint":-1}` (from the start), which **drops all edits**. To try a flag on the current layout, restart from a recorded checkpoint index (`state.cps`) with `"set":{...}`. Afterwards check that the poses survived, by comparing `macros` with what you sent.

## The clock tree

With `--set synth.clock.tree=true` the flow builds a clock tree after placement optimization. Every scene published after that carries it; `state.clock.nets` is zero until then. A session that ran to `state=finished` still answers.

```sh
gui clock                                         # per clock root: endpoints, buffers by master, depth range, wire, insertion, skew, worst stages
gui clock what=nets sort=slew limit=20            # one row per clock net; sort by slew, radius, skew, load, fanout, wire or delay
gui clock what=sinks order=late limit=20          # endpoints by estimated arrival (or order=early)
gui clock what=pair a=launch_reg b=capture_reg    # shared stage, private stages and skew of two endpoints
gui clock what=map metric=skew                    # die grid of local skew (also arrival, sinks, slew); peak_um is the worst bin
gui screenshot out=clk.png layers=comb,regs,macros,clock
```

How to read it:

- **Wire lengths are measured at the frame you are looking at.** Delays, slews and arrivals are the estimates in `pcrs_clock.json`, made at the positions the tree was planned at. `handoff` names that file; with no handoff the reply says "topology only" and those fields are null.
- `depth.min` below `depth.max` means endpoints sit behind different numbers of stages: skew by construction. `private_stages` in `pair` says where two endpoints part.
- A stage whose `far_slew_ps` is close to the library limit is slow and sensitive. Check `masters`: a tree of only the smallest buffer is usually under-driven. `synth.clock.tree.max_slew_ps` sets a transition target for the stages the planner inserts.
- `skew_ps` in `pair` is b minus a. For a path from a to b, positive helps setup and hurts hold.
- The global skew compares flops that may never exchange data. `map metric=skew` shows the spread among neighbours, which is what short paths see. Take a failing path from `critical`, then ask `pair` about its two flops.

Decisions are staged, then applied by a restart. Nothing patches a built tree: the flow rebuilds it with its own electrical and timing checks.

```sh
gui clock_edit op=drive leaf=__pcrs_clk_1cd2... step=2      # absolute drive step of one leaf (leaf_schedule)
gui clock_edit op=arrival 'pins=["capture_reg:CLK"]' wanted_ps=-10   # arrival_targets; needs balance
gui clock_edit op=option key=balance value=true             # also leaf_fanout, leaf_radius_um, max_slew_ps, source_fork, skew_rounds, ...
gui clock_edit op=option key=fast_trunk value=false         # turns a choice of the flow off; likewise windows, window_split, bypass_buffers, window_hold_loss=0, cells=marked
gui clock_edit op=show                                      # what is staged (state.clock.staged counts it)
gui clock_edit op=apply                                     # writes the decision files and restarts with --set
```

`apply` restarts from the start unless you pass `checkpoint` (an index of `state.cps`). The restarted flow stops at the same breakpoints as the first run, so `continue wait=true` through them, wait for the tree, and read `clock` again. A staged `drive` on a leaf replaces the entry the tree was built with for that leaf; other leaves keep theirs. Loads the handoff does not name (retained on the source, driven by a gate) cannot be scheduled, and the reply says so. Compare two trees only inside one session and build, and judge a decision by setup and hold over the whole design, not by the clock numbers alone.

## Centroids

A centroid is a point that pulls its members during placement (kind `centroid` of `livehd.placement.hints`; the page draws it as a circle with a cross, layer `centroids`). Create one from instance names or from the page selection, give it a position (`free`, coordinates, or relative to another centroid), a layout for its members (`floating`, `row`, `column`, `array`: slots around the point before final legalization) and a strength. A centroid can hold other centroids. The records are collateral: the same file a batch run reads, written under the hints record `gui-centroids`, and a clean `lhd synth` reads them back.

```
gui centroids                                                # authored records, and the groups the flow compiled (PCRS leaf groups are pcrs:N)
gui centroid_edit op=create id=regs 'members=["u/f0","u/f1","u/f2"]' layout=row strength=0.2
gui centroid_edit op=create members=selected position=[120,80]    # from the page selection
gui centroid_edit op=set id=regs 'layout={"kind":"array","columns":2,"gap_x_um":0.5}' strength_scale=2
gui centroid_edit op=move to=regs 'members=["u/f9"]'         # a member lives in one centroid
gui centroid_edit op=adopt id=pcrs:1234                      # edit a leaf group PCRS formed: it becomes authored, with its members
gui centroid_edit op=set id=regs apply=false ...             # preview without applying
```

An edit is applied through `intent_apply` at a placement gate (so `expect` and the intent revision protect it), and the hint report lists, per centroid, the members bound, those that did not resolve, the strength, and the largest distance of a member from its layout slot. Dragging a centroid in the page writes its `at` position. The pull is weak by default; raise `strength` (or scale it) on the centroids that matter and judge the result with `evaluate`. Records apply to plain placement; in the macro stages they are not read. A `clock` field is read by PCRS: `arrival_ps` (wanted arrival of the members' clock pins, unless `synth.clock.tree.balance=false`) and `drive_steps` (absolute drive step of their leaf); `drive` (a master) is stored only. They are the decisions of `arrival_targets` and `leaf_schedule`, per centroid.

## Reading results after a restart

- A restart is a new process, and its stops are numbered from 1 again: a stop report whose `epoch` differs from the one you had means the numbers restarted. After a restart, call `wait` without `after` (the client's `--retry S` rides out the moment the socket is down): the first stop is the resume point, with reason `restart`.
- After every `macro_move`, read the client `macros` listing and diff it against the request, including orientation. The packer moves each macro to the nearest legal spot: halo against cells, `max(channel, 2*halo)` against other macros, routing tracks, rows. A drop that is too tight silently becomes a different layout. Large shifts mean the experiment did not test what you intended.
- `geometry` → `macros[].pin_access_proxy` gives, per side, `pins` and `connected_pins`. Unconnected pins cost nothing, so decide by connected pins.

## Efficient floorplan search

1. **Measure noise first.** Run the unchanged layout twice, and once more at the end of each batch. Treat deltas inside that spread as ties. Placement-RC timing on a design far from closure moves little; HPWL is often the more sensitive signal.
2. **Never compare across sessions or builds.** The core outline, the baseline and the defaults can change between a relaunch and a rebuild. Re-measure the reference in the session you are testing.
3. **Coarse before fine.** Settle the topology first, with large moves that change one factor each:
   - which edge or corner each group sits on, versus the centre;
   - grouping and array shape (e.g. 2×8 vs 4×4 vs 8×2);
   - orientation, including mirroring the whole layout;
   - the order of blocks along an edge;
   - whether a group is placed at all or left to the placer.

   Fine nudges of 10–20 µm come last; near a good layout they are usually noise.
4. **Use pin sides.** Group same-master macros into regular arrays and put the side with no connected pins against the core edge. Flip a macro if its pin-free side points inward. Keep pinned faces away from the edge and away from a neighbour's pinned face, or leave a channel between them sized for the connected pins.
5. **Keep the standard-cell region contiguous.** Macro groups in the core interior cut it up and usually cost wirelength and slack.
6. **Generate layouts from the live core.** Read the core outline (client `macros` → `core`) before each submit. Place blocks relative to edges and to each other, with a small margin, snapping to the site width and row height. Hard-coded coordinates break when the core size changes.
7. **Prefer forks to restarts for small changes.** For an edit the solver can apply at the current gate, run a T2 exploration with 100–200 iterations from the current frame and `compare` it with the reference. Restart from scratch only for large topology changes, or for moves the fork cannot express (placed macros, flags).
8. **Script batches.** Script each experiment as submit, then poll the epoch, then read `state`, `macros` and a `screenshot`. Log one JSON row per experiment, and look at screenshots of outliers before trusting their numbers.

## Notes

- Highlights and the selection are session state keyed by node name. They
  survive phase changes, and the page and the agent see the same thing.
- `critical` and `evaluate` are answered by the flow thread at its next poll
  or gate. While GP runs, a call can take up to one poll
  (`synth.place.gui.poll` iterations).
- Code: `pass/place/gui/gui_agent.cpp` (commands and the `help` text),
  `gui_server.cpp` (socket), `gui_session.cpp` (session state). Tests: `gui_session_test`,
  `lhd/tests/lhd_gui_register_smoke.py`, `lhd_gui_explore_smoke.py`.
