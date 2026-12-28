# LiveHD Relational Equivalence Engine (`pass/lec`)

> **Reference — how and why `pass/lec` works today.** The **hierarchical
> decomposition** — what a proven submodule means, what is proven where, and the
> refute-escalation policy — is [`README.md`](README.md) in this directory.
> The original Pono+smt-switch implementation plan and the fluid-pipeline research
> appendix were retired (superseded by the cvc5-direct architecture below); their
> full text is in git history if needed.

`pass/lec` is **not** just a LEC tool — it is a **relational query engine over
LiveHD `LGraph`s** that *happens* to back `lhd lec`. The question it answers is
*"what is the relationship between these two subsets of logic (in one design, or
across two)?"*:

- `prove_equal(a, b)` — are cones `a` and `b` equal for all reachable states & inputs?
- `prove_distinct(a, b)` — are they *guaranteed never* equal?
- `is_sat(predicate)` — is some relation reachable at all? (returns a witness)

Two clients motivate it: **(1) equivalence checking** — `prove_equal(impl.outputs,
ref.outputs)` under `assume_equal(inputs)`, which backs `lhd lec`; and **(2)
design queries for other passes** — e.g. a memory-port optimizer asking
`prove_equal(portA.addr, portB.addr)` to merge ports, or `prove_distinct(write.addr,
read.addr)` to license a no-forwarding assumption. Same engine, same encoder,
different query.

## Architecture: cvc5-direct

The discharge stack is **cvc5 talked to directly via its native C++ API** — no
Pono, no smt-switch. A combinational `prove_equal` is just a miter `bad =
OR(ref_i != impl_i)` discharged with **one `cvc5::Solver::checkSat`** (UNSAT =
equal, SAT = witness). Sequential proofs reuse the same encoder over an unrolled
or inductive frame (below). cvc5 covers `QF_ABV` (bit-vectors + arrays), which is
everything the encoder needs.

```
   L3  Orchestration     pass.lec  /  lhd lec  /  pass-facing query helpers
        v
   L1  Query API         prove_equal / prove_distinct / is_sat  (query.{hpp,cpp})
        |  builds the miter, picks a frame (comb / inductive / BMC), one+ checkSat
        v
   L0  Encoder           LGraph -> cvc5 bit-vector / array terms  (encode.{hpp,cpp})
        |  comb node -> Term ; flop -> cut symbol + next-state ; memory -> array ;
        |  module IO -> input/term ; comb Sub -> inlined ; opaque Sub -> blackbox
        v
       cvc5 (QF_ABV, native C++ API)  +  hermetic @gmp
```

- **L0 Encoder** (`encode.cpp`, ~1.1k lines) is the big reusable piece and is
  deterministic + side-effect free: it is "`cgen` that emits cvc5 terms instead
  of Verilog" — same walk order, same per-op switch as `inou/cgen`.
- **L1 Query API** (`query.cpp`) assembles the relation and chooses the frame.
- **L3** is thin CLI/pass glue mirroring `pass.color` / `pass.partition` / the
  `lhd lec` plumbing.

## Solver profiles and admission

Default `lhd lec` effort is `test`: sampling starts immediately. `quick-check`
and `long-check` select different vector targets. `formal.effort=proof` never
samples, including after an undecided result or a timeout. The opt-in
`formal.lec.confirm_sample` lets it look for a real counterexample once a block was
REFUTED; a silent sample changes nothing. An explicit sampled portfolio
requires BMC arms with models; its coverage comes from one sampler, never the
sum of duplicate profiles. Public `formal.rlimit` and `formal.effort_proof`
are removed.

| Profile | Configuration and eligibility |
|---|---|
| `internal` | Fresh nonincremental checks, CaDiCaL; internal bit-blasting for pure BV, lazy theory solver for arrays/UF/int blasting |
| `lazy` | Fresh checks, CaDiCaL BV solver, arithmetic abstraction size 8 |
| `eager-kissat` | Pure BV, no models; source build's fresh-assumption adapter |
| `eager-cms` | Pure BV, no models; CryptoMiniSat |
| `intblast` | Fresh nonlinear integer translation, `solve-bv-as-int=iand` |
| `witness` | Internal profile with models; confirms SAT from model-free arms |
| `verify` | Property verification only: incremental, explicit CaDiCaL |

`formal.profile` selects the primary profile; `formal.portfolio=auto` is the
portfolio default. Assertion scopes in LEC are term-vector snapshots: every
obligation, sampled trace and state-lead confirmation gets a fresh solver over
that scope. For larger decomposed BMC bases, only SSA definitions reachable
from the obligation and non-definition constraints are asserted first. A sliced
UNSAT proves the full obligation; SAT or undecided is checked again against the
full base, and only its complete model can supply a witness. Small bases and
sampling retain the full base. The term DAG is shared, and a SAT solver stays
alive through model extraction. Property verification keeps native SMT assertion scopes and learnt
clauses. The compiler-private resource tier currently keeps MiniSat: repeated
local resource counts are reproducible for both backends, but cross-platform
resource allowances have not been calibrated.

`lhd.jobs=0` selects affinity-visible CPUs (at most two under Bazel tests).
It is a shared ceiling for formal arms, LLVM object workers and native synthesis.
Admission can fall below it based on external CPU load, measured free memory,
and an average of memory per work unit, weighted by job size. A manager always admits one job globally;
additional work must fit below half the effective physical/cgroup RAM and
available memory. Forked arms share reservations, and parents release killed
workers. Host C++/ninja compilation samples a fixed
limit at launch. ABC keeps independent `abc.threads` scheduling. Retired
`formal.jobs`, `sim.jobs` and `synth.threads` give directed `lhd.jobs` errors.
`--stats` reports admission and per-arm engine/profile/verdict/time/queue/cancel
information.

## How a proof runs

- **Combinational** (default for stateless cones): encode both designs sharing
  the primary-input symbols, miter the outputs, one `checkSat`.
- **Sequential — inductive flop-cut miter** (`formal.engine=ind`):
  flops are **cut points** matched across designs by preserved name
  (`flop_state_key()` normalizes Yosys `$…$` decorations + SSA suffixes → a
  stable 1:1 state map). Assume the mapped current-state equal, prove next-state
  and outputs agree — a combinational base+step, definitive `Proven` without
  unrolling.
  **Trustworthy in ONE direction only: `Proven` is definitive (unbounded), `Refuted`
  is NOT a disproof.** The step case starts from an ARBITRARY equal state, which
  need not be reachable from reset, so ind can FALSE-NEGATIVE — a refuted design may
  well be equivalent (a fail can still be a pass). This is ordinary k-induction
  incompleteness (the step case needs strengthening invariants), not just a
  don't-care resolved differently by two front-ends. `auto` therefore treats an
  ind-Refute as a HINT and waits for bmc; `formal.engine=ind` alone cannot clear
  it and reports REFUTED-unchecked (exit 7: the forced engine cannot check this
  logic), never REFUTED-cex.
  Exception: on a purely **combinational** pair the inductive miter IS the
  combinational miter, so an ind-Refute there is a genuine CEX (`auto` skips bmc).
