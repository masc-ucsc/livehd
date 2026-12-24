# pass/satopt — bounded, proof-backed logic simplification

`pass/satopt` is one engine with independently selectable stages.
It simplifies an LGraph with rewrites that are each
proven, commits them to the graph, and reports what each stage cost and did.
It is an independent pass (no mapper runs it, and it needs no ABC). It runs in
these places:

| Caller | Profile | Stages |
|---|---|---|
| the compile graph pipeline (after cprop/bitwidth, before pass.formal) | shared | `pass.satopt.stages` (default: every stage) |
| `lhd pass satopt lg:DIR --emit-dir lg:OUT` | shared | same |
| `lhd synth`, ahead of either mapper, before `pass.color` (in-memory design; `<root>/lg` is not rewritten) | synthesis | same; `memory` only when `pass.satopt` is unset (and the design has a memory) |
| `lhd synth`, after `pass.color`, before the mapper | shared | `boundary` only, when selected |

The two `lhd synth` steps are identical for `synth.mapper=abc` and `bsyn`: both
mappers receive the same optimized design.

`pass.satopt` is the single public enable switch for the compile step. It is
off by default for every command, including `lhd synth` and `lhd lec`, for both
source and compiled inputs, with one exception: `lhd synth` with `pass.satopt`
unset runs the `memory` stage alone ahead of the mapper (synthesis profile, no
`boundary` step) when the design has a memory -- measured 2026-12-11, clear loops
-5..-28% area, other memory tiles within +-2%, `abc_memall` +2..8%.
`pass.satopt=false` turns that off too. Enable it with `--set pass.satopt=true` or a
configuration setting, or run `lhd pass satopt` explicitly. The mappers never
run satopt themselves; the mapper-local `pass.abc.satopt` option
and pass.abc's `satopt_boundary` label are retired. When enabled, all stages run unless `pass.satopt.stages` narrows them.

SAT proofs preserve behavior, but simplifying the graph does not guarantee
better mapped area or delay. SAT remains opt-in because the evaluated designs
show mixed QoR effects across frontends and mapping policies.

It calls no ABC. `pass/abc` registers its `&fraig` mux-fact prover
(`abc_satopt.cpp`) at static initialization; an ABC-free build skips mux-arm
bit facts but still runs Hotmux exclusivity/collapse. Every other proof uses
cvc5 through `pass/formal`'s `Prover`.

## Stages

Stages always run in this order; the set only selects which run
(`--set pass.satopt.stages=none|default|all|a,b,...`, one spelling for every
caller; an unknown or repeated name is a usage error). Every stage runs by
default; an explicit `pass.satopt.stages` list replaces that.

