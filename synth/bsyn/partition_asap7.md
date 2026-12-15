# How small can BSYN colors be?

**Protect the middle of deep paths first.** Then reduce the soft size target
for the remaining joins. A crossing can repair a pair of adjacent gates. It
cannot recover an entire mapping lost to a poor cut. The best partitions here
usually started with a faster seed, even on runs that accepted no crossing.

The [measurements](partition_asap7.csv) cover 61 partition runs and 24
scheduler runs. The wired 1k configuration below is now the default for
coarse BSYN. Use `synth.partition=auto` to reproduce the old BSYN control
on current builds. The scheduler retains its normal request order.

For a first implementation, keep the small colors on paths with margin.
When a split lands on a critical path, price a local join against the split
using the same launch and capture edges, external loads and area-dependent
wire estimate. Prefer the smaller work unit when timing holds and the
larger one when the evidence is ambiguous. Cache that choice with the two
region signatures and their timing context. The sweeps below compare whole
partitions. They leave this local selection policy to be tested.

## Partition experiment

The control uses the coarse BSYN profile with a 30,000 predicted-AIG target.
The candidate keeps its operator policies and uses these overrides.

```sh
--set synth.partition=coarse \
--set pass.color.synth.flop_to_flop=false \
--set pass.color.synth.convex=true \
--set pass.color.synth.max_gate=1000 \
--set pass.color.synth.deep_path=30 \
--set pass.color.synth.deep_side=5 \
--set pass.color.synth.boundary_wiring=true
```

* In the control, overlapping cones merge all the way to flops regardless
  of the target. Lowering just the target to 4,000 on PicoRV32 left the
  same two mapped regions and identical Verilog.