- **Sequential — BMC from reset** (`formal.engine=bmc`): start from the reset state
  (each flop's constant `initial`, or a shared fresh symbol for a reset-less
  flop) and chain each design's own next-state forward `bound` cycles, so only
  **reachable** states are checked. Reset-phase separation (`formal.phase`):
  `after_reset` (default; hold reset `reset_cycles` cycles to drive both into
  reset state, then deassert and miter the following cycles — free-running
  agreement), `just_reset` (hold every primary reset asserted each cycle and
  miter — agreement during reset), `free_toreset` (resets range freely; the
  solver may still assert them, exploring odd reset patterns), `full` (require
  agreement in BOTH `just_reset` and `after_reset`). The window of `after_reset`
  holds the resets released, so its bounded proof does not cover a reset asserted
  again (a netlist that lost a register's reset but blocks its writes during reset
  and powers on at the reset value passes; induction, where the reset is a free
  input, does not have the gap). `formal.lec.second_reset` closes it, and `full`
  turns it on by itself, because it asks about the reset: the run is then reset,
  `bound` steps, a second reset of `reset_cycles`, `bound` steps, all compared
  except the first reset. The resets are free inputs in the first `bound` steps,
  so the second reset may also come at any of them. The run is about twice as
  long, and so is its solving time. A Verilog reference that writes
  `if (rst) q <= 'x` is then read with that unknown, which every implementation
  value matches (elsewhere the reader refines it to a register without a reset).
  A definition the hierarchical
  driver proves alone holds a reset released only if every instance wires it
  straight to a held reset of the top: one its parent computes (`rst | clr`) is
  free in the window. Primary resets are auto-detected (inputs that drive a
  flop `reset_pin`, plus canonical `rst`/`reset`/`*_n` names with polarity
  inferred) or given explicitly via `formal.reset` (`formal.reset=rst_ni,clr_i:hi`
  when the heuristic mislabels an input; the asserted level follows the flop's
  `negreset`, or an `_n`/`_ni` suffix for a name-detected input). The verdict
  detail line reports the resolved phase and warns `no primary reset input
  found` when nothing was detected. A name-detected input (and an explicit one
  without `:lo`/`:hi`) takes the level its reset LOGIC states when every
  top-level flop `reset_pin` and memory `reset` it reaches agrees on one
  (`reset_input_polarity`: NOT and `== 0` invert, AND/OR, a reduce-OR, a bit
  select and a mux's data arms keep the level; anything else, a mux select
  included, leaves the name's level). `negedge rst_v[1]` and
  `wire rst_n = scan ? 1 : rst_a` are therefore active low. By name both read
  active high, so the prologue drove the reset's inactive level and the window
  held it asserted (`equiv/lec/reset_polarity_structure*`). Structure never
  adds a reset input: `scan` above stays free, so the prologue cannot force
  that reset.
- **auto — managed portfolio** (`formal.engine=auto`): sequential designs
  race `bmc:internal,bmc:lazy,ind:internal`, plus `bmc:intblast` when
  `formal.lec.int_blast` is enabled. Each arm encodes in its own forked process.
  An induction Proven or reachable BMC Refuted cancels the remaining arms.
  An induction Refuted is only a step-case hint. A BMC bounded Proven may settle
  once every induction arm has finished; it stays disclosed as bounded and never
  enters the cache as an unbounded theorem. Combinational designs retain the
  case-split/single-query fast path. An explicit `formal.portfolio` overrides
  that shortcut and supplies a comma-separated list of `bmc:profile` or
  `ind:profile` arms.
  LEC uses one parent-owned `formal.work_budget` wall deadline across queueing,
  encoding, all checks, retries and witness confirmation. Parallel arms share
  the elapsed interval; their solver-time sum is statistics only. A per-unit
  floor or hard-timeout multiplier cannot extend this deadline. A hard child
  receives a sub-deadline so its caller can still be checked in context.
  `formal.work_budget=0` disables the limit. Property verification retains its
  incremental strategy structure; an explicit `formal.effort=proof` also
  selects a shared wall deadline for that command.

- **Observability: unobservable flop bits leave the obligation** (`observe.cpp`,
  single-step inductive miter; `LHD_LEC_OBS_OFF=1` disables, `LHD_LEC_DUMP_OBS=1` lists
  the kept bits and, on stderr, one `[LEC_MERGE] <register> -> <twin>` line per
  one-sided register of the induction: the paired register it was merged with,
  `constant` when it is held at a constant, or `(no twin among the paired
  registers)`). A flop bit is observable iff it reaches a compared obligation
  that is not a candidate cut's next state -- a primary output, a box input, a
  property, a memory port/next state, another cut's (bridged) next state --
  through combinational logic and other observable flop bits. After both sides
  are encoded, a backward bit-demand fixpoint over the cvc5 terms (exact for
  slices, concat, extensions, bitwise logic including the bits a constant
  AND/OR operand forces, comptime shifts/ITE conditions folded by a ground
  evaluator; a low prefix for add/sub/mul; every bit for anything else) finds,
  per name-paired cut present on both sides, the positions `keep` either side
  observes (joint: a kept bit's next state is compared on BOTH sides, so it is
  demanded on both). The cut's unkept bits then leave the induction hypothesis
  AND the step: the wider side (impl on a tie) is **re-encoded** with a current
  state whose unkept bits are fresh symbols, and only the kept next-state bits
  are compared. The analysis only proposes the relation; every remaining
  obligation is solved, so a wrong proposal can cost a proof but never make one
  (and the relation is weaker than full equality, so it is initially true
  whenever full equality is). A narrower flop pairs with a wider one on the low
  (shared) bits when nothing reads the wider side's upper bits; a demand above
  the narrow width keeps the whole cut. Cuts tied by a bridge (bit-blast,
  packed/scalar, memory bank) and pipelined flops keep full width. The verdict
  detail says `observability: N unobservable state bit(s) of K cut(s) left out
  of the obligation {...}`. Motivating case: bedrock's upper-triangle LRU
  matrix (`br_lru_state_internal`), whose reference flop keeps a lower triangle
  nothing reads while an idiomatic implementation stores zeros there. Tests:
  `tests/lec_observe_test.sh` (dead bits prove, live bits never prove under
  `ind` and refute under `auto`), `tests/observe_test.cpp`,
  `inou/prp/tests/equiv/obs_{dead,live}_bits*`.
- **Verified fluid flops** (`formal.lec.fflop`, default true). Before the
  proof, every fluid-flop candidate on both sides (an instance of a fluid-flop
  module family -- Verilog `fflop`, Pyrope `___fstage_*`/`___fflop_*` -- or of a
  def, or an instance, whose name contains "fluid", with a fluid flop's ports)
  is proven equivalent to fflop.v of the same width (`pass/lec/fflop_verify`:
  the def against `fflop::reference_graph`, unbounded, q compared only while
  qValid is set, its four registers paired by structure; cached per def) and
  only then becomes one `Fflop` cell. A def that ignores its clear port (a
  constant-specialized copy, `fflop__k<hash>`) is accepted for an instance that
  ties clear off. The expansion then names every verified fluid flop's registers
  `<instance>.q/.shadowq/.shadowValid/.priv_qValidla2` on both sides, so fluid
  flops pair by instance name whatever their implementation (a Verilog
  `fflop_pipe` against its Pyrope fluid body becomes structurally identical, no
  solver call). A candidate that fails the proof stays an instance, with an
  `fflop-not-collapsed` warning naming the verdict. A negedge implementation
  (`tech/rtl/fluid/stage_flop_retry.v`: negedge q, posedge valid/shadow) is
  equivalent to fflop.v only when the inputs it samples at the fall change right
  after the posedge, so it is checked per instance: every def input that
  reaches a negedge flop combinationally (the retry stage: qRetry, into
  q_enable) must come from a posedge flop, an Fflop cell, a constant, the reset
  net (assumed synchronous), or another instance's output whose driver inside
  that instance is such a pin (a neighbour stage's `dinRetry = shadowValid |
  reset`); inputs that feed only posedge state may come from anywhere. The
  check then wraps both sides in posedge registers on every fluid input and
  output and retimes the candidate's negedge flops to posedge (a flop whose
  controls read only posedge state becomes its expression; any other holds the
  value of the next fall, its controls reading each posedge register's next
  value), so the ordinary engines prove it. Latch builds (`stage_flop_retry`
  without `FLOP_RETRY_USE_FLOPS`) are lowered first: a high-transparent latch fed
  only by a low-transparent one is one posedge flop, and a lone low-transparent
  latch read only by negedge flops is a posedge flop with the same D (any other
  latch is refused, with the reason). Edges come from
  `latch_contract::commit_class_of`, so a flop behind an inverted clock counts as
  negedge. A def whose body holds instances (a netlist stage of library cells)
  is checked on a flattened copy: nested modules from its own library, cells
  from the `lhd lec --lib` models (each cell's flop named after the instance, so
  `q[3]` regroups into `q`); a synthesized retry-stage pipe proves against the
  fflop.v RTL pipe. In `lhd lec` an instance is collapsed only when its key (graph
  entity / cell name) is a verified fluid flop on BOTH sides (info
  `fflop-one-sided` lists the others): a fluid flop collapsed on one side would
  compare fflop.v's timing against the other side's real implementation (a
  negedge stage, or a netlist body of mapped cells the check cannot see into).
  `pass.semdiff.fflop` and `lhd pass fflop` use the same check.
- **Explicit state guards**. Use
  `--set formal.lec.state_guards=payload:full,other:occupied` to try
  induction with equality of each payload required only when its paired
  one-bit state is set. Each guard must remain exact on both sides and
  cannot itself be a payload. This option leaves every output comparison
  intact, including cycles where the guard is false. A missing or unsuitable
  pair contributes no hint. Duplicate payloads and circular pairs are
  configuration errors. The proof must establish the relation across
  transitions and from reset. The verifier can retry with exact equality.
  The cache records the pairs separately from output qualification.
  The default list is empty. See the [offline source analysis](../enableopt/README.md#offline-clock-suggestions).
- **Valid-qualified fluid-flop state** (`formal.lec.valid_qualified`, default
  true since 2026-12-01 (owner); `false` restores full payload equality only.
  The weaker relation can also LOSE a proof (an output that reads a payload while
  invalid, where full equality was inductive: `lhd/tests/lhd_fflop_test`), so a
  qualified run that ends below an unbounded proof (and is not refuted) is
  re-solved once with full equality and the better verdict is kept (detail
  `full payload equality (the valid-qualified relation was not inductive)`);
  single-step inductive miter). Fluid flops are the verified ones above;
  recognizing flattened fluid flops structurally (inline flops of a netlist that
  kept no instance) is still open. A fluid flop's payload is don't-care
  while its valid is clear (owner ruling 2026-11-30, `fflop.v`), so two
  correct implementations may load different garbage there and full equality
  of the payload cut is not inductive (lhdsuite fpu: Verilog `stage` dins are
  built from other expressions than pyrope2's while `dinValid=0`). With the
  option each paired payload cut (fflop.v's names after the Fflop expansion:
  `<cell>.q` guarded by `<cell>.priv_qValidla2`, `<cell>.shadowq` by
  `<cell>.shadowValid`; or a `___fflop_*` mod's `<cell>.qr` by
  `<cell>.qValid`) whose 1-bit valid cut is paired too is related only under
  that valid: the implementation's current payload is seeded
  `v ? s : fresh` over the shared symbols, so the hypothesis is
  `v -> q_ref == q_impl`, and the payload's next state is compared only where
  a next valid (either side's, or an X reference valid) is set. Valid bits are
  compared exactly. Soundness does not depend on the guess: the relation is
  weaker than full equality (initially true whenever full equality is), it is
  re-proven every step, and every output obligation is unchanged, so a payload
  an output reads while invalid still makes the step fail (and BMC refutes it).
  BMC compares outputs, never state, and is unaffected. The verdict detail says
  `valid-qualified state: N fluid-flop payload cut(s) ...`. A windowed cut
  qualifies (the guard wraps the window seed); a bit-blasted one does not, and
  a qualified cut leaves the observability reduction. The phase-composed step
  (latch/negedge designs) keeps full cuts.
- **Valid-qualified outputs** (`formal.lec.valid_outputs=payload:valid,...`,
  default empty). An ASSUMPTION about the environment: the consumer ignores a
  payload output while its valid output is low. Each listed payload output is
  encoded `valid != 0 ? payload : 0` on both sides in every engine (comb, ind,
  BMC, phase), so it is compared only in valid cycles; the valid output keeps
  its exact compare point, and an X reference valid keeps the payload compared.
  The verdict discloses it (`N output(s) compared only while their valid is
  set (formal.lec.valid_outputs=...)`), it is part of the verdict-cache key,
  and the hierarchical driver applies it to the top def only. Without it a
  Verilog that exposes a stage's `q` directly (fpu `norm_icc`) and a Pyrope
  that zeroes the output while invalid differ observably, and that is a real
  difference. Tests: `tests/lec_valid_qualified_test.sh`.
- **Register-cone decomposition** (`formal.lec.cones`, default on): the classical
  compare-point method (van Eijk's register correspondence; "compare points" in
  Formality/Conformal). Cutting at name-matched registers already makes each
  next-state cut an *independent combinational miter* — so before cvc5 sees the
  step obligation, each cut is handed to **abc**: bit-blasted into an AIG and
  proved const-0. Every cone abc proves is **subtracted** from the obligation (an
  OR is UNSAT iff every disjunct is), so cvc5 only ever solves the residue. This
  is what makes a word-level solver viable against a **tech-mapped** netlist,
  where nothing but the state anchors matches structurally: dino
  (`PipelinedDualIssueCPU` vs its sky130 netlist) goes from *undecided after 8
  minutes* to **PROVEN in 40s**, with 23 of 26 cuts discharged by abc in 3.5s.
  Two properties define the design:
  - **The obligation is taken as a cvc5 TERM, not re-sliced from the LGraph**
    (`cone_abc.cpp`). The per-cut diff term already *is* the cone — its
    free-variable support is exactly the cone boundary — so the blast inherits
    encode.cpp's flop reset/enable folding, literal width/sign hints, `--lib` Sub
    inlining and X-masking verbatim. A second, hand-derived lowering of those
    rules is precisely how a bit-level pre-pass would "prove" a cut cvc5 refutes.
    Terms outside the pure bit-vector fragment (arrays, UF, division) are
    declined, and the cut stays with cvc5.
  - **abc only ever SUBTRACTS.** Refuted/undecided/unsupported all mean "keep the
    cut"; cvc5 still owns every verdict and witness. An abc *Refuted* is not a
    refutation at all: free boundary symbols make the abc obligation strictly
    *stronger* than cvc5's (a memory dout is free here, but tied to
    `SELECT(array, addr)` there), so it is reported only as a localization hint —
    `cone diffs {nxt:q}` names the one register whose cone differs.
  The cones of one definition run in one forked child, in order, each to its own
  counts (`formal.lec.conelimit` conflicts, Ivy's inspection limit). Every cone is
  charged to the work clock by its AIG nodes, an undecided one also by the
  conflict limit it ran into (it costs 10 to 100 times a proven one), and once the batch has used what is
  left of the definition's allowance no other cone starts: the rest stays with
  cvc5, and the definitions behind it keep their share.
  **Products and long sums.** SAT sweeping closes `*` against its gates within a
  few conflicts per node when both sides have the same compressor tree, and
  practically never otherwise. (A product with two rows or fewer, or of a constant
  and 8 bits or fewer, is no such problem: an index times the size of an element,
  in front of every read of a packed array, goes with the ordinary cones. Nor is
  a sum whose operands have 12 bits or fewer in all, constants aside.)
  So a cone with any other product, or sum of three
  operands or more, is first compared with bit heaps built in several ways
  (`Blaster::Heap`): by the rules of the common column and Dadda reductions, the
  sums as written, and `matched`, which takes the full adders whose sum and carry
  the gates have in simulation. A heap keeps its value whichever bits a step
  takes, so a wrong guess about the gates costs a proof and cannot make one. The
  screen runs at 100 conflicts per node, and just the heap with the fewest open
  bits goes on with more. The heaps do not use the generators of `pass/synth`: an
  error there must not hide in both sides. The bits of one sum are often separate
  cuts, so those cones go through one sweep together; after four groups in a row
  with no cone small enough for a heap, the rest are ordinary cones. A cube of the case split
  that still has a product asks these engines before cvc5. Not covered: a product
  that synthesis restructured across its adders.
- **The cone cache** (`--workdir`, with the verdict cache): each cone is keyed by
  `cone_digest` — a 128-bit structural hash of its obligation term — and every
  PROVEN digest is persisted in `formal_cache.json` (`"cones": [...]`, salt-gated
  with the verdicts). Because the obligation is self-contained, the digest is a
  **complete** key: nothing about the run qualifies it, so the same cone hits in a
  *different* design. That buys two things the def-pair verdict cache cannot:
  - **incremental LEC** — edit one pipeline stage and only the cones whose
    obligation actually changed are re-proven (note that against a *tech-mapped*
    impl an RTL edit can perturb mapping non-locally, so a neighbouring cone may
    legitimately get a new digest);
  - **resumable progress** — a def that ends undecided caches *nothing* in the
    def-pair cache, but its proven cones still persist, so a re-run at a bigger
    budget only re-attacks the residue. Measured on dino: a starved run proved
    8/26 cones and reported undecided; the next run at full budget replayed those 8
    from cache and reached PROVEN.
  The driver snapshots the PROVEN set once. Workers share that immutable
  snapshot (`Lec_options::_cone_cache`) and return new proofs in
  `Query_result::cone_proven`. Only the driver accesses the cache file.
  A term with no cross-process identity (an unnamed symbol prints as
  `var_<allocation-id>`) is deliberately **undigestable** — it is re-proven every
  run rather than risk one digest standing for two different obligations. A cut
  that needed facts from outside its term (the definitions of its memory reads, a
  merged read port) is proven for this design only and is not stored.
- **Int-blasting** (`formal.lec.int_blast`, default `auto`): hand cvc5 the same
  BV encoding but have its `solve-bv-as-int` preprocessing translate it to
  *unbounded-integer* arithmetic (VMCAI'22 int-blasting; bitwise ops become
  lazily-refined `iand`). The translation is equisatisfiable, so verdicts stay
  sound. This is the word-level escape hatch for the miters bit-blasting cannot
  finish — reassociated / distributed / commuted multiplies, where SAT has to
  re-prove ring axioms bit by bit — at the cost of landing in nonlinear integer
  arithmetic (undecidable, so expect *more* undecided cones on mask/extract-heavy
  cones, never a wrong verdict). Measured: 11/12 arithmetic-rewrite miters that
  neither abc nor BV finish in 60s prove in ~0.1s as integers, while the
  mask/mem-heavy corpus only ever loses under a blanket switch. `auto` therefore
  adds a separate BMC int-blast arm to the proof portfolio; it never replaces
  every bit-vector solver. The serial retry remains for non-portfolio queries
  that gave up before the shared deadline. It cannot run after sampling, after
  timeout, or after an int-blast portfolio arm already tried the obligation.
  Under `auto` a check with more than 32768 terms is not solved as integers (it
  counts as a spent allowance): cvc5 registers the integer terms at a cost that
  grows with the square of their number and that no resource limit sees. A sum of
  1024 distributed products (24k terms) still proves, in 79 s; a 2.7M-term miter
  ran for 30 min and took 41 GB. An explicit mode (or `formal.profile=intblast`) has no such limit.
  `off` disables; `iand | sum | bitwise | bv` force that mode from the first
  check. The ABC cone pre-pass remains bit-level.
- **Tier-2 uncertain state correspondence** (`formal.lec.state_pairing`, default on):
  correspondence is name-first (tier-1: `canon_flop_name` + explicit
  `formal.lec.match`; a rolled comptime loop's wrapper level `u_loop_<n>__li<k>.`
  is folded onto the next segment (`lane_q__li<k>`), the spelling the unrolled
  lowering produces, so rolled and unrolled designs pair tier-1); a renamed flop
  is an unmatched cut point that gates `ind` — the
  only unbounded-PROVEN engine — to undecided. When unmatched state survives
  tier-1, the driver runs `pass/semdiff`'s full-match (SRP/ERP signature) pass
  per def-pair and injects the surviving pairs as **uncertain**
  (`Lec_options::uncertain_match`; explicit `formal.lec.match` pairs seed the
  signatures as anchors; pairs must satisfy the reset/init-equality
  precondition, re-validated by `validate_uncertain_pairs`). `prove_equal`
  enforces the discipline itself: an unbounded inductive PROVEN is accepted —
  self-certifying (any inductive, output-implying, initially-true relation
  certifies, given init-equality) — and disclosed as "PROVEN with N uncertain
  tier-2 pair(s)"; **REFUTED under pairs is never final** (drop ALL, re-solve
  once: a pair-free re-refute is the real REFUTED-cex, else the pair-free
  re-solve's own cause decides); a **bounded bmc proof is never claimed directly** while pairs apply (shared-s0
  over-constraint could mask a bounded CEX). That result triggers one pair-free
  BMC retry through the normal prologue. A detected primary reset establishes
  state normally, except in a multi-clock design: there the pre-reset value of
  reset-bearing state is tracked unknown (`?`) until its own reset lands, since
  a domain's reset need not arrive before another domain samples that state.
  Without reset, otherwise-uninitialized reference state starts
  with a tracked full `?` plane under the default `gold_x=ignore` (implementation
  power-on remains arbitrary); `gold_x=zero` instead gives both sides canonical
  zero. A bounded proof from that pair-free query is accepted (PROVEN-bounded(n));
  a timeout/undecided result never retries.
  A proof persists the pairs as entity-keyed **pair hints** in
  `formal_cache.json`; warm runs re-validate and re-inject them (same
  `um=[…]` cache-key segment ⇒ verdict-cache hit) without the signature pass.
  Hint storage is all-or-nothing (a debug-nid-named pair blocks the whole
  hint — a partial hint would wedge warm runs undecided) and self-healing
  (a replayed hint whose solve does not end Proven is cleared, so the next
  run pairs fresh); `validate_uncertain_pairs`'s collision guards walk the
  full hierarchy, since the miter cuts flops at every descended level.
  After the strict and the width-blind rounds, a third **reset-agnostic**
  round retries the residue (registers only) with the reset value out of the
  kind and every graph input that reaches a reset pin (either side) out of the
  fan-in anchors, ignoring a cell's own self-loop: it pairs a Verilog
  `if (rst) q <= K` (an init-less flop with the reset in its data path) with a
  Pyrope `reg q:[reset_pin=rst] = K`. It admits a pair only when the REF cell
  has no init (or the same one); `validate_uncertain_pairs` accepts an
  init-less ref cell against any impl init under `gold_x=ignore`, since an
  init-less reference power-on value is a don't-care the relation may choose
  equal to the impl's.
  Unpaired state is reported with the reason (ambiguous bucket / kind-init
  mismatch / no full match). Memories pair through their own shape-keyed
  correspondence (below), so tier-2 never aliases them. Regression:
  `lhd/tests/lec_state_pairing_test.sh`.
- **Memory**: `Memory` cells → SMT **theory of arrays**. Corresponding memories
  (matched by shape, then by correspondence NAME -- the hier name, with cgen's
  `__lhdmem_h<hex>_e` wrapper storage decoded back to it -- when that name is
  unique in the shape bucket on both sides, else by occurrence order among the
  memories a name cannot pair; `mem_state_key()`, built once per query and handed
  to the encoder by `set_mem_keys`) collapse to **one shared array symbol**.
  Occurrence order alone crossed two same-shape memories the front-ends list in
  different orders, pairing them against the name correspondence flops use (a
  false REFUTE, or a PROVEN under the crossed correspondence when that pair was
  accepted; `equiv/mem_pair_by_name_2`); `dout = select(array, addr)`,
  next-state `array' = store(array, addr, din)` applied in port order. Read ports
  need no explicit cross-design pairing — `select` at a shared array + equal
  addresses makes douts correspond via the compared (name-matched) outputs; only
  same-cycle same-address WRITE collisions are port-order-sensitive. A `type==2`
  array (runtime-indexed comb array / ROM) has **no cross-cycle persistence**: its
  base contents are rebuilt each cycle from the whole-array `update` bus or the
  comptime `init` constant — built **per design** (not pinned onto the shared
  symbol, which would be a vacuous proof when the two inits differ), so equal
  inits prove and differing inits refute.
- **Register <-> per-bit cells (bus-expansion standard)**: every pass that
  splits one named bus names the pieces Verilog-style (`core/bus_name.hpp`):
  bit i of `x` is `x[i]`, entry i of a memory `m[i]`, bit j of that entry
  `m[i][j]`; emitted Verilog spells them as escaped identifiers (`\x[3] `).
  A netlist read back with its Liberty cell models inlined carries the model's
  state one segment lower (`x[3].flop_16`, `x[3].IQ`), which the parser
  accepts. The BMC and inductive bit-blast bridges (query.cpp
  `bus_bit_groups`) tie impl cell i to bit i of the ref's one N-bit symbol
  only when the one-bit keys cover EXACTLY `x[0]..x[N-1]`, once each, none
  also on the ref side, and the ref's `x` is N bits wide; semdiff's tier-1
  pairing regroups the same names (`reconstruct_bus_groups`) so the pair is not
  reported as unpaired state. A duplicated index, a gap or a width mismatch
  leaves every bit unpaired, and the miter re-verifies any tie it makes (a
  wrong name can cost a proof, never produce one). Legacy `x_<i>` spellings
  are not recognized.
- **Memory <-> mapped storage bank** (query.cpp `find_mem_entry_bank` and the
  two bridges that consume it): `pass.abc memory=true` bit-blasts a Memory
  `<mem>` into per-entry flops `<mem>._mem[i]` (pass/synth/memory_module.cpp;
  canonical key `<mem>__mem[i]`) and the DFF-cell read-back splits each into
  one-bit cells `<mem>._mem[i][b]` (the bus-expansion standard above), so a
  netlist LEC holds the array on one side and N (or N x bits) flop cuts on the
  other. When the bank is TOTAL -- every entry 0..N-1 present at the exact
  width, none of its keys on the memory side -- both engines tie them by name:
  BMC seeds entry i of the shared initial array from the bank's power-on
  symbols (a deterministic function of the free init, never a constant, so
  equal designs prove and a divergent write still refutes on the write path);
  the inductive flop-cut miter assumes cell (i,b) = bit b of `select(A, i)` and
  proves each cell's next state against `select(A', i)`. A partial bank is no
  tie at all. Measured on the lhdtrack `lec_netlist` flow with memory=true:
  br_ram_flops_tile (16x32, EnableReset=0) refuted both cvc5 obligations at
  checked step 1 on a read of never-written entry 0 and now proves UNBOUNDED
  (ind, ~1 s). The same tie exists for a single packed size*bits flop (the
  slang const-indexed unpacked array), when exactly one flop has that width and
  something reads it: a clocked block's blocking temporary (`n = z; ...;
  z <= n;`) is a flop too, but holds no storage. When that flop is cgen's inline storage
  of the memory (`__lhdmem_h<hex>_e_data`, whose name decodes to the memory's)
  and has a reset pin, BMC starts it at its constant `initial`, the way the
  reference memory starts at its initializer: a memory's initializer is its
  reset value AND its power-on contents, and cgen writes both (an `initial`
  block and the reset arm), but the read-back flop keeps one `initial` beside
  its reset pin, which the flop rule reads as a reset value only. Before, with
  a reset the prologue could not force (a derived one), the reference started
  at its initializer against a free implementation and refuted
  (`equiv/lec/mem_storage_poweron*`). Companion rule in `pass.liberty gensim`:
  a QN cell is modeled `Flop(Not(D))` so the model's state IS the pin the
  netlist observes -- `Not(Flop(D))` shared the complement and refuted every
  resetless register read before its first write on ASAP7 only. Regression:
  `lhd/tests/lhd_lec_membank_test.sh`.
- **Hierarchy**: a **combinational** `Sub` whose def is supplied via `lhd lec
  --lib lg:DIR` is **flattened inline** (def encoded with inputs bound to the
  instance's input Vals, outputs wired onto its output pins) — the prime use is
  an ABC standard-cell netlist whose blackbox cells resolve to `pass.liberty
  gensim` models. Unresolved / stateful / too-deep `Sub`s become a sound
  **blackbox** (inputs = compare points, outputs = free symbols shared across the
  designs by the box-correspondence key below).
- **Port boundary** (query.cpp `unfit_sub_ports`): cgen and cgen_sim realize a
  Sub port at its DECLARED width and sign, so a driver whose range does not fit
  the port is truncated or reinterpreted at the boundary, while the occurrence
  view and every inliner thread the sink straight to the leaf driver. Front ends
  insert those masks, so only a malformed port (a width-less rolled-loop carry
  fed 32 bits) is affected: `prove_equal` copies that side into private scratch
  and spells each such boundary as the `Get_mask`/`Sext` the connection performs
  before anything inlines it, and again after compact-loop materialization.
  `LHD_LEC_DUMP_FIT=1` lists each fit. The kernel's asymmetric-hierarchy inline
  (`inline_instances_missing_from_other_side`) dissolves instances BEFORE
  pass/lec sees them, so the splice keeps the same fit itself:
  `graph_util::inline_sub_instance` spells an unfit input as the callee port
  performs it and an unfit output as the callee port and then the parent net
  (`driver_fits_port`/`fit_to_port`, graph/inline_sub.hpp, shared with the fit
  above). A `Sext` fit keeps the port's whole width (its `b` is the kept bit
  COUNT). An output's two steps (port, then net) apply per instance in the
  splice, and here as the port step per definition plus the net step per
  instance; both give the same value. Regressions: query_test
  `AbsentHierarchyInlineKeepsTheSubPortFit`, `SignedPortFitKeepsItsWholeWidth`,
  `InstanceOutputNetStepIsKeptByBothBoundaryViews`; graph inline_sub_test.
  The same splice re-applies pass.legalize's packed-slice repair
  (`split_packed_cycle_slices`) to each host it spliced into: legalize keeps an
  instance whose packed-port loop is acyclic per bit, and dissolving it can
  leave that loop inside the host, a word-level cycle the encoder cannot
  order. A true bit-level loop is left for the encoder to refuse
  (REFUTED-unsupported). Regressions: query_test
  `AbsentHierarchyInlineRepairsAPackedSliceLoop`, `lec_packed_false_loop_test`.
- **Box correspondence** (query.cpp builder, `Encoder::set_box_keys`): every Sub
  the encoder will treat as a box is enumerated ONCE per design (the encoder's
  own hierarchical walk + blackbox predicate) and keyed `defname#tag`. `tag` is
  the **canonicalized instance hier-NAME** when that name occurs exactly once on
  BOTH sides (a Verilog instance name and a Pyrope `::[name=]` attr both land on
  the Sub node), else an occurrence index over the unnamed/unmatched remainder.
  The encoder looks keys up (a miss is a loud encode error, never a silent
  re-count) — this retired the old per-walk occurrence counters, whose drift
  between the encoder and the query-side builders could silently degrade a
  stateful box to a stateless constant one (a false-PROVEN hazard) and whose
  traversal-order pairing falsely refuted reversed interchangeable instances
  (tests/equiv/instance_collapse_order). A key present on ONE side only yields
  one-sided obligations, which BOTH engines gate to an incomplete
  correspondence: no Proven with unchecked obligations, no Refuted through an
  unjustified shared-box assumption — only an undecided result that makes the
  driver iterate (flat retry / inline the child).
- **Proven-module collapse** (`lhd lec --collapse <def>` / `formal.lec.collapse`): a def
  the driver has already proven equivalent is **forced** to the blackbox path
  even when it could be flattened (so the parent stops re-solving its internals).
  A *stateless* leaf is **pairing-free** (`Comb_box`): each output is
  `UF_def_port(inputs)` with ONE uninterpreted function per (def, port) shared
  across both designs and ALL instances, so congruence pairs interchangeable
  instances dynamically — no correspondence key exists to get wrong, no bbin
  obligations are emitted, and instance-count mismatches cost nothing. The
  outputs are still emitted as per-instance fresh symbols on the first visit and
  tied to the UF once the inputs resolve (`Encoded::equalities`), so an
  output-feeds-own-input false cycle cannot deadlock the fixpoint. A **stateful**
  leaf becomes a **state-aware** box: `outputs = UF(state)` (Moore),
  `next_state = UF2(inputs, state)` over one shared state cut per corresponding
  instance pair (name-first pairing above; matched-reset shared init, threaded by
  the BMC unroll), so the leaf output varies per cycle — a constant combinational
  box would false-prove a timing difference through a stateful leaf. Both box
  kinds build their UF input concat from a **NAME-SORTED, cross-design-unioned
  port layout** (`in_ports`) — never a side's own decl order, which front-ends
  permute (slang keeps the .v port list, Pyrope appends implicit clock/reset) and
  a permuted concat feeds the shared UF different values for equal inputs. The
  Moore output is emitted *before* the inputs are resolved, so a collapsed stage
  register whose output feeds glue back to its own stall/enable input does not
  close a false combinational cycle; divergent leaf inputs are still caught by
  the compare points. Collapsing a same-library submodule (one `forward_hier`
  would descend into + the edge resolver would thread through) uses the hhds
  `Hier_opaque_scope` so the leaf is opaque to BOTH the walk and the
  cross-boundary edge resolution.
- **Bottom-up hierarchical** (`formal.lec.hier=true` with
  `formal.lec.hier_order=bottom_up`; the default `top_down` order is described in
  [`README.md`](README.md)): build the module-def
  dependency DAG over the defs present BY NAME in both libraries, topo-order it
  **leaves-first**, and LEC each def under the `auto` portfolio. Record the proven
  set; for each parent, force-black-box its **proven** child instances (collapse,
  above) so the parent proof stops re-solving them. A child left **undecided** —
  not provable in isolation with free inputs (context-dependent equivalence) — is
  **not** collapsed: it stays flattened into the parent and is proven in context
  (the M5 CEGAR / un-black-box fallback). Correspondence is name-based, so no
  semdiff is needed when the call structures match.
  A child the solver **REFUTED** is different (`formal.lec.hier_refute=fail`, the debug mode):
  its parents are **skipped** and the run stops on the block's counterexample
  (fast localization). A block counterexample is not a design verdict and the
  option forbade the escalation that would decide the top, so that run is
  REFUTED-unchecked (exit 7), with the block's trace as the lead.
  `formal.lec.hier_refute=escalate` (the default) inlines the refuted block into
  its caller and proves the caller anyway: a block-boundary CEX can be
  UNREACHABLE in context, so only this mode can prove a top equivalent over a
  differing child. A refuted hierarchy BLOCK is never a refuted design; only the
  top's own outcome is the verdict. A parent **REFUTED under a non-empty collapse
  set is never final**: the collapse over-approximates the children (free/UF box
  values the real leaf may never emit; occurrence-paired unnamed instances may
  mispair), so the driver re-solves the def FLAT before reporting — flat-Proven
  is adopted, a flat undecided result takes its own cause (TIMEOUT-*, REFUTED-*),
  and a REFUTED-cex is only ever reported from a counterexample free of collapse
  boxes (true blackboxes for unresolved defs may remain; a trace that needs only
  a free blackbox output is still REFUTED-cex: the boxed model is the contract). The same confirmation guards a manual `--collapse` on the
  non-hierarchical path. (tests/equiv/instance_state_anon +
  lhd/tests/lec_box_pairing_test pin this.) Each def emits a per-block progress
  line the instant it resolves; the TOP def's verdict is the result. (v1 walks
  the DAG sequentially; proving independent leaves in parallel is a later
  speedup.)
- **Structural def-diff skip** (`formal.lec.semdiff=structural`, M3): in the bottom-up
  flow, run `pass/semdiff::structural_match` per module BEFORE the solver. A def
  whose ref/impl are **structurally identical** (no unmatched node on either side,
  flops anchored by name) **and whose children are all already proven** is dropped
  as proven with **no solver call** — only the *changed* defs reach cvc5 (a
  1000-def design with a 1-def edit checks ≈1 def). The children-proven guard
  keeps it sound: a parent's own-structure match does not cover a child's internal
  diff, so a non-equivalent child is never masked (it fails to match, is solved,
  refutes, and blocks the parent's skip). Cross-front-end pairs (slang vs pyrope)
  are usually *functionally* equivalent but *structurally* different, so semdiff
  skips nothing there and every def is solved — it pays off on re-builds of the
  same source.

## Encoder reference (L0) — LiveHD graph facts

The post-elaboration netlist is an `hhds::Graph`; the op enum and conveniences
live in `graph/cell.hpp` + `graph/node_util.hpp`. Reuse `graph_util::*` verbatim
— do **not** re-derive pin/bit/sign conventions.

**Walk** (mirror `cgen_verilog.cpp::do_from_graph`): module IO from
`Graph::get_io()` (`DeclaredIoPin{name,port_id,bits,unsign}`) → combinational
nodes in topo order via `Graph::forward_class()` → `Memory`/`Sub`/`Flop` via
`forward_class()` filtered by `graph_util::type_op_of(node)`. The
`INPUT/OUTPUT/CONST` singletons are never yielded — reach IO via `get_io()`;
constants appear only as `edge.driver` pins (`graph_util::hydrate_const(pin) -> Dlop`).

**Op classification:** `graph_util::type_op_of(node) -> Ntype_op`. It checks
`get_subnode_gid() != Gid_invalid` first → `Sub` (authoritative). **Never trust
`get_type()` for subs** — `set_subnode` re-stamps the raw type field and value 2
collides with `Sum`.

**Pins / operands:** named sinks (`"a"`,`"b"`,`"din"`,`"clock_pin"`,…) map to a
numeric `Port_id` via `Ntype::get_sink_pid(op,name)`; use
`graph_util::find_sink_pin` / `get_driver_of_sink_name` / `inp_drivers_of`
(multi-driver). For `Sub`, sink/driver names come from the child GraphIO — use
`node.get_sink_pin(name)` / `get_driver_pin(name)`. Single-driver output is
`get_driver_pin(0)`.

**Bit width/sign:** the per-pin `bits` attribute (`graph_util::bits_of`) is the
literal physical container width for both signed and unsigned values. The
`pin_signed` attribute selects the interpretation: absent means unsigned
`[0,2^bits-1]`; present means signed two's complement
`[-2^(bits-1),2^(bits-1)-1]`. `bits=0` means unspecified. There is no hidden
unsigned sign slot, so every encoder and mapped netlist uses `bits_of` directly.

**Op-semantics traps** (build the table from the real `Ntype_op`s, per
`process_simple_node`): `Sum` — a-drivers add, **b-drivers subtract**. `SRA` —
arithmetic (sign-preserving); there is **no** logical-rshift op. `SHL` — `b` is a
single-driver, self-determined unsigned amount. `Get_mask(a,-1)` =
zero-extend; contiguous mask = part-select. `Mux` — `sel` pid0, arm `i` chosen
when `sel==i-1`; `Hotmux` — interleaved one-bit control/value pairs and an optional trailing default (zero if absent). `LT/GT` can be multi-input (all
a-vs-b pairs ANDed). **Decomposed at tolg, so absent as primitives:** `Mod`,
reduce-AND/XOR, popcount, `GE/LE/NE`, logical-rshift — they appear as
`Ror/Not/And/Get_mask/SRA/EQ` compositions. `AttrSet` = no-op pass-through.

**Flop (`Ntype_op::Flop`)** → one cut symbol / state var. Pins: `0 async, 1
initial (reset value), 2 clock_pin, 3 din, 4 enable, 5 negreset, 6 posclk, 7
reset_pin, 8 pipe_min, 9 pipe_max`. `next = enable ? din : q` (enable false =
hold); `reset_pin` active → `q' = initial` (default 0); `pipe_min`>1 models an
N-deep shift register (N state vars). Output `q = driver_pin(0)`.

**Async and sync reset are equivalent to LEC (ruling, 2026-09-28).** The cycle
model observes state only after a clock update: an asserted reset sets the
NEXT state to `initial` whether `async` is set or not, and the intra-cycle
window where an async reset already forces `q` before the edge is not modeled
(a Memory `reset` / `memory_async_reset` likewise). So a design whose async
reset a reader demoted to sync -- slang demotes a golden async MEMORY reset --
is PROVEN against its async twin, and LEC neither models intra-cycle async
reset nor turns a reader-demoted reset undecided. `async` matters only in a
step that is not the flop's own edge -- the phase schedule's microsteps and an
explicit multi-clock commit, where an async reset overrides although the flop's
clock does not commit and a sync one waits for it (encode.cpp). Under one clock
with one step per edge the two are the same.

The one place that models the window is a second reset (`formal.lec.second_reset`)
between two designs whose registers reset in the same way: there a register shows
an asynchronous reset in the step that asserts it, so `rst ? 0 : q` equals `q` for
a `q` that resets to 0 (`Encoded::async_resets`). When registers without a
counterpart reset in both ways, and the two sides differ in how many bits of them
reset asynchronously, they are read as the same registers first and as different
ones next, and only a mismatch of both is reported.

**Clock identity across the two designs.** Each flop's clock is traced to the
clock INPUT that drives it (`flop_clock_input`, through width wrappers). A
design whose flops use two or more clock inputs commits each flop on a detected
edge of its own clock; a single-clock design encodes "one step = one edge".
That decision is made over BOTH designs: `prove_equal` collects each side's
clock inputs (`design_clock_inputs`) and, when the sets differ and their union
-- restricted to names that are inputs on BOTH designs -- holds two or more,
forces the edge-gated encoding on both sides (`Encoder::set_force_multi_clock`).
Without it, a flop moved from `dst_clk` to `src_clk` left each side with one
clock, both encoded as "every step is an edge", and the pair was PROVEN
(suggestions6 1.1; `equiv/clock_identity_1`, `equiv/clock_identity_wrong`).
The restriction keeps a renamed single clock (`clk` in Verilog, Pyrope's minted
`clock`) one clock. A port's TYPE (`Clock`/`Reset` vs `U1`/untyped Verilog)
plays no part: only the net that clocks or resets a flop does
(`equiv/clock_identity`, `clock_identity_2`). The yosys oracle (`lgcheck`,
async2sync) does see that window, so `equiv/async_mem_reset_demoted` stays a
`fixme` tracker that fails only through its lgyosys leg while the native LEC
proves it.

**Memories and gated domains are clocks too (2026-10-02).** The census counts a
Memory's clock lanes (`memory_clocks`: the global `clock_pin`, or one per port
when the cell has several) and the `clk_ref` of a recognized `Clock_cell`, not
only bare flop clocks. In a multi-clock design every memory commit point --
each write port, the whole-array `update`, a sync `reset` (an async one
overrides), and each sync-read register -- is gated on a detected rising edge
of that port's own clock, and a `Clock_cell` or `clk & en` flop commits on its
reference's edge AND its enable. A Memory's `Clock_cell` enable is a property
of each clock SINK, not of the memory: with per-port clocks a port commits on
its own sink's enable only (a plain-clock port used to inherit port 0's gate,
so `if (we0 && en)` on it was PROVEN equal to `if (we0)`;
`equiv/lec/mem_clock_cell_twoport*`, `mem_clock_cell_oneroot*`). A whole-array
`update` whose ports carry different gates, and a phase-scheduled memory whose
ports sit behind a different `Clock_cell` than port 0, are refused. All of them
share ONE previous-level state per clock net (`\x01clkprev:<net>`), so a
reference Memory and the flops a netlist blasted out of it step together. A
memory clock lane that resolves to no input (a derived clock, a mapped buffer
cell) is refused (rc 7) in a multi-clock design rather than encoded as
committing every step. Before this, a memory committed every step:
`br_ram_flops` (memory on `wr_clk`, read register on `rd_clk`) was falsely
REFUTED against its own netlist, and moving a memory's write clock was falsely
PROVEN (`equiv/lec/mem_multiclock*`, `mem_wrrd_clk*`,
`mem_clock_cell_multiclock*`, `clock_cell_multiclock*`, `icg_multiclock*`, and
the netlist fixtures `tests/abc/mem_multiclock.sv`, `mem_wrrd_clk.sv`). Two
write ports on different clocks each commit on their own lane
(`equiv/lec/mem_two_wr_clk*`), and a memory's sync clear / whole-array update
is gated by its own clock edge (`equiv/lec/mem_rst_multiclock*`, netlist
fixtures `tests/abc/mem_rst_multiclock.sv`, `mem_arst_multiclock.sv`,
`mem_clkb_only.sv`).

