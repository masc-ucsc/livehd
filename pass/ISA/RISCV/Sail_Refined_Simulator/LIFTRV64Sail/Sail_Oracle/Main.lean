/-
# lift_oracle: run a RISC-V program on Sail's own Lean model (the reference of route 1)

    lift_oracle <elf> [max:N] [fill:KiB] [loop:sail|loop:fuel]
    lift_oracle selftest

The model is Sail RISC-V's RV32IMC configuration compiled as Lean (`LeanRV64IMAC`, from
`Sail/model`). It is the reference LIFT's fast interpreter is proved against; this driver runs it
as a test oracle (about 58k instructions/s), not as the simulator.

The start mirrors the C emulator's `init_sail`: the configuration registers (`sail_model_init`),
`set_pc_reset_address <entry>`, `enable_htif <tohost>` (the ELF symbol `tohost`), `init_model`,
`init_boot_requirements`. It is `startSeq` on `startState` (`Sail_Oracle/Start.lean`), the definitions
the bridge's start theorem names (`Sail_Bridge/OracleStart.lean`). The step loop mirrors its loop:
`try_step <n> true`, counting retired steps, and `tick_clock` every `plat_insns_per_tick` retired
instructions. It stops when HTIF signals done, on a model error, or after `max` steps (default
10^7).

Two options run Sail's own generated loop instead (`steps` is then 0: Sail's loop does not report
it). `loop:sail` runs Sail's `loop`, which is `loop.while_0` with fuel `2 ^ 62` from the loop
variables `(0, 0)`. `loop:fuel` runs `loop.while_0 max (0, 0)`: the same generated loop, with the
step limit as its fuel; it is the definition the bridge's theorems speak of
(`LIFTRV32Sail/Sail_Bridge/Loop.lean`). `tests/sail_loop_test.sh` checks that both give the step loop's
verdict and `minstret`.

Sail's memory reads fail on a byte never written, so the first `fill` KiB of RAM (default 64) at
0x80000000 start as zero, then the ELF's segments are written. `fill:2097152` fills the whole RAM
(2 GiB): the start state of the bridge's start theorem (too large to run).

