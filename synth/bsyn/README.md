# Backward synthesis

BSYN is an experimental mapper for the fused `lhd synth` flow. It reads the
same colors as USYN. The first mapped hierarchy supplies legal implementations,
the boundary loads and the paths to improve. The native mapper and the fast
timer are required. Ordinary USYN remains the default.

```sh
lhd synth design.sv --top top --workdir W --stats \
  --set synth.mapper=bsyn --set synth.liberty=cells.lib --set synth.sdc=design.sdc \
  --set synth.fanout.audit=true
```

## Selection and verification

* `backseed.cpp` retains the ordered PI, Q, PO and D interfaces, with state
  and clock semantics from the mapped blast. The direct path balances the
  entire root vector once. An XAG value, a subject literal and a particular
  physical producer are distinct. The reverse translation includes expanded
  XORs and inner cells introduced by the native peephole pass.
* `backrequest.cpp` builds a bounded set of actual cells for a truth table
  and ordered support. It checks ordinary functions over 64 bits and grouped
  functions over up to 512 rows. Two-output cells use one pin permutation.
  Internal divisors are functions of the same leaves.
* `backsynth.cpp` traces actual setup endpoints including launch groups and
  limiting transitions. It checks drive strengths along the worst failing
  path before recursive search. Four consecutive AO21 or OA21 stages can
  precompute their response to a late input. Sibling branches can form a
  single seven- to nine-input cut. A window can retain a shared value, split
  readers or duplicate a full buffer or inverter when adding a reader.
  A definition change affects all its occurrences.
* The scheduler tries up to 24 candidates per round plus both orientations
  of one upstream request. One slot can test a group of up to 16 unary
  drivers together, so tied endpoints can improve in the same trial.
  A passing endpoint joins only when its driver exceeds an electrical limit.
  Each installed change counts toward commits. The shortlist gives
  another root a turn after two proposals for one root.
* `backedit.cpp` checks the live cone again and installs on a private copy.
  Only cells whose last reader has gone can disappear. The normal fanout
  trees and sizing precede these trials. All readers, setup and hold floors,
  electrical checks, loops and timing coverage participate in full timing.
  A journal ranks eligible single-occurrence splits after comparison with
  a rebuild. Virtual trees, placed wires and multiple corners use rebuilds.
* For growth, require a worst-slack improvement and nondecreasing TNS.
  Re-evaluate the seed and incumbent at the proposed spacing. A passing
  endpoint keeps zero slack. A failing endpoint keeps the lower of its
  original and stretched slacks against each reference. At equivalent
  timing prefer less master area. The area scale excludes macros.
  The count of electrical violations cannot increase. When growth changes
  existing violations on unrelated wires, compare aggregate excess at
  matching spacing if the control did not add violations. Strict mode
  retains the original absolute excess limit.
  Rebind the winner and retrace. Reapply the sequence on the original
  hierarchy, regenerate timing-only SRAM models on a copy and check
  publication. No partial trial is emitted.

## Options

All names below use the `synth.backsynth.` prefix. `synth.mapper=bsyn` selects
`seed=native` and `search=upstream` unless explicitly overridden. The
`synth.mapper=usyn` control leaves both off. With that control an explicit
search alone selects the direct balanced seed.

| Option | Meaning |
| --- | --- |
| `seed` | `native` keeps the ordinary USYN + native cover and its configured peephole pass. `usyn` imports USYN logic with peepholes off. `raw`, `balanced`, `clean`, `no_mux`, `no_resub` use the direct blast and select the amount of XAG cleanup. |
| `search` | `off` emits just the seed. `check` proves the seed and checks no-edit timing. `sharing`, `split`, `upstream` enable successively more candidates. |
| `prove` | `true` also requires a SAT proof for each mapped seed against the corresponding blast. A timeout fails this check. All installed edits always require exact cut truth. |
| `calls`, `rounds`, `work` | 80 timer calls, 4 rounds and 4,000,000 Boolean search credits by default. Counts include timing controls, journal trials and reserved publication checks. |
| `max_area` | Optional hard Liberty area limit on accepted edits. Zero disables it. |
| `strict` | Protect unstretched failing slacks and electrical excess. |
| `quadratic_percent` | Quadratic share of unplaced wire delay, 40 by default. A length ratio s scales wire C by s and delay by s × (1 + 0.4 × (s − 1)). |
| `def` | Optional prior placement DEF with `synth.lef`. Use matching pin positions and 15 inverse-fanout-weighted sweeps for missing cells. Estimate displacement along each axis from changes in local area. |
| `replay` | `off` runs the selected search. `only` tries cached edits without searching. `recover` retries a failed replay without one changed color at a time. `resume` also allows new edits. |

A named incremental workdir stores dependency-ordered Boolean transactions under
`usyn_cache/backsynth/`. BSYN, USYN and native mapper code, Liberty, top and mapping
recipe identify a file. Each edit validates the subject, support, live masters,
readers and function. Timing is always checked again. A stale edit and dependent
uses are skipped. By default a failed combined replay restores the seed. Recovery
tests all changed colors in name order until a subset passes or the timer
budget runs out. This includes side loads, upstream drivers and area changes.
Recovery never proposes new edits. For a warm measurement
run the **full** command with `--set synth.backsynth.replay=only`. A bare workdir
rebuild can exit before synthesis.

`--stats` prints work, timer calls, rejected trials, commits, replay counts and
the optimization timer's before/after WNS, TNS and standard-cell area.
`-d backseed,backseed-proof,backward-trial` adds individual diagnostics.
With `--result-json`, `qor.bsyn.seed` and `qor.bsyn.selected` report setup
and hold slack, standard-cell area, timed endpoints, cuts, unclocked and
unresolved counts, electrical violations and excess-fanout net counts. A
missing slack is null. The enclosing object includes calls, trials, commits,
journal checks, replay and exhaustion. These describe the backward pass
before placement. The per-region mapping report describes the seed. Use the final emitted netlist,
fanout audit, timing and physical reports for downstream comparisons.

Run `bazel test -c opt --config=all //synth/bsyn:all`. The
[implementation plan](../../todo/livehd/2b-backsynth.html) tracks validation
and remaining experiments. See [measurements and limitations](RESULTS.md)
and the [three-core ASAP7 evaluation](lhdsuite_asap7.md).