**A clock is one BIT of an input (2026-10-02).** `resolve_clk_input` tracks
which bit of the input the edge is detected on (`Clk_root`): a constant-range
`Get_mask` moves it, a mask `And`/pad `Or` keeps it only when the constant
leaves that bit alone, and a non-constant select (`clks[sel]`) does not resolve.
Bit 0 keeps the bare input name; bit k>0 is `name[k]` (the census key, the
`\x01clkprev:` key and the memory lane name), and every endpoint reads its level
from that bit (`clock_level`), never `input != 0`. The peel used to take the
`a` operand of every Get_mask, so `clks[0]` and `clks[1]` were one clock and
moving a memory write or a flop between them was PROVEN
(`equiv/lec/clock_bus_bits*`, `clock_bus_bit_flop*`). prove_equal's
cross-design clock identity strips `[k]` to find the input. Edge normalization
(pass.single_edge, code `clock-bus-bit`) keys a commit class by its INPUT
(`latch_contract::control_root` follows a bit select to the whole bus, and tolg
relies on that), so it tracks the bit separately (`clock_bit_on`) and declines
only when TWO different bits of one input (or a bit it cannot decide) clock
state -- REFUTED-unsupported, rc 7 (`clock_bus_bits_negedge*`; it was PROVEN as
"structurally identical"). One bit used alone is one clock: it normalizes,
every clock_pin is rebound to a select of that bit (a bare bus reads bit 0),
and the reported reference clock is `bus[k]` so a side on clks[0] and one on
clks[1] refuse as different time bases (`clock_bus_bit_single_edge*`,
`clock_bus_bit_lone*`). A DATA-role latch enable is not a clock and is not
checked (`clock_bus_bit_data_latch*`).

