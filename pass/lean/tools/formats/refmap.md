# The `.refmap` format: refinement maps and spec facts

A `.refmap` file says how an implementation certificate refines a spec certificate with
stuttering. `proof/sym_refmap.lean` reads it in two modes:

```bash
sym_refmap refmap    <file.refmap> [jobs:<n>] [runs:<n>] [sf:<n>] [wf:<n>] [init:reset|reset_zero] [emit:[f1:|f2:]<file>] [cache] [solver:<cadical>] [work:<dir>]
                     [lit] [litI:<module>=<constant>] [litS:<module>=<constant>]       (with emit:f1: only)
sym_refmap specfacts <file.refmap> [moore] [jobs:<n>] [sf:<n>] [wf:<n>] [emit:[f1:|f2:]<file>] [cache] [solver:<cadical>] [work:<dir>]
                     [lit] [litS:<module>=<constant>]                                  (with emit:f1: only)
sym_refmap moore     <cert> held:<input>,... out:<output>,...|all [emit:f1:<file> [lit] [litI:<module>=<constant>]]
sym_refmap prodref   <file.prodref> [jobs:<n>] [sf:<n>] [wf:<n>] [sim:fp|ir|vc] [emit:f1:<file> [lit]] [cache] [solver:<cadical>] [work:<dir>]
```

`prodref` reads a `.prodref` file, not a `.refmap` file: see "The product check" at the end.

## The model

The **spec** is a certificate stepped once per **event**. Each event is on one **channel**. A
channel is a set of constant spec inputs that select it, the spec inputs that take its response
words, the spec output that says whether it is allowed, and the spec outputs it presents (its
observed words).

The **map** (`alpha`) gives the spec's state at every implementation cycle: spec flop `k` is
implementation output `alpha[k]`, normalized to its width. The implementation needs observer
outputs for this; `scripts/sym_observe.py` adds them to a copy of the RTL.

A **slot** is an implementation event. It names its channel, the formula over real ports that
fires it, the ports its response words come from, and the words it must present. Slots fire in
file order within a cycle, so one cycle can hold several events (several commits; a bus
handshake and a commit report).

Per cycle `n` from `reset` on, the check proves:
- **allow**: each slot that fires is allowed in the spec state reached so far in the cycle;
- **obs**: it presents the spec's observed words;
- **comm**: the spec run over the fired slots ends in the map's state at `n+1`. A cycle in
  which no slot fires is a stutter: the map must not move.
- **active**: the `active` output keeps holding.
- **rank** (per ranked channel that is allowed in the map's state and gets no event in the
  cycle):
  - `rankLe`: the rank does not rise;
  - `rankLt`: it falls on a helpful cycle (the selector is 0, internal work, or the requirement
    it names fires);
  - `rankSel`: when it stays, the selector stays and its requirement is enabled.

The **base** proves that `active` and the `init` constraints hold at cycle `reset`. Its start, and
the invariant's base's, is one of three:

| option | the start | the verdict |
|---|---|---|
| none | the all-zero state | `RefMapChecked` / `RefMapCheckedOn` from it |
| `init:reset` | the power-on state: every flop with a reset pin at its reset value, every flop without one free (any value) | `RefMapCheckedOnS ... s0 free`: every such start |
| `init:reset_zero` | one power-on state (`initStateOf`): every flop at the certificate's reset value, a flop without a reset pin at its initial value or 0 | `RefMapChecked` / `RefMapCheckedOn` from it |

`init:reset` is what a hardware claim needs: silicon gives a flop without a reset any value at
power-on. `init:reset_zero` is for checks that compare with a simulation, which starts from one
state (`cert_trace`'s and `cert_run`'s `init:reset` is this state). The spelling `init:reset_free`
is refused (exit 2) and names `init:reset`. On a design whose flops all have a reset pin the two
options start from the same state, and the theorem files differ only in their form.

With `init:reset_zero` the theorem file defines `s0` as `initStateOf DI`, and the verdict covers
the runs from it: a design whose flops do not all reset to 0 starts where the hardware does after
a reset, if its flops without a reset happen to hold their certificate values.

