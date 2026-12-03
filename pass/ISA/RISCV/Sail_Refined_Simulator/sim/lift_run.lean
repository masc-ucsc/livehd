/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# lift_run: LIFT's RISC-V simulator (route 1, `Fast`)

    lift_run <elf> [max:N] [stats] [log:commits:<file>]

Runs a RISC-V ELF on `Fast` (`LIFTRVSail/Fast`), the simulator that is proved to step as `Arch`
(`Proof/ArchFast.lean`), which mirrors Sail RISC-V's RV32IMC configuration
(`Sail/intake/configs/rv32imc_lift.json`).

The start is `lift_oracle`'s: the ELF's segments in memory (every other byte reads 0), the pc at
its entry, HTIF at its `tohost` symbol when it has one, then Sail's reset and
`init_boot_requirements` (x10 = 0, x11 = 4096). The loop is the oracle's driver loop: one step at a
time (Sail's `try_step`), the clock (`tick_clock`) every second step. It stops when HTIF reports
the end, at a compressed instruction (`Arch` models C at milestone M4), or after `max` steps
(default 10^10).

Output, one line:

    <name> <verdict> steps=<n> minstret=<n> time_s=<s> mips=<x>

`<verdict>` is `PASS` (HTIF exit code 0), `FAIL(<code>)`, `UNSUPPORTED(pc=0x…)` or `TIMEOUT`.
`time_s` is the run alone (not the loading); `mips` is `minstret` per microsecond. Exit 0 on
PASS, 1 otherwise, 2 on a usage or load error.

Options:
- `stats` adds ` fast=<n> slow=<n> fast_pct=<p>`: the steps taken on the fast path and on the
  slow path (`Arch`'s own step).
- `log:commits:<file>` writes the commit log, one line per retired instruction, in Spike's
  `--log-commits` format (`formats/commit_log.md`). It runs one step at a time through the record
  form of the same step, so it is slower.

Built by `.build-proj.sh` (its imports) and natively by
`formal/lean/Futamura_Projection_Scripts/build-opt.sh` (with `NO_DEFAULT_ROOTS=1`, only its own
modules).
-/
import HDLProof.Run.Image
import LIFTRVSail.Fast.Log

open LIFTRVSail.Fast

def usage : String := "usage: lift_run <elf> [max:N] [stats] [log:commits:<file>]"

/-- The run, as an `IO` action that is not inlined, so the timer brackets it. -/
@[noinline] def runIO (m : M) (n : Nat) : IO (M × Stop × Nat) := pure (run m n)
@[noinline] def runStatsIO (m : M) (n : Nat) : IO (M × Stop × Nat × Nat) := pure (runStats m n)

def main (args : List String) : IO UInt32 := do
  match args with
  | [] => IO.eprintln usage; return 2
  | path :: opts =>
    let mut maxSteps : Nat := 10000000000
    let mut stats := false
    let mut logFile : Option String := none
    for o in opts do
      match o.splitOn ":" with
      | ["max", n] => match n.toNat? with
        | some v => maxSteps := v
        | none => IO.eprintln usage; return 2
      | ["stats"] => stats := true
      | "log" :: "commits" :: rest@(_ :: _) => logFile := some (":".intercalate rest)
      | _ => IO.eprintln s!"unknown option {o}\n{usage}"; return 2
    let b ← IO.FS.readBinFile path
    let img ← match HDLProof.Run.parseElf b with
      | .ok i => pure i
      | .error e => IO.eprintln s!"{path}: {e}"; return 2
    let m0 := load img (HDLProof.Run.elfSymbol? b "tohost")
    let t0 ← IO.monoNanosNow
    let (m, stop, left, slow) ← match logFile with
      | some f =>
        let h ← IO.FS.Handle.mk f .write
        let (m, s, l) ← logRun h m0 maxSteps
        h.flush
        pure (m, s, l, 0)
      | none =>
        if stats then runStatsIO m0 maxSteps
        else do let (m, s, l) ← runIO m0 maxSteps; pure (m, s, l, 0)
    let t1 ← IO.monoNanosNow
    let steps := maxSteps - left
    let secs := (t1 - t0).toFloat / 1e9
    let minstret := m.minstret.toNat
    let verdict := match stop with
      | .done => if m.k.htif.exit_code == 0 then "PASS" else s!"FAIL({m.k.htif.exit_code.toNat})"
      | .unsupported => s!"UNSUPPORTED(pc={hexW m.pc.toNat 8})"
      | .fuel => "TIMEOUT"
    let mips := if secs > 0 then minstret.toFloat / secs / 1e6 else 0
    let mut line := s!"{(path.splitOn "/").getLast!} {verdict} steps={steps} minstret={minstret} time_s={secs} mips={mips}"
    if stats then
      let pct := if steps > 0 then (steps - slow).toFloat * 100 / steps.toFloat else 0
      line := line ++ s!" fast={steps - slow} slow={slow} fast_pct={pct}"
    IO.println line
    return (if verdict == "PASS" then 0 else 1)