Output, one line, in `lift_run`'s format (`pass/ISA/formats/isa_engine.md`): `<name>
PASS|FAIL(<code>)|ERROR(<msg>)|TIMEOUT steps=… minstret=… time_s=… mips=…` (`mips`: `minstret` per
microsecond). Exit 0 on PASS, 1 otherwise, 2 on a usage or load error.

`selftest` runs two programs assembled here (`LIFTRV32Sail.Asm`): one computes 5 + 7, compares it
with 12 and reports pass through HTIF; the control compares with 13 and reports exit code 1. The address
of `tohost` (0x80001000) is made by `lui` and then zero-extended (`slli`/`srli` by 32: RV64's `lui`
sign-extends). Both retire 11 instructions. Prints `PASS lift_oracle64_selftest: …` or
`FAIL lift_oracle64_selftest: …`.
-/
import LeanRV64IMAC
import HDLProof.Run.Image
import LIFTRV64Sail.Sail_Oracle.Regs
import LIFTRV64Sail.Sail_Oracle.Start
import LIFTRV32Sail.Sail_Oracle.Asm

open PreSail Sail LeanRV64IMAC.Functions

namespace LIFTRV64Sail.Sail_Oracle

/-- Run one Sail action. The state comes back in both cases, so the caller never keeps the old
state alive across the call (that would share the maps and make every store a full copy). -/
def runM (m : SailM α) (s : St) : Except String α × St :=
  match m.run s with
  | .ok a s => (.ok a, s)
  | .error e s => (.error e.print, s)

def htifDone (s : St) : Bool :=
  match s.regs.get? Register.htif_done with
  | some v => v
  | none => false
def exitCode (s : St) : Nat := (s.regs.get? Register.htif_exit_code).map (·.toNat) |>.getD 999
def minstretOf (s : St) : Nat := (s.regs.get? Register.minstret).map (·.toNat) |>.getD 0

structure Result where
  verdict  : String
  steps    : Nat
  minstret : Nat
  secs     : Float

/-- Run `img` (HTIF at `tohost`, when given) for at most `maxSteps` steps. -/
def run (img : HDLProof.Run.Image) (tohost : Option Nat) (maxSteps fillKiB : Nat) (sailLoop : Bool)
    (fuelLoop : Bool := false) : IO Result := do
  let mut st ← match runM (startSeq img.entry tohost) (startState img fillKiB) with
    | (.ok (), s) => pure s
    | (.error e, _) => return { verdict := s!"ERROR(init: {e})", steps := 0, minstret := 0, secs := 0 }
  let t0 ← IO.monoNanosNow
  let mut steps := 0
  let mut insnCnt := 0
  let mut err : Option String := none
  if sailLoop then
    let (r, s) := runM (loop ()) st
    st := s
    if let .error e := r then err := some e
  else if fuelLoop then
    let (r, s) := runM (loop.while_0 maxSteps (0, 0)) st
    st := s
    if let .error e := r then err := some e
  else
    for _ in [0:maxSteps] do
      if htifDone st then break
      let (r, s) := runM (try_step steps true) st
      st := s
      match r with
      | .ok waiting =>
        if !waiting then
          steps := steps + 1
          insnCnt := insnCnt + 1
        if insnCnt == plat_insns_per_tick then
          insnCnt := 0
          let (r2, s2) := runM (tick_clock ()) st
          st := s2
          if let .error e := r2 then err := some e; break
      | .error e => err := some e; break
  let t1 ← IO.monoNanosNow
  let verdict :=
    if let some e := err then s!"ERROR({e})"
    else if htifDone st then (if exitCode st == 0 then "PASS" else s!"FAIL({exitCode st})")
    else "TIMEOUT"
  return { verdict, steps, minstret := minstretOf st, secs := (t1 - t0).toFloat / 1e9 }

/-- The self-test program: 5 + 7 compared with `want`; HTIF exit code 0 when equal, else 1. -/
def selftestProgram (want : Int) : ByteArray :=
  open LIFTRV32Sail.Asm in
  let slli64 (rd rs1 : Nat) : UInt32 := iType 32 rs1 1 rd 0x13   -- RV64 slli by 32
  let srli64 (rd rs1 : Nat) : UInt32 := iType 32 rs1 5 rd 0x13   -- RV64 srli by 32
  toBytes [
    addi a0 0 5, addi a1 0 7, add a2 a0 a1, addi a3 0 want,
    bne a2 a3 32,                                          -- to `fail`
    lui t0 0x80001, slli64 t0 t0, srli64 t0 t0,            -- t0 := 0x80001000
    addi t1 0 1, sw t1 t0 0, sw 0 t0 4,                    -- tohost := 1 (exit code 0)
    jal 0 0,
    lui t0 0x80001, slli64 t0 t0, srli64 t0 t0,
    addi t1 0 3, sw t1 t0 0, sw 0 t0 4,                    -- fail: tohost := 3 (exit code 1)
    jal 0 0]

def selftest : IO UInt32 := do
  let mut bad : Array String := #[]
  for (want, verdict) in [((12 : Int), "PASS"), (13, "FAIL(1)")] do
    let img := HDLProof.Run.imageOfBin (selftestProgram want) 0x80000000
    let r ← run img (some 0x80001000) 1000 64 false
    unless r.verdict == verdict && r.minstret == 11 && r.steps == 11 do
      bad := bad.push s!"5+7 vs {want}: got {r.verdict} steps={r.steps} minstret={r.minstret}, want {verdict} 11 11"
  if bad.isEmpty then
    IO.println "PASS lift_oracle64_selftest: 5+7 == 12 passes, the control (13) fails with code 1, 11 instructions each"
    return 0
  for b in bad do IO.println s!"FAIL lift_oracle64_selftest: {b}"
  return 1

def usage : String := "usage: lift_oracle64 <elf> [max:N] [fill:KiB] [loop:sail|loop:fuel] | lift_oracle64 selftest"

def main (args : List String) : IO UInt32 := do
  match args with
  | ["selftest"] => selftest
  | path :: opts =>
    let mut maxSteps := 10000000
    let mut fillKiB := 64
    let mut sailLoop := false
    let mut fuelLoop := false
    for o in opts do
      match o.splitOn ":" with
      | ["max", n] => match n.toNat? with
        | some v => maxSteps := v
        | none => IO.eprintln usage; return 2
      | ["fill", n] => match n.toNat? with
        | some v => fillKiB := v
        | none => IO.eprintln usage; return 2
      | ["loop", "sail"] => sailLoop := true
      | ["loop", "fuel"] => fuelLoop := true
      | _ => IO.eprintln s!"unknown option {o}\n{usage}"; return 2
    let b ← IO.FS.readBinFile path
    let img ← match HDLProof.Run.parseElf b with
      | .ok i => pure i
      | .error e => IO.eprintln s!"{path}: {e}"; return 2
    let r ← run img (HDLProof.Run.elfSymbol? b "tohost") maxSteps fillKiB sailLoop fuelLoop
    let mips := if r.secs > 0 then r.minstret.toFloat / r.secs / 1e6 else 0
    IO.println s!"{(path.splitOn "/").getLast!} {r.verdict} steps={r.steps} minstret={r.minstret} time_s={r.secs} mips={mips}"
    return (if r.verdict == "PASS" then 0 else 1)
  | [] => IO.eprintln usage; return 2

end LIFTRV64Sail.Sail_Oracle

def main (args : List String) : IO UInt32 := LIFTRV64Sail.Sail_Oracle.main args