* [Convex coloring](../../pass/color/README.md#soft-size-bound-convex)
  keeps complete cones and joins cyclic dependencies. A cut on a path
  reaching 30% of the definition's deepest path is also joined if each
  side reaches 5% of that depth. These percentages use predicted logic
  levels. Lower percentages protect **more** boundaries. The 1,000
  target is a soft bound on the remaining merges.
* Boundary wiring exposes constant packing, slices and sign extensions
  in the consuming color. It does not grant permission to rewrite another
  definition. Cross-color edits still use the normal binding and replay checks.

At 1 GHz, each pair goes from control to candidate. Region sizes count the
mapped gates in the largest synthesis work unit. Slack comes from final
unplaced STA. A less negative value is better.

| Design | Regions | Largest region | WNS (ps) | TNS (ps) | Cells | Wall (s) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| PicoRV32 | 2 → 25 | 6,288 → 3,151 | +308.68 → +320.62 | 0 → 0 | 7,038 → 7,153 | 9.34 → 9.68 |
| Rocket | 9 → 54 | 15,497 → 6,839 | +69.32 → +118.52 | 0 → 0 | 20,875 → 21,425 | 26.87 → 22.04 |
| BOOM | 235 → 1,116 | 134,243 → 40,993 | −286.62 → −244.33 | −271,859 → −123,405 | 336,244 → 346,454 | 398.93 → 323.67 |

The BSYN area estimate rose 4.2%, 4.3% and 2.2% respectively. Total area
including memories understates the relative cost of extra logic. BOOM
still misses timing. With boundary wiring off it reached −243.02 ps
and −124,632 ps TNS, essentially the same timing tradeoff. The wired run
saw 56 boundary encounters, 50 after exhaustion, five ineligible and one
blocked by repeated sites. Its gain came without a single timed crossing.
The largest region shrank by 69%, but parent peak RSS rose from 1,940 to
2,067 MiB. Smaller work units do not guarantee lower whole-design memory.

**Use the old control for Minion comparisons for now.** The wired 1k run cut the largest region
from 147,688 to 86,765 gates and wall time from 435 to 352 seconds.
WNS moved from −462.72 to −451.75 ps while TNS worsened from −368,616
to −395,316 ps. The number of timed endpoints changed from 52,256 to
52,373, unresolved sinks from 244 to 220, and loop cuts from 1,881 to
2,908. Both reports flag incomplete timing cell coverage. A 4k run
with 60/10 depth thresholds and wiring off looked better at −420.09 ps,
but it also changed coverage. Compare common endpoints and resolve the
loop cuts before drawing a timing conclusion.

### Why the cut matters

At a target of 1,000 with the usual convex depth settings (60%, 10%),
PicoRV32 reached an 884-gate maximum but lost 46.36 ps of WNS. Raising
the target to 4,000 lost 120.10 ps. Size alone cannot predict quality.
Holding the 1,000 target and 5% side threshold fixed with boundary wiring
off, a 30% path threshold gave +325.65 ps, 35% gave +305.55 ps and 40%
gave +219.07 ps. The latter seed was already down 127 ps versus 30%.
Rocket tolerated more cuts, reaching +89.62 ps with a 3,840-gate maximum
at 60% and 10%. The larger protected region bought more slack.

As a sensitivity check, I shortened only the SDC period. The two IO
delays still track 20% of the period. These are fresh syntheses.

| Design | Period (ps) | Coarse WNS | Protected 1k, wiring off | Protected 1k, wiring on | Protected 4k, wiring on |
| --- | ---: | ---: | ---: | ---: | ---: |
| PicoRV32 | 600 | +15.92 | +4.77 | +19.07 | +23.47 |
| Rocket | 800 | −96.35 | −55.09 | −27.92 | −23.53 |

Rocket TNS moved from −36,488 ps to −6,282 ps at 1k and −2,613 ps at
4k with wiring on. PicoRV32 TNS stayed zero in these four configurations.
Use the 4k alternative when timing is tight and the extra slack matters.
These are experimental settings on one library. No path-depth percentage
has been calibrated across technologies.

## Incremental test

In a scratch PicoRV32 copy, change the two right-shift amounts in the
alternative ALU branches from `reg_op2[4:0]` to `reg_op2[3:0]`.
This intentionally changes functionality. Run the original, then the edit
in the same workdir with incremental reuse enabled. Run the edited source
again in a fresh workdir. Keep replay off so both edited runs redo the
backward search. Each incremental netlist matched its clean edited
counterpart byte for byte.

| Partition | Mapped misses | Gates in missed regions / total | Edit wall (s) |
| --- | ---: | ---: | ---: |
| Coarse | 1 / 2 | 6,242 / 6,379 | 10.31 |
| Protected 4k | 2 / 10 | 4,178 / 6,483 | 10.25 |
| Protected 2k | 2 / 15 | 4,046 / 6,514 | 9.08 |
| Protected 1k | 2 / 25 | 867 / 6,541 | 10.03 |
| Protected 4k with wiring | 2 / 10 | 4,142 / 6,423 | 8.88 |
| Protected 1k with wiring | 2 / 25 | 867 / 6,493 | 8.65 |

The 1k cut reduced the gate count in missed regions by 86%. Counting
misses alone would have suggested the opposite.

The companion Rocket edit zeroed the high bit of the shift amount in
`ALU.sv`, replacing `io_in2_0[4:0]` with `{1'b0, io_in2_0[3:0]}` in
`shamt`. All three rebuilds again matched fresh edited Verilog exactly.

| Rocket partition | Mapped misses | Gates in missed regions / total | Edit wall (s) |
| --- | ---: | ---: | ---: |
| Coarse | 1 / 9 | 15,481 / 18,376 | 15.31 |
| Protected 4k with wiring | 1 / 31 | 6,983 / 18,887 | 16.38 |
| Protected 1k with wiring | 1 / 54 | 6,819 / 18,918 | 16.64 |

Rocket remapped 56% fewer gates but took longer. Frontend work, global
timing and search still run. The next scalability measurement should
separate their costs from remapping across a sequence of representative
edits. These runs do not establish an end-to-end speedup.

## Should the scheduler reserve a crossing?

A scratch build compared three policies on the same inputs. Local skips
crossing requests. Normal uses the existing order. Reserve scans the same
12 worst timed endpoints per round and chooses one eligible driver pair
across contexts. It maximizes the rise/fall arrival increment between
consecutive drivers minus endpoint setup slack. It requests this pair
before ordinary path windows, skips the duplicate later, and moves the
best ranked cross plan to the front of the sharing list. It spends the
same work and timer budgets. The two changes were tested together.

| Design and partition | Local WNS (ps) | Normal | Reserve | Cross trials, normal → reserve |
| --- | ---: | ---: | ---: | ---: |
| PicoRV32 coarse | +306.00 | +308.68 | +308.68 | 4 → 4 |
| PicoRV32 fine 2k | +184.65 | +199.57 | +199.57 | 11 → 11 |
| PicoRV32 convex 1k, 60/10 | +221.80 | +262.32 | +267.72 | 17 → 18 |
| PicoRV32 protected 1k with wiring | +320.62 | +320.62 | +320.62 | 4 → 8 |
| Rocket protected 1k with wiring | +118.52 | +118.52 | +118.52 | 0 → 3 |
| Rocket coarse, native seed | — | +99.05 | +99.05 | 6 → 8 |

Keep normal crossing enabled. The extra reservation helped one losing
partition, and it did not close the gap to coarse. The fine 2k control
had 46 of 65 edges excluded by budget with either order. Funding a trial
also changes the remaining local search, so compare the final designs
even if no cross edit wins.

### Rejected crossings

* On native-seed Rocket the first rejected AO22 → NAND2 route reached
  a graph input after already descending into a child. The turn would
  violate the single ascent followed by a single descent in
  [trace_link](backcross.cpp). The reverse direction did accept a distinct
  inverter → AO22 edit worth 43.67 ps in that round. The later rejection
  from its replacement `bs0_3` never reached the tracer. Separate missing
  direct pin bindings from unsupported route shapes in the next diagnostic.
* In the PicoRV32 45/5 run the AND3 → NAND2 source had a protected
  `resetn` operand. Keep the plain-data restriction.
* Balanced coarse Minion had 33 boundary encounters, 25 limited by
  budget, three ineligible, two repeated-site blocks and three usable
  windows. There were no wiring failures in this sample. It does not
  reproduce the [historical native-seed observation](cross_color_asap7.md).
  Keep distinct-site writes blocked until the changed occurrence can be
  proved and restored independently.

## Method and data

### Verification

For mapped-to-mapped checks I used the coarse net as reference,
Liberty-generated logic models and `lhd lec --set formal.effort=proof`.
PicoRV32 with wiring on returned unbounded `proven-full`. Rocket with
wiring on exhausted the hierarchical work budget after three of four
definitions. A separate flat run with `formal.lec.hier=false` also ran
out of work. BOOM with the protected 1k partition and wiring **off**
exhausted a 60-unit work budget after 166 of 167 definitions. These
timeouts leave the top comparison open. Minion had no equivalence run.
None of these checks prove the flow against source RTL.

The focused regression on the shared checkout passed all ten targets
with `bazel test -c opt --config=all //synth/bsyn:all //pass/color:all`.
The cross-color replay smoke took 4.0 seconds. Three tests used cached
results. The regression used the regular build without scheduler instrumentation.

### Reproduction

LiveHD `d8a4fbeed` plus the local changes present at build time, lhdsuite
`1fbeee2`. Pinned optimized binary SHA-256 prefix `e53d346189b4ab27`
for partitions and incremental runs. The scheduler comparison used a
separate instrumented build `59cb0e45d81a0e2c` for all three arms.
The checkout changed during the study. Compare policies within each build.
The normal scheduler emitted matching Verilog fingerprints on every
balanced-seed configuration shared between the two builds.

Use the [ASAP7 setup](lhdsuite_asap7.md#method) with the six nine-input
masters enabled in a scratch copy (`044efdec00038447`), the suite Verilog
lists and SDCs. PicoRV32 uses `picorv32_top` with `-Dassert(assert_expr)=`.
All runs use six jobs, SRAM threshold 257, nominal 7 nm unplaced wires,
fanout auditing, virtual buffers, timing-based generator selection, no
area limit, placement or routing. Use a fresh workdir per run except in
the incremental experiment. The common options beyond the library,
SDC, source list and top are

```sh
--stats --set lhd.incremental=false --set lhd.jobs=6 \
--set synth.memory=sram --set synth.memory.max_bits=257 \
--set synth.tech_node_nm=7 --set synth.fanout.audit=true \
--set synth.mapper=bsyn --set pass.usyn.tmap=native \
--set synth.backsynth.seed=balanced --set synth.covers=false \
--set synth.backsynth.replay=off --set synth.backsynth.calls=80 \
--set synth.backsynth.rounds=4 --set synth.backsynth.work=4000000
```

The CSV records the actual settings from the top definition, with
`convex` denoting the coarse profile with flop-to-flop merging off and
convexity on. Region sizes use `qor.abc.regions[].gates` from the shared
mapper report. They count definition work before final timing edits.
`weighted_gates` is Σg²/Σg, the expected size of the containing region
for a uniformly chosen mapped gate. Final cells and total area include
macros. `bsyn_um2` is the selected search area. Boundary counts include
revisits across rounds. The local-only arm counts skipped eligible edges
under `limited`. Wall and CPU seconds include Verilog emission. Jobs
overlapped on an 18-CPU host. Peak RSS covers the parent process only.
