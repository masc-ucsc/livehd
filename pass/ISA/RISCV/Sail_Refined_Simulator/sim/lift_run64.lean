/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# lift_run64: LIFT's RV64 simulator (route 1, G5c)

    lift_run64 <elf> [engine:<name>] [max:N] [stats] [log:commits:<file>] [knob:<setting>]...

Runs an RV64 ELF on the RV64 `Arch_Model` (`LIFTRV64Sail`): RV64IMAC with Zicsr, Zicntr and Zifencei in Machine,
Supervisor and User modes with Sv39, Sail RISC-V's RV64IMAC configuration (`Sail/intake/configs/rv64imac_lift.json`),
whose instruction bodies are the `ISem` terms read off Sail's own `execute` (`LIFTRV64Sail/ISemTerms.lean`).
Seven engines, chosen by `engine:<name>`:
- `arch` (the default): the model itself, step by step (`Run.run`, with the runner's page table; `archRunC`, the
  same loop with the registers read into an array after each step, so that a long run is not quadratic, and equal to
  `Run.run`, `LIFTRV64Sail/EngineSound.lean`);
- `fast`: `Fast_Engine` (`LIFTRV64Sail/Fast_Engine/`): flat memory in 4 KiB pages, 64-bit registers, a software TLB
  over Sail's, a fast path on machine words for RV64IM's instructions that cannot trap, and `Arch_Model`'s own step
  for everything else. Its contract is proved (`fastEngine_sound`, `LIFTRV64Sail/EngineSound.lean`): its run is
  `Arch_Model`'s driver loop on the view;
- `generated`: `Fast_Engine`'s state, guards, decoder and slow path, with the fast path's instructions run by the
  functions `isem_gen` generated from their `ISem` terms (`LIFTRV64Sail/Generated_Engine/`). Its contract is proved
  (`generatedEngine_sound`);
- `fast+cache`, `generated+cache`: `fast`'s and `generated`'s instruction codes with a decode cache keyed by the
  physical pc (`LIFTRV64Sail/Cache_Dispatch/`); `fast+block`, `generated+block`: the same with basic blocks over the
  cache, each within one physical page (`LIFTRV64Sail/Block_Dispatch/`). Their contracts are proved
  (`knobEngine_sound`): their runs are `fast`'s and `generated`'s.
`fast`, `generated` and the four are the engines the two knobs compose (`LIFTRV64Sail/Engine_Knobs.lean`: the code
`fast` or `generated`, the dispatch `step`, `cache` or `block`, joined by `+`; a later word overrides an earlier one
of the same knob, so `cache` is `fast+cache`); a name that is neither `arch` nor a knob spelling is refused.

The start is `lift_oracle64`'s (the ELF's segments, the pc at its entry, HTIF at its `tohost` symbol, Sail's reset),
the loop the oracle's (a step, and the clock every second step). It stops when HTIF reports the end, or after `max`
steps (default 10^10).

Output, one line, in `lift_run`'s format, the same for every engine:

    <name> <verdict> steps=<n> minstret=<n> time_s=<s> mips=<x>

`stats` adds the engine's counters and the first one's share of the steps: ` fast=<n> slow=<n> fast_pct=<p>` for
`fast` (the steps on the fast path and on the slow path), ` generated=<n> slow=<n> generated_pct=<p>` for `generated`
(the steps run by the generated functions and on the slow path), ` <name>=<n> slow=<n> <name>_pct=<p>` for the cache
and block engines, ` arch=<n> arch_pct=<p>` for `arch`.

`knob:<setting>` turns off one of Sail's settings for a core profile (`Arch_Model.Profile64`): `misa_ro` (`misa` is
read-only), `no_triggers` (no `tselect`). A core's profile, kept with that core, lists its knobs.

`<verdict>` is `PASS` (HTIF exit code 0), `FAIL(<code>)` or `TIMEOUT`. Exit 0 on PASS, 1 otherwise, 2 on a usage or
load error. `log:commits:<file>` writes the commit log (`formats/commit_log.md`, "RV64"), the same text on every
engine; it runs one step at a time.

Built by `.build-proj.sh` (its imports) and natively by `formal/lean/Futamura_Projection_Scripts/build-opt.sh`
(with `NO_DEFAULT_ROOTS=1`, only its own modules).
-/
import HDLProof.Run.Image
import LIFTRV64Sail.Run
import LIFTRV64Sail.Engine
import LIFTRV64Sail.Generated_Engine.Step

open LIFTRV64Sail LIFTRV64Sail.Run

def usage : String :=
  s!"usage: lift_run64 <elf> [engine:{"|".intercalate (engines.map (·.engine.name))}] [max:N] [stats] [log:commits:<file>] [knob:misa_ro|no_triggers]..."

@[noinline] def startIO (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : Arch_Model.Profile64) :
    IO Arch_Model.Machine :=
  pure (start img tohost prof)

