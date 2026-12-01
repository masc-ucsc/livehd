/-
# `cert_trace`'s open-loop trace, for a step given as a function

`cert_trace` runs routes `ir` and `vc`, which take any certificate. Routes compiled per design
(translation validation's reified step, `ReifyGen`) are their own programs; `traceMain` is the
main such a program calls, with its certificate and its step. It reads `cert_trace`'s
arguments and prints `cert_trace`'s lines, so the traces compare line for line:

    <cycles> <stim> [edges:all|edges:third|edges:file:<path>] [init:reset|init:zero]
        [ckpt-in:<file>] [ckpt-at:<cycle>:<file>] [ckpt-out:<file>] [compact:<cycles>]

* `STEP <k> <out0> <out1> ...`: each output's unsigned value, before the edge.
* The stimulus (`stim v1`), the edge schedule and the start states are `cert_trace`'s
  (`Run/Stim`: `StimTab`, `EdgeTab`, built once per run: `edgesAt`'s edges on every cycle,
  `EdgeTab.at_of`; `Direct.resetState`, `Direct.zeroState`).
* Checkpoints are `lhdcert-ckpt v1` (`Compiler/Ckpt`, `formats/ckpt.md`) with absolute cycle
  numbers: `ckpt-in:` starts at the checkpoint's cycle; `ckpt-at:` and `ckpt-out:` write the
  bytes every other route writes for the same state.
* Compaction is `cert_trace`'s (`Run/Kit`'s `autoCompact`): every 256 cycles on a run longer than
  that of a design with memories, when the certificate meets `compacted_outputs`' hypotheses
  (`compactBlocker`); `compact:<K>` sets the period, `compact:0` turns it off. A compaction's
  checkpoint carries design hash 0 (`restore` ignores it), so a run computes the design hash only
  when it reads or writes a checkpoint (`Run/Kit`). It changes no output when the step
  is `interpretDesign` (`Run/Sound`, `compacted_outputs`), which a reified step is by its
  per-design theorem (`ReifyProof`: `prove_reified_chunked` for the chunked step, `… opt` for
  the chunked step of the optimized program). `traceMainTab` is the trace main of a step that
  keeps memories as vc's tables (`… tables`): no automatic compaction.