| Stage | What it proves and rewrites | Default |
|---|---|---|
| `constants` | a Mux select, Hotmux control or one-bit Flop enable always 0/1 (tied off, dead arms zeroed); an operation output that is one constant (replaced); an unsigned output whose top bits are always 0 (its consumers read the narrower slice); any output whose low k bits are one constant C (its consumers read `Or(And(t, -2^k), C)`, the low-lane form cprop narrows every reading operation through, pass/cprop/cprop_lowlane.cpp) | on |
| `equiv` | an operation output always equal to a value earlier in topological order, same width and sign (consumers rewired) | on |
| `complement` | an output always the complement of an earlier value, when its private cone is larger than the `Not`/mask `Xor` that replaces it | on |
| `odc` | an output none of whose fanout-window exits (one or two levels, at most 16 cells) observes it: a constant, or only its low bits; proven over the window and applied one at a time | on |
| `muxtree` | a private binary select or exclusive Hotmux control has constant truth under at most four ancestor facts; matching simulation columns nominate, a query-local implication proves | on |
| `share` | arithmetic in separate mux regions has exclusive complete activations; share matching operands only after proving exclusivity and rejecting dependency cycles | on |
| `hotmux` | per-bit mux-arm facts (an arm bit is 0/1/equal/complement to another arm's bit whenever selected; ABC `&fraig`), then Hotmux collapse: `unique if` controls proven exclusive globally are stamped proven and cprop's mux sharing absorbs them | on |
| `memory` | memory ports: synthesis merges/removes/narrows ports, clears read/write collision windows (`fwd`/`undef` bits) proven unreachable, and folds whole-array clears into the reset (a group of write ports with one enable whose constant addresses cover every entry with the entry's reset value -- a Verilog `for` flush/reset loop -- becomes `reset \|= enable`, when every later write is proven exclusive with it and no read forwards from it; a memory with no contents takes the cleared words as `initial`); the ports `pass.memport` assigned to a declared `ports` spec are not merged; shared only ties a write enable proven never active | on |
| `resub` | experimental: a one-bit output whose private cone has 2+ cells re-expressed as And/Or/Xor/And-not of two nearby one-bit values | on |
| `simp_ctrl` | derive and prove a Boolean function over up to three existing one-bit signals for mux selects and Flop/memory enables; commit only when it removes more cells than it adds | on |
| `boundary` | bits of a value that crosses a synthesis color, or an instance boundary, proven constant (0 or 1, any position); the colors or definitions that read it read `Or(And(value, keep), constant)` | on (needs colors: inapplicable in the compile step; `lhd synth` runs it after pass.color) |

Targets of the value stages are operation cells only (Sum, Mult, Div, And, Or,
Xor, Not, Ror, Rxor, Popcount, EQ, LT, GT, SHL, SRA, two-arm Mux, Hotmux);
wiring, constants, inputs and state or instance outputs may be the value a
target is replaced with, never a target. Other constant-bit runs are left
alone on purpose: rebuilding a value from lanes hid an affine shift amount
from the word-select ware and grew a 4:1 word select 4x.

`boundary` (`satopt_boundary.cpp`) is the one stage that reads the synthesis colors, so it cannot run in the
compile step (it reports `inapplicable` there). Under `lhd synth` (`pass.satopt=true` and the stage selected)
lhd runs it as its own `pass.satopt` step right after `pass.color`, on the in-memory colored design, before
either mapper, with `cleanup=false` (a fold would leave new cells uncolored). With `--top` it has two parts:

1. **Instances** (`prove_instance_bits`, once, on the whole hierarchy). The constant bits
   of every definition output are read as constants by each instance's readers, and the bits of a definition
   input that *every* instance drives with one constant are read as constants inside the definition, to a
   fixpoint of at most six rounds. The shared structural pass before it (`pass.specialize`, the per-bit join)
   already carries what `bit_facts::known_bits` can read off the graph; this adds what only a proof finds.
2. **Colors** (`prove_boundary_bits`, on each colored definition).
   A combinational value read by a cell of another color is proven bit by bit; each reading color gets its own
   `Or(And(value, keep), constant)` cells, so its region sees the constants instead of free inputs.

Both prove through instances (`descend_subs`) and treat an instance output they cannot enter as a free word
(`Prove_options::subs_as_symbols`). Nothing is replaced: the producer and the readers of its own color keep the
value, so every rewrite keeps every function and they are applied together. Partial facts are taken for unsigned
values only (a signed value must be one whole constant). There is no proof cache yet: the search reruns.
Measured 2026-11-19 (asap7, `lhd synth`, `pass.satopt.stages=boundary`): HighTide floonoc comb area 3085.1 ->
2966.9 um2 (-3.8%) for 52 s of proofs, all of it from the instance part.

```
lhd synth design.v --top top --set pass.satopt=true --set pass.satopt.stages=boundary
```

`simp_ctrl` runs after `resub` and is independent of it. For example:

```
lhd compile design.v --set pass.satopt=true --set pass.satopt.stages=simp_ctrl
```

An explicit stage list replaces the default list, e.g.
`pass.satopt.stages=constants,hotmux,memory` for the audited core only.
The new stage only rewrites unsigned one-bit controls whose readers are all
Mux/Hotmux select pins, Flop enables, or memory port/bulk-update enables.
It excludes data readers, wide selectors and multi-bit write masks. Comparisons
and reductions can supply one-bit inputs; their datapaths are not resynthesized.

Simulation proposes an arbitrary truth table (not a fixed gate template).
Conflicting output samples for the same candidate inputs reject that support.
Missing rows propose zero, then a SAT counterexample fills them or disproves
that support. A proven table becomes a small shared And/Or/Xor/Mux expression.
Every rewrite is unconditionally equivalent, including Hotmux controls; the
stage neither assumes nor discharges unique-if obligations and needs no ODC.

The search is bounded to 12 candidate signals, four upstream Boolean levels,
up to three replacement inputs, 320 support attempts, 16 proof queries per
control and eight refinements per support. Candidate neighbors must depend only
on already collected upstream values. The removable-cone estimate stops at 48
Boolean cells; proofs additionally cap the cone at 512 pins. The shared work,
query and solver-resource budgets still apply. Solver state is allocated only
after simulation and gain filters accept a candidate. This stage currently
reruns its bounded search rather than persisting proof-cache rows.

`muxtree` rejects empty simulation contexts and keeps Unknown/Refuted/budget-out
candidates unchanged. Private regions stop at names, colors, runtime checks,
state holds and shared outputs. It never asserts a contextual Hotmux control
globally: false controls can be disabled; a true control stays intact while
other exclusive controls can be disabled. Proof hypotheses are query-local,
and simulation/prover state is rebuilt after mutations.

`share` initially accepts exactly one binary-mux data use of an unnamed,
uncolored Mult/Div/Rem (result width at least 4) or variable SHL/SRA (at least 8).
Multiple uses, graph outputs and opaque/check uses reject the operator. It
requires matching result realizations and an operand-width ratio at most two,
uses cprop's exact shape/carrier checks, tries at most 32 previous candidates
per bucket entry, and caps dependency walks at 256 pins. Neither activation nor
new operands may reach either replaced output. These stages rerun their bounded
searches rather than persisting contextual proof rows; report JSON includes both
stages, and normal compile-cache reuse still applies. For isolated comparison:

```
lhd compile design.v --set pass.satopt=true --set pass.satopt.stages=muxtree,share
```

## Profiles

`Profile::shared` keeps every observable check: every graph output, state
update, memory behavior, opaque interface, `unique if` exclusivity obligation
(a Hotmux that loses its reader is kept, its controls are never changed or read
in a replacement, and a rewrite that would leave every arm identical needs the
controls proven exclusive first), property markers (Sub nodes), and the latch
contract (a latch Q stays a direct arm of its hold mux). `Profile::synthesis`
(lhd synth's pre-color step, for either mapper) may ignore obligations and
refine memory don't-cares.

## Simulation and proofs

`Word_sim` (`satopt_sim.hpp`) evaluates LGraph operations at word level over
columns of patterns: seven corners (0, all ones, 0101…, 1010…, signed min,
signed max, 1), then seeded random patterns (`pass.satopt.samples`, 64 by
default), then counterexamples. A leaf's pattern depends only on its instance
path, node, port and column. It only nominates: every rewrite is proven by
cvc5 (`formal::Prover`: `is_true/is_false`, `masked_const`, `masked_relation`,
`unchanged_under`, `are_exclusive`) or, for mux facts, by the registered bit
prover. A refuted query's model (`Prove_options::produce_model`) becomes a new
column, so later candidates it refutes need no query. Unknown proves nothing.

## Budget, cache, report

One deterministic budget bounds a run (`--set pass.satopt.<knob>`, also read by
synthesis): `work` (simulation values, walks, solver cone pins; default 2e8),
`queries` (solver calls; 2e5), `budget_k`/`cone_max` (per query), `samples`,
and `time_ms` (a wall-clock backstop, 0 = off, not deterministic). A stage may
spend an equal share of what is left among itself and the applicable stages
still waiting (what it leaves unspent flows to them), so a long stage list
cannot starve the late stages. Out of budget
a stage keeps what it proved and reports `exhausted`.

Other stages cache proofs under `<workdir>/satopt_cache` when `lhd.incremental` is on:
per definition, keyed by an exact source descriptor (nodes, edges, widths,
constants, Sub callees, IO declarations), the code salt (this package, the
synthesis salt, the cvc5 encoder, MODULE.bazel), the proof-relevant options
and every descended definition. A row whose search was cut short is never
reused as complete, and a reused row charges what its search cost, so cold and
warm runs leave the same budget to later work.

Each run reports per stage `state` (disabled / inapplicable / exhausted /
completed), `ms`, `work`, `candidates`, `sim_rejects`, `queries`, `proven`,
`refuted`, `unknown`, `reused`, `applied`, `bits`, `nodes_removed` and
`budget_skips`: the result JSON's `satopt` member for compile (and so for a
`lhd synth`/`lhd lec` from source) and `lhd pass satopt` (`--stats` prints one
line).

## Files

| File | Role |
|---|---|
| `satopt_stages.{hpp,cpp}` | stages, profiles, `Budget`/`Meter`, `Report`, the coordinator `run()` |
| `satopt_muxtree.{hpp,cpp}` | bounded contextual select proofs |
| `satopt_share.{hpp,cpp}` | exclusive arithmetic sharing with complete-use guards |
| `satopt_ctrl.{hpp,cpp}` | small-support, exact control resynthesis (`simp_ctrl`) |
| `satopt_sim.{hpp,cpp}` | `Word_sim`: patterns, models, signatures, window re-simulation |
| `satopt.{hpp,cpp}` | selector proofs, `Satopt_seeds`, the source key, synthesis dead-logic drop |
| `satopt_sweep.{hpp,cpp}` | value stages: constants/narrowing, equiv, complement, odc, resub |
| `satopt_mux.{hpp,cpp}` | mux-arm facts (bit prover callback) and Hotmux collapse |
| `satopt_memory.{hpp,cpp}` | memory-port proofs |
| `satopt_detail.hpp` | shared internals: proof cut, arms, `Arm_builder`, `Select_rewrite`, prover options |
| `pass_satopt.cpp` | the `pass.satopt` plugin (labels, cleanup, copy-out with callees, report file) |

## Tests

Unit: `satopt_test` (one binary running all `pass/satopt/*_test.cpp`), and
`//pass/abc:abc_satopt_test` (ABC mux facts). End to
end: `//lhd/tests:lhd_satopt_test` (compile opt-in and standalone LEC,
idempotence, stages, budgets, cache across edits, reports, synthesis from a
source vs an lg: input),
`lhd_formal_fail_test` (a failing `unique if` still fails after satopt), and
`prp-sim-satopt_committed`.
