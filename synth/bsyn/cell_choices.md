# Timing-driven cell choices in BSYN

These rounds are on by default. `--set synth.backsynth.cell_work=0` turns them
off. The extra rounds run on the selected, sized and fanout-repaired
netlist, so they can also see logic produced by arithmetic generators. They need
an active backward search, at least one configured round and at least four
remaining timer calls. They can run before placement in the same synthesis
invocation. They skip backward search with DEF feedback and replay-only or recovery runs.
Under [relaxed setup](README.md#relaxed-setup) the backward search has no rounds. These
rounds run there too: all of the slack can go into area.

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

A form goes only when another one is no larger and no slower from any leaf. Its
output cell counts with the best strength for the load of the window, rounded to a
doubling of the reference load. The cells inside drive a few pins and count at the
reference load. In area the smallest strength of a cell stands for all of them.
Near ties merge when more than twelve remain. A function
that reads a leaf on several branches comes apart only through the last rule.
Each window has one output. A cell whose result is also read elsewhere stays,
and two-output cells are not considered.

A form with up to 24 combinations of strengths is priced with each of them. A
form with more starts at the smallest strengths, and the one that gains the
most delay per area goes up while one gains. So the work grows with the sum of
the strengths of its cells, not with their product. When a round of
large windows gains nothing, the next one tries the small windows alone.
Set `cell_inputs=6` and `cell_gates=2` for single cells and pairs of cells only.

### Forms that cannot win

Most sized forms lose to a solution that their stage keeps already. So a form is bounded before it is
priced, once for all orders of its pins. The bound puts every signal on the best pin of its group, with the least
capacitance and the fastest transition it can have there. The arcs come from the same grids, lowered at each point to the
least value at that or any slower transition and larger load. A form is passed over behind a solution in front when
one kept solution beats the bound by the rule that drops priced forms, with the same tolerance. It must also be too
slow for the single changes offered to the timer and, for a form with many strengths, for the choice of the strength that
goes up next. Then its price could change nothing: the selection is the one that pricing every form gives. Present
cells are always priced, at every strength. A form is priced as well when a bound cannot be trusted, for example behind a
transition beyond the end of the tables.

`LHD_BSYN_CHECK=1` checks this in any run. It prices the forms passed over too, and stops with an error when a bound is
above a price or when such a form would have mattered. It also compares the price of every split in
`backforms.cpp` with the price of its cells and solves every order of pins from the start. The netlist stays the same and
the rounds take longer.

### Trading area and delay

With `synth.backsynth.cell_trade=false` no edit may add area or delay. By default
an edit is also accepted when it lowers
area × delay^`synth.backsynth.delay_exponent` for the whole design. The delay
is the period minus the worst slack, plus the mean miss of the endpoints that
failed at the start, so a gain on one of many tied paths counts for its share.
The selection of a path weighs its plans by the same product, each one by the whole
step it makes: the first ps of a large step is worth less than the last one.
On a design that fails setup, worst and total slack still may not get worse.
A design that meets setup may give slack back for area and has to keep
meeting it ([below](#cells-off-the-slowest-paths)). With separate port
targets or multiple clocks, the failing check with worst slack sets the
price of a timing gain. Area sweeps use the time available on each path
and retain the guard for every launch and capture pair.

Pins that the function of a cell cannot tell apart form a group. Examples include
the two pins of each product of an AO22 and all three of a NAND3. A form says which signals go
to which group. The order inside a group is solved instead of enumerated. The
signals arrive at known times except for the one of the path, so each group
takes them in the order whose latest contribution to the output is the
earliest, then the next latest, and so on. That is a bottleneck assignment on
at most six signals. Larger groups give the latest signal the fastest pin. It is solved with the path input at its latest, at its
earliest and as it is now, and each distinct order is priced. The forms of
every window compete at the strengths found this way, next to the present cell
at every strength. Rise and fall have their own times. The output of an inverting
cell rises behind the falling edge of its input, so the slow edges of two such
cells in a row are not on the same path. Arc delays and transitions are read from
one grid per cell pin and edge, the worst of the conditional tables of the Liberty
at each point.

At each stage the search compares arrival and slew of both edges at the two ends of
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
can still land. The search uses the wire scale of final STA.

A distribution buffer can compete at other strengths. A window containing
its driver can also replace both stages with a gate driving the readers
directly. A cell still needed by other readers stays. The form index does
not generate arbitrary new buffer trees. The fanout planner chooses the
branches, and the whole-design sizer can move a sink or bypass a stage.

The area sweep leaves the final buffer driving a loaded output port at
the strength selected for delay. The critical path search can still
improve that stage. Other buffers and the logic feeding the port remain
eligible for area recovery.

The rounds repeat on the new netlist until no path and no sweep gains (`stop` is
`converged`). The limits are 64 rounds (`rounds`), the timer
call limit shared with the main search (`calls`) and the work budget, which
charges one credit per window looked at (`work`). `interrupted` counts paths
whose selection ended on the budget. Such a path changes nothing.

When a clock is [out of reach](README.md#a-clock-out-of-reach), the rounds end where they meet their aim. The aim
moves and they go on, until it no longer moves or the timer calls run out.

### Cells off the slowest paths

A design mapped for speed holds many cells that are faster than they need to be. So each round also gives a turn to the
next part of the design, about one cell in thirty. A cell that had no turn yet starts a chain, which follows the latest
inputs backwards to a register or to a cell that had one. The chain is selected like a traced path, with one difference.
What its slack leaves above the slack the design keeps, it may lose for nothing. That is the worst slack plus
`synth.timing.window_percent` of the delay, or that share of the period once the clock is met. One timer call then judges
the paths and the cells of a round together.

With independent setup targets, the backward walk carries the window
of each launch group, capture clock, corner and setup budget. At a
shared pin the smallest remaining margin limits the proposed change.
The timer checks the affected setup relations separately, even when
another launch still determines the same endpoint's worst slack.

A chain that is not one of the slowest looks for area alone. Only forms smaller than the cells they replace take part, and
the search drops a form as soon as its area shows that it cannot be one of them. This makes a turn many times cheaper.

Every cell gets two turns. The first one looks at the cell itself and at pairs of cells. The second one adds the forms
composed of several cells, which cost more to find. The cells that these edits build get no turn of their own, because they
were the best choice a moment ago. When the aim moves, the rounds that follow only look at the slowest paths.

A clock that is met needs no more speed. The rounds then leave the slowest paths alone, and in area × delay² a delay
below the requested period less `synth.timing.window_percent` counts as that period. So the design gives its spare time
back for area down to there, and further only where the exchange still pays. It never gives up a clock that it meets.

A strength that is too weak for its net would make the timer refuse the whole batch. The trial of each edit therefore
checks the slew, capacitance and fanout limits of the nets it touches. A net that was over a limit before may stay so, but
not break it on more pins or by more.

With `synth.wire_spread=color` all nets of a color stretch when it grows. The trial of an edit does not see that, and the
timing of the whole batch does. An endpoint may lose a thousandth of its setup budget to it, as long as the worst and the
total slack do not fall.

## After an edit

The rounds start from the cells that sizing and buffering chose for the whole design. Any edit of the design moves those, so
the swaps of the last run no longer fit. With a named workdir the finished netlist of every color is kept instead, one set
for each aim (`cells1`, `cells2`, ... in the backward cache). The next run compares what the mapper made of each color. A
color with the same mapped netlist takes back its finished one as a whole. That happens ahead of the fanout trees already
(`restore_finished`), so the trees and the sizes on top of them are only for the others. Colors that an edit
[across two colors](README.md#cross-color-edits) changed also have to have the same edits, because one can give a port
another meaning. A run that goes on [without a search](README.md#after-an-rtl-edit) takes the edits back with the colors, and
an edited color keeps the finished cells that still fit.

The rounds then look at the open colors only: the ones with new logic, and the ones that are slower than last time and
slower than the whole design was at the end. One that still meets the requested clock stays closed. With no open color there is
no round. The turns pass the finished cells of an edited color, and only a slow path gives them another one. A color stays out of
this when its ports
or those of its cells differ, or when a net it shares would break a fanout rule: too many pins, or a reader that needs a
buffer at the driver. The module around a memory counts with the nets that the memory drives. If the result is
worse than the design the run started from, and the exchange of area for time does not pay either, the rounds start again
from that design with every color open. A run ends with the same aim as the one that left the record, which marks its last one
(`last`). One that was stopped before that did not, and the next run goes on to the other aims.

## Results

Counters and before/after timing appear under `qor.bsyn.cell_choices`, one entry for each aim. They include
`rounds`, `stop`, `paths`, `windows`, `candidates` (sized forms priced, without
those [passed over](#forms-that-cannot-win); records from before the bounds count every sized form, several times as many),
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

`backpath_test` runs every selection with and without the check, on carry chains, sums and random cones among others.

To measure the effect on a design, use separate work directories for
`cell_work=0` and the positive budget. Keep the Liberty file, SDC, loads
and other settings fixed. Record both result JSON files and compare
setup and hold slack, area, wall time and equivalence. Check the units of
the timing source before comparing delay values. Keep measurements with
the benchmark run outside this source tree.
