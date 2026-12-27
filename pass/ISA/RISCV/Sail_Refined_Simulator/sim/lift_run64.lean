/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# lift_run64: LIFT's RV64 simulator (route 1, G5c)

    lift_run64 <elf> [engine:<name>] [max:N] [stats] [log:commits:<file>] [knob:<setting>]...
    lift_run64 <elf> check:class [max:N]

Runs an RV64 ELF on the RV64 `RV64_Arch_Model` (`LIFTRV64Sail`): RV64IMAC with Zicsr, Zicntr and Zifencei in Machine,
Supervisor and User modes with Sv39, Sail RISC-V's RV64IMAC configuration (`Sail/intake/configs/rv64imac_lift.json`),
whose instruction bodies are the `ISem` terms read off Sail's own `execute` (`LIFTRV64Sail/ISemTerms.lean`).
Seven engines, chosen by `engine:<name>` (`selectEngine`, `LIFTRV64Sail/Engine.lean`; `defaultEngine`, `fast`, when
none is named):
- `arch`: the model itself, one driver step at a time with the runner's page table (`archEngine`: `Run.run`'s step
  and fold, with the registers read into an array after each step, so that a long run is not quadratic);
- `fast`: `Fast_Engine` (`LIFTRV64Sail/Fast_Engine/`): flat memory in 4 KiB pages, 64-bit registers, a software TLB
  over Sail's, a fast path on machine words for RV64IM's instructions that cannot trap, and `RV64_Arch_Model`'s own step
  for everything else. Its contract is proved (`fastEngine_sound`, `LIFTRV64Sail/EngineSound.lean`): its run is
  `RV64_Arch_Model`'s driver loop on the view;
- `generated`: `Fast_Engine`'s state, guards, decoder and slow path, with the fast path's instructions run by the
  functions `isem_gen` generated from their `ISem` terms (`LIFTRV64Sail/Generated_Engine/`). Its contract is proved
  (`generatedEngine_sound`);
- `fast+cache`, `generated+cache`: `fast`'s and `generated`'s instruction codes with a decode cache keyed by the
  physical pc (`LIFTRV64Sail/Cache_Dispatch/`); `fast+block`, `generated+block`: the same with basic blocks over the
  cache, each within one physical page (`LIFTRV64Sail/Block_Dispatch/`). Their contracts are proved
  (`knobEngine_sound`): their runs are `fast`'s and `generated`'s.
`fast`, `generated` and the four are the engines the two knobs compose (`LIFTRV64Sail/Engine_Knobs.lean`: the code
`fast` or `generated`, the dispatch `step`, `cache` or `block`, joined by `+`; a later word overrides an earlier one
of the same knob, so `cache` is `fast+cache`); a name that is neither `arch` nor a knob spelling (the old words `gen`
and `cached` included) is refused before the file is read, with the engines there are. Every engine runs through the
one interface (`IsaEngine`: its `run`, its `runStats` for `stats`, `IsaEngine.logRun` for a commit log), and every
engine the selector returns has LIFT's contract (`selectEngine_sound`, `selectEngine_run`,
`LIFTRV64Sail/EngineSound.lean`): its run is `RV64_Arch_Model`'s driver loop from this start, on the view.

The start is `lift_oracle64`'s (the ELF's segments, the pc at its entry, HTIF at its `tohost` symbol, Sail's reset),
the loop the oracle's (a step, and the clock every second step). It stops when HTIF reports the end, or after `max`
steps (default 10^10).

Output, one line, in `lift_run`'s format, the same for every engine:

    <name> <verdict> steps=<n> minstret=<n> time_s=<s> mips=<x>

`stats` adds the engine's counters and the first one's share of the steps: ` fast=<n> slow=<n> fast_pct=<p>` for
`fast` (the steps on the fast path and on the slow path), ` generated=<n> slow=<n> generated_pct=<p>` for `generated`
(the steps run by the generated functions and on the slow path), ` <name>=<n> slow=<n> <name>_pct=<p>` for the cache
and block engines, ` arch=<n> arch_pct=<p>` for `arch`.

`knob:<setting>` turns off one of Sail's settings for a core profile (`RV64_Arch_Model.Profile64`): `misa_ro` (`misa` is
read-only), `no_triggers` (no `tselect`). A core's profile, kept with that core, lists its knobs. The selected engine
then loads with the profile (`withProfile`: the same engine with its loader given the profile); the theorems are
about Sail's settings.

