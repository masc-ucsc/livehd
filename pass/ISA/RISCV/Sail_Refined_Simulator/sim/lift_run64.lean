/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# lift_run64: LIFT's RV64 simulator (route 1, G5c stage 1)

    lift_run64 <elf> [max:N] [log:commits:<file>] [knob:<setting>]...

Runs an RV64 ELF on the RV64 `Arch_Model` (`LIFTRV64Sail`): RV64IMAC with Zicsr, Zicntr and Zifencei in Machine
mode, Sail RISC-V's RV64IMAC configuration (`Sail/intake/configs/rv64imac_lift.json`), whose instruction bodies are
the `ISem` terms read off Sail's own `execute` (`LIFTRV64Sail/ISemTerms.lean`). One engine, the model itself (a fast
engine for RV64 is not in stage 1).

The start is `lift_oracle64`'s (the ELF's segments, the pc at its entry, HTIF at its `tohost` symbol, Sail's reset),
the loop the oracle's (a step, and the clock every second step). It stops when HTIF reports the end, or after `max`
steps (default 10^10).

Output, one line, in `lift_run`'s format:

    <name> <verdict> steps=<n> minstret=<n> time_s=<s> mips=<x>

`knob:<setting>` turns off one of Sail's settings for a core profile (`Arch_Model.Profile64`): `misa_ro` (`misa` is
read-only), `no_triggers` (no `tselect`). A core's profile, kept with that core, lists its knobs.

`<verdict>` is `PASS` (HTIF exit code 0), `FAIL(<code>)` or `TIMEOUT`. Exit 0 on PASS, 1 otherwise, 2 on a usage or
load error. `log:commits:<file>` writes the commit log (`formats/commit_log.md`, "RV64").

Built by `.build-proj.sh` (its imports) and natively by `formal/lean/Futamura_Projection_Scripts/build-opt.sh`
(with `NO_DEFAULT_ROOTS=1`, only its own modules).
-/
import HDLProof.Run.Image
import LIFTRV64Sail.Run

open LIFTRV64Sail LIFTRV64Sail.Run

def usage : String := "usage: lift_run64 <elf> [max:N] [log:commits:<file>] [knob:misa_ro|no_triggers]..."

@[noinline] def startIO (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : Arch_Model.Profile64) :
    IO Arch_Model.Machine :=
  pure (start img tohost prof)

@[noinline] def runIO (pages : Std.HashMap Nat ByteArray) (m : Arch_Model.Machine) (n : Nat) :
    IO (Arch_Model.Machine × Nat × Stop) := pure (run pages m 0 n)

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
    m := m''
    cnt := cnt'
    left := left - 1
  return (m, left, .fuel)

def main (args : List String) : IO UInt32 := do
  match args with
  | [] => IO.eprintln usage; return 2
  | path :: opts =>
    let mut maxSteps : Nat := 10000000000
    let mut logFile : Option String := none
    let mut prof : Arch_Model.Profile64 := {}
    for o in opts do
      match o.splitOn ":" with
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
    let m0 ← startIO img (HDLProof.Run.elfSymbol? b "tohost") prof
    let t0 ← IO.monoNanosNow
    let (m, left, stop) ← match logFile with
      | some f =>
        let h ← IO.FS.Handle.mk f .write
        let r ← logRun h (pagesOfImage img) m0 maxSteps
        h.flush
        pure r
      | none => runIO (pagesOfImage img) m0 maxSteps
    let t1 ← IO.monoNanosNow
    let steps := maxSteps - left
    let secs := (t1 - t0).toFloat / 1e9
    let minstret := m.csr.minstret.toNat
    let verdict := match stop with
      | .done => if m.htif.exit_code == 0 then "PASS" else s!"FAIL({m.htif.exit_code.toNat})"
      | .fuel => "TIMEOUT"
    let mips := if secs > 0 then minstret.toFloat / secs / 1e6 else 0
    IO.println s!"{(path.splitOn "/").getLast!} {verdict} steps={steps} minstret={minstret} time_s={secs} mips={mips}"
    return (if verdict == "PASS" then 0 else 1)
