# State-context optimization

`pass.enableopt` runs once between the first bitwidth and second cprop in the
normal compile pipeline. It owns existing flop/latch hold removal, simplification
of private data under enable conditions, reset/hold recognition, and stateful
mux sharing. It does not run cprop, a private fixed point, or width inference.
Memory-port and clock-edge transformations require separate semantic rules.

A forward sweep computes structural Boolean identities, Boolean producer facts,
and conservative state independence. Shared enable clauses are decoded once.
Private destination data regions use sparse branch facts and rollback; unknown
shared boundaries stop specialization. The remaining dependency query caches
private-region results, and unknown never means absence of feedback. Always-open
latch removal requires a proof that D cannot depend on Q.

The second cprop normalizes new expressions and deletes dead producers; the
second bitwidth re-infers annotations. Initialization, reset polarity/priority,
clock behavior and pipeline depth are preserved. Feedback-to-enable extraction
is restricted to private, single-stage flop regions.

## Optional clock gates

`compile.clock.optional_gates=off` is the default and leaves the data
choice in the graph. With `keep`, `split`, `bits` or `bypass`, the common compile recipe
runs `pass.enableopt.fills` once after the second fold and bitwidth pass.
At that point both Pyrope and Slang can expose a mux at the flop input.

For a whole-word unknown mux arm, these modes connect the other arm
to this flop's D pin. Other users of the mux retain their original value.
Nested choices contribute one condition per mux. A mixed pattern or
zero-extended short unknown is insufficient permission to gate a word.
The check uses the literal before extension. For example, a signed
`0sb?` in an eight-bit word can only select 0 or −1. Only `0b?`
in this example gives eight independent choices.

The same opt-in modes select the known arm for latch data, persistent
memory writes and partial register writes. These choices never create
a clock gate. Each memory write port keeps its address, enable and priority.
Whole-array updates use the full array width. Clockless arrays and
non-storage consumers keep their original expressions.

For a partial write, the pass uses each declared concatenation lane or
static mask window as the destination. It copies the affected wiring
for this storage input and preserves feedback muxes that hold the rest
of the word. A fill must cover the entire lane or window. For example,
an optional low nibble cannot stop a required high-nibble write.
The diagnostic reasons are `latch`, `memory-write` and `partial-word`.

* `bypass` uses the selected data with the existing clock and write enable.
  On a saved LGraph it also removes the optional guard from existing gates,
  retaining the required enable and parent clock.