**Memory (`Ntype_op::Memory`)** → SMT theory of arrays. **16-pin port stride**
(`Ntype::Memory_port_stride`): port *k*'s pins are at `pid + 16*k`
(`get_sink_name` does `pid % 16`); per-port logical pins `0 addr, 2 clock_pin,
3 din, 4 enable, 10 rdport (1=read/0=write)`; comptime / cell-global pins (block
0 only) `1 bits, 5 fwd, 6 posclk, 7 type (0 async-rd / 1 sync-rd / 2 array-ROM),
8 wensize, 9 size, 11 init, 12 update, 13 update_enable, 14 reset, 15 undef`.
Read-data output for read port *N* = `driver_pin(wr_ports + N)`; the whole-array
async read uses the reserved driver pid `Memory_readall_pid`.

`fwd` and `undef` are the two per-(read,write) matrices, both indexed `bit
(r*n_wr + w)`: `fwd` says read *r* sees write *w*'s NEW data on a same-cycle
same-address collision, `undef` (Pyrope `ordering="none"`) says it sees nothing
DEFINED. Both clear = the committed value, defined. The encoder models `undef`
purely as an X bit-plane (`Val::x_mask`) on the read dout — the value stays
`select(a_cur, addr)`, so the `shared_cur` dout-merge is untouched — and the
plane is minted only on the REFERENCE side (`formal.lec.gold_x=ignore`) and only
for latency-0 reads (`next_read` threads a bare Term with no plane slot; dropping
it for `type==1` only makes the miter stricter). Gated by
`//lhd/tests:lec_mem_undef_test`.

