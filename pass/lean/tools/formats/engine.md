# Embedding the simulation engines

This document is for a program that runs a LiveHD design inside itself. The program is the host.
It drives the design cycle by cycle, with its own buses, memory and devices. LiveHD gives it the
step: one clock step of the design, on a route that is proved against the design's semantics.

The interface is the engine (`Engine σ`), chosen by knobs (`Knobs`, `EngineSelector`). Around it
sit a few library pieces that every driver in this repository shares (the run kit), the theorems
a caller can rely on, and two file formats (certificates and checkpoints).

- Section 1: what an engine is, and how to hold its state.
- Section 2: how to get one: the knobs, the routes, the refusals.
- Section 3: the theorems, what they assume, and what is not proved.
- Section 4: the run kit: start states, checkpoints, compaction, stimulus, edges, the two loops.
- Section 5: certificates and checkpoints.
- Section 6: how to build against master.
- Section 7: a worked example, which `tests/run_tier.sh quick` runs.

The code is in `formal/lean/LeanSemanticPrimitives/Compiler/` (`Engine.lean`, `VcEngine.lean`,
`Moore.lean`) and `pass/lean/tools/HDLProof/Run/`. Two drivers in this repository are built on
the same interface: `cert_run` (`pass/lean/tools/sim/cert_run.lean`, a closed loop with a host)
and `cert_trace` (`formal/lean/Futamura_Projection_Scripts/cert_trace.lean`, an open loop over a
stimulus file). Read them for complete programs.

Lean names here are written as they read with `open Compiler HDLProof.Run`. So `Engine` is
`Compiler.Engine`, `Direct.checkDesign` is `Compiler.Direct.checkDesign`, and `Knobs` is
`HDLProof.Run.Knobs`. `Projection.*` names are written in full. `Compiler.*` is in
`formal/lean/LeanSemanticPrimitives`, `HDLProof.*` in `pass/lean/tools/HDLProof`.

## 1. What an engine is

```lean
-- Compiler/Engine.lean
structure Engine (σ : Type) where
  name   : String
  load   : RuntimeState → σ
  step   : ClockEdges → RuntimeInput → σ → Except (String × σ) (Array BV × σ)
  view   : σ → RuntimeState
  reload : σ → RuntimeState → σ := fun _ s => load s
  peek?  : Option (ClockEdges → RuntimeInput → σ → Except (String × σ) (Array BV × σ)) := none
```

An engine is one route of the simulator, as a loop runs it. `σ` is the route's own state type. A
route keeps in it whatever makes the next step fast. The ir and ref routes keep the runtime state
itself. The vc route keeps memory tables and the last step's slot environment. The fp route keeps
the residual program's encoded state.

### The types

- `RuntimeState` is the design's state: `flops : Array BV`, by flop ordinal, and
  `mems : Array (Int → BV)`, by memory ordinal.
- `RuntimeInput` is `Array BV`: one value per input ordinal. A design reads ordinals `0` to
  `maxInput D - 1`. Give each value at its declared width (`inputWidth D j`).
- `ClockEdges` is `Array Bool`: one entry per declared clock (`D.clocks.size`). An entry is `true`
  when that clock fires in this step. `allEdges D` fires every clock.
- `BV` is a width and an integer value. `mk_bv w v` builds one. `bv_uint b` reads its unsigned
  value.
- The `_io.json` file beside a certificate names every input, output, flop and memory by ordinal
  (`IoMeta.load`, `IoMeta.inputOrd`, `IoMeta.outputName`).

### The fields

- `name` is the route: `"ir"`, `"vc"`, `"ref"` or `"fp"`. Use it in messages.
- `load s` is the engine state that stands for runtime state `s`. Use it for the start
  (`startState D false`, the power-on state) and for a restored checkpoint (`Ckpt.restore c`). It
  never fails. A route that cannot run a design refuses earlier, in `EngineSelector`.
- `step e i q` is one clock step with edges `e` and inputs `i`.
  - `.ok (outs, q')`: `outs` are the outputs before the edge; `q'` is the state after the edge.
  - `.error (why, q)`: the step is refused. The engine hands its state back.
- `view q` is the runtime state that `q` stands for. Use it to write a checkpoint, to compare two
  engines, or to compact. On fp it decodes the whole state, so call it only where you need the
  state.
- `reload q s` is the state for runtime state `s`, keeping what of `q` stays valid. vc keeps its
  slot environment and rebuilds its memory tables. The other routes do `load s`. Use it when you
  replace the state, as compaction does (section 4).
- `peek?`, when it is `some pk`: `pk e i q` gives the outputs before the edge for inputs `i`, and
  does not take the edge. The state it returns stands for the same runtime state. vc's peek
  computes the environment for `i` and keeps it, so a following step with the same `i` reuses it.
  ir, ref and fp have no peek of their own. A Moore loop gives them one (section 4).

The outputs are the design's outputs before the clock edge: the values that the current state and
the current inputs produce. The edge then commits the next state.

### How to hold the state

