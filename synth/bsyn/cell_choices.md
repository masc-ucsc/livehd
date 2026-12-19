# Timing-driven cell choices in BSYN

Enable the experiment with `--set synth.backsynth.cell_work=1000000`.
Zero is the default. The extra rounds run on the selected, sized and fanout-repaired
netlist, so they can also see logic produced by arithmetic generators. They need
an active backward search, at least one configured round and at least four
remaining timer calls. They skip placement, DEF timing and replay-only or recovery runs.

## How a path is chosen

The cost of a form depends on its neighbours. The cell in front slows down with the capacitance
the form puts on it, and the form slows down with the load the cells behind
present. A choice that looks bad now can be the best one once the next stage
is resized, so no candidate is dropped by rank, by an area allowance or by a
count per window.

Each traced path is a chain of stages, launch first. A window replaces one to
three consecutive stages, together with the cells beside the path that only
those stages read, with an equivalent implementation on two to six leaves.
Including side cells lets wider gates compete. For example, two AND2
gates feeding an OR2 can become one AO22, or an AOI22 and an inverter.
For each window function the index lists matching single cells with at
most six inputs and pairs of such cells where the first feeds the second.
Both cells may read the same leaves. For example,
`!(a & b | !(a | b))` implements XOR with a NOR2 and an AOI21. The forms are
found on demand and cached. The index omits redundant buffers and cells
whose output could be replaced by a leaf without changing the function.

Pins that the function of a cell cannot tell apart form a group. Examples include
the two pins of each product of an AO22 and all three of a NAND3. A form says which signals go
to which group. The order inside a group is solved instead of enumerated. The
signals arrive at known times except for the one of the path, so each group
takes them in the order whose latest contribution to the output is the
earliest, then the next latest, and so on. That is a bottleneck assignment on
at most six signals. It is solved with the path input at its latest, at its
earliest and as it is now, and each distinct order is priced. Every form of
every window competes at every drive strength of each of its cells, next to
the present cell at every strength. Arc delays and transitions are read from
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
from the fastest plan and up to eight alternatives per window.
A proposed batch must survive timing
on the design, including the existing endpoint setup and hold checks. It must
keep or improve maximum endpoint arrival, WNS, TNS, cell area and electrical
violation count, and pass the fanout check. The search preserves distribution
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