`<verdict>` is `PASS` (HTIF exit code 0), `FAIL(<code>)` or `TIMEOUT`. Exit 0 on PASS, 1 otherwise, 2 on a usage or
load error. `log:commits:<file>` writes the commit log (`formats/commit_log.md`, "RV64"), the same text on every
engine; it runs one step at a time.

`check:class` runs the class check instead of an engine (`Class_Check.classLoop`, `LIFTRV64Sail/Class_Check.lean`):
the model's own loop, `Run.run` with the registers compacted after each step (the loop of `engine:arch`, which every
engine's run is, by the contracts), and before each step until HTIF's end the check `stepFail` of the class
`StepOK64` that the theorems about the whole machine assume. Its line is the result line, then `class=inside` when every
step is in the class, or `class=outside first_step=<k> pc=<pc> priv=<U|S|M> why=<condition> <addresses>
outside_steps=<n>`: the first step outside (counted from 0) and why (`Class_Check.Fail.text`), and how many steps are
outside. When it says `class=inside` and the run ends with HTIF's `done`, Sail's start sequence and its own loop end
with the same exit code, and so does every engine (`Sail_Bridge.check_class_eq_sail_to_end`,
`Sail_Bridge.selectEngine_eq_sail_to_end_from_image64_class`, kernel-checked). Exit 0 on PASS with `class=inside`, 1
otherwise. It takes `max:N` and no other option.

Built by `.build-proj.sh` (its imports) and natively by `formal/lean/Futamura_Projection_Scripts/build-opt.sh`
(with `NO_DEFAULT_ROOTS=1`, only its own modules).
-/
import HDLProof.Run.Image
import LIFTRV64Sail.Engine
import LIFTRV64Sail.Class_Check

open LIFT LIFTRV64Sail

def usage : String :=
  s!"usage: lift_run64 <elf> [engine:{"|".intercalate (engines.map (·.engine.name))}] [max:N] [stats] [log:commits:<file>] [knob:misa_ro|no_triggers]...
       lift_run64 <elf> check:class [max:N]
  knobs: <code>[+<dispatch>], code fast|generated, dispatch step|cache|block (a later word overrides)"

/-- The engine `b` that `selectEngine name` returned, loading with the core profile `prof` (Sail's settings: `b`
itself): a knob engine loads `Fast_Engine.load` with the profile, `arch` `archLoad` with it. -/
def withProfile (prof : RV64_Arch_Model.Profile64) (name : String) (b : AnyEngine RefState) : AnyEngine RefState :=
  if prof == {} then b
  else match Knobs.parse name with
    | some kn => ⟨_, { knobEngine kn with load := fun img tohost => Fast_Engine.load img tohost prof }⟩
    | none => ⟨_, { archEngine with load := archLoad prof }⟩

/-- The start state, before the timer starts. -/
@[noinline] def loadIO {σ : Type} (E : Engine σ) (img : HDLProof.Run.Image) (tohost : Option Nat) : IO σ :=
  pure (E.load img tohost)

/-- The run, as an `IO` action that is not inlined, so the timer brackets it. -/
@[noinline] def runIO {σ : Type} (E : Engine σ) (m : σ) (n : Nat) : IO (σ × Stop × Nat) := pure (E.run m n)
@[noinline] def runStatsIO {σ : Type} (E : Engine σ) (m : σ) (n : Nat) : IO ((σ × Stop × Nat) × Counters) :=
  pure (E.runStats m n)