**Unknown (`?`) bits.** An undriven net and an open input are `?` constants by
the time LEC reads the graph, so one rule per side covers every source:

- *Reference* (`formal.lec.gold_x=ignore`): a `?` bit reads as 0 with its bit set
  in `Val::x_mask`, and the miter leaves the bits that depend on it out of the
  compare. A flop's reset or power-on value and the contents of a ROM, a
  combinational array or an initialized memory keep their `?` bits the same way.
  A register whose reset value is `?` in every bit has no reset in LiveHD (owner
  ruling): it takes its next value while the reset is asserted, and an
  implementation that resets it refutes.
- *Implementation*: a `?` bit and a division by zero read 0 and carry no plane (it
  would let the implementation mask its own bugs). With
  `formal.lec.impl_x=free` every use reads a fresh symbol instead
  (`Encoder::set_undef_const_free`, listed in `Encoded::free_undef`), new in
  every encode and therefore in every step, so the reference has to accept every
  value the implementation can take. The known bits of a partly unknown constant
  stay known. BMC, the sampled check and both inductions use the same encoding.
  The sampler draws the free values like inputs but never counts them as input
  vectors. A counterexample lists them apart from the inputs, because `lhd sim`
  cannot drive them.

A constant `?` flop enable or latch gate reads as on. With `impl_x=free` it is
unknown like any other bit: the flop updates or holds, and the latch output is
any value. The reference then also tracks what it otherwise leaves out for its
cost (`ref_undef_exact` in `encode.cpp`): an unknown write into a combinational
array, an unknown reset, and these two controls. Without that a design would
refute against itself.

