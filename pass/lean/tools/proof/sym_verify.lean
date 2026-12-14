/-
`sym_verify` -- prove an unbounded invariant of a design on its projection
residual (M3).

    sym_verify <cert> [!]<output>[,[!]<output>...] [asm:[!]<output>] [in:<input>=<value>]...
               [k:<n>[,<n>...]] [base] [closed|rebuild] [sim:fp|ir|vc (default vc)] [route:fused|var|plain] [emit:<file>] [sf:<n>] [wf:<n>]
               [solver:<cadical>] [work:<dir>] [init:zero|reset|reset_zero|ckpt:<file>] [unreach:<ckpt>]
    sym_verify <cert> conj:<spec> [houdini] [asm:...] [in:...] [jobs:<n>] [sim:...] [solver:...] [work:<dir>]

The specializer is `MemFused.projectMemFDesignAt`: the memory interpreter
with `env0` inlined and the node fold fused into its readers, whose residual
is close to linear in the design. It is correct by
`projectMemFDesignAtW_correct`, so the residual is a `Sym.MemResidual` by
`MemResidual.of_projF`. `route:var` uses `MemVariant.projectMemVarDesignAt`
(`env0` inlined only, `of_projVar`); `route:plain` uses the original
`projectMemDesignAt` (`of_proj`).