`traceRun` is the loop for any state type (`TraceSim`): the legacy model keeps its own record
and is converted only where a checkpoint is taken or read
(`Legacy_Fast_Model_Simulator/scripts/make_legacy_sim.py --trace`); `traceMain` is it for a step
on `RuntimeState`; `TraceSim.ofEngine` is it for any route's engine (`Compiler/Engine`), which is
how `cert_trace` runs every route `EngineSelector` builds. The loop hands the state from one cycle
to the next as the argument of a recursive function (`traceLoop`), so each step holds the only
reference to it and an engine that keeps state (vc's tables and environment) updates it in place.
-/
import HDLProof.Run.Engine
import HDLProof.Run.Kit
import HDLProof.Run.Stim
import LeanSemanticPrimitives.Compiler.Ckpt
import LeanSemanticPrimitives.Compiler.DirectTrace
import LeanSemanticPrimitives.Compiler.MemAddr

namespace HDLProof
namespace Run

open Compiler

/-- A route compiled for one design, as `traceRun` drives it: its own state `σ`, and how a
checkpoint is taken of it and put back into it. -/
structure TraceSim (σ : Type) where
  /-- `init:zero` (true) or the power-on state (false) -/
  init    : Bool → σ
  /-- one step: the outputs before the edge and the next state, or why the step is refused -/
  step    : ClockEdges → RuntimeInput → σ → Except String (Array BV × σ)
  /-- the state a checkpoint is taken of -/
  view    : σ → RuntimeState
  /-- a checkpoint `Ckpt.validate` accepted, as this route's state -/
  restore : Ckpt.Ckpt → σ
  /-- replace the state by its restored checkpoint (design hash, cycle), when the route keeps
  memories as chains of functions; `none` turns compaction off. `traceLoop` passes design hash
  0: the checkpoint never leaves memory, and `restore` ignores it. -/
  compact : Option (Nat → Nat → σ → σ) := none
  /-- whether automatic compaction applies; `false` for a route that keeps its memories as
  tables (vc's default engine), where only an explicit `compact:<K>` compacts -/
  autoCompact : Bool := true
  /-- run once the start state is set and the checkpoints are checked, just before the first
  cycle, with the cycle count, the start cycle and the action that writes the checkpoints due at
  the start; `some code` ends the run with that exit code (a route that refused the design) -/
  atStart : Nat → Nat → IO Unit → IO (Option UInt32) := fun _ _ _ => pure none

/-- `traceRun`'s cycles `k .. stop - 1` from state `s`: the state goes from one cycle to the next as
this function's argument (module header). The final state and the number of compactions, or
`none` after a refused step, which is reported. -/
partial def traceLoop {σ : Type} (D : DesignCert) (sim : TraceSim σ) (edges : EdgeTab) (tab : StimTab)
    (saveAt : Nat → σ → IO Unit) (start stop compactK : Nat) (k : Nat) (s : σ)
    (compactions : Nat) : IO (Option (σ × Nat)) := do
  if k ≥ stop then return some (s, compactions)
  saveAt k s
  let (s, compactions) :=
    if compactK > 0 && k > start && (k - start) % compactK == 0 then
      match sim.compact with
      | some f => (f 0 k s, compactions + 1)
      | none => (s, compactions)
    else (s, compactions)
  match sim.step (edges.at k) (tab.inputAt k) s with
  | .error e =>
    (← IO.getStdout).flush
    IO.eprintln s!"step {k}: refused: {e}"
    return none
  | .ok (outs, s') =>
    IO.println s!"STEP {k} {" ".intercalate (outs.toList.map (fun o => toString (bv_uint o)))}"
    traceLoop D sim edges tab saveAt start stop compactK (k + 1) s' compactions

/-- `cert_trace`'s loop, for a route compiled for `D` (named `route` in messages). The compaction
period is `knobs.compact` (`none`: automatic, `some 0`: off, `some K`: every `K` cycles); a
`compact:<K>` argument sets it, read by `Knobs.apply?`. The other knobs are the caller's
(`EngineSelector` reads them). -/
def traceRun {σ : Type} (route : String) (D : DesignCert) (sim : TraceSim σ) (args : List String)
    (knobs : Knobs := {}) : IO UInt32 := do
  match args with
  | cyc :: stimPath :: rest =>
    let some cycles := cyc.toNat? | IO.eprintln s!"cycles {repr cyc} is not a number"; return 2
    let mut edgeOpt := "edges:all"
    let mut zeroInit := false
    let mut ckptIn : Option String := none
    let mut ckptAt : Array (Nat × String) := #[]
    let mut ckptOut : Option String := none
    let mut knobs := knobs
    if knobs.compact.getD 0 > 0 && sim.compact.isNone then
      IO.eprintln s!"compact: route {route} has no compaction"
      return 2
    let mut sched := false
    for opt in rest do
      if opt.startsWith "edges:file:" then
        edgeOpt := opt; sched := true
      else if opt.startsWith "ckpt-in:" then
        ckptIn := some (opt.replace "ckpt-in:" "")
      else if opt.startsWith "ckpt-out:" then
        ckptOut := some (opt.replace "ckpt-out:" "")
      else if opt.startsWith "compact:" then
        match knobs.apply? opt with
        | some (.ok k) =>
          if k.compact.getD 0 > 0 && sim.compact.isNone then
            IO.eprintln s!"compact: route {route} has no compaction"
            return 2
          knobs := k
        | some (.error e) => do IO.eprintln e; return 2
        | none => do IO.eprintln s!"unknown option {opt}"; return 2
      else if opt.startsWith "ckpt-at:" then
        match (opt.replace "ckpt-at:" "").splitOn ":" with
        | k :: p@(_ :: _) =>
          match k.toNat? with
          | some k => ckptAt := ckptAt.push (k, ":".intercalate p)
          | none => do IO.eprintln s!"ckpt-at: {repr k} is not a number"; return 2
        | _ => do IO.eprintln s!"ckpt-at expects <cycle>:<file>, got {repr opt}"; return 2
      else
        match opt with
        | "edges:all" => if !sched then edgeOpt := opt
        | "edges:third" => if !sched then edgeOpt := opt
        | "init:reset" => zeroInit := false
        | "init:zero" => zeroInit := true
        | _ => do IO.eprintln s!"unknown option {opt}"; return 2
    let st ← match parseStim (← IO.FS.readFile stimPath) with
      | .ok s => pure s
      | .error e => do IO.eprintln s!"stimulus: {e}"; return 2
    let edges ← match ← readEdgeSpec edgeOpt with
      | .ok e => pure e
      | .error e => do IO.eprintln s!"edges: {e}"; return 2
    let tab := StimTab.of D st
    let compactAuto := knobs.compact.isNone
    let mut compactK : Nat := knobs.compact.getD 0
    if compactAuto && sim.compact.isSome then
      match autoCompact D cycles with
      | some (.ok k) => compactK := k
      | some (.error why) => IO.eprintln s!"automatic compaction off: {why}"
      | none => pure ()
    let mut s := sim.init zeroInit
    let hash := designHashLazy D
    let mut start := 0
    if let some p := ckptIn then
      match ← readCkpt D hash p with
      | .error (.parse m) => do IO.eprintln m; return 2
      | .error (.invalid m) => do IO.eprintln m; return 1
      | .ok c =>
        unless c.exts.isEmpty do
          IO.eprintln s!"note: {p}: {c.exts.size} ext sections not read"
        s := sim.restore c
        start := c.cycle
    if let some m := ckptAtOutside ckptAt start cycles then
      IO.eprintln m
      return 2
    let saveAt (k : Nat) (st : σ) : IO Unit := do
      for (j, p) in ckptAt do
        if j == k then writeCkpt D hash p k #[] (sim.view st)
      if k == start + cycles then
        if let some p := ckptOut then writeCkpt D hash p k #[] (sim.view st)
    if let some rc ← sim.atStart cycles start (saveAt start s) then return rc
    -- automatic compaction does not apply to a route that keeps its memories as tables
    if compactAuto && !sim.autoCompact then compactK := 0
    let some (sEnd, compactions) ← traceLoop D sim (EdgeTab.of D edges (start + cycles)) tab saveAt
        start (start + cycles) compactK start s 0
      | return 1
    saveAt (start + cycles) sEnd
    if compactK > 0 then
      (← IO.getStdout).flush
      IO.eprintln s!"compactions {compactions} (every {compactK} cycles{if compactAuto then ", automatic" else ""})"
    return 0
  | _ =>
    IO.eprintln s!"usage: <{route} trace> <cycles> <stim> [edges:all|edges:third|edges:file:<path>] \
[init:reset|init:zero] [ckpt-in:<file>] [ckpt-at:<cycle>:<file>] [ckpt-out:<file>] [compact:<cycles>]"
    return 2

/-- The trace main of a route compiled for `D` whose step works on `RuntimeState`, as
translation validation's reified step does (`interpretDesign`'s type): checkpoints are taken of
its state as it is, and it compacts as `cert_trace` does. -/
def traceMain (route : String) (D : DesignCert)
    (step : ClockEdges → RuntimeInput → RuntimeState → RuntimeResult) (args : List String) :
    IO UInt32 :=
  traceRun route D
    { init := startState D
      step := fun e i s => let r := step e i s; .ok (r.outputs, r.nextState)
      view := id
      restore := Ckpt.restore
      compact := some fun hash k s => Ckpt.restore (Ckpt.save D hash k #[] s) } args

/-- The trace main of a route compiled for `D` whose step keeps memories as vc's tables
(`ResidualFlat.RuntimeStateF`), as translation validation's reified step with `tables` does
(`ReifyGen`, `ReifyTab`): the start and a restored checkpoint are loaded into tables over each
memory's depth (`ResidualFlat.ofState`, vc's load), and a checkpoint is taken of the state the
tables stand for (`ResidualFlat.absS`; `absS_ofState`: a load stands for the state loaded). A
write updates its table instead of adding a function in front of the image, so the run needs no
automatic compaction (vc's tables do not take it either); an explicit `compact:<K>` reloads the
restored checkpoint, as on every route. -/
def traceMainTab (route : String) (D : DesignCert)
    (step : ClockEdges → RuntimeInput → ResidualFlat.RuntimeStateF →
      Array BV × ResidualFlat.RuntimeStateF) (args : List String) : IO UInt32 :=
  let depth := vcDepth D
  traceRun route D
    { init := fun z => ResidualFlat.ofState depth (startState D z)
      step := fun e i s => .ok (step e i s)
      view := ResidualFlat.absS
      restore := fun c => ResidualFlat.ofState depth (Ckpt.restore c)
      compact := some fun hash k s =>
        ResidualFlat.ofState depth (Ckpt.restore (Ckpt.save D hash k #[] (ResidualFlat.absS s)))
      autoCompact := false } args

/-- The trace main's view of a route's engine (`Compiler/Engine`): the start is the engine's
load of the power-on or all-zero state, a checkpoint is loaded from its restored state, compaction
reloads the restored checkpoint of the state the engine stands for (an engine keeps what stays
valid: vc its slot environment), and a refused step drops the state the engine hands back. -/
def TraceSim.ofEngine {σ : Type} (D : DesignCert) (E : Engine σ) (autoCompact : Bool := true)
    (atStart : Nat → Nat → IO Unit → IO (Option UInt32) := fun _ _ _ => pure none) : TraceSim σ :=
  { init := fun z => E.load (startState D z)
    step := fun e i q => match E.step e i q with
      | .ok r => .ok r
      | .error (err, _) => .error err
    view := E.view
    restore := fun c => E.load (Ckpt.restore c)
    compact := some fun hash k q => E.reload q (Ckpt.restore (Ckpt.save D hash k #[] (E.view q)))
    autoCompact, atStart }

end Run
end HDLProof