With `init:reset` the flops without a reset pin (a memory word, a datapath register) are free
at the start: every other flop is at its reset value, and those hold any value, as after power-on or
after a reset cycle that leaves them as they were. The invariant's base and the map's base start
from a template state (`Sym.startT s0 free`: the flops outside `free` are `s0`'s constants, the flops
in `free` variables), so their obligations hold for every such start (`runConjTOfS`,
`runRefMapOfS`); the step obligations are the same as with one start. A map whose `init` line gives
such a flop's spec register a constant then fails its base, and an invariant that fixes such a flop
fails its base (`COUNTEREXAMPLE (invariant base)`). The template has no memory constants, so these
base obligations also leave every memory word free: a map or an invariant that needs a memory's
power-on words fails its base with `init:reset` (the check is sound, not complete, there), and
`init:reset_zero` gives the memories their images. The verdict covers every start `s0'` that agrees
with `s0` outside `free` and has its shape (`Sym.StartIn s0 free s0'`): `RefMapCheckedOnS.passes`
gives `RefMapPasses` for each, the same statement a verdict from one start gives, so every theorem
about verdicts applies. `Check.ResetAll` relates it to a reset in the middle of a run:
`resetFreeB` (every flop outside `free` resets asynchronously, active low, on one input; decided)
and `reset_next_startIn` (after a reset cycle the state is such a start). The implementation's **invariant** (`inv`) is proved first, by the
conjunctive checker. Every step obligation assumes it at cycle `n`.

The **spec facts** are checked once per spec, independently of any implementation:
- **moore**: per channel, the allow output and the observed words do not depend on the
  response;
- **persist**, **outC**, **comm**: per pair of channels both allowed in a state, each event
  leaves the other allowed and its words unchanged, and the two orders reach the same state.

With the facts, each channel's stream is a function of the environment's answers (Kahn
determinism). Two implementations that refine one spec show the same streams.

`specfacts ... moore` is the **Moore-only mode**, for a spec that is not confluent by nature (a
memory: a write and a read of one word, in either order, reach different states): it checks
`moore` per channel and `persist` per ordered pair only (`runSpecFactsMOf`, `SpecFactsMOK`). That
is enough for a run's refinement (`execOf_refines_m`, `execR_refines_m`), for progress
(`refmap_progress_m_any`, from `Theory.channel_progress_p`) and for wired products
(`refmap_wireN`), not for `refmap_compose` (two implementations of one spec). Its F1 statement is
`Check.SpecFactsMChecked` (`SpecFactsMCheckedOn` on ir or vc).

`moore` is the **per-output Moore check** (`Check.isMooreOut`): each named output is the same for
any two input vectors that agree on the held inputs. With `held:rst_ni`, a flop with an
asynchronous reset on `rst_ni` is a register (`Compiler.Moore.isMoore` taints it, so no design whose
flops all reset asynchronously passes that check). No solver. Results: `MOORE OUTPUTS PROVED` (exit
0), `NOT MOORE: [outputs]` (exit 1). `emit:f1:` states `checked : MooreOutChecked DI held outs`;
`Check.refOut_moore` reads it on a run: such an output at cycle `n` is a function of the state at
`n` and the held inputs at `n`.

## Directives

One directive per line; `#` starts a comment. Names are those of the certificates'
`_io.json` sidecars. Paths are relative to the `.refmap` file.

| directive | meaning |
|---|---|
| `impl <cert>` | the implementation certificate (not read by `specfacts`) |
| `spec <cert>` | the spec certificate (memory-free) |
| `inv <file>` | the implementation's invariant, in the `sym_verify conj:` format; none means no invariant |
| `asm [!]<output>` | a cycle assumption on an implementation output |
| `in <input>=<value>` | a cycle assumption on an implementation input (repeatable) |
| `reset <n>` | the first refined cycle (default 1) |
| `active [!]<output>` | an implementation output that holds from `reset` on (checked) |
| `alpha <spec-reg> <output>` | the map for spec register `<spec-reg>` (every spec register needs one; `specfacts` reads none) |
| `init <spec-reg> <int>\|out0:<output>\|free` | the map's value at `reset`: a constant, implementation output `<output>` at cycle 0, or unconstrained (default) |
| `chan <name> allow:[!]<spec-out> [sel:<spec-in>=<v>,...] [resp:<spec-in>,...] [obs:<spec-out>,...] [rank:<rank-out>/<sel-out>]` | a channel. `rank` names implementation outputs: the rank, and the selector (0: internal work; `j+1`: waiting on requirement `j`) |
| `slot <chan> <bool> [resp:<port>,...] [obs:<word>,...]` | a slot, fired by `<bool>`; named `<chan>#<index>` in reports |
| `req <name> en:<bool> fires:<bool>` | an environment requirement, in file order (`j`): enabled, and its helpful action |
| `group <spec-reg>,<spec-reg>,...` | spec registers checked in one comm obligation; every other register is checked alone |
| `split <conjunct>` | a `oneof` conjunct of the invariant to split every step obligation on |
| `asm_port <formula>` | the causal part: what the `asm` output means over ports (at every cycle the `asm` output equals the formula; with no `asm` line, the formula is checked to be true) |
| `guar <formula>` | the causal part: a guarantee over ports, at every cycle (repeatable) |

A `<bool>` has no spaces: `!`, `&`, `\|`, parentheses; atoms `<port>` (nonzero), `<port>==<n>`,
`1`, `0`. A `<port>` is `out:<name>` (cycle `n`), `out:<name>@next` (cycle `n+1`) or
`in:<name>` (cycle `n`).