`sim:fp|ir|vc` picks the symbolic step (`Kit.SymRoute`): `fp` the specialized residual above,
`ir` the certificate's nodes walked directly (`irStepper_sound`), `vc` the verified compiler's
bindings (`vcStepper_sound`). The default is `vc`; a run naming `closed`, `emit:` or `route:`
and no `sim:` uses `fp` (`route:` is fp's alone). `closed` and `emit:` work on every route: on
fp they use the closed check of the fp variant (`runInvKF`, `runInvKV`, `runInvK`), on ir and
vc the closed `runInvKOn .ir` / `runInvKOn .vc` (`runInvKOn_sound`, through
`Sim.stepper_sound`). A base counterexample is replayed on fp's simulator whatever the route.

Outputs and inputs are named by ordinal or by name (names come from the
`<top>_io.json` next to the certificate). The property holds at a cycle when
the output is NONZERO (or ZERO, with `!`). Assumptions restrict which cycles
count: an output (`asm:`), and inputs held at fixed values (`in:`, e.g.
`in:rst_ni=0` for "reset held"). The initial state is all-zero (flops, memory
words, defaults) unless `init:` names another. `init:reset_zero` is one power-on state
(`initStateOf`: every flop at its reset value, a flop without a reset at the certificate's value,
its initial value or 0, every memory at its power-on image: the start `cert_trace` and the runners
use). `init:reset` is the power-on state with the flops without a reset free (any value), as
`sym_refmap refmap ... init:reset` checks it; k-induction here checks from one state, so
`init:reset` is accepted only when every flop has a reset (the power-on state is then the one
state `initStateOf`) and is refused otherwise, naming those flops. `init:ckpt:<file>` is an
`lhdcert-ckpt v1` checkpoint (validated, then `CkptStateM.toStateM`). `emit:` writes the same
start into the theorem file. `init:` applies to invariants; `conj:` specs start all-zero.

`unreach:<ckpt>`: after an invariant is PROVED, conclude that no run from the start state
reaches a state matching the checkpoint (`HDLProof.Reach.not_reachable_of_verdict`, which takes
the verdict theorem's own statement): the property must have no output assumption, the
certificate and checkpoint must pass the checks `unreachSideB` names, and the checkpoint's own
state must violate the property on a probe input (every input 0, assumed inputs at their
values). The line `UNREACHABLE: <ckpt>` (or `UNREACHABLE NOT CONCLUDED` and why) precedes the
RESULT line; with `emit:` the theorem file also proves `unreachable`.

Steps: load and admit the certificate; specialize the memory interpreter to
it ONCE; then, per candidate property and k (k-major,
first proved wins), build the BASE and STEP obligations of k-induction
(`Sym.baseObl`, `Sym.stepObl`); write each as DIMACS (`Sym.cnfOf`, the CNF
the checker checks); run the UNTRUSTED solver for a binary LRAT proof; then
evaluate the VERIFIED check `Sym.runInvKOf` on that residual, whose acceptance
is `Sym.runInvKOf_sound_ref` given the specializer run (the same trusted native
run, D1, as every FP route). The check is evaluated through
`Sym.runInvKOf_of_obls` over the obligations already built; `rebuild`
evaluates `runInvKOf` itself (repeats the symbolic evaluation), `closed` the
closed check of the route (also rebuilds the step: `runInvKF_sound` on fp,
`runInvKOn_sound` on ir and vc). A satisfiable BASE obligation is a counterexample from the initial
state, replayed on the projection's simulator; a satisfiable STEP obligation
only says the property is not k-inductive. A model the simulator does not confirm gives
`COUNTEREXAMPLE NOT REPLAYED (base)` (exit 7) with the reason: the replay simulator could not be
built (on ir and vc it is specialized at `sf:`/`wf:`, and fp setup running out of fuel needs more,
e.g. `sf:20000000 wf:500000`), the simulator gave no result at a cycle, or the model did not
reproduce (the symbolic step and the simulator disagree).

Every replayed base counterexample is also written to `<work>/[<tag>_k<k>_]cex_inputs.tsv`:
one row per cycle of the obligation (`cycle` then one column per input, named from the
certificate's `_io.json`, unsigned decimal values) and a last line `# fails at cycle <j>`.

`base` builds and solves the BASE obligation only (no step obligation): a bounded search from the
initial state over the cycles 0..k-1. Its results are `COUNTEREXAMPLE (base, replayed)` (exit 1)
or `NO COUNTEREXAMPLE UP TO k = <k>` (exit 8), a search result and not a proof: with several k
values the search deepens until a counterexample.

`conj:<spec> houdini` (Houdini, `Kit.Houdini`): the largest inductive subset of the spec's lines.
Each round drops the lines whose conjunct is not preserved under the kept lines, and the lines whose
conjunct fails from the start state (each solved alone), until a round proves all kept lines; that
round's verified check is the verdict (`INVARIANT PROVED (...; Houdini kept k of n lines)`), and
`<work>/houdini.tsv` lists every line as kept or dropped, with the round and the reason. A dropped
line is not refuted: it may hold on every reachable state and still not be inductive with the rest.
`NOT INDUCTIVE (Houdini: no line is left)` when every line is dropped.

RESULT lines: `INVARIANT PROVED (k=…)`, `COUNTEREXAMPLE (base)`,
`NOT K-INDUCTIVE (step)`, or a refusal with its reason. With several
candidates or k values each attempt's line is prefixed `[<out> k=<k>]` and a
`SUMMARY:` line follows. `emit:<file>` writes the F2 theorem form of the
proved attempt (stated over the route's closed check); `conj:` has no theorem form and refuses
`emit:` (exit 2).
-/
import HDLProof.Sym.ConjT
import LeanSemanticPrimitives.Projection.CertLoadAny
import Lean.Data.Json
import HDLProof.Kit.Driver
import HDLProof.Kit.ConjRun
import HDLProof.Kit.Houdini
import HDLProof.Kit.SymRoute
-- leanStr: the string literals of the theorem files
import HDLProof.Kit.LeanText
import HDLProof.Sym.Closed
-- init:ckpt: a checkpoint as the start state
import LeanSemanticPrimitives.Projection.CkptStateM
-- unreach:<ckpt>: the verdict excludes a checkpoint
import HDLProof.Reach.Refute

open Compiler Projection HDLProof HDLProof.Sym HDLProof.Driver Projection.MemProjection Projection.HwMem
open HDLProof.Kit (SymRoute mkSymRoute defaultSim simWhy leanStr leanBytes hexBytesDef)
open Std.Tactic.BVDecide

/-! ## Counterexample replay -/

/-- Decode the base obligation's input variables into `k` input vectors. -/
def decodeInputs (φ : BVLogicalExpr) (model : Std.HashMap Nat Bool) (inW : List Nat) (k : Nat) :
    Array RuntimeInput := Id.run do
  let entry := φ.bitblast
  let nodes := atomNodes entry.aig
  let nIn := inW.length
  let mut out := #[]
  for j in List.range k do
    out := out.push ((inW.zipIdx.map fun (w, t) =>
      mk_bv w (Int.ofNat (modelValue nodes model (j * nIn + t) w))).toArray)
  return out

/-- What running a solver's model on the simulator gave. -/
inductive ReplayRes where
  /-- The property fails at this cycle, the assumptions holding up to it. -/
  | fails (j : Nat)
  /-- `mkMemSimOfW` refused the residual (`admitsWB` or `checkResidual`). -/
  | noSim
  /-- The simulator gave no result at this cycle. -/
  | stuck (j : Nat)
  /-- Every cycle ran and the property did not fail while the assumptions held;
  `some a`: the assumptions first failed at cycle `a`. -/
  | holds (asmFail : Option Nat)

/-- Run the decoded inputs on the projection's simulator from `s0`; the first
cycle whose assumptions held so far and whose property fails. -/
def replay (D : DesignCert) (R : Program) (sp : InvSpec) (s0 : StateM) (ins : Array RuntimeInput) :
    ReplayRes := Id.run do
  let some sim := mkMemSimOfW D R | return .noSim
  let mut st := s0
  let mut asmFail : Option Nat := none
  for j in List.range ins.size do
    match runMemSim sim (edgesAll D) ins[j]! st with
    | none => return .stuck j
    | some r =>
      if asmFail.isNone && !asmBit r.outputs ins[j]! sp.asmOut sp.asmIn then asmFail := some j
      if asmFail.isNone && !propBit r.outputs sp.prop then return .fails j
      st := r.nextState
  return .holds asmFail


/-! ## F2: the theorem form -/

def leanProp (p : PropSpec) : String := s!"\{ out := {p.out}, nz := {p.nz} }"

def leanSpec (sp : InvSpec) : String :=
  let asmOut := match sp.asmOut with | none => "none" | some p => s!"some {leanProp p}"
  let asmIn := "[" ++ ", ".intercalate (sp.asmIn.map fun (k, c) => s!"({k}, {c})") ++ "]"
  let mds := "[" ++ ", ".intercalate (sp.L.mds.map fun (a, d) => s!"({a}, {d})") ++ "]"
  s!"\{ prop := {leanProp sp.prop}, asmOut := {asmOut}, asmIn := {asmIn}, k := {sp.k}, fuel := {sp.fuel}, \
inW := {sp.inW}, L := \{ fws := {sp.L.fws}, mds := {mds} } }"

/-- The emitted start state of the all-zero default (`init:zero`), as it has always been written. -/
def zeroS0Def : String := "def s0 : StateM :=
  { flops := D.flops.map (fun f => mk_bv f.width 0)
  , mems  := D.memories.map (fun md =>
      { words := List.replicate (2 ^ md.aw) (mk_bv md.dw 0), dflt := mk_bv md.dw 0 }) }"

/-- A self-contained Lean file whose `invariant` is `runInvKF_sound` (`runInvKV_sound`
with `route:var`, `runInvK_sound` with `route:plain`; `runInvKOn_sound` on ir and vc) applied
to a `native_decide` of the closed check on THIS certificate's text. -/
def emitF2 (path : System.FilePath) (name : String) (certText : String) (sf wf : Nat) (sp : InvSpec)
    (pfB pfS : ByteArray) (route sim : String) (s0Def : String := zeroS0Def) (extraImport : String := "")
    (extraDefs : String := "") : IO Unit := do
  let fpChk := if route == "plain" then "runInvK" else if route == "var" then "runInvKV" else "runInvKF"
  let chk := if sim == "fp" then s!"{fpChk} {sf} {wf}" else s!"runInvKOn .{sim}"
  let snd := if sim == "fp" then s!"{fpChk}_sound" else "runInvKOn_sound"
  let src := s!"/- Generated by sym_verify (sim:{sim}). The certificate is the DCERT4 text below;
the LRAT proofs came from an untrusted solver and are checked by `{chk.splitOn " " |>.head!}`, which
`native_decide` evaluates (trusted-native: one `_native` axiom). -/
import HDLProof.Sym.Closed
import LeanSemanticPrimitives.Compiler.CertIOCodec{extraImport}
open Compiler Projection HDLProof HDLProof.Sym

namespace SymF2.{name}

def certText : String := {leanStr certText}

def D : DesignCert := CertIO.certOf certText

/-- The text admits: `D` is the certificate it describes, not the empty design. -/
theorem certText_reads : CertIO.certReads certText = true := by native_decide

{s0Def}

def spec : InvSpec := {leanSpec sp}

{hexBytesDef}def pfB : ByteArray := {leanBytes pfB}
def pfS : ByteArray := {leanBytes pfS}

theorem verdict : {chk} D spec s0 pfB pfS = true := by native_decide

theorem invariant (ins : Nat → RuntimeInput) (hins : ∀ n, (ins n).toList.map BV.width = spec.inW) :
    ∀ n, (∀ j, j ≤ n → asmBit (refOut D (StateM.denote s0) ins j) (ins j) spec.asmOut spec.asmIn = true) →
      propBit (refOut D (StateM.denote s0) ins n) spec.prop = true :=
  {snd} verdict ins hins

#print axioms invariant
{extraDefs}
end SymF2.{name}
"
  IO.FS.writeFile path src

/-- One k-induction attempt for one property, on the residual `R` specialized
once for all attempts. Returns the exit code and the verdict. -/
def attempt (cert : String) (solver : String) (work : System.FilePath) (sf wf : Nat)
    (D : DesignCert) (rt : SymRoute) (s0 : StateM) (tag : String) (prop : PropSpec)
    (asmOut : Option PropSpec) (asmIn : List (Nat × Int)) (kd : Nat) (closed rebuild : Bool) (route sim : String)
    (emit : Option String) (baseOnly : Bool := false)
    (start : String := "all-zero") (s0Def : String := zeroS0Def) (s0Import : String := "")
    (unreach : Option (String × Compiler.Ckpt.Ckpt × String) := none) :
    IO (UInt32 × String) := do
  let pre := if tag.isEmpty then "" else s!"[{tag} k={kd}] "
  let fin (code : UInt32) (v : String) : IO (UInt32 × String) := do
    say s!"  {pre}RESULT: {v}"; return (code, v)
  let nIn := inputCount D
  let sp : InvSpec :=
    { prop, asmOut, asmIn, k := kd, fuel := rt.fuel + 16
    , inW := inputWidths D nIn, L := shapeOf D }
  unless sideOK D sp s0 do
    return ← fin 4 "REFUSED (side checks: shape, input bound, flop bound, edges, or an input value out of range)"
  let t2 ← IO.monoMsNow
  let φB ← match baseObl D rt.S sp s0 with
    | some φ => pure φ
    | none => do
        let why := match baseRun D rt.S sp s0 with
          | .error m => m | .ok (_, st) => if scopedB st then "?" else "definitions not scoped"
        return ← fin 4 s!"REFUSED (base obligation: {why})"
  let φS ← if baseOnly then pure (.const true) else match stepObl D rt.S sp with
    | some φ => pure φ
    | none => do
        let why := match stepRun D rt.S sp with
          | .error m => m
          | .ok ([], _) => "no step"
          | .ok (s :: _, st) =>
              if !scopedB st then "definitions not scoped"
              else if stateShapeOf s.2.2 != some sp.L then "the next state leaves the layout" else "?"
        return ← fin 4 s!"REFUSED (step obligation: {why})"
  let t3 ← IO.monoMsNow
  say s!"  {pre}obligations built in {t3 - t2} ms (symbolic evaluation of {if baseOnly then s!"{kd} steps, base only" else s!"{kd} + {kd + 1} steps"})"
  let wtag := if tag.isEmpty then "" else s!"{tag.map fun c => if c.isAlphanum then c else '_'}_k{kd}_"
  let (aB, bbB, satB, ncB) ← solve solver work s!"{wtag}base" φB
  say s!"  {pre}base: {ncB} clauses; bit-blast+CNF+write {bbB} ms, solver {satB} ms"
  let pfB ← match aB with
    | .unsat p => pure p
    | .sat model => do
        let ins := decodeInputs φB (parseModel model) sp.inW kd
        let notReplayed (why : String) : IO (UInt32 × String) :=
          fin 7 s!"COUNTEREXAMPLE NOT REPLAYED (base): {why}"
        let R ← match rt.fpProgramE sf wf D with
          | .ok R => pure R
          | .error e =>
              return ← notReplayed s!"the solver found a model, but the replay simulator could not be built \
({e} at sf:{sf} wf:{wf}); the model was not checked. Rerun with more fp fuel, e.g. sf:20000000 wf:500000"
        match replay D R sp s0 ins with
        | .noSim =>
            return ← notReplayed "the solver found a model, but the replay simulator refused the fp residual \
(admitsWB or checkResidual); the model was not checked"
        | .stuck j =>
            return ← notReplayed s!"the simulator gave no result at cycle {j} of the solver's model"
        | .holds none =>
            return ← notReplayed s!"the solver's model did not reproduce: on the simulator the property held at \
every cycle 0..{kd - 1} (the symbolic step and the simulator disagree)"
        | .holds (some a) =>
            return ← notReplayed s!"the solver's model did not reproduce: on the simulator the assumptions failed at \
cycle {a} and the property held at every cycle before it (the symbolic step and the simulator disagree)"
        | .fails j =>
            say s!"  {pre}counterexample inputs (cycle: ordinal values): {(ins.toList.take (j + 1)).zipIdx.map fun (i, c) => (c, i.toList.map bv_uint)}"
            let names ← ioNames cert "inputs"
            let nameOf (t : Nat) : String := (names[t]?.filter (!·.isEmpty)).getD s!"in{t}"
            let hdr := "\t".intercalate ("cycle" :: (List.range nIn).map nameOf)
            let rows := ins.toList.zipIdx.map fun (i, c) =>
              "\t".intercalate (toString c :: i.toList.map fun b => toString (bv_uint b))
            let tsv := work / s!"{wtag}cex_inputs.tsv"
            IO.FS.writeFile tsv ("\n".intercalate (hdr :: rows) ++ s!"\n# fails at cycle {j}\n")
            say s!"  {pre}counterexample inputs written to {tsv}"
            return ← fin 1 s!"COUNTEREXAMPLE (base, replayed): the projection's simulator from the initial state fails the property at cycle {j} with assumptions holding"
    | .failed w => return ← fin 5 s!"SOLVER FAILED (base): {w}"
  if baseOnly then
    return ← fin 8 s!"NO COUNTEREXAMPLE UP TO k = {kd} (base only: a search result over cycles 0..{kd - 1}, not a proof)"
  let (aS, bbS, satS, ncS) ← solve solver work s!"{wtag}step" φS
  say s!"  {pre}step: {ncS} clauses; bit-blast+CNF+write {bbS} ms, solver {satS} ms"
  let pfS ← match aS with
    | .unsat p => pure p
    | .sat _ => return ← fin 1 s!"NOT K-INDUCTIVE (step) at k = {kd}: a larger k or a stronger property is needed"
    | .failed w => return ← fin 5 s!"SOLVER FAILED (step): {w}"
  let t4 ← IO.monoMsNow
  -- `admitsWB D` held before specializing, and `R` is this process's run of
  -- the specializer (the D1 trusted native run every FP route makes), so it is
  -- a `MemResidual` (`of_projF`; `of_projVar` / `of_proj` with `route:var` / `route:plain`);
  -- `runInvKOf_sound_ref` takes exactly those two facts. By default
  -- `runInvKOf` is evaluated through `runInvKOf_of_obls`: over the `baseObl` /
  -- `stepObl` values built above, so the symbolic evaluation is not repeated.
  -- `rebuild` evaluates `runInvKOf` itself; `closed` the route's closed check
  -- (`runInvKF` / `runInvKV` / `runInvK` on fp, `runInvKOn` on ir and vc), which
  -- also rebuilds the step (re-specializes on fp, re-compiles on vc).
  let simV : HDLProof.Sym.Sim := if sim == "ir" then .ir else if sim == "vc" then .vc else .fp sf wf
  let closedName := if sim != "fp" then s!"runInvKOn .{sim}"
    else if route == "plain" then "runInvK" else if route == "var" then "runInvKV" else "runInvKF"
  let sndName := if sim != "fp" then "runInvKOn_sound" else s!"{closedName}_sound"
  let mode := if closed then s!"closed {closedName}: rebuild the step, re-build, "
    else if rebuild then "runInvKOf: re-build, " else "runInvKOf via runInvKOf_of_obls: "
  let ok ← if closed then IO.lazyPure (fun _ =>
             if sim != "fp" then runInvKOn simV D sp s0 pfB pfS
             else if route == "plain" then runInvK sf wf D sp s0 pfB pfS
             else if route == "var" then runInvKV sf wf D sp s0 pfB pfS
             else runInvKF sf wf D sp s0 pfB pfS)
           else if rebuild then IO.lazyPure (fun _ => runInvKOf D rt.S sp s0 pfB pfS)
           else IO.lazyPure (fun _ => sideOK D sp s0 && checkUnsat φB pfB && checkUnsat φS pfS)
  let t5 ← IO.monoMsNow
  say s!"  {pre}verified check ({mode}LRAT-check both) in {t5 - t4} ms"
  if ok then
    -- unreach:<ckpt>: the invariant excludes the checkpoint (HDLProof.Reach.not_reachable_of_verdict)
    let mut extraDefs := ""
    let mut extraImport := s0Import
    if let some (up, c, ctext) := unreach then
      let probe : RuntimeInput := sp.inW.toArray.mapIdx fun k w => mk_bv w ((sp.asmIn.lookup k).getD 0)
      let r0 := StateM.denote s0
      let why : Option String :=
        if sp.asmOut.isSome then some "the property has an output assumption (asm:); unreach: needs none"
        else if !HDLProof.Reach.designOKB D then some "the direct simulator refuses the certificate"
        else if Compiler.MemAddr.addrError D != none then some "the memory-address check fails"
        else if Compiler.Ckpt.imgRootError D != none || Compiler.Ckpt.wordError D != none then
          some "a certificate rule of checkpoints fails (imgRootError or wordError)"
        else if Compiler.Ckpt.validate D (Compiler.Ckpt.designHash D) c != none then some "the checkpoint does not validate"
        else if !HDLProof.Reach.unreachSideB D c r0 then some "the start state's memories do not fit the certificate"
        else if !HDLProof.Reach.probeB D c sp.inW sp.asmIn sp.prop probe then
          some "the checkpoint's own state satisfies the property on the probe input (inputs 0, assumed inputs at their values)"
        else none
      match why with
      | some w => say s!"  {pre}UNREACHABLE NOT CONCLUDED ({up}): {w}"
      | none =>
        say s!"  {pre}UNREACHABLE: {up} -- not_reachable_of_verdict: no run from the {start} state (every clock \
firing, inputs at their declared widths meeting the input assumptions) reaches a state matching the checkpoint"
        extraImport := extraImport ++ "\nimport HDLProof.Reach.Refute"
        let probeLit := "#[" ++ ", ".intercalate (probe.toList.map fun b => s!"mk_bv {b.width} {b.value}") ++ "]"
        extraDefs := s!"
def targetText : String := {leanStr ctext}

def target : Compiler.Ckpt.Ckpt := match Compiler.Ckpt.parse targetText.toUTF8 with
  | .ok c => c
  | .error _ => default

def probe : RuntimeInput := {probeLit}

theorem side : HDLProof.Reach.unreachSideB D target (StateM.denote s0) = true := by native_decide

theorem probeOK : HDLProof.Reach.probeB D target spec.inW spec.asmIn spec.prop probe = true := by native_decide

/-- No run from the start state reaches a state matching the checkpoint. -/
theorem unreachable : ¬ HDLProof.Reach.Reachable D (StateM.denote s0)
    (HDLProof.Reach.symAdm D spec.inW spec.asmIn) (HDLProof.Reach.Matches D target) :=
  HDLProof.Reach.not_reachable_of_verdict side rfl (fun ins hins => invariant ins hins) probeOK

#print axioms unreachable
"
    if let some ef := emit then
      let name := ((System.FilePath.mk ef).fileStem.getD "F2").map fun c => if c.isAlphanum then c else '_'
      emitF2 ef name (← IO.FS.readFile cert) sf wf sp pfB pfS route sim s0Def extraImport extraDefs
      say s!"  {pre}theorem form written to {ef} ({sndName} via native_decide)"
    fin 0 s!"INVARIANT PROVED (k={kd}) -- runInvKOf_sound_ref: on every run from the {start} state, the property holds at every cycle whose assumptions held"
  else
    fin 6 "CHECK REJECTED (the verified checker did not accept the proofs)"

/-! ## Conjunctive induction with register facts and case splits (M8)

`sym_verify <cert> conj:<spec> ...`. One conjunct (or one group) per line:

    <name> [!]<output>                   an output, nonzero (zero with `!`)
    <name> eq <reg> <reg>                two registers hold equal values
    <name> eqif <case> <reg> <reg>       ... whenever <case> holds
    <name> oneof <case>;<case>;...       the state is in one of these cases
    ... [hyps: <name> ...] [split: <name of a oneof>]

A <case> is `<reg>=<value>[,<reg>=<value>...]`. A register is a flop name from
the io sidecar, or the BASE name of a bit-blasted register (`x` for `x[0]`,
`x[1]`, ...): an `eq` pairs such registers bit by bit and a case assigns them
bit by bit. `hyps:` lists the conjuncts a target's STEP assumes (all when
absent); `split:` checks the target once per case of that `oneof`, each from a
template state in which the case's registers are constants and every `eq`
(and every `eqif` the case satisfies) shares one variable. Each case is one
symbolic run, built `runs:<n>` at a time (default: `jobs`; a run holds its
symbolic state until the final check); the obligations are solved in parallel
(`jobs:<n>`, default 8). The verdict is `runConjTOf` (`runConjTOf_sound_ref`),
evaluated as `sideOKC && checkT` over the runs built here. A satisfiable STEP
is decoded through its case's template into a state and two cycles of inputs;
every conjunct is evaluated on it at both cycles, and `<work>/cti_<target>.txt`
lists the conjuncts false at each cycle, the nonzero inputs, the registers that
change and the whole state by register name (untrusted diagnostics). `replay`
also re-runs the two cycles on the projection's simulator. -/

/-! ## Counterexample evaluation (diagnostics only)
A counterexample report evaluates the decoded state through the run's definitions.
That output is untrusted: no verdict uses it. `evalD` is `BVExpr.eval` reading the
variables from an array, with every shift amount clamped to the width (`x <<< n` for
`n >= w` equals `x <<< w`), so a large symbolic amount never makes `Nat.shiftLeft`
build `2^n`. `extendD` extends the primary values through the definitions in order,
like `extendSt`, in linear time. -/
def conjMain (cert specPath : String) (rest : List String) : IO UInt32 := do
  let opt (k : String) : Option String := rest.findSome? (fun t => (t.dropPrefix? (k ++ ":")).map (·.toString))
  let sf := ((opt "sf").bind (·.toNat?)).getD 20000
  let wf := ((opt "wf").bind (·.toNat?)).getD 200
  let jobs := max 1 (((opt "jobs").bind (·.toNat?)).getD 8)
  let solver ← match opt "solver" with
    | some s => pure s
    | none => do pure ((← IO.appDir) / "cadical").toString
  -- a conjunctive invariant has no theorem form: emit: is refused, not ignored
  if (opt "emit").isSome then
    IO.eprintln "emit: is not supported with conj: (sym_verify writes no theorem file for a conjunctive invariant)"
    return 2
  let work := System.FilePath.mk ((opt "work").getD "sym_work")
  IO.FS.createDirAll work
  let D ← Projection.CertLoadAny.admitFile cert
  let lines ← match parseSpec (← IO.FS.readFile specPath) with
    | .ok l => pure l
    | .error e => do IO.eprintln s!"{specPath}: {e}"; return 2
  if lines.isEmpty then IO.eprintln s!"{specPath}: no conjuncts"; return 2
  let flopNames ← ioNames cert "flops"
  let mut fidx : Std.HashMap String Nat := {}
  for (n, k) in flopNames.toList.zipIdx do
    unless n.isEmpty do fidx := fidx.insert n k
  let L := shapeOf D
  let propOfTok (tok : String) : IO (Option PropSpec) := do
    let (nz, name) := if tok.startsWith "!" then (false, (tok.drop 1).toString) else (true, tok)
    return (← resolvePort cert "outputs" name).map fun n => { out := n, nz }
  let asmOut ← match opt "asm" with
    | none => pure none
    | some a => do
        let some p ← propOfTok a | IO.eprintln s!"no output {repr a}"; return 2
        pure (some p)
  let mut asmIn : List (Nat × Int) := []
  for tok in rest.filterMap (fun t => (t.dropPrefix? "in:").map (·.toString)) do
    match tok.splitOn "=" with
    | [nm, vs] =>
        let some k ← resolvePort cert "inputs" nm | IO.eprintln s!"no input {repr nm}"; return 2
        let some v := vs.toInt? | IO.eprintln s!"bad value {repr vs}"; return 2
        asmIn := asmIn ++ [(k, v)]
    | _ => IO.eprintln s!"in:<input>=<value>, got {repr tok}"; return 2
  -- the conjuncts of a list of lines (Kit.ConjRun.buildConj: the builder sym_refmap reads its
  -- `inv` file with)
  let partsOf (ls : List SpecLine) : IO (Except String ConjParts) := buildConj ls fidx L.fws (fun tok => do
      return match ← propOfTok tok with
        | some p => .ok p
        | none => .error s!"no output {repr tok}")
  match ← partsOf lines with
  | .ok _ => pure ()
  | .error e => IO.eprintln e; return 2
  say s!"{cert}"
  say s!"  shape: sources {D.sources.size} nodes {D.nodes.size} outputs {D.outputs.size} \
flops {D.flops.size} memories {D.memories.size} clocks {D.clocks.size}"
  unless HwMem.admitsWB D do
    say "  RESULT: REFUSED (the memory route does not admit this certificate)"; return 4
  let t0 ← IO.monoMsNow
  let fpOnly := (opt "route").isSome
  let sim := defaultSim (opt "sim") fpOnly
  let rt ← match ← IO.lazyPure (fun _ => mkSymRoute sim "fused" sf wf D) with
    | .ok rt => pure rt
    | .error e => do say s!"  RESULT: REFUSED ({e})"; return 4
  let t1 ← IO.monoMsNow
  say s!"  route sim:{sim}{simWhy (opt "sim") fpOnly}: {rt.name}, set up in {t1 - t0} ms"
  say s!"  [time] setup {t1 - t0}"
  let s0 := zeroState D
  let houdini := rest.contains "houdini"
  let inNames ← ioNames cert "inputs"
  -- Houdini (Kit.Houdini): drop the lines a round does not prove until one round proves all
  let mut cur := lines
  let mut drops : List HoudiniDrop := []
  let mut round := 0
  repeat
    round := round + 1
    let C ← match ← partsOf cur with
      | .ok C => pure C
      | .error e => do IO.eprintln e; return 2
    let conjs := C.conjs
    let n := conjs.size
    let sp : ConjTSpec := { conjs := conjs.toList, hyps := C.hyps.toList, split := C.split.toList, asmOut, asmIn,
                            fuel := rt.fuel, inW := inputWidths D (inputCount D), L }
    let allC := sp.allCases
    let nObl := (List.range n).foldl (fun acc t => acc + (sp.casesOf t).length) 0
    say s!"  conjunctive invariant{if houdini then s!" (Houdini round {round})" else ""}: {cur.length} lines, {n} conjuncts, \
{allC.length} case(s), {nObl} step obligations; k = 1; jobs {jobs}; initial state all-zero"
    -- the runs, the obligations and their counterexample reports: Kit.ConjRun's loop, which the
    -- `inv` phase of sym_refmap runs too
    let job : ConjJob :=
      { D, S := rt.S, sp, s0, names := C.names, flopNames, inNames, solver, work, jobs
      , runJobs := max 1 (((opt "runs").bind (·.toNat?)).getD jobs), filePre := "conj"
      , ctiPre := if houdini then s!"r{round}_" else ""
      , replay := if rest.contains "replay" then some ((fun _ => rt.fpProgramE sf wf D), s!"sf:{sf} wf:{wf}") else none }
    let r ← proveConj job
    match r with
    | .refused why => say s!"  RESULT: REFUSED ({why})"; return 4
    | .solverBase w => say s!"  RESULT: SOLVER FAILED (base): {w}"; return 5
    | .solverStep tag w => say s!"  [{tag}] RESULT: SOLVER FAILED: {w}"; return 5
    | .solverTask e => say s!"  RESULT: SOLVER FAILED (task: {e})"; return 5
    | .baseCex =>
      if !houdini then
        say "  RESULT: COUNTEREXAMPLE (base): some conjunct fails from the initial state"; return 1
      let bad ← match ← baseFailing job C.names (cur.map (·.name)) with
        | .ok b => pure b
        | .error e => do say s!"  RESULT: SOLVER FAILED (Houdini base): {e}"; return 5
      if bad.isEmpty then
        say "  RESULT: SOLVER FAILED (Houdini: the base fails but no line fails alone)"; return 5
      say s!"  Houdini round {round}: dropped (fail from the start state): {bad}"
      drops := drops ++ bad.map fun l => { line := l, round, reason := "fails from the start state" }
      cur := keepLines cur bad
    | .notInductive failing =>
      if !houdini then
        say s!"  RESULT: NOT INDUCTIVE (step): not preserved under their hypotheses: {failing}"; return 1
      let bad := (failing.map lineOfTag).eraseDups
      say s!"  Houdini round {round}: dropped (not preserved): {bad}"
      drops := drops ++ bad.map fun l => { line := l, round, reason := "not preserved" }
      cur := keepLines cur bad
    | .proved pfB pfL rb r0 runList _ =>
      let t3 ← IO.monoMsNow
      let ok ← IO.lazyPure (fun _ => sideOKC D sp.plain s0 && checkT sp s0 rb r0 runList pfB pfL)
      let t4 ← IO.monoMsNow
      say s!"  verified check (runConjTOf = sideOKC && checkT over the runs above; LRAT-check all) in {t4 - t3} ms"
      if houdini then
        let tsv := "line\tverdict\tround\treason\n" ++ String.join (cur.map fun l => s!"{l.name}\tkept\t{round}\tproved\n")
          ++ String.join (drops.map fun d => s!"{d.line}\tdropped\t{d.round}\t{d.reason}\n")
        IO.FS.writeFile (work / "houdini.tsv") tsv
        say s!"  Houdini: kept {cur.length} of {lines.length} lines in {round} round(s): {cur.map (·.name)}"
        for d in drops do say s!"  Houdini: dropped {d.line} (round {d.round}: {d.reason})"
      if ok then
        say s!"  RESULT: INVARIANT PROVED (conjunctive, k=1{if houdini then s!"; Houdini kept {cur.length} of {lines.length} lines" else ""}) -- runConjTOf_sound_ref: on every run from the all-zero state, every conjunct holds at every cycle whose assumptions held"
        return 0
      else
        say "  RESULT: CHECK REJECTED (the verified checker did not accept the proofs)"
        return 6
    if cur.isEmpty then
      let tsv := "line\tverdict\tround\treason\n" ++ String.join (drops.map fun d => s!"{d.line}\tdropped\t{d.round}\t{d.reason}\n")
      IO.FS.writeFile (work / "houdini.tsv") tsv
      for d in drops do say s!"  Houdini: dropped {d.line} (round {d.round}: {d.reason})"
      say s!"  RESULT: NOT INDUCTIVE (Houdini: no line is left)"
      return 1
  return 1

def main (args : List String) : IO UInt32 := do
  match args with
  | cert :: props :: rest =>
    if let some spec := props.dropPrefix? "conj:" then
      return ← conjMain cert spec.toString rest
    let opt (k : String) : Option String := rest.findSome? (fun t => (t.dropPrefix? (k ++ ":")).map (·.toString))
    let ks := (((opt "k").getD "1").splitOn ",").filterMap (·.toNat?)
    let sf := ((opt "sf").bind (·.toNat?)).getD 20000
    let wf := ((opt "wf").bind (·.toNat?)).getD 200
    let solver ← match opt "solver" with
      | some s => pure s
      | none => do
          let sys ← IO.appDir
          pure (sys / "cadical").toString
    let work := System.FilePath.mk ((opt "work").getD "sym_work")
    IO.FS.createDirAll work
    let D ← Projection.CertLoadAny.admitFile cert
    -- a theorem file embeds the certificate and decodes it with `CertIO.certOf`, the admission
    -- `admitFile` just passed (`readCertChecked`), so its `certText_reads` theorem holds
    let propOfTok (tok : String) : IO (Option PropSpec) := do
      let (nz, name) := if tok.startsWith "!" then (false, (tok.drop 1).toString) else (true, tok)
      return (← resolvePort cert "outputs" name).map fun n => { out := n, nz }
    let mut cands : List (String × PropSpec) := []
    for tok in props.splitOn "," do
      let some p ← propOfTok tok | IO.eprintln s!"no output {repr tok}"; return 2
      cands := cands ++ [(tok, p)]
    if ks.isEmpty then IO.eprintln "k:<n>[,<n>...]"; return 2
    let asmOut ← match opt "asm" with
      | none => pure none
      | some a => do
          let some p ← propOfTok a | IO.eprintln s!"no output {repr a}"; return 2
          pure (some p)
    let mut asmIn : List (Nat × Int) := []
    for tok in rest.filterMap (fun t => (t.dropPrefix? "in:").map (·.toString)) do
      match tok.splitOn "=" with
      | [nm, vs] =>
          let some k ← resolvePort cert "inputs" nm | IO.eprintln s!"no input {repr nm}"; return 2
          let some v := vs.toInt? | IO.eprintln s!"bad value {repr vs}"; return 2
          asmIn := asmIn ++ [(k, v)]
      | _ => IO.eprintln s!"in:<input>=<value>, got {repr tok}"; return 2
    -- the start state: all-zero (the default), the power-on state, or a checkpoint
    -- `init:reset` leaves the flops without a reset free; this checker has one start state, so it
    -- takes `init:reset` only when there is no such flop (the power-on state is then `initStateOf`)
    let noReset : List Nat := (List.range D.flops.size).filter fun j => (D.flops[j]?.map (·.resetPin.isNone)).getD false
    let (s0, start, s0Def, s0Import) ← match opt "init" with
      | none | some "zero" => pure (zeroState D, "all-zero", zeroS0Def, "")
      | some "reset_zero" =>
        pure (initStateOf D, "power-on (flops at their reset values, the flops without a reset at the certificate's values, memories at their power-on images)",
              "def s0 : StateM := Projection.HwMem.initStateOf D", "")
      | some "reset" =>
        if noReset.isEmpty then
          pure (initStateOf D, "power-on (every flop has a reset: flops at their reset values, memories at their power-on images)",
                "def s0 : StateM := Projection.HwMem.initStateOf D", "")
        else do
          let names ← ioNames cert "flops"
          let fn := noReset.map fun j => names.getD j s!"flop{j}"
          say s!"{cert}"
          say s!"  RESULT: REFUSED (init:reset leaves the flops without a reset free, and k-induction here checks \
from one state; {noReset.length} flop(s) without a reset: {fn}; init:reset_zero checks from the power-on state with \
them at the certificate's values)"
          return 4
      | some x =>
        if x.startsWith "ckpt:" then
          let p := (x.drop 5).toString
          let txt ← IO.FS.readFile p
          match Compiler.Ckpt.parse txt.toUTF8 with
          | .error e => IO.eprintln s!"{p}: {e}"; return 2
          | .ok c =>
            if let some e := Compiler.Ckpt.validate D (Compiler.Ckpt.designHash D) c then
              IO.eprintln s!"{p}: {e}"; return 2
            pure (CkptStateM.toStateM c, s!"checkpoint (cycle {c.cycle} of {p})",
                  s!"def ckptText : String := {leanStr txt}\n\ndef s0 : StateM := match Compiler.Ckpt.parse ckptText.toUTF8 with\n  | .ok c => Projection.CkptStateM.toStateM c\n  | .error _ => default",
                  "\nimport LeanSemanticPrimitives.Projection.CkptStateM")
        else do IO.eprintln s!"init:{x} is not one of zero | reset | reset_zero | ckpt:<file>"; return 2
    -- unreach:<ckpt>: after a proof, conclude that the checkpoint is unreachable
    let unreach ← match opt "unreach" with
      | none => pure none
      | some p => do
        let txt ← IO.FS.readFile p
        match Compiler.Ckpt.parse txt.toUTF8 with
        | .error e => IO.eprintln s!"{p}: {e}"; return 2
        | .ok c => pure (some (p, c, txt))
    say s!"{cert}"
    say s!"  shape: sources {D.sources.size} nodes {D.nodes.size} outputs {D.outputs.size} \
flops {D.flops.size} memories {D.memories.size} clocks {D.clocks.size}"
    let pstr (p : PropSpec) : String := s!"output {p.out} {if p.nz then "nonzero" else "zero"}"
    say s!"  propert{if cands.length == 1 then "y" else "ies (first proved wins)"}: \
{", ".intercalate (cands.map fun (t, p) => s!"{t} = {pstr p}")}\
{match asmOut with | some a => s!", assuming {pstr a}" | none => ""}\
{if asmIn.isEmpty then "" else s!", assuming inputs {asmIn}"}; k in {ks}; initial state {start}"
    unless HwMem.admitsWB D do
      say "  RESULT: REFUSED (the memory route does not admit this certificate)"; return 4
    let t0 ← IO.monoMsNow
    let route := (opt "route").getD "fused"
    unless ["fused", "var", "plain"].contains route do
      IO.eprintln s!"route:{route} is not one of fused | var | plain"; return 2
    let fpOnly := rest.contains "closed" || (opt "emit").isSome || (opt "route").isSome
    let sim := defaultSim (opt "sim") fpOnly
    let rt ← match ← IO.lazyPure (fun _ => mkSymRoute sim route sf wf D) with
      | .ok rt => pure rt
      | .error e => do say s!"  RESULT: REFUSED ({e})"; return 4
    let t1 ← IO.monoMsNow
    say s!"  route sim:{sim}{simWhy (opt "sim") fpOnly}: {rt.name}, set up in {t1 - t0} ms"
    say s!"  [time] setup {t1 - t0}"
    let single := cands.length == 1 && ks.length == 1
    let mut last : UInt32 := 2
    let mut verdicts : List String := []
    for kd in ks do
      for (tok, prop) in cands do
        let (code, v) ← attempt cert solver work sf wf D rt s0 (if single then "" else tok) prop
          asmOut asmIn kd (rest.contains "closed") (rest.contains "rebuild") route sim (opt "emit")
          (rest.contains "base") start s0Def s0Import unreach
        verdicts := verdicts ++ [s!"{tok} k={kd}: {(v.splitOn " --").head!}"]
        last := code
        if code == 0 then
          unless single do say s!"  SUMMARY: {tok} PROVED at k={kd} after {verdicts.length} attempt(s)"
          return 0
        -- base-only: a counterexample ends the search, none at this k deepens it
        if rest.contains "base" && code == 1 then
          unless single do say s!"  SUMMARY: {tok} COUNTEREXAMPLE at k={kd}"
          return 1
        -- a refusal or a solver failure not tied to the property repeats for every candidate
        if code == 4 || code == 5 then
          unless single do say s!"  SUMMARY: stopped ({v})"
          return code
    unless single do say s!"  SUMMARY: none proved: {verdicts}"
    return last
  | _ =>
    IO.eprintln "usage: sym_verify <cert> [!]<out>[,[!]<out>...] [asm:<output>] [in:<input>=<value>]... [k:<n>[,<n>...]] [base] [closed|rebuild] [sim:fp|ir|vc (default vc)] [route:fused|var|plain] [emit:<file>] [sf:<n>] [wf:<n>] [solver:<cadical>] [work:<dir>] [init:zero|reset|reset_zero|ckpt:<file>] [unreach:<ckpt>]"
    return 2
