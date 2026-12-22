# Timing-driven cell choices in BSYN

These rounds are on by default. `--set synth.backsynth.cell_work=0` turns them
off. The extra rounds run on the selected, sized and fanout-repaired
netlist, so they can also see logic produced by arithmetic generators. They need
an active backward search, at least one configured round and at least four
remaining timer calls. They skip placement, DEF timing and replay-only or recovery runs.

## How a path is chosen

The cost of a form depends on its neighbours. The cell in front slows down with the capacitance
the form puts on it, and the form slows down with the load the cells behind
present. A choice that looks bad now can be the best one once the next stage
is resized, so no candidate is dropped by rank, by an area allowance or by a
count per window.

Each traced path is a chain of stages, launch first. A window replaces
consecutive stages, together with the cells beside the path that only
those stages read, with an equivalent implementation. It has at most
`synth.backsynth.cell_inputs` leaves (default 9) and
`synth.backsynth.cell_gates` gates (default 9, inverters not counted).
Including side cells lets wider gates compete. For example, two AND2
gates feeding an OR2 can become one AO22, or an AOI22 and an inverter.
For a function of up to six leaves the index lists matching single cells with at
most six inputs and pairs of such cells where the first feeds the second.
Both cells may read the same leaves. For example,
`!(a & b | !(a | b))` implements XOR with a NOR2 and an AOI21. The forms are
found on demand and cached. The index omits redundant buffers and cells
whose output could be replaced by a leaf without changing the function.

### Larger windows

[`backforms.cpp`](backforms.cpp) adds the forms that need more leaves or more than two
cells. It works on the exact truth table of the window and uses no SAT:

- The whole function as one cell, in either phase of each leaf and of the
  output. From seven leaves on this covers the cells with disjoint AND or OR
  groups, such as an eight-input AOI332 or a nine-input OAI333.
- A set of leaves that the function reads through one signal becomes a cell
  of its own, and the rest is solved again on that signal. Of the
  leaves that can trade places, the early ones go in first.
- The latest leaf selects between, or enables, the two functions that remain
  when it is fixed to zero and one.

A form goes only when another one is no larger and no slower from any leaf at
the reference load. The smallest strength of a cell stands for all of them
here. Near ties merge when more than twelve remain. A function
that reads a leaf on several branches comes apart only through the last rule.
Each window has one output. A cell whose result is also read elsewhere stays,
and two-output cells are not considered.

A form with up to 24 combinations of strengths is priced with each of them. A
form with more starts at the smallest strengths, and the one that gains the
most delay per area goes up while one gains. So the work grows with the sum of
the strengths of its cells, not with their product. When a round of
large windows gains nothing, the next one tries the small windows alone.
Set `cell_inputs=6` and `cell_gates=2` for single cells and pairs of cells only.

### Trading area and delay

With `synth.backsynth.cell_trade=false` no edit may add area or delay. By default
an edit is also accepted when it lowers
area × delay^`synth.backsynth.delay_exponent` for the whole design. The delay
is the period minus the worst slack, plus the mean miss of the endpoints that
failed at the start, so a gain on one of many tied paths counts for its share.
On a design that fails setup, worst and total slack still may not get worse.
A design that meets setup may give slack back for area and has to keep
meeting it. The option needs a single clock period.

Pins that the function of a cell cannot tell apart form a group. Examples include
the two pins of each product of an AO22 and all three of a NAND3. A form says which signals go
to which group. The order inside a group is solved instead of enumerated. The
signals arrive at known times except for the one of the path, so each group
takes them in the order whose latest contribution to the output is the
earliest, then the next latest, and so on. That is a bottleneck assignment on
at most six signals. Larger groups give the latest signal the fastest pin. It is solved with the path input at its latest, at its
earliest and as it is now, and each distinct order is priced. The forms of
every window compete at the strengths found this way, next to the present cell
at every strength. Arc delays and transitions are read from
one grid per cell pin, the worst of the rise, fall and conditional tables of
the Liberty at each point.

At each stage the search compares arrival and slew at the two ends of
the load range, along with area. It prunes intermediate solutions and
thins large sets of similar solutions. The `merged_stages` counter records
how often thinning happened. The final load is known at the last stage,
where the search selects plans for the entire path. Net fanout limits
and the library's `max_fanout` constrain each choice.

Each path offers the timer up to three plans with different tradeoffs
between area and arrival time. The timer also considers individual edits
from the fastest plan and up to eight alternatives per window. An alternative
is skipped when another one of its window is estimated no slower and no larger.
A proposed batch must survive timing
on the design, including the existing endpoint setup and hold checks. Without `cell_trade` it must
keep or improve maximum endpoint arrival, WNS, TNS, cell area and electrical
violation count, and pass the fanout check. An edit that breaks the fanout
rules is found by bisection and dropped alone, so the other edits of its batch
can still land. The search preserves distribution
buffers and uses the wire scale of final STA.

The rounds repeat on the new netlist until no path gains (`stop` is
`converged`). The limits are 64 rounds (`rounds`), the timer
call limit shared with the main search (`calls`) and the work budget, which
charges one credit per window looked at (`work`). `interrupted` counts paths
whose selection ended on the budget. Such a path changes nothing.

Counters and before/after timing appear under `qor.bsyn.cell_choices`. They include
`rounds`, `stop`, `paths`, `windows`, `candidates` (solutions priced),
`plans`, `commits`, `two_cell` (committed two-gate plans, including
replacements of existing pairs), `wide` (committed plans of a window with
more than three leaves) and `pin_swaps` (single-cell edits that keep the
master).

## Reproducing the checks

Run the path and function checks together with the mapped examples.

```sh
bazel test -c opt --config=all //synth/bsyn:backpath_test //synth/bsyn:backrequest_test //synth/bsyn:mapper_smoke //synth/bsyn:cover_smoke
```

The smoke tests use the generated `tech/lhdfake2n/base/cells.lib` from
`//tech/lhdfake2n:base`. They check mapped equivalence, replay and behavior
under tight budgets. The cover test also compares a tight clock, a clock
with positive slack inside the delay guard and a relaxed area target.

To measure the effect on a design, use separate work directories for
`cell_work=0` and the positive budget. Keep the Liberty file, SDC, loads
and other settings fixed. Record both result JSON files and compare
setup and hold slack, area, wall time and equivalence. Check the units of
the timing source before comparing delay values. Keep measurements with
the benchmark run outside this source tree.