1. A step is a pure function. You may step twice from one state, for example once on a guess and
   once on the final inputs. Both results are correct: the theorems cover every state the engine
   gave you (section 3). The cost: the first step cannot update the state in place, so vc copies
   its environment (about 1 ms per copy on SoomRV's SoC). A peek avoids that: peek with the guess,
   then step once.
2. Use each state once. Hand the state from one step to the next as the argument of a recursive
   function. Do not keep it in a `let mut` variable of a `for` loop.
   Measured on SoomRV's SoC, route vc, 1,024 cycles: a recursive loop took 7.03 s; a `for` loop
   with `let mut q` took 8.9 to 9.1 s, in every vc mode. The `for` loop kept `q` shared during the
   step. So vc's step copied its environment (`lean_copy_expand_array`) instead of updating it in
   place: about 1.8 ms more per cycle.
3. Take the state apart before you update it. The vc engines start each operation with
   `match q with | ⟨tabs, env0, started, envIn⟩ => ...`. The old record is gone before the
   environment and the tables are updated, so they stay unshared. An engine you write yourself
   should do the same.
4. A refused step hands the state back. A loop that stops on a refusal still has its state, and
   it held no second reference to it during the step.
5. Write the loop as a `partial def` whose recursive call is its last action. Lean compiles that
   call to a jump (`goto _start` in the C), so a long run needs no stack. `cert_run`'s `runLoop`,
   `traceLoop` (`Run/Trace`) and the example's `runSteps` (section 7) are such loops.

### The core engine: one structure for every Lean engine

`Engine σ` is the RTL side's interface and does not change. LIFT's ISA engines have their own
(`IsaEngine`, [`pass/ISA/formats/isa_engine.md`](../../../ISA/formats/isa_engine.md)). Both map into
one core structure, `Sim.Engine_Core` (`formal/lean/LeanSemanticPrimitives/Sim/Engine_Core.lean`),
which a lockstep harness or a theorem uses to see any engine one step at a time:

- `Engine.toEngineCore E` is `E` as a core engine. Its input is a tick (`(edges, inputs)`), its
  output the outputs before the edge, and its stop a refusal's message. It has no counters, no
  log line and no checkpoint bytes: a checkpoint is `Ckpt.save` of `view` (section 5). `reload`
  and `peek?` stay this structure's own.
- `engineReferenceOf ref` is the reference step as a core reference: it starts from the runtime
  state given and never stops.
- `Engine.SoundWith.toEngineCore`: a sound engine is a sound core engine. The run theorems of
  section 3 are proved from the core's (`Sim.Engine_Core.trace_inv`).

[`sim/formats/engine-interfaces.md`](../../../../sim/formats/engine-interfaces.md) compares the
core, both Lean structures and the native simulator's `Native_state_image` and `Rt`, field by field.

### Other functions on engines

- `Engine.ofStep name f` is the engine of a step `f` on runtime states
  (`f : ClockEdges → RuntimeInput → RuntimeState → Except String RuntimeResult`). Its state is
  the runtime state.
- `Engine.withPeek E pk` is `E` with the peek `pk` (`Compiler/Moore`).
- `Engine.run`, `Engine.trace` and `Engine.runFinal` run a list of `(edges, inputs)` pairs as total
  functions. The theorems about whole runs are stated over them (section 3). `runFinal` is tail
  recursive; `run` and `trace` are not. Use `run` and `trace` for proofs and short replays, not
  for long runs.

## 2. How to get an engine

### Knobs

```lean
-- HDLProof/Run/Engine.lean
structure Knobs where
  route      : Route := .vc
  vcOpt      : Bool := true
  vcInc      : VcInc := .event
  vcMem      : VcMem := .table
  irStaged   : Bool := true
  fpShare    : Bool := true
  fpLoopFull : Bool := false
  compact    : Option Nat := none
  moore      : Bool := true
  fpMem      : FpMem := .auto
```

The defaults are the fastest proved combination: vc, optimized, event-driven, memories as tables.
Each knob has a word that the drivers take on their command line.

| knob | default | option word | what it selects |
|---|---|---|---|
| `route` | `.vc` | `route:ir`, `route:vc`, `route:ref`, `route:fp` (`route:tv` is `vc`) | the route |
| `vcOpt` | `true` | `opt:off` (also sets `fpShare := false`) | vc runs the optimized program (`ResidualOpt.optimizeWith`) |
| `vcInc` | `.event` | `inc:off` (`.off`), `inc:scan` (`.scan`; after `inc:off` it stays `.off`) | vc's step after the first: event-driven, incremental visiting every binding, or the full step |
| `vcMem` | `.table` | `mem:fun` (`.func`) | vc's event-driven step keeps memories as tables, or as functions |
| `irStaged` | `true` | `ir:raw` (`false`) | ir runs the staged step (`Staged.step`), or `Direct.directStepRaw` |
| `fpShare` | `true` | `share:off` (`false`) | fp shares the residual's list tails (`Projection.ShareTails`) |
| `fpLoopFull` | `false` | `loop:full` (`true`) | fp's earlier step on runtime states (`fpStep`), which converts the whole state every step |
| `compact` | `none` | `compact:K` (`some K`; `compact:0` is off) | the compaction period of a run: `none` is automatic (every `autoCompactK` cycles when the run and the certificate allow), `some 0` off, `some K` every `K` cycles; `EngineSelector` does not read it, the loops do: `traceRun` (`cert_trace`, the TV and legacy drivers) and `cert_run` |
| `moore` | `true` | `moore:off` (`false`) | whether a closed loop takes one evaluation of the outputs per cycle on a Moore design; `EngineSelector` does not read it, `cert_run` does |
| `fpMem` | `.auto` | `fpmem:auto`, `fpmem:tree` (`.tree`), `fpmem:chain` (`.chain`) | how fp's encoded engine holds its state's memory images: balanced trees (a read or a write walks `log2 depth` levels) or cons chains (every access checks the whole table first, as before the knob); `.auto` takes trees when the RAM words that check visits per cycle are at least 10 per certificate node (`fpMemChoice`), chains otherwise; `loop:full` keeps chains. [`Projection/README_memory_images.md`](../../../../formal/lean/LeanSemanticPrimitives/Projection/README_memory_images.md) has the study behind it |

- `Knobs.apply? k opt` applies one option. It gives `none` when `opt` is not a knob word,
  `some (.ok k')` with the new knobs, or `some (.error msg)`. The three errors are
  `unknown route route:<x>`, `compact: "<opt>" is not a number of cycles` and
  `unknown fp memory mode fpmem:<x> (fpmem:auto, fpmem:tree or fpmem:chain)`.
- `Knobs.parse k opts` applies a list of options in order. It returns the knobs and the options
  that are not knobs, in their order, for the driver.

```lean
Knobs.parse {} ["route:fp", "share:off", "max:100"]   -- .ok ({ route := .fp, fpShare := false }, ["max:100"])
```

### EngineSelector

```lean
-- HDLProof/Run/Engine.lean
def EngineSelector (D : DesignCert) (k : Knobs) : Except SelectError SelectedEngine

structure SelectedEngine where
  σ           : Type
  engine      : Engine σ
  notes       : Array String := #[]
  autoCompact : Bool := true
  moorePeek   : Option (Moore.ConePlan → ClockEdges → RuntimeInput → σ →
    Except (String × σ) (Array BV × σ)) := none

structure SelectError where
  route   : Route
  detail  : String
  message : String
```

`EngineSelector D k` does the route's one-time work for design `D` and returns its engine.

- ir: `Direct.checkDesign D`, then `Staged.prepare` (none with `ir:raw`).
- vc: `compileDesign D`, the optimizer (none with `opt:off`), the check that every binding reads
  only earlier slots (`ResidualInc.wellOrdered`), and the fanout table (`ResidualInc.fanout`).
- ref: nothing. Its step is `interpretDesign D` itself.
- fp: the certificate checks (`fpChecks`), the specialization (`fpResidual`), the residual's
  check (`Projection.HwMem.mkMemSimOfW`), the shared tails (`Projection.ShareTails.shareSim`) and
  the choice of memory images (`fpMemChoice D k.fpMem`: trees or chains, and why).

The fields of `SelectedEngine`:
- `σ` and `engine`: the engine, on its route's state type.
- `notes`: one line per thing prepared. vc gives two: the optimizer's verdict and sizes, and the
  incremental mode (`cert_trace opt:stats` prints them). fp gives one: its memory images, trees or
  chains, and why, for example `fp memory images: trees (fpmem:auto: 16384 RAM words checked per
  cycle over 583 nodes = 28.10 per node, at least 10)` (`cert_trace opt:stats`, `cert_run` and
  `dcert2_memroute` print it).
- `autoCompact`: whether automatic compaction helps. It is `false` for vc's default engine,
  which keeps memories as tables.
- `moorePeek`: for an engine with no peek of its own, a peek that evaluates the design's output
  cone (section 4). `SelectedEngine.mooreEngine b p` is the engine with that peek, on the cone's
  plan `p` (`Moore.conePlan D`).

`SelectedEngine` holds a type, so it lives in `Type 1`, and an `IO` action cannot return it. Use
it in one of two ways:

```lean
-- match on the result, as cert_trace and cert_run do
match EngineSelector D { route := .ir } with
| .error e => IO.eprintln e.message
| .ok sel => loop sel.engine (sel.engine.load (startState D false))

-- or hand a continuation to withSelectedEngine
let r ← withSelectedEngine D knobs fun σ (E : Engine σ) notes => do ...   -- IO (Except SelectError α)
```

### Refusals

`SelectError` carries the route, the refusal itself (`detail`) and the message the drivers print
(`message`).

| route | refused when | `message` |
|---|---|---|
| ir | `Direct.checkDesign` refuses | `ir: the direct simulator refuses the certificate: <check>` |
| vc | `compileDesign` refuses | `vc: compileDesign refused: <error>` |
| fp | `fpChecks`: `Direct.checkDesign`, `MemAddr.addrError`, `MemAddr.depthError`, `Ckpt.imgRootError` or `Ckpt.wordError` | `fp: <the check's message>` (for `Direct.checkDesign`: `fp: the direct check refuses the certificate: <check>`) |
| fp | the specialization fails | `fp: specialization failed (<error>)` |
| fp | the memory route does not admit the residual | `fp: the memory route does not admit the design, or checkResidual rejects its residual` |
| ref | never | |

A built engine can still refuse a step:
- ir (both modes) runs `Direct.checkRuntime` before each step: the edge vector has one entry per
  clock, there are at least `Direct.inputArity D` inputs, and the state has the design's flop and memory
  counts. The message is the check's (`Direct.SimError.render`).
- fp refuses with `fp: the runtime policy refuses the state, the input or the edge vector` or
  `fp: the residual gave no value`.
- vc and ref never refuse a step.

### Fallbacks between proved-equivalent modes

Sometimes a route can run a design, but not in the mode the knobs ask for. Then `EngineSelector`
runs another mode of the same route instead of refusing. Every mode is proved equal to
`interpretDesign` (section 3), so a fallback changes a run's speed, never its results. There are
three:

| asked for | what runs | why | where it shows |
|---|---|---|---|
| `route:tv` | vc | TV simulators are generated per design (`make_tv_sim.py`); `EngineSelector` has no TV engine | nowhere: `Knobs.apply?` reads `route:tv` as `route:vc` |
| vc with `inc:event` or `inc:scan` (the default is event-driven), on a program that is not well-ordered: a binding reads a later slot (`ResidualInc.wellOrdered`) | `vcFullEngine` | the incremental modes need a well-ordered program | the note `vc incremental: off (not well-ordered)` (`cert_trace opt:stats`) |
| vc with the optimizer on (the default), when `ResidualOpt.optimizeWith` refuses its own result | the unoptimized program | an optimization that fails its check is not used | the note `vc optimize: REFUSED (unoptimized)` (`cert_trace opt:stats`) |

These fallbacks are kept on purpose (2026-12-06). They differ from the native simulator's rule in
AGENTS.md ("a design or run the flow cannot do is an error that names the construct, never a
reroute"): here the replacement is a proved-equivalent mode of the same route, not another
simulator. LiveHD's repository-wide rules on fallbacks are still to be settled.

### The routes

`R0` is `compileDesign D`'s program, and `R` is `ResidualOpt.optimize R0` (`R0` with `opt:off`).

| route and knobs | engine | `σ` | own peek | proved against |
|---|---|---|---|---|
| `route:ir` | `irEngine D` (staged) | `RuntimeState` | no | `interpretDesign D` |
| `route:ir ir:raw` | `irRawEngine D` | `RuntimeState` | no | `interpretDesign D` |
| `route:ref` | `refEngine D` | `RuntimeState` | no | `interpretDesign D` (it is that) |
| `route:vc` (the default) | `vcEngine R (ResidualInc.fanout R) (vcDepth D)` | `VcState` | yes | `denoteResidual R` |
| `route:vc mem:fun` | `vcEvFunEngine R (ResidualInc.fanout R)` | `VcFunState` | yes | `denoteResidual R` |
| `route:vc inc:scan` | `vcScanEngine R` | `VcFunState` | yes | `denoteResidual R` |
| `route:vc inc:off` | `vcFullEngine R` | `RuntimeState` | no | `denoteResidual R` |
| `route:fp` | `fpEncEngine D sim sh t` (`t` from `fpMemChoice`) | `FpEncState` | no | `interpretDesign D`, up to agreement below each memory's depth |
| `route:fp fpmem:tree` | `fpEncEngine D sim sh true` | `FpEncState` | no | the same |
| `route:fp fpmem:chain` | `fpEncEngine D sim sh false` | `FpEncState` | no | the same |
| `route:fp loop:full` | `Engine.ofStep "fp" (fpStep D ⟨sim, sh⟩)` | `RuntimeState` | no | the same |

- ir is the direct simulator. Its staged step specializes each node once (`Compiler/DirectStaged`).
  It is the checker route: simple, and slower than vc.
- ref is `interpretDesign` itself. It is exact by definition and slow on memories: each write
  wraps the memory function, so a read walks back through the writes.
- vc is the verified compiler: `compileDesign` turns the certificate into a straight-line program.
  Its default engine keeps memories as tables (`Compiler/ResidualFlat`). Each step after the first
  visits only the bindings that a changed slot reaches (`Compiler/ResidualEv`), and compiled code
  skips chunks of 16 bindings with nothing pending (`Compiler/ResidualWork`). The other three
  modes are older and slower; they stay selectable so earlier runs can be reproduced. Measured per
  cycle on SoC (cert_trace, 512 cycles): `vcEngine` 5.2 ms, `vcEvFunEngine` 7.6 ms,
  `vcScanEngine` 16.8 ms, `vcFullEngine` 134 ms. A program that is not well-ordered runs
  `vcFullEngine` whatever the knobs say.
- fp is the Futamura projection's residual: the simulator specialized to the design
  (`dcert2_memroute`'s route). Its engine keeps the residual's state encoded between steps,
  checks the runtime policy's size half once, and decodes only the outputs (`Run/FpEngine`).
  `loop:full` converts the whole state to the residual's and back every step. fp builds its state
  through a checkpoint, which keeps only the words below each memory's depth. Its memory images
  are chains (every access checks the whole table, O(depth)) or balanced trees (O(log depth)):
  `fpmem:tree`, `fpmem:chain`, or `fpmem:auto`, which takes trees when the RAM words checked per
  cycle are at least 10 per node. A tree is built at load, after the same whole-table check, and
  only from the state's memories; ROM literals stay chains. Traces and checkpoints are the same
  either way. [`Projection/README_memory_images.md`](../../../../formal/lean/LeanSemanticPrimitives/Projection/README_memory_images.md) has the study, the measurements and the design. So its state agrees
  with `interpretDesign`'s there, and its outputs are exact (section 3).
- `Route.parse?` and `Route.name` convert between a route and its word.

## 3. What is proved

### The soundness statement

```lean
-- Compiler/Engine.lean
abbrev RefStep := ClockEdges → RuntimeInput → RuntimeState → RuntimeResult

structure Engine.SoundWith {σ : Type} (E : Engine σ) (ref : RefStep) (Inv : σ → Prop) : Prop where
  load   : ∀ s, Inv (E.load s) ∧ E.view (E.load s) = s
  reload : ∀ q s, Inv q → Inv (E.reload q s) ∧ E.view (E.reload q s) = s
  step   : ∀ q, Inv q → ∀ e i o q', E.step e i q = .ok (o, q') →
    Inv q' ∧ o = (ref e i (E.view q)).outputs ∧ E.view q' = (ref e i (E.view q)).nextState
  peek   : ∀ pk, E.peek? = some pk → ∀ q, Inv q → ∀ e i o q', pk e i q = .ok (o, q') →
    Inv q' ∧ o = (ref e i (E.view q)).outputs ∧ E.view q' = E.view q

def Engine.Sound {σ : Type} (E : Engine σ) (ref : RefStep) : Prop :=
  ∃ Inv : σ → Prop, E.SoundWith ref Inv
```

In words:
- `ref` is a reference step. For a design it is `interpretDesign D`, the certificate's semantics.
- A loaded or reloaded state has the invariant `Inv`, and it stands for the runtime state given.
- From a state with `Inv`, a step that succeeds gives `ref`'s outputs and a state with `Inv` that
  stands for `ref`'s next state.
- From a state with `Inv`, a peek that succeeds gives `ref`'s outputs and a state with `Inv` that
  stands for the same runtime state.

So every state you get from `load`, `reload`, `step` or `peek?` has `Inv`, and every step from it
is `ref`'s step. That holds for a second step from the same state too. The statement says nothing
about a step that is refused, and it does not promise that a step succeeds.

### The theorems

A theorem marked "gate" has an `#audit_axioms` line (`Projection/AxiomGate`). The build fails if
it, or anything it uses, rests on an axiom other than `propext`, `Classical.choice` and
`Quot.sound`: a `sorry`, a `native_decide` or a declared axiom. The other theorems are checked by
Lean as usual, and most print their axioms (`#print axioms`).

vc's chain to `interpretDesign` is gated link by link. The Mathlib-free links
(`ResidualOpt.validate_sound`, `ResidualOpt.optimize_correct`, `Engine.Sound.of_ref_eq`,
`vcFullEngine_sound`) are gated in `Compiler/VcAudit.lean`, which `.build-proj.sh` builds; the other
vc engines in `Compiler/VcEngine.lean`; `EngineSelector_vc_sound` in `HDLProof/Run/Engine.lean`. On
the lake side, the compiler's theorems (`compileOp_correct`, `compileGraph_correct`,
`compileDesign_correct`, `compileAndRun_correct`) and every theorem of `Compiler/CompileOpt.lean`
are gated in `CompileOpt`, and `EngineSelector_vc_sound_interp` and its Moore form in
`HDLProof/Run/EngineInterp.lean`.

Whole runs of one engine (`Compiler/Engine.lean`):

| theorem | says | assumes |
|---|---|---|
| `Engine.run_sound` | `E.run (E.load s) ticks = .ok os` gives `os = refOutputs ref s ticks`: the outputs of `ref` iterated from `s` | `E.Sound ref` |
| `Engine.trace_sound` | `E.trace (E.load s) ticks = .ok (rs, qf)` gives every step's result (outputs and next state) as `refRun ref s ticks`'s, and `E.view qf` as its last state | `E.Sound ref` |
| `Engine.runFinal_sound` | `E.runFinal (E.load s) ticks = .ok qf` gives `E.view qf` as `refRun ref s ticks`'s last state | `E.Sound ref` |
| `Engine.Sound.of_ref_eq` | a proof against one reference holds against an equal one | `∀ e i s, ref e i s = ref' e i s` |
| `Engine.SoundWith.toEngineCore`, `Engine.Sound.toEngineCore` (gate) | the engine as a core engine (`Engine.toEngineCore`) is sound against `engineReferenceOf ref` | `E.SoundWith ref Inv`, `E.Sound ref` |

The three run theorems above come from the core's, stated once for every Lean engine
(`Sim/Engine_Core.lean`, all gate, in `Sim/Audit.lean`): `Sim.Engine_Core.trace_inv` and
`SoundWith.trace_load` (a completed run is the reference's run), `trace_halts` and `trace_exact`
(with exact stops, `Halts_As`, which RTL engines do not have: they may refuse any step),
`step_agree` (two engines with the contract and exact stops take the same step from states that view
the same), `SoundWith.agree` and `trace_agree_exact` (two engines run alike from one start).

The engines (`Compiler/Engine.lean`, `Compiler/VcEngine.lean`, `Compiler/Moore.lean`):

| theorem | says | assumes |
|---|---|---|
| `irEngine_sound`, `irRawEngine_sound` | the ir engines are sound against `interpretDesign D` | `Direct.checkDesign D = .ok ()` |
| `refEngine_sound` | the ref engine is sound against `interpretDesign D` | nothing |
| `vcEngine_sound`, `vcEvFunEngine_sound`, `vcScanEngine_sound` | the vc engines are sound against `denoteResidual R` | `ResidualInc.wellOrdered R = true` (with the fanout table `ResidualInc.fanout R`) |
| `vcFullEngine_sound` | the full-step vc engine is sound against `denoteResidual R` | nothing |
| `irEngine_moore_sound`, `irRawEngine_moore_sound`, `refEngine_moore_sound` (gate) | these engines with their Moore peeks (`irMoorePeek`, `refMoorePeek` on `Moore.conePlan D`) are sound as without them | as without them |
| `Engine.SoundWith.withPeek` | a peek that hands its state back and gives `ref`'s outputs keeps an engine sound | that peek property |

vc against the design (`Compiler/CompileOpt.lean`, the lake side, which imports Mathlib; all gate):

| theorem | says | assumes |
|---|---|---|
| `compileDesign_correct` | `denoteResidual R0 e i s = interpretDesign D e i s` for every edge vector, input and state | `compileDesign D = .ok R0` |
| `compileOpt_correct` | the same for `ResidualOpt.optimize R0` | `compileDesign D = .ok R0` |
| `vcEngine_sound_interp`, `vcEngine_sound_interp_noopt`, `vcEvFunEngine_sound_interp`, `vcScanEngine_sound_interp`, `vcFullEngine_sound_interp` | each vc engine on the program `compileDesign` gave is sound against `interpretDesign D` | `compileDesign D = .ok R0`, and well-ordering where the mode needs it |

What `EngineSelector` returns (`HDLProof/Run/Engine.lean`, all gate):

| theorem | says | assumes |
|---|---|---|
| `EngineSelector_ir_sound`, `EngineSelector_ref_sound` | `b.engine.Sound (interpretDesign D)` | `k.route = .ir` (`.ref`) and `EngineSelector D k = .ok b` |
| `EngineSelector_vc_sound` | there is an `R0` with `compileDesign D = .ok R0` and `b.engine.Sound (denoteResidual (if k.vcOpt then ResidualOpt.optimize R0 else R0))` | `k.route = .vc` and `EngineSelector D k = .ok b` |
| `EngineSelector_fp_agree` | `fpChecks D = none` and `EngineAgree D b.engine Inv` for some `Inv` | `k.route = .fp` and `EngineSelector D k = .ok b` |
| `EngineSelector_runCycles_fp` | a closed-loop run on fp's engine, from the load of `s0`, prints `Direct.refTrace`'s outputs from `s0` and ends in a state that agrees with `Direct.refTrace`'s | as above, and `Fits ctx.D s0` |
| `EngineSelector_ir_moore_sound`, `EngineSelector_ref_moore_sound`, `EngineSelector_vc_moore_sound`, `EngineSelector_fp_moore_agree` | `b.mooreEngine (Moore.conePlan D)` is sound (agrees, for fp) as `b.engine` is | as for the engine |

vc's selected engine against the design (`HDLProof/Run/EngineInterp.lean`, the lake side, which
imports Mathlib; gate):

| theorem | says | assumes |
|---|---|---|
| `EngineSelector_vc_sound_interp` | `b.engine.Sound (interpretDesign D)`, for every vc mode | `k.route = .vc` and `EngineSelector D k = .ok b` |
| `EngineSelector_vc_moore_sound_interp` | `(b.mooreEngine p).Sound (interpretDesign D)`, for every cone plan `p` | as for the engine |

- The selector runs every check its route needs, so these theorems have no hypothesis about the
  design. The ir theorem needs no `Direct.checkDesign` argument: a successful selection implies it.
- vc's statement comes in two halves, in two builds. `EngineSelector_vc_sound` is in the
  Mathlib-free build: the engine is its program's `denoteResidual`'s. `compileOpt_correct` and
  `compileDesign_correct` are on the lake side: that program is `interpretDesign`'s.
  `EngineSelector_vc_sound_interp` states both in one theorem: with `k.route = .vc`, the engine
  `EngineSelector D k` returns is sound against `interpretDesign D`, in every mode, with no
  hypothesis about the design. It is on the lake side, which builds `HDLProof.Run.Engine` and the
  modules it imports for it (the `HDLProof` library in `lakefile.toml`).
  `EngineSelector_vc_moore_sound_interp` says the same of the Moore loop's engine. CompileOpt's
  `*_interp` theorems say it for each vc engine by name (with `Engine.Sound.of_ref_eq`).

fp's form, `EngineAgree D E Inv` (`HDLProof/Run/Sound.lean`), is weaker than `Sound`:
- `Fits D s`: `s` has one memory per declared memory, and every word below a memory's depth is no
  wider than the memory's width (`Projection.CkptResume.WordsFit`).
- `Projection.CkptResume.StateAgree D s t`: every flop agrees at its width, and every memory word
  below its depth agrees.
- `load` and `reload` of a state that fits give a state that fits and agrees with it.
- From a state with `Inv` that fits, a step gives `interpretDesign`'s outputs exactly, and a next
  state that fits and agrees with `interpretDesign`'s (`AgreeR`).
- The reason: fp's encoded state is built through a checkpoint, which keeps only the words below
  each depth. No step reads past a depth (`Projection/MemAddrSound`), so the outputs are exact.
- `fpEncEngine_agree` and `fpStep_agree` (both gate) prove it for the two fp engines.
  `fpEncEngine_agree` holds with the memory images as chains and as trees (`fpEncEngine D sim sh t`
  for either `t`).

The memory images (`Projection/MemTree`, `Projection/MemImage`, all gate):

| theorem | says |
|---|---|
| `MemTree.get_bld`, `MemTree.set_bld` | the walk to a word of a tree finds the word; replacing it gives the tree of the updated words |
| `MemImg.valMemRead_eq`, `valMemWrite_eq`, `valMemWriteBE_eq` and their disabled and out-of-range twins | each memory primitive on `encMemImg m` is the reference operation, for a chain and for a tree (their statements are unchanged) |
| `MemImg.valMemRead_refuses_badWords` | a chain with a word that is not a bit vector is refused (unchanged) |
| `MemImg.ofChain?_refuses_badWords`, `StateM.toTrees?_refuses` | a tree is built only after the same whole-table check: a chain, or a state, with a bad word is refused there |
| `MemImg.ofChain?_good`, `valMemWrite_good`, `valMemWriteBE_good`, `valMemRead_good` | what is built is a good tree (one `encMemImg` builds), the writes keep it good, and a read of it never refuses |
| `HwMem.memLoadO_agree`, `HwMem.memToBusO_agree` | `Op_MemLoad` and `Op_MemToBus` in the interpreter are the reference's on both encodings |

Loops (`HDLProof/Run/Sound.lean`):

| theorem | says | assumes |
|---|---|---|
| `cycleStep_sound` | after `cycleStep ctx E st = .ok co`, `co.next.s` has `Inv`; an applied cycle is `interpretDesign` on the tick it records (`co.tick`): its outputs are `co.outs` and its next state is `E.view co.next.s`; a cycle that stops before its edge leaves the state as it was | `E.SoundWith (interpretDesign ctx.D) Inv`, `Inv st.s` |
| `cycleStep_spec` (gate) | the same for any engine and any step property (`LoopSpec E Inv Spec`) | `LoopSpec E Inv Spec`, `Inv st.s` |
| `runCycles_sound` (gate) | `runCycles ctx E n st = .ok (ts, os, st', why)` gives `Direct.refTrace ctx.D (E.view st.s) ts` with outputs `os` and final state `E.view st'.s`, for every host | `E.SoundWith (interpretDesign ctx.D) Inv`, `Inv st.s` |
| `runCycles_agree` (gate) | the same up to agreement, from any state `t` the start agrees with | `EngineAgree ctx.D E Inv`, `Direct.DesignSemWF ctx.D`, `MemAddr.addrError ctx.D = none`, `Ckpt.imgRootError ctx.D = none`; the start has `Inv`, fits and agrees with `t` |
| `runCycles_fp_outputs` (gate) | a run on a step that agrees (`StepAgree`) prints `Direct.refTrace`'s outputs | `StepAgree ctx.D step`, `fpChecks ctx.D = none`, the start fits |
| `cycleStep_stepFinal` (gate) | in an applied cycle, the recorded outputs are the outputs on the guess, and the host's `plan` on them gives the inputs the cycle applied and the host state it committed | `LoopSpec`, `LoopOut`, and, when `ctx.moore`, outputs that do not depend on the inputs |
| `cycleStep_stepFinal_sound`, `cycleStep_stepFinal_agree` (gate) | the same, on an engine sound against (agreeing with) `interpretDesign` | as above, and `ctx.moore = true → Moore.isMoore ctx.D = true` |
| `compacted_outputs` (gate) | a run cut into segments, its state replaced by the restored checkpoint of itself after each one, prints the outputs of the run that is not cut | `Direct.DesignSemWF D`; `MemAddr.addrError`, `Ckpt.imgRootError` and `Ckpt.wordError` all `none`; a start state with the design's memory count whose words fit (`Projection.CkptResume.WordsFit`) |

Moore designs (`Compiler/Moore.lean`, all gate):

| theorem | says | assumes |
|---|---|---|
| `Moore.isMoore_sound` | `(interpretDesign D e i s).outputs = (interpretDesign D e i' s).outputs` for all edges `e`, inputs `i` and `i'`, and states `s` | `Moore.isMoore D = true` |
| `Moore.coneOutputs_eq` | `Moore.coneOutputs D (Moore.conePlan D) i s = (interpretDesign D e i s).outputs`: the output cone alone gives the outputs | nothing |

Stimulus and edges (`HDLProof/Run/Stim.lean`, `Run/Loop.lean`, both gate):

| theorem | says | assumes |
|---|---|---|
| `EdgeTab.at_of` | `(EdgeTab.of D e lim).at k = edgesAt D e k` for every schedule `e`, run end `lim` and cycle `k` | nothing |
| `Ctx.edgesOn_mk'` | a run's context (`Ctx.mk'`) gives `edgesAt`'s edges on every cycle | nothing |

Checkpoints and certificates:
- `Compiler/CkptSound.lean` (gate): `Ckpt.save_restore` (a valid checkpoint, restored and saved, is
  itself), `Ckpt.validate_save` (every saved checkpoint is valid), `Ckpt.restore_save_flop` and
  `Ckpt.restore_save_mem`
  (a restored state reads like the saved one, each flop at its width and each memory word below
  its depth).
- `Projection/CkptResume.lean` (gate), namespace `Projection.CkptResume`: `step_agree` (two states
  that agree give equal outputs and next states that agree), `trace_agree`, and `resume_exact` (a
  run from the restored checkpoint
  of a state prints what a run from the state prints). They assume `Direct.DesignSemWF D`,
  `MemAddr.addrError D = none` and `Ckpt.imgRootError D = none`; `resume_exact` also takes a state
  with the design's memory count whose words fit. `resume_exact_reached` (any state a run from
  power-on reaches) and `resume_exact_from_ckpt` (any state a run from a valid checkpoint reaches)
  add `Ckpt.wordError D = none`.
- `Compiler/CertIORoundTrip.lean` and `Compiler/CertIOParity.lean`, on the lake side (gate in
  `Compiler/CertIOAudit.lean`): `CertIO.parseCert_renderCert` (the reader inverts the writer) and
  `CertIO.renderCert_injective` (equal bytes are the same certificate).

### What the theorems assume

- `Direct.checkDesign D = .ok ()`: the certificate is well formed for the direct simulator (every
  dependency earlier, operators at their arities and widths, slots in range).
  `Direct.checkDesign_sound` turns it into `Direct.DesignSemWF D`. `EngineSelector` runs it for ir and fp.
- The memory address and depth checks: `MemAddr.addrError D = none` (no address a step forms
  reaches past a memory's depth) and `MemAddr.depthError D = none` (every depth fits its
  `2 ^ aw` table). The certificate admission runs both (section 5), so every admitted certificate
  passes them.
- The checkpoint rules on the certificate: `Ckpt.imgRootError D = none` (every next image of a
  memory is a version of that memory) and `Ckpt.wordError D = none` (every word stored into a
  memory has the memory's width). fp, compaction and resuming need them. `fpChecks` and
  `compactBlocker` check them.
- Runtime shapes. ir checks them before every step (`Direct.checkRuntime`) and refuses otherwise, so its
  theorem needs none. vc's and ref's theorems hold for every state and input. fp needs a start
  state that fits (`Fits D s0`): `startState D false`, `startState D true` and every restored valid
  checkpoint fit (`Projection.CkptResume.wordsFit_reset`, `wordsFit_zero`, `wordsFit_restore`).
- vc's incremental modes need a well-ordered program. `EngineSelector` checks it and falls back to
  the full step, so its theorem has no such hypothesis.

### What is not proved

- lhd's export. lhd (C++) writes the certificate, and the Lean side takes it as the design.
  Nothing proves that a certificate means the RTL it came from. Tests compare them:
  `tests/lhd_dcert_test.sh` (lhd's DCERT4 bytes are `CertIO.renderCert` of the Lean literal it writes),
  `tests/vref_test.sh` (every route against Verilator), and the exporter's oracles (against
  iverilog).
- Native code. The theorems are about the Lean definitions. A compiled program also trusts the
  Lean compiler, the C compiler, Lean's runtime and GMP. The `@[csimp]` replacements
  (`Translation/FastBV` and others) are theorems of the form `f = fFast`, so swapping them in
  changes nothing proved. Nothing else in code generation is proved.
- The loops that run. `Engine.run`, `Engine.trace`, `Engine.runFinal` and `runCycles` are the
  proved loops. `traceLoop`, `cert_run`'s `runLoop` and your own loop are `partial def`s that call
  the same `step` or `cycleStep`; the loop itself has no proof.
- The host. Your buses, memory, devices and their timing are yours. `cycleStep_stepFinal` says
  only that the host acted on the outputs the cycle recorded. `cert_run`'s `plan` and `commit` have
  no proof that they implement a bus protocol.
- Parsers and options: `parseStim`, `parseEdges`, `Bind.parse`, `IoMeta.parse`, `Knobs.parse`,
  `Ckpt.parse`. They are tested (`tests/stim_tab_check.lean`, `tests/engine_check.lean`'s option
  table, `tests/ckpt_selftest.sh`), not proved. `StimTab.inputAt` is tested against `inputAt`, not
  proved equal.
- That a step succeeds. `Sound` speaks only of steps that succeed.
- Speed. The choice of a Moore peek by the cone's size (`Moore.ConePlan.cheap`), automatic compaction
  and `fpmem:auto`'s choice of fp's memory images (`fpMemChoice`) are policies. Each choice is
  proved correct whichever way it goes.
- The TV and legacy routes. They are per-design programs, not engines `EngineSelector` builds.
  TV's per-design proof (`prove_reified_chunked`, `… opt tables` for the step its driver runs by
  default) is not run by its driver; legacy has no proof.

## 4. The run kit

The run kit is what every driver here does besides stepping. Use the pieces you need.

### `HDLProof/Run/Kit.lean`

- `startState D zero`: `Direct.zeroState D` when `zero`, else the power-on state
  `Direct.resetState D` (every flop at its reset value, every memory at its power-on image).
- `designHashLazy D`: the design hash (`Ckpt.designHash`), computed on its first use. The hash
  renders the whole certificate: 3.9 s and about 800 MB on SoomRV's SoC. Compute it only when you
  read or write a checkpoint file.
- `readCkpt D hash p`: reads the checkpoint file `p`, parses it and validates it against `D`. A
  refusal is `CkptRefusal.parse msg` (the bytes do not parse) or `CkptRefusal.invalid msg` (it does
  not belong to the certificate). `CkptRefusal.msg` gives the message, which starts with the file's
  name.
- `writeCkpt D hash p k exts s`: writes the checkpoint of runtime state `s` at cycle `k`, with ext
  sections `exts`, to `p`.
- `ckptAtOutside ckptAt start cycles`: the first requested checkpoint cycle outside a run, as a
  message.
- Compaction. A route that holds memories as functions grows a chain of closures with every
  write. Compaction replaces the state by the restored checkpoint of itself, in memory:
  `E.reload q (Ckpt.restore (Ckpt.save D 0 k #[] (E.view q)))`. Design hash 0 is fine there:
  `Ckpt.restore` ignores it. `compacted_outputs` proves that compaction changes no output.
  - `autoCompactK` is 256 cycles.
  - `compactBlocker D` is why `compacted_outputs` does not cover `D`, or `none`.
  - `autoCompact D cycles` is the drivers' policy: every 256 cycles on a run longer than that, of a
    design with memories, when `compactBlocker D` is `none`.
  - Skip it when `SelectedEngine.autoCompact` is `false` (vc's default engine keeps tables).

### `HDLProof/Run/Stim.lean`

- `Stim`, `parseStim`: the `stim v1` format. `in <ordinal> <width> <value>` holds on every cycle;
  `at <cycle> in <ordinal> <width> <value>` wins on that cycle. An unlisted input is 0 at its
  declared width.
- `inputAt D st k` is cycle `k`'s inputs. `StimTab.of D st` builds them as tables once per run, and
  `StimTab.inputAt tab k` reads them without scanning the stimulus.
- `inputWidth D j` and `maxInput D` are an input's declared width and the input count.
- `EdgeSpec` is `.all` (every clock fires on every cycle), `.third` (no clock fires on cycles with
  `k % 3 = 2`) or `.file rows` (an `edges v1` file, `parseEdges`, `readEdgeSpec`). `edgesAt D e k`
  is cycle `k`'s edges.
- `EdgeTab.of D e lim` builds the schedule as a table for a run that ends before cycle `lim`.
  `EdgeTab.at t k` reads it. `EdgeTab.at_of` proves it equal to `edgesAt`.
- `ticks D st e start n` is the `Direct.Tick` list of cycles `start` to `start + n - 1`, as
  `Compiler.Direct.refTrace` takes it.
- Cycle numbers are absolute: cycle `k`'s tick is the same whether a run starts at 0 or resumes
  from a checkpoint before `k`.

A host that makes its own inputs does not need `Stim`. It builds a `RuntimeInput` of `maxInput D`
values, each `mk_bv (inputWidth D j) v`, with ordinals from `_io.json`.

### The open loop: `HDLProof/Run/Trace.lean`

An open loop knows every cycle's inputs in advance: a stimulus.
- `TraceSim σ` is a route as the open loop drives it: `init`, `step`, `view`, `restore`,
  `compact`, `autoCompact`, `atStart`.
- `TraceSim.ofEngine D E autoCompact atStart` makes one from an engine.
- `traceLoop` is the loop: one recursive function, the state as its argument, one `STEP` line per
  cycle.
- `traceRun route D sim args knobs` is `cert_trace`'s whole program after the certificate: it reads
  the arguments, the stimulus, the edges and the checkpoints, compacts with the period
  `knobs.compact` (a `compact:<K>` argument sets it; `knobs` defaults to `{}`, automatic), and runs
  `traceLoop`.
- `traceMain route D step args` is the same for a step on `RuntimeState` (translation validation's
  per-design drivers).

### The closed loop: `HDLProof/Run/Loop.lean`

A closed loop decides each cycle's inputs from the design's outputs. `cycleStep ctx E st` is one
such cycle, as a pure function; `cert_run` iterates it.
- `Ctx` is the run's context: the design `D`, the host's `bind` file (`Run/Host`), the stimulus
  (`stim`, `stimTab`), the edges (`edges`, `edgeTab`), the input widths `inW`, and `moore`.
  `Ctx.mk' D bind stim edges lim` builds one with its tables.
- `LoopState σ` is `{ s : σ, host : HostState, cycle : Nat }`.
- `CycleOut σ` is a cycle's result: `next` (the loop state after it), `tick` (the edges and inputs
  applied), `outs`, `events` (bus transfers), `status` (a reason to stop, or `none`), `applied`
  (whether the edge was committed), and the engine's `peeks` and `steps`.
- One cycle: the guess (`Ctx.guess`: the stimulus, the bind file's constants and reset, every bus's
  `ready` and `rdata` at 0); the outputs before the edge on the guess; the host's `plan` on them
  (`Plan.stop` or `Plan.go inputs host done events`); the step on the final inputs; `commit`.
- With a peek, the cycle peeks with the guess, peeks again with the final inputs only when they
  differ (the Mealy check), and takes one step. Each state is used once.
- Without a peek, it steps on the guess, and steps again from the same state on the final inputs
  when they differ.
- A Mealy design is one whose outputs read an input in the same cycle. When the outputs on the
  final inputs differ from those on the guess, the cycle stops with status `mealy`: the host decided
  on outputs that are not the design's.
- Moore mode (`ctx.moore`): no output reads an input in the same cycle, so the outputs on the guess
  are the outputs on the final inputs (`Moore.isMoore_sound`). The cycle evaluates the outputs once
  and steps once, with no Mealy check. Set `ctx.moore` only when `Moore.isMoore D` holds:
  `cycleStep_stepFinal_sound` assumes it.
- An engine with no peek of its own gets one for a Moore loop: `SelectedEngine.mooreEngine b p`,
  with `p := Moore.conePlan D`. Its peek evaluates the output cone alone (`Moore.coneOutputs`).
  `cert_run` uses it when the cone has at most 1/32 of the nodes (`Moore.ConePlan.cheap`); with a larger
  cone the engine steps on the guess instead.
- `runCycles ctx E n st` is `n` cycles as a total function; the theorems are stated over it.

`Ctx`'s host is `cert_run`'s bind file: valid/ready buses, host memory, a console, registers
(`bind.md`). A program with its own buses writes its own cycle in the same order. A sketch:

```lean
/-- One cycle of a host with its own buses. `decide` turns the outputs before the edge into the
final inputs. Returns the outputs and the state after the edge. -/
def hostCycle {σ : Type} (E : Engine σ) (moore : Bool) (e : ClockEdges) (guess : RuntimeInput)
    (decide : Array BV → RuntimeInput) (q : σ) : Except (String × σ) (Array BV × σ) :=
  match E.peek? with
  | some pk =>
    match pk e guess q with
    | .error r => .error r
    | .ok (og, q1) =>
      let i := decide og
      if moore || i == guess then E.step e i q1
      else
        match pk e i q1 with
        | .error r => .error r
        | .ok (o, q2) => if o == og then E.step e i q2 else .error ("mealy", q2)
  | none =>
    match E.step e guess q with
    | .error r => .error r
    | .ok (og, qg) =>
      let i := decide og
      if i == guess then .ok (og, qg)
      else
        match E.step e i q with   -- a second step from the same state: allowed, and correct
        | .error r => .error r
        | .ok (o, q') => if moore || o == og then .ok (o, q') else .error ("mealy", q)
```

The theorems in section 3 still apply to every step and peek such a cycle takes:
`Engine.SoundWith` speaks of each one. `cycleStep_sound` and `runCycles_sound` are about
`cycleStep` itself.

## 5. Certificates and checkpoints

### Certificates: DCERT4 only

- A certificate (`.dcert`) is lhd's export of a design. The format is DCERT4. Every driver and
  proof tool reads DCERT4 only.
- `Projection.CertLoadAny.admitFile p` reads and admits a certificate file. It is
  `CertIO.loadCert p`, which is `CertIO.readCertChecked` on the file's bytes.
- `CertIO.readCertChecked` parses the bytes (`CertIO.parseCert`). Then it runs
  `CertIO.certWfError`: at least one clock, every flop and memory clock declared, every output slot
  in range, every commit-table entry and asynchronous image inside the design, every memory's depth
  inside its table (`MemAddr.depthError`), and no address past a depth (`MemAddr.addrError`).
- A refusal from `Projection.CertLoadAny.admitFile` is an `IO.userError`: `<file>: parse: ...` or `<file>: refused: ...`.
  With bytes in hand, call `CertIO.readCertChecked` directly; it returns `Except String DesignCert`.
- An old DCERT3 file is refused. `dcert_upgrade <in.dcert> <out.dcert>`
  (`pass/lean/tools/sim/dcert_upgrade.lean`) converts it to the same record in DCERT4: each memory
  gets depth `2 ^ aw`, the meaning DCERT3 always had. The design hash does not change, so old
  checkpoints still check. DCERT1 is refused everywhere.
- The `_io.json` beside a certificate names its ports, flops and memories (`IoMeta`). The
  certificate itself stores no names.

### Checkpoints: `lhdcert-ckpt v1`

`ckpt.md` is the format's reference. What an embedder needs:
- A checkpoint is one state at one cycle: every flop, and every memory word a step can read.
  Every route writes the same bytes for the same state, and every route resumes from any route's
  checkpoint.
- `design`: the design hash, fnv1a64 of the certificate's DCERT4 rendering (`Ckpt.designHash`,
  over `CertIO.renderCert D`). `Ckpt.validate` refuses a checkpoint of another design.
- `cycle`: the steps applied since power-on. Cycle numbers are absolute.
- `flops`: `(width, value)` per flop ordinal, unsigned.
- `mems`: per memory, its shape (`aw`, `dw`, `depth`), a default value, and the words below `depth`
  that differ from it.
- `exts`: named, opaque sections. A host keeps its own state there; `cert_run` keeps its host in
  the section `cert_run host v1` (`extName`, `HostState.encode`, `HostState.decode`). A tool copies a
  section it does not know unchanged. A driver that advances the state does not carry the sections
  over, because they describe the old cycle.
- The functions (`Compiler/Ckpt.lean`): `Ckpt.save D hash cycle exts s` (a runtime state to a
  checkpoint), `Ckpt.restore c` (a checkpoint to a runtime state; each memory a table, built once),
  `Ckpt.render` (to bytes), `Ckpt.parse` (from bytes, with the digest checked),
  `Ckpt.validate D hash c` (`none`, or the first rule that fails).
- To resume: `E.load (Ckpt.restore c)` after `readCkpt` accepted `c`. `Projection.CkptResume.resume_exact` proves the
  run continues as if it had not stopped.
- `lhd_ckpt` (`pass/lean/tools/sim/lhd_ckpt.lean`) checks, compares, seals and normalizes
  checkpoint files.

## 6. Building against master

### The toolchain

The Lean pin is `formal/lean/lean-toolchain` (`leanprover/lean4:v4.36.0-rc1`). Run `lean` from
inside `formal/lean`, so elan picks the pin. Build your program with the same version: `.olean`
files are tied to the compiler that wrote them. Another Lean refuses them (`failed to read file
'.../HDLProof/Run/Engine.olean', incompatible header`). For a program in its own folder, copy
`formal/lean/lean-toolchain` into that folder, so elan picks the pin there too.

### The Mathlib-free build: `.build-proj.sh`

```bash
cd formal/lean
bash .build-proj.sh                 # every module, into .olean-dev, with the axiom gate
bash .build-proj.sh HDLProof/Run/Engine   # one module
LEAN_PATH=$PWD/.olean-dev lean --run my_program.lean <args>   # run a program, interpreted
```

- It builds the import closure of its roots, in dependency order
  (`Futamura_Projection_Scripts/lean_modules.py`). The roots include every file in
  `pass/lean/tools/{proof,sim,tests}`, so what those files import is built.
- Everything the engines need is in this build: no Mathlib.
- A full build writes `.olean-dev/SOURCES.sha256`, the hash of every source it built. A failed build
  removes it.

### Native programs: `build-opt.sh`

```bash
cd formal/lean
OPT=-O2 ROOT=/abs/path/to/root bash Futamura_Projection_Scripts/build-opt.sh /abs/path/to/my_program.lean
/abs/path/to/root/nat/my_program <args>
```

- `ROOT` must be an absolute path. The build keeps its `.olean` files in `$ROOT/olean`, and its C
  files, objects and binaries in `$ROOT/nat`.
- It builds the library modules that its roots and the program import, then compiles and links the
  program to `$ROOT/nat/<program>`. Several programs on one command line share one module build.
- It is incremental: only a module whose source, or an import, changed is rebuilt. `FORCE=1`
  rebuilds everything; a new toolchain or `OPT` does too. `JOBS=<n>` sets the parallel C compiles
  (default 4).
- `EXTRA_MODULES="Compiler/ReifyGen"` (paths under `LeanSemanticPrimitives/`) adds modules that no
  root imports, for this invocation only.
- It writes `$ROOT/nat/<program>.sources.sha256` for each program.
- The program file may live outside the repository. Its imports must be library modules
  (`LeanSemanticPrimitives.*`, `HDLProof.*`) or the toolchain's: `lean_modules.py` refuses any
  other import.

A program with modules of its own builds them itself, against `$ROOT/olean`, and links them with
the library's objects in `$ROOT/nat`. An example: `main.lean` imports `App.Host` (`App/Host.lean`),
which imports `HDLProof.Run.Engine` and `HDLProof.Run.Kit`; `main.lean` also imports
`LeanSemanticPrimitives.Projection.CertLoadAny`. From the program's folder, after a `build-opt.sh`
with `ROOT=$R` that built those modules (any program that imports them does):

```bash
L=<repo>/formal/lean; R=/abs/path/to/root
cp $L/lean-toolchain .                      # the pin, here too
# the library modules the program imports, and theirs: their objects, in dependency order
LIB=$(cd $L && python3 Futamura_Projection_Scripts/lean_modules.py HDLProof.Run.Engine HDLProof.Run.Kit \
    LeanSemanticPrimitives.Projection.CertLoadAny \
  | while read m; do m=${m#LeanSemanticPrimitives/}; echo "$R/nat/${m//\//_}.o"; done)
# the program's own modules, in dependency order, under one source root (this folder)
mkdir -p olean/App
LEAN_PATH=$R/olean:$PWD/olean lean -R $PWD -o olean/App/Host.olean -c App_Host.c App/Host.lean
LEAN_PATH=$R/olean:$PWD/olean lean -R $PWD -o olean/main.olean -c main.c main.lean
leanc -O2 -c -o App_Host.o App_Host.c
leanc -O2 -c -o main.o main.c
leanc -O2 -o my_program main.o App_Host.o $LIB
```

`build-opt.sh` names an object by its module path without `LeanSemanticPrimitives/`, with `_` for
`/`: `Compiler_Engine.o`, `HDLProof_Run_Engine.o`.

### The lake side

`lake build LeanSemanticPrimitives.Compiler.CompileOpt` builds the theorems that import Mathlib:
`compileDesign_correct`, `compileOpt_correct` and the `*_interp` theorems, under the axiom gate.
`lake build
LeanSemanticPrimitives.Compiler.CertIOAudit` builds the certificate format's theorems under the
axiom gate. `lake build HDLProof.Run.EngineInterp` builds `EngineSelector_vc_sound_interp` and
`EngineSelector_vc_moore_sound_interp` under the axiom gate, and the `HDLProof` modules it
imports (`HDLProof.Run.Engine` and 8 more). Lake finds them through the `HDLProof` library in
`lakefile.toml` (`srcDir` `../../pass/lean/tools`); name the module, since the library has no root
file. The rest of `HDLProof` is built by `.build-proj.sh` only. Lake reads Mathlib from
`formal/lean/.lake/packages` (Mathlib `v4.36.0-rc1`, `lakefile.toml`). A program needs none of this
to run.

### Freshness

`pass/lean/tools/tests/check_fresh.sh <repo root>` checks that `.olean-dev` was built from the
current sources (`SOURCES.sha256`). `check_fresh.sh <repo root> <ROOT>/nat <program>` checks a
native program (`<program>.sources.sha256`). Each prints one `FAIL` line and the changed files,
and exits 1, when the build is stale. Every self-test here runs it first.

### What to import

| for | import |
|---|---|
| `Engine`, `Engine.Sound`, the ir and ref engines | `LeanSemanticPrimitives.Compiler.Engine` |
| the vc engines | `LeanSemanticPrimitives.Compiler.VcEngine` |
| the Moore check, the output cone, `Engine.withPeek` | `LeanSemanticPrimitives.Compiler.Moore` |
| `Knobs`, `EngineSelector`, `withSelectedEngine`, the selector's theorems | `HDLProof.Run.Engine` |
| the fp engine | `HDLProof.Run.FpEngine` |
| loading a certificate | `LeanSemanticPrimitives.Projection.CertLoadAny` (or `LeanSemanticPrimitives.Compiler.CertIOCodec`) |
| checkpoints | `LeanSemanticPrimitives.Compiler.Ckpt`, and `HDLProof.Run.Kit` for files and compaction |
| stimulus and edges | `HDLProof.Run.Stim` |
| port names | `HDLProof.Run.IoMeta` |
| the open loop | `HDLProof.Run.Trace` |
| the closed loop | `HDLProof.Run.Loop`, with `HDLProof.Run.Host` for `cert_run`'s host |
| the loop theorems | `HDLProof.Run.Sound` |
| vc against `interpretDesign` (lake side) | `LeanSemanticPrimitives.Compiler.CompileOpt` |
| vc's selected engine against `interpretDesign` (lake side) | `HDLProof.Run.EngineInterp` |
| an axiom gate of your own (`#audit_axioms`) | `LeanSemanticPrimitives.Projection.AxiomGate` |

## 7. A worked example

`pass/lean/tools/tests/engine_example.lean` loads a certificate, picks knobs, builds the engine,
runs cycles with a stimulus, prints the outputs, saves a checkpoint, and continues two cycles from
that checkpoint. Its stimulus is written for `tests/fixtures/cert_admit_selftest/ram12.dcert`, a 12-word RAM with a
combinational read. The listing below is the file without its header comment.
`tests/run_tier.sh quick` checks that it still is (test `engine_example`).

<!-- engine_example.lean listing: begin -->
```lean
import HDLProof.Run.Engine
import HDLProof.Run.Kit
import HDLProof.Run.Stim
import HDLProof.Run.IoMeta
import LeanSemanticPrimitives.Projection.CertLoadAny

open Compiler HDLProof.Run

/-- The stimulus (`stim v1`): input ordinals from `ram12_io.json`: 1 rp, 2 rw (the read address
`{rp, rw}`), 3 wd, 4 we, 5 wp, 6 ww (the write address `{wp, ww}`). An input a cycle does not
name is 0. -/
def stimText : String := "stim v1
at 0 in 4 1 1
at 0 in 6 2 1
at 0 in 3 8 17
at 0 in 2 2 1
at 1 in 4 1 1
at 1 in 6 2 2
at 1 in 3 8 34
at 1 in 2 2 1
at 2 in 4 1 1
at 2 in 5 2 2
at 2 in 6 2 3
at 2 in 3 8 255
at 2 in 2 2 2
at 3 in 1 2 2
at 3 in 2 2 3
at 4 in 4 1 1
at 4 in 3 8 255
at 6 in 4 1 1
at 6 in 6 2 3
at 6 in 3 8 90
at 6 in 2 2 3
at 7 in 2 2 3
at 8 in 2 2 1
at 9 in 1 2 2
at 9 in 2 2 3
"

/-- Cycles `k .. stop - 1` from engine state `q`. The state goes to the next cycle as this
function's argument, so each step holds the only reference to it (engine.md, section 1). -/
partial def runSteps {σ : Type} (E : Engine σ) (edges : EdgeTab) (tab : StimTab)
    (k stop : Nat) (q : σ) : IO (Except String σ) := do
  if k ≥ stop then return .ok q
  match E.step (edges.at k) (tab.inputAt k) q with
  | .error (why, _) => return .error s!"cycle {k}: refused: {why}"
  | .ok (outs, q') =>
    IO.println s!"STEP {k} {" ".intercalate (outs.toList.map fun o => toString (bv_uint o))}"
    runSteps E edges tab (k + 1) stop q'

def main (args : List String) : IO UInt32 := do
  let cert :: cyc :: out :: opts := args
    | IO.eprintln "usage: engine_example <cert> <cycles> <out.ckpt> [knob options]"; return 2
  let some n := cyc.toNat? | IO.eprintln s!"cycles {repr cyc} is not a number"; return 2
  -- the certificate (DCERT4), admitted as every driver admits it; port names from its _io.json
  let D ← Projection.CertLoadAny.admitFile cert
  let io ← IoMeta.load cert
  -- the knobs: the defaults (vc, optimized, event-driven, memories as tables), then the options
  let (knobs, rest) ← match Knobs.parse {} opts with
    | .ok r => pure r
    | .error e => do IO.eprintln e; return 2
  unless rest.isEmpty do
    IO.eprintln s!"not a knob: {rest}"
    return 2
  -- the stimulus and the edge schedule, as tables built once
  let st ← match parseStim stimText with
    | .ok st => pure st
    | .error e => do IO.eprintln s!"stimulus: {e}"; return 2
  let tab := StimTab.of D st
  let edges := EdgeTab.of D .all (n + 2)
  let hash := designHashLazy D
  -- the engine, in continuation style: its state type `σ` is the route's own
  let r ← withSelectedEngine D knobs fun σ (E : Engine σ) notes => do
    IO.eprintln s!"engine {E.name}"
    for note in notes do IO.eprintln note
    IO.println s!"OUTPUTS {" ".intercalate ((List.range D.outputs.size).map io.outputName)}"
    match ← runSteps E edges tab 0 n (E.load (startState D false)) with
    | .error e => IO.eprintln e; return 1
    | .ok q =>
      -- the checkpoint of the state after `n` cycles, read back and validated
      writeCkpt D hash out n #[] (E.view q)
      match ← readCkpt D hash out with
      | .error r => IO.eprintln r.msg; return 1
      | .ok c =>
        IO.println s!"CKPT cycle {c.cycle}"
        -- two more cycles from the checkpoint, in a new engine state
        match ← runSteps E edges tab c.cycle (c.cycle + 2) (E.load (Ckpt.restore c)) with
        | .error e => IO.eprintln e; return 1
        | .ok _ => return 0
  match r with
  | .ok rc => return rc
  | .error e => IO.eprintln e.message; return 1
```
<!-- engine_example.lean listing: end -->

Run it interpreted, from `formal/lean`, after `.build-proj.sh` (`OUT` is any scratch folder):

```bash
LEAN_PATH=$PWD/.olean-dev lean --run ../../pass/lean/tools/tests/engine_example.lean \
  ../../pass/lean/tools/tests/fixtures/cert_admit_selftest/ram12.dcert 8 $OUT/ram12.ckpt
```

Or natively (`ROOT` is an absolute build folder):

```bash
OPT=-O2 ROOT=$ROOT bash Futamura_Projection_Scripts/build-opt.sh ../../pass/lean/tools/tests/engine_example.lean
$ROOT/nat/engine_example ../../pass/lean/tools/tests/fixtures/cert_admit_selftest/ram12.dcert 8 $OUT/ram12.ckpt route:ir
```

It prints these lines, and writes the same checkpoint bytes, with every knob setting the test
runs: none (vc's default), `mem:fun`, `inc:scan`, `inc:off`, `opt:off`, `route:ir`,
`route:ir ir:raw`, `route:ref`, `route:fp`, `route:fp share:off`, `route:fp loop:full`,
`route:fp fpmem:tree` and `route:fp fpmem:chain`.
`cert_trace` on the same stimulus prints the same `STEP` lines.

```
OUTPUTS bad_rd ok_rd ok_w0 rd_o
STEP 0 1 1 1 0
STEP 1 1 1 1 17
STEP 2 1 1 1 34
STEP 3 0 1 1 254
STEP 4 1 1 1 0
STEP 5 1 1 1 254
STEP 6 1 1 1 0
STEP 7 1 1 1 90
CKPT cycle 8
STEP 8 1 1 1 17
STEP 9 0 1 1 254
```

The design: the read address is `{rp, rw}`, the write address `{wp, ww}`. A write of `0xff` stores
`0xfe`. `rd_o` is the word at the read address before the edge. `ok_w0` is 1 while word 0 is not
`0xff`. `ok_rd` is 1 when the read address is below 12 or the word read is 0; `bad_rd` is the same
with 11. Cycles 0, 1, 2, 4 and 6 write. Each read shows a word written in an earlier cycle, so a
write shows on the next cycle. Cycles 3 and 9 read word 11 (`0xfe`), so `bad_rd` is 0 there. Cycles
8 and 9 run from the checkpoint, in a new engine state, and continue the trace.

On stderr the program prints the engine's name and its notes. On vc:

```
engine vc
vc optimize: accepted; sources 33 -> 18, bindings 42 -> 33
vc incremental: on (event-driven, memories as tables)
```

The checkpoint at cycle 8 holds memory 0's five written words:

```
lhdcert-ckpt v1
design f2c2fbae336c4010
cycle 8
flops 0
mems 1
mem 4 8 12 0 5
0 fe
1 11
2 22
3 5a
b fe
exts 0
digest 0b4fab79fd67776c
```