The plane is per bit, as in constant folding (`encode.cpp`: `mux_x_plane`,
`shift_x_plane`, `predicate_unknown`):

| operation | unknown result bits |
|---|---|
| bit select, concat, extension, NOT, XOR | where an operand bit is unknown |
| AND, OR | same, unless a known 0 (AND) or 1 (OR) decides the bit |
| shift, variable bit select | the plane moves by the amount; every bit when the amount has an unknown bit |
| mux | those of the selected arm; with an unknown selector, the bits that are unknown in, or differ between, the arms it may select |
| add, subtract, multiply | from the lowest unknown bit up |
| `==`, `<`, `>`, OR-reduction | the one-bit result, unless known bits decide it (`==`: a known bit differs; OR-reduction: a known 1) |
| memory read | every bit when the address has an unknown bit |
| register, latch, or registered read or memory write whose enable or clock gate is unknown | the bits that are unknown or differ between the new and the held value |
| anything else | every bit |

The terms are built only where an operand has a plane that is not the constant 0.
A memory read gets one when `may_be_unknown` finds an unknown bit in the cone of
its address.

**Ports that can release.** Such a port is a value port and its drive mask, a
second port (`graph/release_pair.hpp`). `release_align.hpp` pairs the masks:

- The masks of two matched value ports are the same port whatever they are called:
  `attrs::drive_port` decides, and the reference's name is the one reported.
- The masks are compared like any other output. The value is a don't-care in the
  bits the reference releases (`Lec_options::release_unknown`), because `?` is what
  the port reads there. The bits of an input that nobody drives are unknown to the
  reference too.
- Without a mask an output always drives: its mask is all ones. A mask that is
  always ones is therefore equivalent to none, and a design that can release a port
  refutes against one that never does, with the mask in the counterexample.
- Without a mask an input is not tested. The mask on the other side is an input
  that only one side reads.

The don't-care holds for the ports of the design the user names. A parent reads the
value of its child as it is, so a definition proven alone compares the value in
every bit. A module read from Verilog marks those bits `?` in its own logic.
Regression: `//pass/lec:lec_release_pair_test`.