/-- Run `img` on the engine `E` and print the result line. -/
def runWith {σ : Type} (E : Engine σ) (path : String) (b : ByteArray) (img : HDLProof.Run.Image)
    (maxSteps : Nat) (stats : Bool) (logFile : Option String) : IO UInt32 := do
  let m0 ← loadIO E img (HDLProof.Run.elfSymbol? b "tohost")
  let t0 ← IO.monoNanosNow
  let ((m, stop, left), counters) ← match logFile with
    | some f =>
      let h ← IO.FS.Handle.mk f .write
      let r ← E.logRun h.putStrLn m0 maxSteps
      h.flush
      pure r
    | none =>
      if stats then runStatsIO E m0 maxSteps
      else do let r ← runIO E m0 maxSteps; pure (r, #[])
  let t1 ← IO.monoNanosNow
  let steps := maxSteps - left
  let secs := (t1 - t0).toFloat / 1e9
  let (a, _) := E.view m
  let minstret := a.csr.minstret.toNat
  let verdict := match stop with
    | .done => if a.htif.exit_code == 0 then "PASS" else s!"FAIL({a.htif.exit_code.toNat})"
    | .unsupported => s!"UNSUPPORTED(pc={Run.hexW a.pc.toNat 16})"
    | .fuel => "TIMEOUT"
  let mips := if secs > 0 then minstret.toFloat / secs / 1e6 else 0
  let mut line := s!"{(path.splitOn "/").getLast!} {verdict} steps={steps} minstret={minstret} time_s={secs} mips={mips}"
  if stats then
    for (c, n) in counters do line := line ++ s!" {c}={n}"
    if let some (c, n) := counters[0]? then
      let pct := if steps > 0 then n.toFloat * 100 / steps.toFloat else 0
      line := line ++ s!" {c}_pct={pct}"
  IO.println line
  return (if verdict == "PASS" then 0 else 1)

/-- The class check's loop, as an `IO` action that is not inlined, so the timer brackets it. -/
@[noinline] def classIO (pages : Std.HashMap Nat ByteArray) (m : RV64_Arch_Model.Machine) (n : Nat) :
    IO ((RV64_Arch_Model.Machine × Nat × Run.Stop) × Option Class_Check.Outside × Nat) :=
  pure (Class_Check.classLoop pages m 0 0 none 0 n)

/-- `check:class`: the class check's loop from the image's start (`Class_Check.classStart`), and its line. -/
def checkClass (path : String) (b : ByteArray) (img : HDLProof.Run.Image) (maxSteps : Nat) : IO UInt32 := do
  let (pages, m0) := Class_Check.classStart img (HDLProof.Run.elfSymbol? b "tohost")
  let t0 ← IO.monoNanosNow
  let ((a, left, stop), first, out) ← classIO pages m0 maxSteps
  let t1 ← IO.monoNanosNow
  let steps := maxSteps - left
  let secs := (t1 - t0).toFloat / 1e9
  let minstret := a.csr.minstret.toNat
  let verdict := match stop with
    | .done => if a.htif.exit_code == 0 then "PASS" else s!"FAIL({a.htif.exit_code.toNat})"
    | .fuel => "TIMEOUT"
  let mips := if secs > 0 then minstret.toFloat / secs / 1e6 else 0
  IO.println s!"{(path.splitOn "/").getLast!} {verdict} steps={steps} minstret={minstret} time_s={secs} mips={mips} {Class_Check.classText first out}"
  return (if verdict == "PASS" && first.isNone then 0 else 1)

def main (args : List String) : IO UInt32 := do
  match args with
  | [] => IO.eprintln usage; return 2
  | path :: opts =>
    let mut maxSteps : Nat := 10000000000
    let mut logFile : Option String := none
    let mut prof : RV64_Arch_Model.Profile64 := {}
    let mut engine := defaultEngine
    let mut stats := false
    let mut check := false
    let mut other := false
    for o in opts do
      match o.splitOn ":" with
      | ["engine", e] => engine := e; other := true
      | ["stats"] => stats := true; other := true
      | ["check", "class"] => check := true
      | ["max", n] => match n.toNat? with
        | some v => maxSteps := v
        | none => IO.eprintln usage; return 2
      | "log" :: "commits" :: rest@(_ :: _) => logFile := some (":".intercalate rest); other := true
      | ["knob", "misa_ro"] => prof := { prof with misaWritable := false }; other := true
      | ["knob", "no_triggers"] => prof := { prof with triggers := false }; other := true
      | _ => IO.eprintln s!"unknown option {o}\n{usage}"; return 2
    if check then
      if other then IO.eprintln s!"check:class takes max:N and no other option\n{usage}"; return 2
      let b ← IO.FS.readBinFile path
      match HDLProof.Run.parseElf b with
      | .ok img => return (← checkClass path b img maxSteps)
      | .error e => IO.eprintln s!"{path}: {e}"; return 2
    match selectEngine engine with
    | .error e => IO.eprintln s!"{e}\n{usage}"; return 2
    | .ok sel =>
      let b ← IO.FS.readBinFile path
      let img ← match HDLProof.Run.parseElf b with
        | .ok i => pure i
        | .error e => IO.eprintln s!"{path}: {e}"; return 2
      runWith (withProfile prof engine sel).engine path b img maxSteps stats logFile