A `<word>` is `<port>`, or a slice `<port>[lo:len]`, optionally guarded: `<word>?<port>.<bit>`
reads 0 unless that bit is set.

### The causal part: assumptions and guarantees over ports

`asm_port` and `guar` take a `<formula>` (no spaces) over the ports of a cycle and of the cycle
before: `!`, `&`, `|`, parentheses; atoms `<p>` (nonzero), `<p>==<n>`, `<p>==<p>` (two ports
equal by value), `1`, `0`; a `<p>` is `in:<name>`, `out:<name>`, `in:<name>@prev` or
`out:<name>@prev`. At cycle 0 a `@prev` read reads the cycle itself, so a handshake rule
(`!(in:v@prev&!in:rdy@prev)|(in:v&in:x==in:x@prev)`: valid held until ready, payload stable)
holds there. A map with a causal part refines from cycle 0 (`reset 0`; otherwise REFUSED).

The check adds two targets per case: `asm_port` (the `asm` output at `n+1` equals the formula over
the ports of `n+1` and `n`) and `guar#k` per guarantee (the formula holds at `n+1`). Unlike every
other target, they assume the `asm` output at cycle `n` only, and at `n+1` only the `in` constants.
The base checks both at cycle 0 from the `in` constants alone. So (`runRefMapOf_sound_c`,
`RefMapFactsC`; `Check.RefMapCausal`):
- `good_of_port`: when the `in` constants and the formula of `asm_port` hold at every cycle,
  every cycle meets the map's assumptions; the assumption is then a statement about ports;
- `guar_causal`: at cycle `n`, every guarantee holds when the `in` constants held up to `n` and the
  `asm_port` formula before `n`: the "assume up to cycle n-1" form circular assume-guarantee needs
  (`Theory.ag_inductionN`).

A neighbour's guarantee discharges an assumption through the wiring: `Kit.PF.bit_ren` reads a
formula over one design's ports as the renamed formula over the other's (one design's input is the
other's output).

### Lines read only by the judge and the product search

`refmap` and `specfacts` ignore these. `sym_refmap judge` (one concrete run: does ANY stuttering
alignment of the spec match the implementation?) and `scripts/mk_product.py` (the product model
for a bounded search) read them, with `impl`, `spec`, the one `chan`, the one `slot` and `asm`.
They need no `alpha`, `init`, `group` or `inv`.
Both read the `chan` and `slot` lines with the grammar above, the judge with the parser `refmap`
uses (`HDLProof/Kit/RefMapFile.lean`); `mk_product.py --dump` prints how the product reads a file
and `tests/refmap_contract_dump.lean` how the judge does, and `tests/judge_selftest.sh` checks that
the two agree on its contracts.

Both give the chan's `sel:` and `allow:` one meaning. An event of D0 (a step of the judge's
alignment, a firing slot of the product) takes the spec input vector of the refinement (`specIn`):
each `resp:` input its response word, each `sel:` input its constant cut to the input's width (a
`resp:` input keeps its word; the first `sel:` of an input counts), every other input 0. The event
must be allowed: the `allow:` output, read on D0 with those inputs, is nonzero (zero for
`allow:!<out>`). The judge drops a candidate whose step is not allowed (`D0 does not allow the
event`); the product wires the constants to D0's inputs and makes `ok` fail in a step where the
slot fires and D0 does not allow it.

| directive | meaning |
|---|---|
| `xfer <bool>` | an implementation transfer (repeatable): the spec may not hold (stutter) in a step where one is true |
| `maxstall <n>` | at most `n` holds in a row, in steps (default 0: lockstep) |
| `period <P> [<k>]` | random runs only: inputs change only at steps `t` with `t % P = k` (default `k` = 1 when `P` > 1: the real clock's input timing on a `single_edge` certificate with P slots); the product adds the same rule for P = 2 to `env_ok` |
| `drive <input> <v0> <n> <v1>` | random runs only: the input is `v0` before step `n` and `v1` from step `n` on (a schedule `asm` requires, e.g. a reset) |

An output channel the change delays without a ready is read late: `out:<name>@next` in the slot's
`obs`, for its valid and every word it guards, and in the `xfer` lines that read its valid
(`xfer out:<valid>@next`). The judge warns about a word whose payload and guard are read at
different cycles, and about an `xfer` that reads an output at a cycle the slot never observes it
at. The product search reads `@next` too, with `period 1`: it runs D0 one step behind D1, so its
counterexample at cycle m is the judge's step m-1 (the TSV has rows 0..m). With `period 2` it
refuses `@next`; read the channel late through delay registers in D0's observers there.

The judge's results: `NO MATCH at step n` (no alignment exists on the run UNDER THIS CONTRACT: the
report lists every last candidate and why it fails), `MATCH FOUND` (and, if the slot's own stall
choice fails on the run, the step where it does: STALL CHOICE WRONG), `ENVIRONMENT VIOLATED` (no
random vector kept `asm` at a step). A NO MATCH is not by itself a bug: a contract that reads a
delayed channel in the same cycle, or allows fewer holds than the change adds, rejects a right
implementation too. Each NO MATCH comes with the run's inputs as a trace, whether the run kept
`asm`, the failing channels as transactions (D0's words, and D1's transactions on the channel
around the step), and a `CLASS:` hint from re-reading the same run under relaxed contracts:
`DELAY?` (the channel read later removes it), `STUTTER?` (a larger `maxstall`, or one `xfer`
left out, removes it) or `VALUE DIFFERENCE` (none does); on a trace the relaxed contracts read
on past its end, over random inputs that keep `asm`. A delay or a wait counts only if the
change adds it, which the RTL decides. Random runs keep `asm` (a vector that breaks it is drawn
again, `tries:`), and the transactions searched are counted per channel: a MATCH FOUND on runs
with no transaction on a channel says nothing about that channel.