`impl_x=free` does not cover a disabled or out-of-range implementation memory
read, a register or memory with no stated power-on value (it shares the
reference's symbol), `formal verify`, or `formal.solver=lgyosys`. Regression:
`//pass/lec:lec_impl_x_test`.

## `lhd lec` CLI & options

`lhd lec` lives in `lhd_kernel_formal.cpp::lec_command` and discharges via
`lec::prove_equal` directly (clean `equiv_fail` error + witness). Sides take
`--impl KIND:PATH` / `--ref KIND:PATH` (`verilog:`/`lg:`/`pyrope:`/`ln:` or a
bare path; verilog elaborates through `--reader`, default slang). The top is
picked per side via `--impl-top` / `--ref-top`, falling back to `--top`, falling
back to the sole module. `--lib lg:DIR` (repeatable) supplies Sub def graphs for
inline flattening. On a `verilog:` side (and a `formal verify` Verilog design)
each `--lib` is also re-emitted to Verilog through cgen and handed to slang as a
**library file** (`-v`), so a mapped netlist resolves its cells at elaboration
time. A library cell is elaborated only when the design instantiates it: unused
cells never become roots, and an RTL side keeps the sole-module fallback. A
netlist side does gain its instantiated cells as modules, so it needs
`--impl-top`/`--ref-top`/`--top`. Only `lg:` libraries are accepted. An explicit
`--set pass.satopt=true` optimizes the elaborated sides, never the model library.

```
lhd lec --impl impl.prp --ref ref.v
lhd lec --impl lg:impl/ --ref lg:ref/ --top foo --set formal.engine=bmc --set formal.phase=after_reset
lhd lec --impl net.v --ref gold.v --set formal.solver=lgyosys --top foo   # yosys/lgcheck backend
# Cross-front-end: read the same RTL through both readers and prove them equal.
lhd compile dut.sv --reader slang       --top dut --emit-dir lg:i --workdir wi
lhd compile dut.sv --reader yosys-slang --top dut --emit-dir lg:r --workdir wr
lhd lec --impl lg:i --ref lg:r --top dut --workdir wl
```

Output: one verdict word with its modifier (pass/lec/README.md has the full
table): `PROVEN-full`, `PROVEN-bounded(n)` and `TESTED-sampled(N)` exit 0;
`TIMEOUT-budget` / `TIMEOUT-memory` exit 0 with a warning (no proof, no
counterexample); `REFUTED-cex` + a counterexample exits 10;
`REFUTED-interface`, `-unsupported`, `-unchecked`, `-vacuous` (nothing to
compare, or a contradictory assume set) and `-unexplained` exit 7. `unknown` is never printed.

The `pass.lec` Eprp method's `add_label_optional(...)` calls **are** the switch
registry, surfaced under TWO `--set` namespaces: a flag `lhd formal verify`
shares (`kFormalCommonFlags`, `lhd/lhd_kernel_internal.hpp`) is `formal.<flag>`,
everything LEC-only is `formal.lec.<flag>` (`lhd list options formal` /
`lhd list options formal.lec` and `lhd describe formal.<flag>` derive from
them). Both namespaces sit in `kSetPasses[]`, so a typo hard-errors (never a
silent no-op); the old `lec.<flag>` spelling was REMOVED and is rejected with a
pointer to the new name.

| Flag | Meaning | Default |
|---|---|---|
| `formal.engine` | discharge frame: `auto` (parallel portfolio) \| `bmc` \| `ind` (inductive flop-cut) \| `ic3`. Each engine is trustworthy in ONE direction, so a lone engine can report what `auto` would not: **`ind` can false-negative** (its `Refuted` is not a disproof — the step case starts from an arbitrary, possibly UNREACHABLE state, so a fail can still be a pass; only its `Proven` is definitive), and **`bmc`'s `Proven` is only bounded** (only its `Refuted` is definitive). Combinational pairs excepted: there ind-Refuted is genuine | `auto` |
| `formal.solver` | backend: `cvc5` (in-process) \| `bitwuzla` (opt-in, may be unbuilt) \| `lgyosys` (yosys/lgcheck) | `cvc5` |
| `formal.profile` | primary solver profile (table above) | `internal` |
| `formal.portfolio` | `auto` or comma-separated `engine:profile` arms | `auto` |
| `lhd.jobs` | shared ceiling; 0 selects available CPUs, admission also checks load/memory | `0` |
| `formal.bound` | BMC / induction depth bound `k` | `6` |
| `formal.lec.free_bypass` | Check [independent optional clock choices](#optional-clock-choices) in one whole-design query. | `false` |
| `formal.work_budget` | Shared wall deadline in seconds for LEC (`0` disables), including queued arms and retries; property verification retains its default soft accounting unless proof effort is explicit | `120` |
| `formal.witness` | print the counterexample on `Refuted` (and gate the simfail testbench below) | `true` |
| `formal.simfail` | with `--workdir`, write a self-contained Pyrope simulation test driving BOTH designs with the counterexample sequence. The filename is derived as `simfail_<resolved-top>.prp` | `true` |
| `formal.simfail_run` | run the generated test through `lhd sim --set sim.vcd=true` to dump the waveform (same basename, `.vcd`) | `true` |
| `formal.phase` | BMC reset phase: `after_reset` \| `just_reset` \| `free_toreset` \| `full` (`just_reset` and `after_reset`, with a second reset) | `after_reset` |
| `formal.reset_cycles` | `after_reset` phase: reset-hold prologue length | `2` |
| `formal.reset` | explicit reset inputs `name[:lo\|:hi]`, comma-sep (else auto-detect) | `""` |
| `formal.lec.collapse` | proven-module collapse: comma-sep def names forced to the sound blackbox | `""` |
| `formal.lec.hier` | hierarchical decomposition (`formal.lec.hier_order`: `top_down`, the default, or the legacy `bottom_up` leaves-first order described above): LEC every def under `formal.engine`, collapsing proven children (`false` = flat single LEC) | `true` |
| `formal.lec.hier_refute` | what a REFUTED block means: `fail` (the block's counterexample is the run verdict; its parents are skipped — only a proven child collapses, so a parent over a refuted child would grind out a whole-design flat miter) \| `escalate` (flatten it and prove the parents anyway, so a top PROVEN over a differing block still passes) | `escalate` |
| `formal.lec.confirm_sample` | after a block is REFUTED, sample the requested top once from reset (at most half of `formal.lec.confirm_work`) before the in-context confirmation. A confirmed mismatch is the run's REFUTED-cex with a top-level trace; finding nothing changes nothing | `false` |
| `formal.lec.semdiff` | structural def-diff skip: `structural` (drop a structurally-identical def with no solver; `true`/`on` alias) \| `none`. NB cross-front-end pairs never match | `structural` |
| `formal.lec.learn` | `auto` reuses and records winning engines, case splits and validated state-pair hints under `--workdir`. `on` derives fresh hints on a proof cache miss. `off` ignores and preserves stored hints. Exact verdict and cone caches are independent. | `auto` |
| `formal.lec.state_pairing` | tier-2 uncertain state correspondence: pair name-unmatched flops via semdiff's full-match signature pass, injected as uncertain (drop-and-retry on REFUTE, no bounded-Proven, an ind proof self-certifies + persists pair hints) | `true` |
| `formal.lec.gold_x` | a `?` bit of the reference: `ignore` (any implementation value matches it) \| `zero` (reads 0, on both sides) | `ignore` |
| `formal.lec.impl_x` | a `?` bit or a division by zero of the implementation: `zero` (reads 0) \| `free` (any value, one per use: the reference must accept them all; needs `gold_x=ignore`) | `zero` |
| `formal.lec.second_reset` | a bounded proof of `after_reset` also covers a reset asserted again: reset, `bound` steps, a second reset of `reset_cycles`, `bound` steps, with the resets free in the first `bound` steps. `auto` = `true` under `formal.phase=full`, else `false`. Two kinds of pair check only a part, and the headline says so (`part of a second reset`). State that only the implementation resets takes its value after every reset, as after the first one. Where an asynchronous reset stands against a synchronous one under a phase schedule, the resets stay released in the first `bound` steps, and the second reset asserts all of them, lasts as long as the first one, and is compared only after its end. When the active assumptions exclude a second reset there is none (the detail says so). The sampled efforts have no second reset: `true` without `formal.effort` runs a proof | `auto` |
| `formal.lec.decompose` | split the miter into per-cut queries: `auto` (sweep, fall back to the monolithic solve on a non-discharging cut) \| `true` (sweep only, report the hard residue, no monolithic solve) \| `false` (monolithic only) | `auto` |
| `formal.lec.cones` | register-cone (compare-point) decomposition: bit-blast each per-cut obligation into an AIG and discharge it with abc, subtracting every cone abc proves from the cvc5 obligation. `auto` \| `true` (also report each cone's outcome) \| `false` | `auto` |
| `formal.lec.conelimit` | per-cone abc SAT conflict budget (`0` = abc's own default) | `10000` |
| `formal.lec.cross` | also run `lgcheck` and assert agreement (bring-up only) | `false` |

The `lgyosys` solver shells out to `inou/yosys/lgcheck` (yosys `equiv`, the
former `lhd check`) — the only backend that reads Verilog without a front-end
reader, kept as a **bring-up cross-check oracle** and the path for gate-level
netlists; the goal is to *replace* it (it does not scale past combinational
logic). It is **never** on the production trust path. Rule of thumb: the
**cvc5** default for graphs, cross-front-end checks, and whenever the yosys SAT
blows up (memory / register-file equivalence is SAT-hard for bit-blasting;
cvc5 uses bit-vector + array reasoning and reachable-state unrolling);
`formal.solver=lgyosys` for Verilog-in-hand and gate-level netlists. lgcheck
runs `equiv_make` + `equiv_simple` + `equiv_induct` (induction with no base
case, so each such proof counts only when it also holds from power-on:
`inou/yosys/power_on.py` rejects a paired register that starts at a different
`init` than its gold counterpart, and when the power-on values do not settle
every pair, a `sat -tempinduct` from power-on must prove the pairs of the stage
itself; a design with clock gates or several clocks is proven on the clock-event
model of `inou/yosys/event_model.py`, one free tick per clock edge, which also
pairs the registers by their mapped names; a design no engine models gets no
verdict: one with a combinational loop, several drivers on one net, a register
that reads its own clock as data, or an instance without a body), then a
**bounded miter**
of `LGCHECK_BMC_STEPS` steps (default 6 when lgcheck runs standalone) whose
counterexample lands in lgcheck's `lgcheck_bmc.log`; the per-step log is the
`lec.lgcheck` entry under `--workdir` (rewritten on every run, never appended).
The miter runs after `clk2fflogic`, so a step is one global-clock sample and a
clock edge takes two: `lhd lec` always sets `LGCHECK_BMC_STEPS = 2*(N-1)` (at
least 1) from `formal.bound` = N design cycles (`N <= 0` is the native default
6), overriding the environment, so lgcheck covers the native window of N steps
(N-1 edges). lgcheck exit codes: 0 = unbounded equivalence, 1 = refuted
(counterexample), 2 = inconclusive, 5 = setup failure. An exit 2 whose log
carries the complete-window marker (`BMC: found no counterexample within
<steps> steps top:`) before any `INCONCLUSIVE:` line is a **bounded** result
over lgcheck's own window (zero-init; a reset is held only at steps 1-2 instead
of the native reset-hold prologue, an alignment that is unverified): it may
corroborate a native pass, recorded as
`crosscheck: {verdict: proven, exit_code: 2, bounded: true, bound: N}` and
printed as `lgcheck -> equivalent for N cycles (bounded; deeper cycles not
checked)`, but it never contradicts a native REFUTE. The cross-check rulings:
a native TIMEOUT that lgcheck decides adopts lgcheck's decision (proven, or
REFUTED-cex); a native REFUTED-cex that lgcheck cannot decide stays REFUTED-cex
with a warning; a native proof that lgcheck refutes is the DISAGREE internal
error. Any other non-zero lgcheck exit is undecided, never a disproof.

## Optional clock choices

To check every combination of applied and bypassed optional gates, run

```sh
lhd compile design.prp --top top --emit-dir lg:source
lhd compile design.prp --top top --set compile.clock.optional_gates=keep --emit-dir lg:candidate
lhd lec --ref lg:source --impl lg:candidate --top top --set formal.effort=proof --set formal.lec.free_bypass=true
```

The reference retains the unknown data arm, including when read from a
graph with an optional pin. Ordinary implementation checks apply the
concrete gate. With `free_bypass`, proof preparation gives each occurrence
of an implementation gate a new primary input and replaces its guard P
with `P | choice`. The required enable E, flop controls and initialization
stay in force. All sinks of one gate share that choice. Each step is free
to choose again. The result recipe records the number of choices.

The proof uses the full hierarchy in one query because the choice ports
belong only to the implementation's internal definitions. It refuses
an implementation with no visible optional gates, sampled effort and
external cross-checking. The counterexample includes the private inputs.
Automatic simfail replay cannot drive them on the original interface.
Only `proven-full` establishes equivalence for every execution. See the
[two-instance and history tests](../../lhd/tests/optional_clock_proof.py).

## The simfail witness testbench (`lhd lec --workdir DIR`)

When `--workdir` is set, a **REFUTED** verdict does more than print a
counterexample string: it drops a runnable, self-contained Pyrope reproduction
into the workdir. `formal.simfail` writes `simfail_<resolved-top>.prp`, a single file holding

- **both designs** re-emitted as Pyrope (`lhd compile --emit-dir pyrope:`; the
  ref side's modules are prefixed `lecref_` on a name clash),
- a wrapper `mod __simfail_dut_pair` that instantiates BOTH and exposes their
  outputs as `impl_<o>` / `ref_<o>`, and
- a `test` that drives the BMC counterexample's exact per-cycle input sequence
  (reset-hold prologue included) via `const _drv_<in> = [...]` arrays.

`formal.simfail_run` (default true, active with `--workdir`) then runs `lhd sim
--set sim.vcd=true` on it, producing **one** VCD (`simfail_<resolved-top>.vcd`,
beside `simfail_<resolved-top>.json` — the same trace, machine readable) whose
`impl_*` vs `ref_*` traces show exactly where and how the two designs diverge —
open it in a waveform viewer, or edit the `.prp` and re-run. The trace is the
uncapped structured witness the BMC engine records (`Query_result::trace`); the
inductive engine's single-step CEX is not a reachable-from-reset sequence, so it
produces no testbench (a plain `auto`/`bmc` REFUTE always does). Turn the whole
thing off with `formal.witness=false` or `formal.simfail=false`; keep only the `.prp`
with `formal.simfail_run=false`. Regression: `pass/lec/tests/lec_witness_prpfail_test.sh`.

Two shapes matter when reading one:

- **Import vs inline.** When both sides are `.prp` files with DISTINCT stems and
  a `pub` top, the test `import`s the ORIGINALS, so fixing the bug and re-running
  the SAME test picks the fix up — re-run it with both sources passed
  positionally (the header line spells the command out). Nothing is re-emitted in
  that case, so a construct `pass.prp_writer` cannot yet write does not cost you
  the testbench. Otherwise (an `lg:`/Verilog side, a non-`pub` top —
  `simfail-top-not-pub` warns — or colliding stems) each side is re-emitted as
  Pyrope and inlined, with ref-side name clashes renamed to `lecref_*`; that form
  is self-contained but cannot follow an edit to the original.
- **Struct ports are driven per leaf.** A test can only poke a named top-level
  port, so `io:(valid:U1, bits:(x:U4))` becomes the flat wrapper ports
  `io__valid` / `io__bits__x`, rebuilt into the struct at each call site
  (`io.bits.x = io__bits__x`). A leaf only one side declares appears on the
  wrapper and is bound only on that side.

`lhd formal verify` writes the same artifacts for a refuted obligation
(`simfail_<formal-test>.prp`), wrapping a struct-ported DUT the same way and
re-checking the violated statement in the test body so the replay FAILS on it.

To read the replayed VALUES back without opening a waveform, re-run the test
under [`lhd sim --query`](https://masc-ucsc.github.io/docs/pyrope/09b-simquery/)
— the wrapper exposes the two sides as `_lec_dut.impl_<out>` /
`_lec_dut.ref_<out>`, so `{"op":"changes","signal":"_lec_dut.impl_o", …}` gives
the transitions and `{"op":"values","kind":"flop","at":{"cycle":N}}` gives the
state cut. Mind the sampling rule: a flop reports its SETTLED end-of-period
value while an output reports what it drove DURING the period, so the state a
cycle-N output inherits is the flop read at cycle N-1.

## Current limitations

- `Fflop` is not encoded (`fail_unsupported` in `encode.cpp`); a `Latch` is
  encoded only through the phase scheduler (`formal.lec.phase_sched`, default
  on) and is refused the same way with it off. `--trust DEF` /
  `formal.lec.trust` is the disclosed escape hatch for a def the encoder cannot
  model; `formal.ignore_memory` the analogue for a memory.
- **`ind` incompleteness** — a false REFUTE on an unreachable state (use `bmc`;
  `auto` already treats an ind-Refute as a hint, see above).

## Build facts (cvc5)

cvc5 **1.4.2 builds from source** through `rules_foreign_cc`, avoiding the
release binary's glibc floor. Bazel fetches checksum-pinned cvc5, CaDiCaL,
SymFPU, LibPoly, Kissat and CryptoMiniSat archives before CMake runs; dependency
build actions use local archives and cannot auto-download. GMP is the existing
hermetic `@gmp` module. A hermetic Python 3.12 runtime and pinned pyparsing
supply code generation; `tomllib` is built into that runtime.

The tagged source uses CMake **Production**, with PIC static libraries, Poly,
Kissat and CryptoMiniSat enabled; GPL mode, MPFR, parser, executable, bindings,
docs and solver tests are disabled. IPO is disabled so native object/COMDAT
symbols survive the isolation step. CaDiCaL and Kissat/Kitten symbols are made
private to cvc5, including helper symbols shared with ABC. The Kissat adapter
rebuilds its permanent CNF with query-local assumption units and returns the
complete assumption set as an UNSAT core; it cannot leak assumptions across
checks. Kissat still needs the parent's wall cancellation. The multi-backend BV
solver also marks a backend undecided answer as model-unsound in the SAT context; otherwise
CryptoMiniSat timing out could become a false SAT when no conflict was emitted.
The division/remainder regression tests several caps and rejects that outcome.

`@cvc5` is the stable dependency. `--define=cvc5_prebuilt=1` temporarily
selects the pinned host release (Linux x86_64/arm64, macOS arm64); eager Kissat
is refused there because the stock assumption wrapper aborts. Linux x86_64
source/prebuilt builds have been exercised here; arm64 and macOS require their
own host validation. Static GMP retains its LGPL relink obligation.

## Tests

`bazel test //pass/lec/...`: `cvc5_link_smoke` (link + a `QF_ABV` checkSat),
`query_test` (encode + prove_equal on tiny comb graphs), `lec_cross_test`
(verdicts agree with `lgcheck`), `lec_phase_test` (BMC reset phases),
`lec_mem_test` / `lec_arrfield_test` / `lec_combarray_test` (the array engine on
compiled RTL). The strongest encoder check: emit *both* the SMT model and the
cgen Verilog from the **same** graph and LEC them via `lgcheck` — any
disagreement is an encoder bug caught before it can mask a real design diff.

`cone_abc_test` applies the same idea to the cone bit-blaster, which is the
soundness boundary of `formal.lec.cones` (a proven cone is *subtracted* from the cvc5
obligation): every case — hand-picked identities, the shift/compare/extend
boundaries, and a randomized fuzz over the whole supported op set — asks cvc5 and
abc the same question and fails on any disagreement. Using the SMT solver as the
oracle is the only check that covers the op set without re-deriving the semantics
a second time and getting them wrong the same way twice. `lec_cones_test` pins
the end-to-end contract on an RTL-vs-tech-mapped netlist: cones discharge the
cuts, `cones=false` reaches the same verdict, and a mutated netlist is still
REFUTED with the residue naming the one differing register.

## References

- **cvc5** C++ API (`TermManager`, scoped `Kind`, `mkBitVector`/`mkArraySort`,
  `Solver::checkSat`) · github.com/cvc5/cvc5 (modified BSD-3, `--no-gpl`)
- **LiveHD encoder surface** — `graph/cell.hpp` (`Ntype_op`),
  `graph/node_util.hpp` (`graph_util::*`), `inou/cgen/cgen_verilog.cpp`
  (reference walker / `process_simple_node`), `inou/yosys/lgyosys_tolg.cpp`
  (Flop/Memory/Sub builder), `pass/bitwidth/bitwidth.cpp` (range-derived literal hints)
- **SEC methodology** — van Eijk register correspondence (TCAD'00); Cheng SEC
  (HLDVT'05); ABC `dsec`/`dprove` (FRAIG SAT-sweeping)