@[noinline] def runIO (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (n : Nat) :
    IO (Arch_Model.Machine × Nat × Stop) := pure (archRunC pages m 0 n)

/-- The run with the commit log written to `h`, one step at a time. -/
partial def logRun (h : IO.FS.Handle) (pages0 : Std.HashMap Nat ByteArray) (m0 : Arch_Model.Machine) (n : Nat) :
    IO (Arch_Model.Machine × Nat × Stop) := do
  let mut m := m0
  let mut pages := pages0
  let mut cnt := 0
  let mut left := n
  while true do
    if left == 0 then return (m, 0, .fuel)
    if m.htif.done then return (m, left, .done)
    let (st, m', cnt') := Arch_Model.driverStep m cnt
    -- the line of the step: `try_step`'s result, the machine before and after (the clock does not show)
    if let some l := commitLine m st m' then h.putStrLn l
    let (pages', m'') := fold pages m st m'
    pages := pages'
    m := compactX m''
    cnt := cnt'
    left := left - 1
  return (m, left, .fuel)

/-! ## The `fast` engine -/

@[noinline] def fastLoadIO (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : Arch_Model.Profile64) :
    IO Fast_Engine.M :=
  pure (Fast_Engine.load img tohost prof)

@[noinline] def fastRunIO (m : Fast_Engine.M) (n : Nat) : IO (Fast_Engine.M × Fast_Engine.Stop × Nat) :=
  pure (Fast_Engine.run m n)

@[noinline] def fastStatsIO (m : Fast_Engine.M) (n : Nat) : IO (Fast_Engine.M × Fast_Engine.Stop × Nat × Nat) :=
  pure (Fast_Engine.runStats m n)

/-! ## The `generated` engine -/

@[noinline] def genRunIO (m : Fast_Engine.M) (n : Nat) : IO (Fast_Engine.M × Fast_Engine.Stop × Nat) :=
  pure (Generated_Engine.genRun m n)

@[noinline] def genStatsIO (m : Fast_Engine.M) (n : Nat) : IO (Fast_Engine.M × Fast_Engine.Stop × Nat × Nat) :=
  pure (Generated_Engine.genRunStats m n)

/-- `generated`'s run with each step's commit-log line handed to `emit`, one step at a time (`genRun m 1`), as
`Fast_Engine.logRun` does for `fast`. -/
partial def genLogRun (emit : String → IO Unit) (m : Fast_Engine.M) (n : Nat) :
    IO (Fast_Engine.M × Fast_Engine.Stop × Nat) := do
  let mut m := m
  let mut left := n
  while true do
    if left == 0 then return (m, .fuel, 0)
    if m.k.hot.done then return (m, .done, left)
    let (m', _, _) := Generated_Engine.genRun m 1
    if let some l := Fast_Engine.commitLine m m' then emit l
    m := m'
    left := left - 1
  return (m, .fuel, left)

/-- What the result line reports of a run: the machine at the end, the steps left, whether HTIF reported the end,
and the counters for `stats`. -/
structure Outcome where
  m        : Arch_Model.Machine
  left     : Nat
  done     : Bool
  counters : List (String × Nat)

/-- The run on the `arch` engine (`archRunC`, which is `Run.run`, or `logRun` with a commit log). -/
def runArch (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : Arch_Model.Profile64) (maxSteps : Nat)
    (logFile : Option String) : IO (Outcome × Nat) := do
  let m0 ← startIO img tohost prof
  let t0 ← IO.monoNanosNow
  let (m, left, stop) ← match logFile with
    | some f =>
      let h ← IO.FS.Handle.mk f .write
      let r ← logRun h (pagesOfImage img) m0 maxSteps
      h.flush
      pure r
    | none => runIO (pagesOfImage img) m0 maxSteps
  let t1 ← IO.monoNanosNow
  return ({ m := m, left := left, done := stop == .done, counters := [("arch", maxSteps - left)] }, t1 - t0)

/-- The run on the `fast` engine (`Fast_Engine.run`, `runStats` for `stats`, or `logRun` with a commit log), or on
the `generated` engine (`gen` true: `Generated_Engine.genRun`, `genRunStats`, `genLogRun`); both load with
`Fast_Engine.load`. -/
def runFast (gen : Bool) (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : Arch_Model.Profile64)
    (maxSteps : Nat) (stats : Bool) (logFile : Option String) : IO (Outcome × Nat) := do
  let m0 ← fastLoadIO img tohost prof
  let t0 ← IO.monoNanosNow
  let (m, stop, left, slow) ← match logFile with
    | some f =>
      let h ← IO.FS.Handle.mk f .write
      let (m, stop, left) ← if gen then genLogRun h.putStrLn m0 maxSteps else Fast_Engine.logRun h.putStrLn m0 maxSteps
      h.flush
      pure (m, stop, left, none)
    | none =>
      if stats then do
        let (m, stop, left, slow) ← if gen then genStatsIO m0 maxSteps else fastStatsIO m0 maxSteps
        pure (m, stop, left, some slow)
      else do
        let (m, stop, left) ← if gen then genRunIO m0 maxSteps else fastRunIO m0 maxSteps
        pure (m, stop, left, none)
  let t1 ← IO.monoNanosNow
  let steps := maxSteps - left
  let counters := match slow with
    | some s => [(if gen then "generated" else "fast", steps - s), ("slow", s)]
    | none => []
  return ({ m := (Fast_Engine.view m).1, left := left, done := stop == .done, counters := counters }, t1 - t0)

/-! ## The cache and block dispatches -/

@[noinline] def knobRunIO (E : Engine Fast_Engine.M) (m : Fast_Engine.M) (n : Nat) :
    IO (Fast_Engine.M × Fast_Engine.Stop × Nat) :=
  pure (E.run m n)

@[noinline] def knobStatsIO (E : Engine Fast_Engine.M) (m : Fast_Engine.M) (n : Nat) :
    IO ((Fast_Engine.M × Fast_Engine.Stop × Nat) × LIFT.Counters) :=
  pure (E.runStats m n)

/-- The run on a knob engine (`knobEngine kn`: its run, its counting run for `stats`, or `IsaEngine.logRun`, one step
at a time, with a commit log); it loads with `Fast_Engine.load`, with the core profile. -/
def runKnob (kn : Knobs) (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : Arch_Model.Profile64)
    (maxSteps : Nat) (stats : Bool) (logFile : Option String) : IO (Outcome × Nat) := do
  let E := knobEngine kn
  let m0 ← fastLoadIO img tohost prof
  let t0 ← IO.monoNanosNow
  let ((m, stop, left), cs) ← match logFile with
    | some f =>
      let h ← IO.FS.Handle.mk f .write
      let r ← E.logRun h.putStrLn m0 maxSteps
      h.flush
      pure r
    | none =>
      if stats then knobStatsIO E m0 maxSteps
      else do
        let r ← knobRunIO E m0 maxSteps
        pure (r, #[])
  let t1 ← IO.monoNanosNow
  return ({ m := (Fast_Engine.view m).1, left := left, done := stop == .done,
            counters := if stats then cs.toList else [] }, t1 - t0)

def main (args : List String) : IO UInt32 := do
  match args with
  | [] => IO.eprintln usage; return 2
  | path :: opts =>
    let mut maxSteps : Nat := 10000000000
    let mut logFile : Option String := none
    let mut prof : Arch_Model.Profile64 := {}
    -- `none`: `arch`; else the knob engine's knobs
    let mut engine : Option Knobs := none
    let mut stats := false
    for o in opts do
      match o.splitOn ":" with
      | ["engine", e] =>
        if e == "arch" then engine := none
        else match Knobs.parse e with
          | some kn => engine := some kn
          | none =>
            IO.eprintln s!"unknown engine {e} (engines: {", ".intercalate (engines.map (·.engine.name))})\n{usage}"
            return 2
      | ["stats"] => stats := true
      | ["max", n] => match n.toNat? with
        | some v => maxSteps := v
        | none => IO.eprintln usage; return 2
      | "log" :: "commits" :: rest@(_ :: _) => logFile := some (":".intercalate rest)
      | ["knob", "misa_ro"] => prof := { prof with misaWritable := false }
      | ["knob", "no_triggers"] => prof := { prof with triggers := false }
      | _ => IO.eprintln s!"unknown option {o}\n{usage}"; return 2
    let b ← IO.FS.readBinFile path
    let img ← match HDLProof.Run.parseElf b with
      | .ok i => pure i
      | .error e => IO.eprintln s!"{path}: {e}"; return 2
    let tohost := HDLProof.Run.elfSymbol? b "tohost"
    let (o, ns) ← match engine with
      | none => runArch img tohost prof maxSteps logFile
      | some ⟨.hand, .step⟩ => runFast false img tohost prof maxSteps stats logFile
      | some ⟨.generated, .step⟩ => runFast true img tohost prof maxSteps stats logFile
      | some kn => runKnob kn img tohost prof maxSteps stats logFile
    let m := o.m
    let steps := maxSteps - o.left
    let secs := ns.toFloat / 1e9
    let minstret := m.csr.minstret.toNat
    let verdict :=
      if o.done then (if m.htif.exit_code == 0 then "PASS" else s!"FAIL({m.htif.exit_code.toNat})")
      else "TIMEOUT"
    let mips := if secs > 0 then minstret.toFloat / secs / 1e6 else 0
    let mut line := s!"{(path.splitOn "/").getLast!} {verdict} steps={steps} minstret={minstret} time_s={secs} mips={mips}"
    if stats then
      for (c, n) in o.counters do line := line ++ s!" {c}={n}"
      if let some (c, n) := o.counters.head? then
        let pct := if steps > 0 then n.toFloat * 100 / steps.toFloat else 0
        line := line ++ s!" {c}_pct={pct}"
    IO.println line
    return (if verdict == "PASS" then 0 else 1)
