/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# fast_lockstep: LIFT's `Fast_Engine` against `RV32_Arch_Model`, step by step (no Sail)

    fast_lockstep <elf> [max:N]
    fast_lockstep selftest
    fast_lockstep control
    fast_lockstep random [count:N] [steps:N] [seed:S] [body:N]

The harness is `LIFTRV32Sail/Fast_Engine/Lockstep.lean`; the programs are `lift_lockstep`'s
(`Sail_Oracle/Programs.lean`: the directed self-tests and the random programs from a seed), assembled in
Lean at run time.

Output, one line per program:
- `<name> SAME steps=… verdict=… minstret=… fast=…`: no difference (`fast`: steps on `Fast_Engine`'s
  fast path);
- `<name> UNSUPPORTED step=… pc=… half=…`: both stopped at a step `RV32_Arch_Model` does not model, every step
  before it the same (a compressed instruction before milestone M4's C slice; none since, and an
  ELF run that stops so fails);
- `<name> DIFF step=… pc=… insn=…`, then one line per differing field (`  <field> fast=… arch=…`).

Exit 0 when no program has a DIFF (and, for `selftest`, every verdict is the expected one).
`control` checks the harness: each perturbation of `Fast_Engine`'s state must be reported in its field.

Built natively by `tests/fast_lockstep_test.sh` (build-opt.sh, `NO_DEFAULT_ROOTS=1`); it also runs
interpreted (`lean --run`), which the SLT/SLTU mutant check uses.
-/
import HDLProof.Run.Image
import LIFTRV32Sail.Fast_Engine.Lockstep
import LIFTRV32Sail.Sail_Oracle.Programs

open LIFTRV32Sail.Fast_Engine LIFTRV32Sail.FastLockstep

namespace FastLockstepMain

def report (o : Outcome) : IO Unit := do
  IO.println o.line
  for l in o.details do IO.println l

def selftest : IO UInt32 := do
  let mut bad := 0
  for (name, prog, want) in LIFTRV32Sail.Programs.selftests do
    let img := HDLProof.Run.imageOfBin prog 0x80000000
    let o ← runImage name img (some LIFTRV32Sail.Programs.tohostAt) 100000
    report o
    unless o.status == "SAME" && o.verdict == want do
      if o.status == "SAME" then IO.println s!"  (expected verdict {want})"
      bad := bad + 1
  let n := LIFTRV32Sail.Programs.selftests.length
  if bad == 0 then
    IO.println s!"PASS fast_lockstep_selftest: {n} programs, Fast and Arch the same at every step, verdicts as expected"
    return 0
  IO.println s!"FAIL fast_lockstep_selftest: {bad} of {n} programs"
  return 1

