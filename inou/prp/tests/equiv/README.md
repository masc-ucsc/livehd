# `inou/prp/tests/equiv` — equivalence fixtures

Two axes live here, and a design can sit on both:

| axis | files | target |
| --- | --- | --- |
| Pyrope ↔ **HDL** | `foo.prp` + hand-written `foo.v` or `foo.sv` | `prp-equiv-foo` |
| Pyrope ↔ **Pyrope** | `foo.prp` + `foo_1.prp`, `foo_2.prp`, … | `prp-lec-foo_1`, … (`prp-lec-foo` if grouped) |

For the HDL axis, `prp-equiv-foo` lowers the Pyrope to Verilog and proves the
two equivalent with the default `lhd lec` solver and native Slang reader, then
asks a SECOND, independent engine the same question (see [Two engines, one
pair](#two-engines-one-pair)). The golden is written by hand
from the same specification, never generated, so it is an independent statement
of what the design must compute.

## One source pair, one reader matrix

This directory is the canonical location for paired HDL/Pyrope behavior tests.
Give a stem exactly one HDL source: `foo.v` or `foo.sv`, alongside `foo.prp`.
Both Bazel discovery and the harness reject ambiguous `.v`/`.sv` twins.

Shared backend fixtures declare `:reader_matrix: true` in their Pyrope header.
The consolidated legacy fixtures below use this matrix inside their existing
`prp-equiv-*` target. Ordinary language fixtures retain their existing checks;
they do not pay for an additional backend compilation.

| HDL suffix | frontend coverage inside `prp-equiv-foo` |
| --- | --- |
| `.v` | direct `slang`, plus `yosys-slang` → LGraph → Verilog → LEC against the handwritten Pyrope |
| `.sv` | direct `slang` |

The Yosys leg compiles the original HDL, with its original parser constructs;
it does not read Verilog regenerated from Pyrope. The extra leg checks the
reader pipeline with the default SAT optimization setting; the original native
proof continues to run its existing full SAT optimization sweep. The bitfuzz
leg continues to exercise the native implementation while the reader matrix
uses the unmodified HDL/Pyrope sources. Every leg checks the fixture's decided
`proven`/`refuted` expectation; an inconclusive result is reported as such.
Its compile and LEC logs live under the fixture's `yosys-slang/` scratch directory.
Escaped dotted module names retain their source spelling: automatic elaboration
selects them, and the harness resolves their actual graph name from `library.txt`.

The `basic_logic`, `basic_addition`, `basic_shifts`, `basic_wiring`, `basic_state`,
and `inc_after_nb` pairs consolidate 25 former `inou/yosys/tests/*.v` fixtures.
Their HDL retains the original module bodies and parser forms; the Pyrope is
an independent model. `fixtures.bzl` maps the old `yosys_compile-*` and
`slang_compile-*` target names to these shared tests, so requesting an old name
does not duplicate compilation or create another test action. Specialized
backend-only fixtures remain in `inou/yosys/tests`.

Moving syntax-only snippets into the external docs repository is a separate
follow-up. This repository's regression never reads sibling snippet files.

A pair whose `:type:` also carries `simulation` has its own `test` block. When
its stem is on `_EQUIV_SIM` in `inou/prp/BUILD` (matched_filter), that block runs
in its own target, `prp-sim-equiv-foo`, and `prp-equiv-foo` (and its `--bitfuzz`
leg) runs only the equivalence (`--mode equiv`), so no target pays for both
the simulation host build and the proof. (`prp-simeq-*` is a different family:
the differential-simulation testbenches of `README_simeq.md`.)

Imported helpers may live in a same-stem directory, for example
`imported_bool_cast.prp` imports `imported_bool_cast/leaf.prp`. The automatic
equivalence, state-matching, and Verilog round-trip targets stage those helpers;
only top-level `.prp` files are discovered as fixtures.

## Proof budgets

These fixtures reject contradictory decided verdicts, unsupported encodings,
and failed setups. An accepted timeout is inconclusive, never proof; an
expected-refutation case still requires its counterexample. The shared `../lec.py` runner sets
`formal.work_budget` (20 seconds by default for proof gates) and enforces an outer
watchdog at twice that budget, including setup and loading. A `:set:
formal.work_budget=N` override controls both budgets where the harness accepts
`:set:` flags. The Verilog round-trip runner uses `:native_check_timeout: N`
for its emitted-versus-handwritten Pyrope leg and `:verilog_check_timeout: N`
for its original-Verilog leg. Both default to 20 seconds. Budget the legs
together to keep the whole test under its runtime limit; an accepted timeout
is inconclusive, never a proof.

Ordinary Slang/Yosys integration uses the same runner with a five-second
internal budget and ten-second watchdog. Those sanity checks may report an
explicit internal timeout as **inconclusive**, but a mismatch, refusal, failed
setup, or watchdog overrun fails. They do not claim proof on timeout.

## Two engines, one pair

Only `prp-equiv-*` — the Pyrope-generated Verilog against the hand-written
golden — is checked TWICE, by two engines that share no code:

| engine | how it is invoked | reads | verdict |
| --- | --- | --- | --- |
| native (default) | `lhd lec` (`formal.solver=cvc5`) | both sides through Slang into LGraph | must PROVE, or the pair fails |
| `lgyosys` oracle | `inou/yosys/lgcheck` directly | both sides as Verilog TEXT, through `read_verilog -sv` | only a REFUTATION fails the pair |

The oracle exists because a proof engine can fail by *succeeding*: an
obligation quietly dropped, a vacuous miter, a top that resolves to an empty
def, and every pair in this directory still reports PROVEN while checking
nothing. No amount of native-side testing can see that — a second engine can.
So every pair is also handed to yosys `equiv_simple` / `equiv_induct` plus a
bounded miter (`inou/yosys/lgcheck`, called as a subprocess by `prplib.py`'s
`run_yosys_lec`, not through `lhd lec --set formal.solver=lgyosys`: that path
re-runs the native proof and forces the Slang reader, which cannot select an
escaped dotted golden top such as `\trivial_if.fun3`).

The oracle is deliberately ONE-SIDED, because yosys' SAT is the backend LiveHD
is replacing and does not scale past small combinational logic. lgcheck exit 1
— a real counterexample — is the only verdict that fails a pair; an
`inconclusive`, a spent budget, or a read yosys cannot do is printed and
tolerated. It never turns into a claim of proof, and it never substitutes for
the native proof above.

Every other LEC in this repository stays on `lhd lec` with the default cvc5
solver — the Pyrope↔Pyrope groups, `equiv_slang`, the Verilog round trip,
state matching — because it is far faster and it is the engine under test.

Measured over the whole corpus (2026-09-21, 326 pairs, 10s budget): **287
proven by yosys, 29 inconclusive, 1 setup-failed, 0 refuted** — and the
`--bitfuzz` legs land on exactly the same three buckets, which is the
stronger half of the result: there the native check reads BOTH sides through
the fuzzed path, while yosys reads the two Verilog texts and cannot be fooled
symmetrically. A pair yosys cannot decide is usually a memory or a rolled loop;
the one setup failure is `unused_generic`, whose golden spells the clock `clk`
while cgen emits `clock`, so `equiv_make` finds no matching port (the native
engine pairs clocks semantically). Adding the oracle costs about 2s on a pair it
proves and the full budget on one it cannot.

The oracle never runs twice on the same bytes. A pair whose own `:set:` already
asks `lhd lec` for `formal.solver=lgyosys` (lgcheck through yosys' `read_slang`,
and it must agree) skips the separate leg; it trades the leg's `read_verilog`
front end for `read_slang`, still an independent lowering and still strict. A
`--bitfuzz` leg whose emitted netlist is byte-identical to the plain
compile's (proved by redoing the plain compile) skips every lgcheck run:
lgcheck reads only the two Verilog texts, so the plain leg already checked
those exact inputs.

Because a one-sided check is exactly the kind of thing that silently becomes a
no-op, `//inou/prp:prp-yosys-lec-oracle` is the guard on the guard: it drives
`run_yosys_lec` over two hand-written `.v` files and requires that it still
proves an equivalent pair, REFUTES an off-by-one one, and honors the opt-out.

## Bitfuzz coverage

Each `prp-equiv-*` and `prp-lec-*` target runs two legs: the plain run, then
the same fixture again with `--with-bitfuzz`, one target for both so a pair
is not duplicated as a `-bitfuzz` twin target. The second leg enables
`compile.bitfuzz.mode=wires` for explicit compilation
and the source compilations inside `lhd lec`. It strips internal combinational
width/sign annotations after lowering, before cprop. IO, constants, register
and memory outputs, and instance boundaries are preserved. Cprop must preserve
integer semantics without consulting annotations; the ordinary bitwidth pass
recovers them. The fuzz pass does not infer or restore missing annotations.
Both legs run under `bazel test --config=frontend //...` with the same equivalence
expectations. A bitfuzz-leg failure fails the target.

Run one manually with:

```
python3 inou/prp/tests/pyrope_test.py -i inou/prp/tests/equiv/trivial_if.prp --bitfuzz
```

## Header tags

Every tag is a `:name: value` line inside the leading `/* … */` block.

| tag | meaning |
| --- | --- |
| `:type: equiv` | run the LEC pair (`equiv_slang` compares both emitted Verilog sides) |
| `:verilog_top:` | module to compare on the GOLDEN side (default: first module in the `.v`) |
| `:pyrope_top:` | generated module to compare on the Pyrope side |
| `:compile_top:` | optional source top to materialize explicitly during Pyrope compilation, including a defaulted generic among multiple public templates |
| `:set: k=v …` | extra `--set` flags, applied to every mode |
| `:reset_style: async` | elaborate implicit resets as async, so the golden can spell an async `always` |
| `:native_check_timeout: N` | v2prp2v only: positive seconds for the Pyrope LEC leg (default 20); a timeout is inconclusive |
| `:verilog_check_timeout: N` | v2prp2v only: positive seconds for the original-Verilog LEC leg (default 20); a timeout is inconclusive |
| `:expect_instances:` | instance-count assertion — see `../sim/README.md` |
| `:name_match_only:` | accept a STRUCTURAL state pair — see below |
| `:yosys_lec: false` | drop the `lgyosys` oracle for this pair; say WHY in the header prose |
| `:yosys_lec_timeout: N` | the oracle's `LGCHECK_EQUIV_TIMEOUT` in seconds (default 3; the outer wall is 3N) |
| `:equiv_lec_grep: REGEX` / `:equiv_lec_grep_not: REGEX` | must (not) appear in this pair's native `lhd lec` output (repeatable); the base `:lec_grep:` tags belong to the `prp-lec-*` groups below |
| `:equiv_impl_grep: REGEX` / `:equiv_impl_grep_not: REGEX` | must (not) match the Verilog LiveHD emits for the Pyrope side (`impl.v`; Python `re`, MULTILINE; repeatable; the plain leg only, since `-bitfuzz` reshapes wires). For what the output-only LEC and the by-name state pairing cannot see, such as a register's enable (`stage_payload_split`, `fbuf`) |
| `:v2prp_native_expect: refuted` | the `prp-v2prp2v-*` native leg only (handwritten Pyrope as the REFERENCE, the golden's round trip as the implementation) must refute, while the equiv test still proves: a Pyrope twin that refines its golden with power-on contents the golden leaves undefined is the defined side of that leg, and an initialized reference against an uninitialized implementation is REFUTED-cex |
| `:lec_expect: refuted` | a MUTATED pair: the golden deliberately computes something else, so the native `lhd lec` must REFUTE it, the `lgyosys` oracle must not prove it, and the `prp-v2prp2v-*` native leg must refute too (its golden-vs-round-trip leg still proves). A regression guard for a false PROVEN, such as `spec_types_cast_runtime_zext` |

## Pyrope ↔ Pyrope variants (`prp-lec-*`)

Not every claim has a Verilog counterpart. "These two spellings are the same
design", "rolled and unrolled agree", "this refutes in the index domain" are
claims about two PYROPE sources, and they are written as a **group**, wired by
the file NAME alone:

```
foo.prp      the reference
foo_1.prp    a variant — LEC'd against foo.prp
foo_2.prp    another variant, also against foo.prp (never against foo_1)
```

Each variant gets one `prp-lec-<variant>` target: no script, no BUILD edit, so a
new claim about `foo` is one new file. A multi-variant base listed in
`_PRPLEC_GROUPED` (`inou/prp/BUILD`) runs instead as ONE `prp-lec-<base>` target
that LECs every `<base>_<N>.prp` against the base, each with its own header
tags; the log names the failing variant, and a new variant of such a base joins
its group automatically. `foo.prp` keeps its `prp-equiv-foo` /
`prp-statematch-foo` targets if it has a golden `.v` — the axes are independent.

A variant that is **header-only** (tags, no Pyrope code) means *the base source
with MY flags*. That is how a compile-flag differential is written without
duplicating the design; with no flags of its own it becomes the SELF check (one
design elaborated twice, which must reproduce its own structure).

Both sides are handed straight to `lhd lec` when their compile flags agree.
When a variant overrides `:set:`, each side is compiled to its own `lg:` library
first — one `--set` cannot say two things.

| tag | on | meaning |
| --- | --- | --- |
| `:type: lec` | base | marks the group (the target passes `--mode lec` anyway) |
| `:lec_top:` | base | top entity on BOTH sides (default `top`) |
| `:set: k=v …` | both | COMPILE flags for that side; a variant with none inherits the base's |
| `:lec_set: k=v …` | both | extra `--set` for `lhd lec` (base = shared, variant = adds) |
| `:lec_sweep: k=v1,v2` | both | run the pair once per value (repeatable ⇒ cartesian) |
| `:lec_expect: proven\|refuted` | variant | what the run must report (default `proven`) |
| `:lec_grep: REGEX` | both | must appear in the `lhd lec` output (repeatable) |
| `:lec_grep_not: REGEX` | both | must NOT appear (repeatable) |
| `:compile_grep: REGEX` | both | must appear in the IMPL side's own `lhd compile` output, per-pass logs included (repeatable): a claim about how the variant COMPILED (e.g. that an aegraph rule fired: `aegraph-rule not_not .*extracted=[1-9]`), not how it was proven. It forces the per-side pre-compile and adds `lhd.stats=true` to the impl compile so the pass census exists |

`:lec_grep:` is what keeps a fixture honest about HOW it was proven: `loop_roll_mixed_1`
would still say PROVEN if the compact-vs-unrolled normalization stopped working
and CVC5 picked up the slack, so it also demands `0 via solver`.

Run a group by hand (name the base for every variant, or one variant alone):

```
./inou/prp/tests/prplec.py inou/prp/tests/equiv/loop_lec_index.prp
./inou/prp/tests/prplec.py inou/prp/tests/equiv/loop_lec_index_1.prp -v   # full lec output
```

Every failure prints the exact `lhd lec` command line it ran, so reproducing one
outside the harness is a copy-paste.

## State-name correspondence

Proving the pair equivalent says the two designs COMPUTE the same thing. It
says nothing about whether they SPELL their state the same way — and that
spelling is load-bearing: hierarchical LEC pairs boxes by name, VCD diffs and
checkpoints are name-keyed, and a structural pairing degrades to `Unknown` the
moment two flops look alike to the matcher.

So every STATE-BEARING equiv pair has a `prp-statematch-<name>` target, which runs:

```
lhd compile --emit-dir lg:lg1 foo.prp     # ref  — the Pyrope design
lhd compile --emit-dir lg:lg2 foo.v       # impl — the golden
lhd pass semdiff --stats --ref lg:lg1 --impl lg:lg2
```

Every ref-side register and memory in `semdiff[stats]` must find a counterpart,
**BY NAME** unless the fixture sets `:name_match_only: false` to accept a
structural pair. `--stats` measures the hierarchy `lhd lec` compares: an
instance whose definition the other side lacks (a helper module one front end
flattened, a cgen `cgen_memory_*` wrapper) is dissolved into its caller first,
exactly as lec[hier] does (`pass.semdiff.inline_absent`, on under `--stats`),
so its state pairs where the other side holds it -- a wrapped memory pairs
memory-to-memory. A design with no registers and no memories has nothing to
correspond, so it is EXCLUDED from the axis by `_STATEMATCH_COMB` in
`inou/prp/BUILD` rather than run as a silent pass (measured 2026-09-21: 190 of
319 pairs were vacuous this way; 47 more blank ones were added 2026-10-17). A
pair whose claim IS that no state appears stays out of that exclude list so it
keeps running. A state-bearing pair whose name pairing a kept pair already
asserts (the `mem` array fixtures that differ only in `ordering=` / reset /
`initial=` attributes, init constants or store logic) is excluded the same way
by `_STATEMATCH_REDUNDANT`; its `prp-equiv-*` / `prp-v2prp2v-*` targets stay.
A side `lhd compile` will not lower is a
FAILURE, not a skip — the equivalence proof goes through yosys/lgcheck and can
stay green while `lhd compile` refuses the very same file, which is exactly the
hole this check exists to expose. (A refusal that is the WHOLE point of a
fixture belongs in `../errors/`, not here — that is where `latch_rule_a`,
`latch_rule_b` and `reg_clock_from_logic` live.) The old exhaustive-match
false-positive reproducer is now `latch_match_exhaustive`, paired with a
combinational reference; `latch_match_partial` checks that a reachable hold
path still retains its latch.

**There is no header tag for "this one does not match."** A pair whose state
finds no counterpart FAILS, and the known-broken set is carried by the bazel
`fixme` tag (`_STATEMATCH_FIXME` in `inou/prp/BUILD`) — the repo's one
convention for "red, and we know it". `--test_tag_filters=fixme` runs exactly
that set. A per-fixture header tag would have made them green, which is the
silence this check exists to break.

It is a SEPARATE target from `prp-equiv-<name>` on purpose: a pair can be proven
equivalent and still spell its state differently, and folding the two together
would mean `fixme`-ing a live equivalence proof every time the naming is the
only thing wrong.

For a hierarchical Pyrope design with a flat golden, set
`:state_match_flatten: true` together with `:pyrope_top:` and `:verilog_top:`.
The harness flattens both selected tops with `lhd pass color flat` before
matching their state by instance-qualified name. This changes the comparison
scope, not the requirement that every register and memory find a counterpart.
`generic_tuple_register` uses this mode with field-named golden registers;
its separate `lhd/tests:lec_tuple_register_test` retains the packed golden and
checks unbounded equivalence plus behavioral mutations.

### The gap classes

In rough order of how much they are worth fixing:

1. **An unnamed state element on the Pyrope side.** A `pipe` stage flop reaches
   the LGraph with no name at all, so it can never name-pair (`pipe1_pass`,
   `pipe_bare`, `tup_port_pipe` — all three currently pass only because they
   carry `:name_match_only: false`). A real lowering gap.
2. **The golden names the same thing differently.** The `mem_*` family (`t` vs
   `data`), the `latch_*` family (`l` vs `q`), `reg_tuple_reset` (`bank.x` vs
   `bx`). Renaming the golden's signal is the fix; then drop the tag.
3. **Different hierarchy.** The golden puts the state in a submodule the Pyrope
   side keeps flat, or the reverse (`struct_top_port`, `mod_mul_add`,
   `sim_sub_*`). Nothing to pair at the compared top.
4. **Different representation.** `stage[3]` is ONE depth-3 flop against the
   golden's three regs; a ROM written as a `case` has no memory cell at all
   (`mem_rom`, `pipe3_mul`, `mem_whole_*`).

The `lec/` subdirectory extends the numbered-variant convention to standalone
Verilog soundness cases, including expected refutations. `roundtrip/` contains
Pyrope writer fixtures checked against their source. Both, together with the
synthesis corpus in `../abc/`, join `//inou/prp:integration` automatically.