* `keep` shares a [Clock_cell](../../graph/README.md#clock-gates) across
  compatible positive-edge flops on the same clock. A synchronous reset
  opens the optional gate. Unsupported flop clocks use the bypass behavior.
  Synthesis checks the group size after required-enable factoring and
  bypasses the optional guard below `synth.clock.gate_min_bits`.
* `split` uses the same guard and required controls as `keep`, with a
  separate optional gate for each translated register word. The bits of a
  word stay together. Existing gate groups on a saved graph keep their
  grouping. To prove independent choices, compile the source with `split`
  and compare to the original with `formal.lec.free_bypass=true`. A proof
  that used one shared decision covers only that grouping.
* `bits` separates independent choices inside a translated signed or unsigned register
  of up to 1,024 bits. It slices D and the reset value, preserves the clock
  and enable on every lane and restores the sign of Q for all readers. Each new gate
  gets its own free input in LEC and its own stream in randomized simulation.
  Unsupported initial values and wider registers keep a word
  decision (`reason=unsplit-word`). Imported optional gates stay coupled.
  Check the reported choice count before relying on a bit-level proof.

Use `--emit diagnostics:decisions.jsonl` for the decisions. The
`optional-clock-decision` records give the definition, source register,
width, action and reason, plus the guard mux location when available.
The summary counts created groups, kept words, bypassed words and
unmatched words. A mixed unknown pattern stays on D. The records cover
direct mux arms and the width-preserving slices this pass recognizes.
They count words in each definition before specialization.

During synthesis, `optional-clock-map` reports an explicit group bypass
and each plain optional gate's membership after factoring. It distinguishes
unused gates, groups below `synth.clock.gate_min_bits` and eligible groups.
Unused cells can remain when factoring moved every sink to a replacement.
Gate numbers are local to the graph at that step. A new group carries the
location of its first matched arm. A member's compile record retains its own
location. Inspect the final routed audit for physical gate membership.

Use `-d optional-clock-decision,optional-clock-map` to see decisions on
stderr, or `-d optional-clock` for the traversal trace. The end-to-end test
`bazel test -c opt --config=all //lhd/tests:optional_clock_gate` covers
mode changes in one workdir, native simulation, Verilog round trips
and source and mapped proofs. See [native random bypass](../../sim/README.md#optional-clock-gates)
for per-edge choices and checkpoint replay.

Validation: `bazel test -c dbg //pass/enableopt:enableopt_test
//pass/cprop:cprop_test //pass/lec:query_test` (one command). The tests include
2048-deep private hold chains, shared enable clauses across 1024 registers,
pipeline restrictions, and transition equivalence.

## Offline clock suggestions

Run this explicitly on a Pyrope entry file. Synthesis never runs the
search. Use the same compiler for analysis and for checking a report.

```sh
python3 scripts/clock_suggest.py bank.prp --top top --workdir review
python3 scripts/clock_suggest.py bank.prp --top top --workdir review --check
```

The command prints the report and diff paths. Each analysis has a fresh
run directory with a proposed copy, individual and joint proof commands,
logs and witnesses. The input stays untouched. Review the diff relative
to the source directory. Repeat the analysis on the proposed copy to
check for a second diff. Use `--check` with the original arguments to
detect a changed source, compiler, tool, activity file, diff, proposed
copy or proof result. A freshness check does not reprove the result.

Keep imports under the entry file's directory. The analysis reads the
compiler's unit inventory and checks the source snapshots, including
transitive imports. It recreates the relative paths in each proof directory
and under `suggested/`. The report fingerprints every original and proposed
file. A change to a parent can invalidate an unchanged child's proof.

The `definition` field on each `sub` node in `lhd tool cat` JSONL connects
the instance to its elaborated module. The analysis follows those edges
from the selected top. Register names in induction hints include the
instance path. An input for checking arbitrary data passes through each
named call on that path in the temporary proof sources. For example,
an edit at `top.stage_a.u` gets a new input on the top, the intermediate
module and the leaf. The review diff contains only the proposed write.
The proof covers the whole design, including readers in other modules.
If several occurrences share a definition, each gets its own record and
the definition stays unchanged.

To test individual callers of a shared module, repeat `--prove-occurrence`
with their top-qualified instance names.

```sh
python3 scripts/clock_suggest.py entry.prp --top top --workdir review \
  --prove-occurrence top.left.u --prove-occurrence top.right.u
```

This mode produces an empty diff and an unchanged `suggested/` tree.
In a temporary copy the analysis gives each selected path private
definitions, checks the instance bindings and proves the unedited copy
equivalent to the original. It matches each write back to the original
span. A `proven-occurrence` record gives the proposed write for that
caller only. Applying it to the shared definition could affect other
callers. Selected edits must also pass together. A counterexample gives
`rejected` or `rejected-joint`. A bounded proof alone is inconclusive.
Pass the same occurrence options to `--check` to verify the proof copies,
including sources used for independent data inputs.

For simple writes, the elaborated clock, enable and reset
identify candidate one-bit state on the same domain. The analysis tries
its incoming value as the write condition. In a mixed guard it keeps the
advance condition and proposes a `0b?` arm for invalid cycles. Both
conditions can combine Boolean inputs with `and`, including active-low
inputs and parenthesized alternatives such as
`(from_a or from_b) and !flush`. For a mixed guard, the source and the
elaborated gates must agree on which alternatives belong together.
The analysis preserves the grouping when counting sampled edges.

The proposed write preserves the source expression. It can combine inputs,
registers and decimal literals with parentheses and binary `+`, `-`, `*`,
`&`, `|` and `^` on one line. Calls and control flow are excluded. Feedback
can expose stale data on later cycles, even if all current outputs are
masked. The same whole-design proofs apply to these expressions.

`--compare-data` also tries a required hold on equal data. If supplied,
`--activity FILE.csv` provides input and old register values just before
each rising edge. Use integer values and names relative to the top as
headers, for example `stage_a.u.advance` and `stage_a.u.flush`.
For equal-data comparisons, supply the elaborated D value in the column
named by `data_sample`. This is the input name for a direct connection
or a column such as `stage_a.u.payload.din` for a computed value.
The analysis does not evaluate Pyrope expressions in Python.
Suppressed word edges count opportunities only on advances outside
reset. A mixed guard may already suppress these edges. Missing required
columns produce a null estimate. This estimate ignores mapping, gate
sharing and clock tree costs.

The command checks each edit against the original and repeats that
comparison with all earlier accepted edits. It requires unbounded
equivalence of all outputs after reset with translation off, bypassed
and kept. A fill also requires a proof with independent bypass choices
and a separate comparison with an arbitrary new input word per edit on
each edge. When several words share a guard, the kept implementation
can share a gate. The free-bypass proof uses split gates and checks
that the number of choices equals the number of proposed fills.
A state guard is an induction hint. No output is hidden. Proofs must
report zero trusted definitions and zero ignored memories.
Bounded, failed and inconclusive attempts produce no corresponding edit.

The analysis handles unambiguous scalar or integer registers with simple
assignments and direct positive clock and reset inputs. To check arbitrary
data across a module boundary it needs a named call such as
`const u = store(...)`.
Use `--generated` for generated source without a recognizable header.
Ambiguous bindings, generated modules and pre-existing unknown arms
can produce occurrence-bound records for review only. Unsupported source
shapes may yield no candidate.