/-- Each perturbation of `Fast_Engine`'s state, after step 40 of the `traps` self-test, must be reported
as a difference in its field (the memory byte, which no instruction touches, only at the end). -/
def control : IO UInt32 := do
  let img := HDLProof.Run.imageOfBin LIFTRV32Sail.Programs.traps 0x80000000
  let cases : List (String × String × (M → M)) := [
    ("x12", "  x12 ", fun m => { m with x := rset m.x ⟨12, by decide⟩ (rget m.x ⟨12, by decide⟩ + 1) }),
    ("x0 (stored)", "  x0 ", fun m => { m with x := m.x.set! 32 7 }),
    ("mstatus", "  mstatus ", fun m => { m with k := { m.k with mstatus := m.k.mstatus ^^^ 0x80 } }),
    ("mip", "  mip ", fun m => { m with mip := m.mip ^^^ 0x8 }),
    ("minstret", "  minstret ", fun m => { m with minstret := m.minstret + 1 }),
    ("priv", "  priv ", fun m => { m with k := { m.k with priv := .user } }),
    ("htif", "  htif_payload_writes ", fun m => { m with k := { m.k with htif := { m.k.htif with payload_writes := 5#4 } } }),
    ("tick count", "  insnCnt ", fun m => { m with cnt := !m.cnt }),
    ("memory", "  mem[0x80003000] ", fun m => { m with pages := wr8 m.pages 0x80003000 0x5A })]
  let mut bad := 0
  for (name, want, f) in cases do
    let o ← runImage s!"control {name}" img (some LIFTRV32Sail.Programs.tohostAt) 100000 (some (40, f))
    if o.status == "DIFF" && o.details.any (·.startsWith want) then
      IO.println s!"caught {name}: {o.line}"
    else
      bad := bad + 1
      IO.println s!"MISSED {name}: {o.line}"
  if bad == 0 then
    IO.println s!"PASS fast_lockstep_control: {cases.length} perturbations of Fast, each reported in its field"
    return 0
  IO.println s!"FAIL fast_lockstep_control: {bad} of {cases.length} perturbations not reported"
  return 1

def random (count steps seed body : Nat) : IO UInt32 := do
  let mut bad := 0
  let mut unsup := 0
  let mut total := 0
  let mut fast := 0
  for k in [0:count] do
    let sd := seed + k
    let prog := LIFTRV32Sail.Programs.randomProgram sd body
    let img := HDLProof.Run.imageOfBin prog LIFTRV32Sail.Programs.rpBase
    let o ← runImage s!"random seed={sd}" img (some LIFTRV32Sail.Programs.rpTohost) steps
    report o
    match o.status with
    | "SAME" => total := total + o.steps; fast := fast + o.fast
    | "UNSUPPORTED" => unsup := unsup + 1
    | _ => bad := bad + 1
  if bad == 0 && unsup == 0 then
    IO.println s!"PASS fast_lockstep_random: {count} programs (seeds {seed}..{seed + count - 1}, {body} body instructions, at most {steps} steps), {total} steps ({fast} on the fast path), all the same"
    return 0
  IO.println s!"FAIL fast_lockstep_random: {bad} differences, {unsup} unsupported, of {count}"
  return 1

def usage : String :=
  "usage: fast_lockstep <elf> [max:N] | selftest | control | random [count:N] [steps:N] [seed:S] [body:N]"

/-- `key:value` options with natural values. -/
def opts (args : List String) (keys : List String) : Except String (List (String × Nat)) := do
  let mut out := []
  for a in args do
    match a.splitOn ":" with
    | [k, v] =>
      unless keys.contains k do throw s!"unknown option {a}"
      match v.toNat? with
      | some n => out := (k, n) :: out
      | none => throw s!"bad value in {a}"
    | _ => throw s!"unknown option {a}"
  return out

def main (args : List String) : IO UInt32 := do
  let getOpt (os : List (String × Nat)) (k : String) (d : Nat) : Nat := (os.find? (·.1 == k)).map (·.2) |>.getD d
  match args with
  | ["selftest"] => selftest
  | ["control"] => control
  | "random" :: rest =>
    match opts rest ["count", "steps", "seed", "body"] with
    | .ok os => random (getOpt os "count" 100) (getOpt os "steps" 2000) (getOpt os "seed" 1) (getOpt os "body" 1000)
    | .error e => IO.eprintln s!"{e}\n{usage}"; return 2
  | path :: rest =>
    match opts rest ["max"] with
    | .error e => IO.eprintln s!"{e}\n{usage}"; return 2
    | .ok os =>
      let b ← IO.FS.readBinFile path
      let img ← match HDLProof.Run.parseElf b with
        | .ok i => pure i
        | .error e => IO.eprintln s!"{path}: {e}"; return 2
      let o ← runImage ((path.splitOn "/").getLast!) img (HDLProof.Run.elfSymbol? b "tohost") (getOpt os "max" 1000000)
      report o
      return (if o.status == "SAME" then 0 else 1)
  | [] => IO.eprintln usage; return 2

end FastLockstepMain

def main (args : List String) : IO UInt32 := FastLockstepMain.main args
