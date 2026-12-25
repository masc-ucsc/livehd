/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# lift_run: LIFT's RISC-V simulator (route 1)

    lift_run <elf> [engine:<spelling>] [max:N] [stats] [log:commits:<file>] [ckpt-in:<file>] [ckpt-out:<file>]

Runs a RISC-V ELF on one of route 1's engines (`LIFTRV32Sail/Engine.lean`,
`pass/ISA/formats/isa_engine.md`), chosen by `engine:<spelling>`. Since G4 the engines are composed of two
knobs (`LIFTRV32Sail/Engine_Knobs.lean`), spelled as words joined by `+` and applied in order to the defaults
(a later word overrides an earlier one of the same knob):
- the instruction code: `fast` (the default: `Fast_Engine`'s hand-written arms, proved to step as `RV32_Arch_Model`
  by M2.3) or `generated` (milestone G3: the functions generated from the `ISem` terms, proved through the
  compiler's theorem);
- the dispatch: `step` (the default: fetch and decode every step), `cache` (milestone M5b: a decode cache,
  HTIF's `done` tested only after slow steps) or `block` (milestone M5c: basic blocks over the decode
  cache, the guards, the interrupt test, the fuel test and the counters once per run of blocks).
The engines are `fast` (`Fast_Engine`, the simulator), `generated`, `fast+cache`, `generated+cache`, `fast+block`,
`generated+block`, and `arch` (`RV32_Arch_Model` itself, the reference, slow). Each cache and block engine is proved
once for every instruction code with the contract (`Cache_Dispatch/Sound.lean`, `Block_Dispatch/Sound.lean`,
`Instruction_Code/Contract.lean`); `engine:cache` and `engine:block` (the old engines' words) are knob spellings
of `fast+cache` and `fast+block`. The old aliases `cached` and `gen` were removed once the census used the
canonical names: they are unknown engines (exit 2).
`RV32_Arch_Model` mirrors Sail RISC-V's RV32IMC configuration (`Sail/intake/configs/rv32imc_lift.json`). Every
engine the selector returns runs `RV32_Arch_Model`'s driver loop (`EngineSound.lean`, `selectEngine_run`).

The start is `lift_oracle`'s: the ELF's segments in memory (every other byte reads 0), the pc at
its entry, HTIF at its `tohost` symbol when it has one, then Sail's reset and
`init_boot_requirements` (x10 = 0, x11 = 4096). The loop is the oracle's driver loop: one step at a
time (Sail's `try_step`), the clock (`tick_clock`) every second step. It stops when HTIF reports
the end or after `max` steps (default 10^10); `UNSUPPORTED`, a step `RV32_Arch_Model` does not model, was a
compressed instruction before milestone M4's C slice, and no engine stops so since
(`selectEngine_ne_unsupported`).

Output, one line, the same for every engine:

    <name> <verdict> steps=<n> minstret=<n> time_s=<s> mips=<x>

`<verdict>` is `PASS` (HTIF exit code 0), `FAIL(<code>)`, `UNSUPPORTED(pc=0x…)` or `TIMEOUT`.
`time_s` is the run alone (not the loading); `mips` is `minstret` per microsecond. Exit 0 on
PASS, 1 otherwise, 2 on a usage or load error (an unknown engine included).

Options:
- `stats` adds the engine's counters, ` <name>=<n>` each, then the first one's share of the steps,
  ` <name>_pct=<p>`. `fast`: ` fast=<n> slow=<n> fast_pct=<p>`, the steps taken on the fast path and
  on the slow path (`RV32_Arch_Model`'s own step). `arch`: ` arch=<n> arch_pct=<p>`. `generated`:
  ` generated=<n> slow=<n> generated_pct=<p>`. The cache and block engines name their first counter as
  themselves: `fast+cache`: ` fast+cache=<n> slow=<n> fast+cache_pct=<p>`, `fast+block`:
  ` fast+block=<n> slow=<n> fast+block_pct=<p>` (the steps on the fast path, in blocks or by the cache's
  step, and on the slow path), and the same for `generated+cache` and `generated+block`.
- `log:commits:<file>` writes the commit log, one line per retired instruction, in Spike's
  `--log-commits` format (`formats/commit_log.md`), the same text on every engine. It runs one step
  at a time (`IsaEngine.logRun`), so it is slower.
- `ckpt-out:<file>` writes the state at the end of the run as a checkpoint (`lift-ckpt v1`,
  `pass/ISA/formats/isa_engine.md` §6, milestone M6); `ckpt-in:<file>` starts the run from a checkpoint
  instead of the ELF's start (the ELF is still read). The six knob engines share their state, so a
  checkpoint written by one resumes on any other; `arch` has no checkpoints (exit 2). With `max:N` and
  `ckpt-out:`, a run stops after `N` steps and saves; a run from that checkpoint goes on as the whole run
  would (`Fast_Arch_Proof.restore_save`: `restore (save m) = .ok m`). `steps=` counts the steps of this run;
  `minstret=` is the state's, so it counts from the program's start. A file that is not a checkpoint exits 2.

A core's own profile (a `LIFT.IsaEngine` defined in a design repository, with its contract) is run by that
repository's driver through the same interface (`IsaEngine.run`, `IsaEngine.logRun`); `lift_run` runs route 1's
engines only.

Built by `.build-proj.sh` (its imports) and natively by
`formal/lean/Futamura_Projection_Scripts/build-opt.sh` (with `NO_DEFAULT_ROOTS=1`, only its own
modules).
-/
import HDLProof.Run.Image
import LIFTRV32Sail.Engine

open LIFT LIFTRV32Sail
open LIFTRV32Sail.Fast_Engine (hexW)

def usage : String :=
  s!"usage: lift_run <elf> [engine:{"|".intercalate (engines.map (·.engine.name))}] [max:N] [stats] [log:commits:<file>] [ckpt-in:<file>] [ckpt-out:<file>]
  knobs: <code>[+<dispatch>], code fast|generated, dispatch step|cache|block (a later word overrides)"

/-- The start state, before the timer starts. -/
@[noinline] def loadIO {σ : Type} (E : Engine σ) (img : HDLProof.Run.Image) (tohost : Option Nat) : IO σ :=
  pure (E.load img tohost)

/-- The run, as an `IO` action that is not inlined, so the timer brackets it. -/
@[noinline] def runIO {σ : Type} (E : Engine σ) (m : σ) (n : Nat) : IO (σ × Stop × Nat) := pure (E.run m n)
@[noinline] def runStatsIO {σ : Type} (E : Engine σ) (m : σ) (n : Nat) : IO ((σ × Stop × Nat) × Counters) :=
  pure (E.runStats m n)

/-- Run `img` on the engine `E` and print the result line. -/
def runWith {σ : Type} (E : Engine σ) (path : String) (b : ByteArray) (img : HDLProof.Run.Image)
    (maxSteps : Nat) (stats : Bool) (logFile : Option String) (ckptIn ckptOut : Option String) : IO UInt32 := do
  if (ckptIn.isSome && E.restore?.isNone) || (ckptOut.isSome && E.save?.isNone) then
    IO.eprintln s!"engine {E.name} has no checkpoints\n{usage}"; return 2
  let mut m0 ← loadIO E img (HDLProof.Run.elfSymbol? b "tohost")
  if let (some f, some rs) := (ckptIn, E.restore?) then
    let bytes ← IO.FS.readBinFile f
    match rs bytes with
    | .ok m => m0 := m
    | .error e => IO.eprintln s!"{f}: {e}"; return 2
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
    | .unsupported => s!"UNSUPPORTED(pc={hexW a.pc.toNat 8})"
    | .fuel => "TIMEOUT"
  let mips := if secs > 0 then minstret.toFloat / secs / 1e6 else 0
  let mut line := s!"{(path.splitOn "/").getLast!} {verdict} steps={steps} minstret={minstret} time_s={secs} mips={mips}"
  if stats then
    for (c, n) in counters do line := line ++ s!" {c}={n}"
    if let some (c, n) := counters[0]? then
      let pct := if steps > 0 then n.toFloat * 100 / steps.toFloat else 0
      line := line ++ s!" {c}_pct={pct}"
  IO.println line
  if let (some f, some sv) := (ckptOut, E.save?) then IO.FS.writeBinFile f (sv m)
  return (if verdict == "PASS" then 0 else 1)

def main (args : List String) : IO UInt32 := do
  match args with
  | [] => IO.eprintln usage; return 2
  | path :: opts =>
    let mut maxSteps : Nat := 10000000000
    let mut stats := false
    let mut logFile : Option String := none
    let mut engine := defaultEngine
    let mut ckptIn : Option String := none
    let mut ckptOut : Option String := none
    for o in opts do
      match o.splitOn ":" with
      | ["max", n] => match n.toNat? with
        | some v => maxSteps := v
        | none => IO.eprintln usage; return 2
      | ["engine", e] => engine := e
      | ["stats"] => stats := true
      | "log" :: "commits" :: rest@(_ :: _) => logFile := some (":".intercalate rest)
      | "ckpt-in" :: rest@(_ :: _) => ckptIn := some (":".intercalate rest)
      | "ckpt-out" :: rest@(_ :: _) => ckptOut := some (":".intercalate rest)
      | _ => IO.eprintln s!"unknown option {o}\n{usage}"; return 2
    match selectEngine engine with
    | .error e => IO.eprintln s!"{e}\n{usage}"; return 2
    | .ok sel =>
      let b ← IO.FS.readBinFile path
      let img ← match HDLProof.Run.parseElf b with
        | .ok i => pure i
        | .error e => IO.eprintln s!"{path}: {e}"; return 2
      runWith sel.engine path b img maxSteps stats logFile ckptIn ckptOut