Controls, `sym_refmap judge <file.refmap> <runs> control:pos|neg [delay:<out>=<k>,...]
[flip:<out>@<valid>,...]`: the same contract with D0 run as the implementation (by the spec
certificate's port names; the slot fires always). `pos`: D0 with each `delay:` output passed
through `k` registers (the delays the change adds, from the RTL) must MATCH on every run; a NO
MATCH means the contract is stricter than the change allows. `neg`: D0 with one output bit
flipped at a time (`flip:` bit 0 of `<out>` while `<valid>` is 1; by default bit `lo` of every
observed word, every cycle) must NO MATCH; a flip made but never seen is a word the contract
does not compare. A channel with no transaction on the positive control's random runs fails
the controls (on a trace, the counts are reported only). Neither needs a separate certificate.

## Example

```
impl alt_lean/alt.dcert
spec two_lean/two.dcert
reset 0
alpha ra ra_o
alpha rb rb_o
init ra 0
init rb 0
chan a sel:sel=0 resp:x obs:ra_o allow:ok rank:rk_a/sl
chan b sel:sel=1 resp:x obs:rb_o allow:ok rank:rk_b/sl
slot a out:ph_o resp:in:x obs:out:ra_o
slot b !out:ph_o resp:in:x obs:out:rb_o
```

`tests/refmap_selftest.sh` builds this and the other fixtures, including the failing ones.

## Results

| result | exit | meaning |
|---|---|---|
| `REFINEMENT PROVED` | 0 | `runRefMapOf` accepted the proofs: `runRefMapOf_sound` gives `RefMapFacts` on every run |
| `SPEC FACTS PROVED` | 0 | `runSpecFactsOf` accepted the proofs: `runSpecFactsOf_sound` gives `SpecFactsOK` |
| `NOT INDUCTIVE (invariant)` | 1 | an invariant conjunct is not preserved; fix `inv` (see `sym_verify conj:`) |
| `COUNTEREXAMPLE (invariant base)` | 1 | an invariant conjunct fails from the initial state |
| `NOT A REFINEMENT (step): [targets]` | 1 | the named targets have a counterexample from an invariant state |
| `COUNTEREXAMPLE (base)` | 1 | `active` or `init` fails at `reset` |
| `SPEC FACTS FAIL: [targets]` | 1 | the spec is not Moore, or two channels do not commute |
| `MOORE OUTPUTS PROVED` | 0 | (`moore`) `isMooreOut` holds: `isMooreOut_sound` |
| `NOT MOORE: [outputs]` | 1 | (`moore`) the named outputs read a free input in the same step |
| `REFUSED (...)` | 4 | a side condition or the specialization failed (the invariant's too) |
| `SOLVER FAILED (...)` | 5 | the solver gave no answer, in any phase (the invariant's too) |
| `CHECK REJECTED` | 6 | the verified checker did not accept the solver's proofs |

A step counterexample is written to `<work>/cti_<target>.txt`. It lists the slots that fired,
the nonzero inputs of both cycles, the spec registers on which the spec after the cycle
differs from the map at `n+1`, the map at `n`, and the implementation's registers at `n`. A
target name longer than 120 characters (a group lists its registers) is cut to its first 80,
followed by `__target<index>`.
`<work>/refmap_table.tsv` (`specfacts_table.tsv`) has clauses and solver time per obligation.

`cache` reuses an LRAT proof already in `<work>` when the obligation's CNF there is
byte-identical, without running the solver. The verified check re-checks every proof
either way, so the cache saves solver time only. A satisfiable or failed obligation leaves no
LRAT file (the solver writes one on any answer), so a counterexample is found again. Use it to
emit a verdict file from a round that has already solved everything.

## Theorem files

`emit:` writes a Lean file stating the verdict on the routes the run used (with `init:reset`
always the route form `Check.RefMapCheckedOnS <impl route> <spec route> DI DS spec s0 free`, the
check `runRefMapOnS`; the file defines `free`, the flops without a reset):
- **fp on both designs:** `Check.RefMapChecked sf wf sf wf DI DS spec s0`
  (`Check.SpecFactsChecked sf wf DS spec`), the check `runRefMapF` (`runSpecFactsF`) on the
  fused route. `emit:` with no `sim:` runs on fp.
- **ir or vc, or two routes:** `Check.RefMapCheckedOn <impl route> <spec route> DI DS spec s0`
  (`Check.SpecFactsCheckedOn <route> DS spec`), the check `runRefMapOn` (`runSpecFactsOn`).
  A route is `.ir`, `.vc` or `(.fp sf wf)` (`Sym.Sim`). `sim:vc` gives
  `RefMapCheckedOn .vc .vc ...`; `simI:vc simS:fp` gives `RefMapCheckedOn .vc (.fp sf wf) ...`.

The closed check on each route builds the symbolic step it proves sound (`Sym.Sim.stepper`,
`Sym.Sim.stepper_sound`): fp specializes the memory interpreter (`MemResidual.of_projF`), ir
walks the certificate's nodes (`irStepper_sound`), vc compiles it with the verified compiler
(`compileDesign`, `vcStepper_sound`). The certificates are included as text (`include_str`,
paths relative to the file) through `Check.certOf`, so two files that include the same spec
text name the same spec certificate.

- `emit:f2:<file>` embeds the proofs and proves the statement by `native_decide`: the axioms
  are the standard ones plus one `native_decide` axiom. The kernel cannot decide the verdict
  (`decide +kernel`): the checker bit-blasts each obligation through Std's AIG, whose cache is a
  `Std.HashMap` keyed by `Decl` with a derived `Hashable`, and the kernel cannot reduce
  `mixHash` (an `opaque`), so a cache lookup gets stuck (Lean's `bv_decide` is native for the
  same reason). The proofs of a real design are also gigabytes.
- `emit:f1:<file>` states it as one named axiom `checked`. The axiom's docstring records the
  routes and the SHA-256 of the certificates and of the proofs. Use this for proofs too large
  to embed.

### F1 files on Lean literals (`lit`)

By default a theorem file defines each design as `CertIO.certOf` of the certificate's text, and
proves `CertIO.certReads` of the text by `native_decide` (`cert<I|S>_reads`): `certOf` gives the
empty design for a text it refuses, and the guard rules that out. Decoding a real certificate's
text in the kernel is out of reach (the kernel runs out of memory on the codec), so a kernel-only
proof cannot use that guard, and a theorem about the design has to name the Lean literal that lhd
writes beside each certificate (`<name>_Lgraph.lean`, `def <name>_designCert : DesignCert`).

`emit:f1:<file> lit` (opt-in; without it the file is as above) writes the F1 file on the
literals:
- it imports each certificate's literal module and defines `DI`/`DS` as its constant: by default
  module `<name>_Lgraph` and constant `<name>_designCert` for the certificate `<dir>/<name>.dcert`,
  whose `<dir>/<name>_Lgraph.lean` must define it; `litI:<module>=<constant>` and
  `litS:<module>=<constant>` name others (a copy of the literal under another name, for two
  designs with the same top name in one build);
- the certificate file is still included as text (`certI`, `certS`), and two `#guard`s tie the
  literal to it when the file is compiled:
  `#guard Compiler.CertIO.renderCert DI == certI.toUTF8` (the literal renders to the file, byte for
  byte; by `CertIO.renderCert_injective`, equal renderings are the same certificate), and
  `#guard Compiler.Ckpt.designHash DI == <n>`, the design hash (fnv1a64 of the DCERT4 rendering)
  of the certificate the run checked, also in the docstring (`literal I: ...`). The second catches
  a certificate file and literal replaced together after the check;
- a `#guard` adds no declaration: `checked` depends on the standard axioms and itself only (no
  `native_decide` anywhere in the file), and a literal of another design fails the build
  (`did not evaluate to true`).

The run checks before it starts that every literal module named by default exists and defines
its constant, and after admitting each certificate that the file is the DCERT4 rendering of what
it describes (`renderCert`); either failure exits 2. `lit` with `emit:f2:` or without `emit:`, and
`litI:` with `specfacts`, exit 2.

The literal module must be on the build's search path under the module name, and compiled (a
`#guard` evaluates the constant). lhd's file is such a module, but it imports
`Compiler.CompileDesign` (Mathlib, `lake env`) and holds the compiler's theorems, whose
checks run over the whole design while the file builds (measured with `native_decide`, before
they became kernel decisions: a 1,397-node spec's file built in 34 s, most of it the Mathlib
import; a 54k-node core's was still building after 71 min).
`pass/lean/Exporter/DesignCert/scripts/cert_module.py <Top>_Lgraph.lean <out.lean>` writes its
certificate half: lhd's definition byte for byte (cut where `cert_cut.py` cuts), the import
redirected to `Compiler.CertIOCodec` (it builds against `formal/lean/.olean-dev`), and
`set_option compiler.extract_closed false` before it, since the code generator's closed-term
extraction is quadratic on a large array literal. That core's half builds in about 4 min and
6.3 GB. `--rename <constant>=<new>` and `--namespace <ns>` give the copy another name (for
`litI:`/`litS:`). The guards check the result, whatever writes it. The self-test builds its
fixtures this way (`tests/refmap_selftest.sh`, `thm/L1*.lean`, with two negative controls).

`Check.RefMapRef` turns such statements into theorems over `interpretDesign`'s outputs
(`refOut`). Every statement gives the route-free `Check.RefMapPasses` /
`Check.SpecFactsPass` (`checked.passes`), and the theorems take those, so verdicts from
different routes and in different forms compose:
- `refmap_compose_any`: two maps of one spec, the spec's facts, the same start and one
  environment `E` give equal streams on every channel;
- `start_any`: their starts agree when their `init` lines do (`InitAgree`);
- `refmap_progress_any`: under justice, every allowed ranked channel gets an event.
- `refmap_compose_exec_any` (`Check.RefMapExec`): one map, the spec's facts, and an executable
  model's run of the same spec (`Theory.Exec`, its refinement proved about the model on the
  spec's own map) from the same start, both answered by one `E`, give equal streams on every
  channel (`refmap_compose_exec_ref` for the fp form).

`refmap_compose_ref`, `start_ref` and `refmap_progress_ref` are the same theorems for the fp
form, taken directly. The selftest's `thm/Compose.lean` (fp) and `thm/ComposeAny.lean` (vc,
vc with an fp spec, ir; and the fp form mixed with the route form) are complete examples.

## Wired products: what a leaf verdict must provide

`Check.refmap_wire1` (`HDLProof/Check/RefMapWire.lean`) composes two verdicts whose designs are wired
by one channel into a refinement of the wired product of their specs (`Theory.Spec.wire`). It fixes
what each leaf's `.refmap` must say about the wire:
- **wire names in slots:** the producer's slot and the consumer's slot of the wire name the same
  handshake (one design's `out:<valid>` is the other's `in:<valid>`, and back for ready), and the
  consumer's `resp:` words are the producer's `obs:` words, in order and of the same widths;
- **slot order within a cycle:** each design keeps its own order; the product runs the producer's
  slots before the wire, the consumer's slots before the wire, the wire, then the rest of each. With
  several wires both designs must list the wire slots in the same relative order (not covered by
  `refmap_wire1`, which has one wire);
- **assumptions:** each design's `asm`/`in` lines are discharged by its neighbour's guarantees:
  an `active` line of the neighbour's map (`active_all`), carried through the wiring to an `in`
  constant (`asmBit_inConst`), or in general `goodR_of_ag` (`Theory.ag_induction`), which needs each
  guarantee at cycle `n` from the assumptions before `n` only (Moore boundaries: registered outputs).
`tests/refmap_wire_test.sh` is the worked example.

`Check.refmap_wireN` (`HDLProof/Check/RefMapWireN.lean`) is the general form: N checked designs
(`LeafR`) wired by several channels, in both directions, refine `Theory.Spec.prodN` of their
specs. A **schedule** lists every slot of every design once per cycle, in each design's own order
(`Covers`), each slot alone (`solo i s`) or as one end of a wire (`wire i s j t f`: design `i`'s slot
`s` and design `j`'s slot `t` are one handshake, and design `j`'s response words are `f` of design
`i`'s observed words and response words, so a word the producer receives, such as a free read
value, can pass through). Product channel `k` is schedule entry `k`. The hypotheses are what
wiring the ports gives: each wire's two slots fire together and the consumer's `resp:` words are
`f` of the producer's `obs:`/`resp:` words. The spec facts may be the Moore-only ones. The
assumptions are discharged with the causal part (`guar_causal`, `good_of_port`,
`Theory.ag_inductionN`).

## The product check (`prodref`): a wired product of spec certificates refines an end spec

`Check.refmap_wireN` turns N leaf verdicts into a refinement of `Theory.Spec.prodN` of their spec
certificates (the product). `sym_refmap prodref` checks, once, that the product refines one more
spec certificate, the **end spec** E (`Check.ProdRef`). The system theorem then follows by vertical
composition: the product run refines E through the map (`Check.prodRef_exec`,
`Theory.Exec.mapG_refines`), and its visible events are a hidden trace of E
(`Theory.Exec.mapG_htrace`: E's internal events, such as a write's commit, hidden).

The map from the product's state to E's state is a **glue** certificate: a combinational design (no
flops, no memories) whose inputs are the components' flops, component by component, each in its
certificate's flop order (lhd sorts a design's inputs by name, so name them for that order). Its
outputs give E's flops (`alpha`) and one invariant bit (`inv`). Each product event maps to a list of
E events (`dec`); none is a stutter of E.

The check builds, per product channel, one symbolic step from a FREE product state (every
component's flops free, of the declared widths) with free response words. It assumes the glue's
invariant bit, the channel's allow bit (both ends of a wire) and the response bounds (`rok`). It
asks the solver to refute:
- `pres`: the invariant bit fails after the event;
- `allow #m`: E's m-th event is not allowed in E's state reached so far;
- `obs #m`: E's m-th event does not present its declared words;
- `comm g`: E's flops in group g, after E's events, differ from the map's after the event.

The **base** asks that, from any product state whose components meet their `init` constants, the
invariant holds and the map's state meets E's `init` constants.

`runProdRefOf_sound`: if the check passes, `ProdRefFacts` hold, and
`ProdRefFacts.toRef : Theory.SpecRefinesOG (prodSpec DSs ps) (specOf DE ps.E.rm) (P1Of DG ps) (GOf ps)`
(`Theory.Hide`): a refinement with outputs, guarded. The guard `GOf ps` admits the events whose
response words keep their `rok` bounds: an environment assumption about the answers (the masters
use mapped addresses only), never about the state. `prodRef_exec` needs every event of the run
admitted (`Exec.Admitted`). The product's channels of a wired system are `schedEnts L sched`
(`schedPD_eq`), so `refmap_wireN`'s conclusion is a run of `prodSpec`.

### Directives

| directive | meaning |
|---|---|
| `comp <name> <file> [init:<file>]` | component i (in file order): the `spec` and `chan` lines of `<file>` (a `.specfacts` or `.refmap` file; its other lines are ignored), and the constant `init <register> <value>` lines of the init file (default `<file>`); the leaf's `.refmap` is the natural init file |
| `end <name> <file> [init:<file>]` | the end spec, read the same way |
| `glue <cert>` | the glue certificate |
| `alpha <E-register> <glue-output>` | the map, one line per E register |
| `inv [!]<glue-output>` | the glue's invariant bit |
| `group <E-reg>,<E-reg>,...` | E registers checked in one `comm` obligation; every other register alone |
| `pchan <name> <comp>.<chan>` | a product channel: a component's channel alone |
| `pchan <name> <comp>.<chan> > <comp>.<chan> <src>,...` | a wire: the producer's channel, then the consumer's, whose response words are the sources, in order |
| `dec <pchan> <E-chan> [resp:<src>,...] [obs:<src>,...]` | one E event of a product event, in order: E's channel, its response words, and the words it must present |
| `rok <pchan> <j> <b>` | the guard: the product channel's response word `j` is below `b` (repeatable) |

A source `<src>` reads the product event's words as `Check.wireF` does: `o<k>` the producer's
presented word k, `r<k>` its response word k, `g<g>.<a>.<b>` presented word a when presented word g
is nonzero, else response word b (read data compared only on a watched word, passed on whole). A
`dec`'s `obs:` sources are `o<k>` only: E presents what the product presents. Product channel k is the
k-th `pchan` line; a wired system's product channels must be its schedule's (`schedEnts`), in order.

### Results

| result | exit | meaning |
|---|---|---|
| `PRODUCT REFINEMENT PROVED` | 0 | `runProdRefOn` accepted the proofs: `runProdRefOf_sound` |
| `NOT A REFINEMENT (step): [<pchan> \| <target>]` | 1 | the named targets have a counterexample from an invariant state |
| `COUNTEREXAMPLE (base)` | 1 | the invariant or E's `init` fails from the components' `init` |
| `REFUSED (...)` | 4 | a side condition (shapes, the glue combinational with inputs below the components' flop count, wires between different components, a `dec`'s `obs:` reading a response word) or a run failed (a word that does not resolve, a width that differs) |
| `SOLVER FAILED (...)` | 5 | the solver gave no answer |
| `CHECK REJECTED` | 6 | the verified checker did not accept the solver's proofs |

A step counterexample is written to `<work>/cti_<pchan>_<target>.txt`: the response words, the
invariant after the event, the E registers on which E after its events differs from the map after
the event, the map before the event (the glue run concretely), and the nonzero product state. The
base's is `<work>/cti_base.txt`. `<work>/prodref_table.tsv` has clauses and solver time per
obligation. `emit:f1:<file>` (with `lit` as for `refmap`, every certificate's literal beside it)
states `checked : ProdRefCheckedOn <route> DSs DE DG ps`; `checked.passes : ProdRefPasses` feeds
`ProdRefPasses.toRef` and `prodRef_exec`. `tests/prodref_selftest.sh` is the worked example, with a
wrong wiring, a wrong end spec, a wrong `init`, a missing guard and a lying solver.

## The spec link (`speclink`): a spec model written by hand is the spec certificate

Every verdict about a spec certificate DS speaks of `Check.specOf DS sp`, the channel spec the
certificate denotes. It is defined through the certificate's semantics (`noncomputable`), so no
property of it can be read off by evaluation. `sym_refmap speclink` ties it to a model written by
hand in Lean, `Check.SpecModel` (`Check.SpecLink`):

- `regs`: the registers, `(name, width)`, in the certificate's flop order (its `_io.json` flop
  ordinals: lhd sorts them by name);
- `chans`: per channel of the table, in its order: `name`, `rws` (the response words' widths, which
  must be the table's), `allow` (nonzero: allowed), `out` (the presented words, one per `obs:`
  word), `next` (each register's next value, one per register, taken modulo its width).

Each item is a `Check.ME`: an exact integer over `reg k` (register k's unsigned value) and `resp k`
(response word k's unsigned value at its width): `lit`, `add`, `sub`, `mul`, `eq` and `lt` (1 or 0),
`ite c a b` (`a` when `c` is not 0), `wrap w a` (`a` modulo `2^w`), and the derived `not`, `ne`,
`and`, `or`, `le`, `inc`, `dec`, `pick`. `allow` and `out` read the response words as 0, as `specOf`
reads the spec's outputs before the response exists; `next` is compared on EVERY state of the
declared shape, allowed or not (write the guard into the model when the certificate has one).
`SpecModel.toSpec` is the model as a `Theory.Spec` of `specOf`'s types, computable.

The file is a `.specfacts` file (its `spec` and `chan` lines; other lines are ignored) with one more
line:

| directive | meaning |
|---|---|
| `model <file>` | the model as text: `SpecModel.render` of the Lean constant (an S-expression, `(model (regs (<name> <width>) ...) (chan <name> (rws ...) (allow E) (out E ...) (next E ...)) ...)`; `;` starts a comment) |

The run first checks the model against the certificate and the table: the register names in flop
order and the channel names (exit 2), the widths, the response widths, the number of presented words
and of next values (`REFUSED (the model's shape: ...)`, exit 4). Then, from a FREE state of the
declared shape and FREE response words, per channel, one obligation per item: `allow <chan>`,
`out <chan> #<j> (<output>)`, `next <chan> <register>`.

| result | exit | meaning |
|---|---|---|
| `SPEC LINK PROVED` | 0 | `runSpecLinkOf` accepted the proofs: `runSpecLinkOf_sound`, `SpecLinkOK` |
| `SPEC LINK FAILS: [<target>, ...]` | 1 | the named items differ on some state; each counterexample (the registers and the response words) is in `<work>/cex_<target>.txt` |
| `REFUSED (...)` | 4 | the spec's side conditions, or the model's shape |
| `SOLVER FAILED (...)` | 5 | the solver gave no answer |
| `CHECK REJECTED` | 6 | the verified checker did not accept the solver's proofs |

`SpecLinkOK DS sp M`: on every normalized state of the declared shape (`SpecNorm`) the two specs
allow the same events, present the same words and reach the same state (`en`, `out`, `δ`), and the
certificate's spec keeps the states normalized (`pres`). Along runs: `SpecLinkOK.valid_iff`,
`run_eq`, `annot_eq`; `SpecLinkOK.exec_refines`: a run that refines `specOf DS sp` through normalized
states (every leaf verdict's `execOf`, `Check.cycles_of`) refines `M.toSpec`. `specOf` depends on the
table only (`SameSpec`, `specOf_same`), so a link checked on the `.specfacts` table holds for every
map with the same table (`SpecLinkOK.same`).

`emit:f1:<file>` needs `model:<module>=<constant>`: the hand-written model's Lean module and
constant. The file imports the module (it must be on the build's search path before the F1 file),
includes the model text the check read (`modelS`) and ties the two by the build-time guard
`#guard SpecModel.parseIs modelS <constant>`: the text denotes exactly the constant, so a model text
of another model, even one of the same meaning, fails the build. It states
`checked : SpecLinkChecked <sf> <wf> DS spec <constant>` (`SpecLinkCheckedOn <route> ...` off fp);
`checked.ok : SpecLinkOK DS spec <constant>`. With `lit` (or `litS:`) the certificate is its Lean
literal, as for `refmap`. `tests/speclink_selftest.sh` is the worked example: a model, four wrong
models (a next value, an allowed bit, a presented word, a next value on a state where the channel is
not allowed), names and shapes refused, a lying solver, a text that is not a model, the F1 file with
its guards, a theorem file that reads `specOf`'s events off the model, and a model text that fails
the guard.
