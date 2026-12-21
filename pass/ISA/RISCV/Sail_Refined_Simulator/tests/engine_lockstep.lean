/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# engine_lockstep: any two of LIFT's RISC-V engines, step by step (no Sail)

    engine_lockstep <A> <B> selftest
    engine_lockstep <A> <B> control
    engine_lockstep <A> <B> random [count:N] [steps:N] [seed:S] [body:N]
    engine_lockstep <A> <B> runs [count:N] [steps:N] [seed:S] [body:N]
    engine_lockstep <A> <B> smc
    engine_lockstep <A> <B> ckpt [count:N] [steps:N] [seed:S] [body:N]
    engine_lockstep <A> <B> <elf> [max:N]

`<A>` and `<B>` name engines (`LIFTRV32Sail/Engine.lean`: `arch`, or the knobs' spelling: `fast`, `generated`,
`fast+cache`, `generated+cache`, `fast+block`, `generated+block`; `cache` and `block` are knob spellings). The harness
is `LIFTRV32Sail/EngineLockstep.lean`; `A` is the engine under test (its memory is read at the end), `B`
the one whose view gives each step's pc, instruction and store bytes. The programs are
`lift_lockstep`'s (`Sail_Oracle/Programs.lean`), assembled in Lean at run time.

- `selftest`, `random`, `<elf>`: one line per program, in the format of every lockstep of route 1
  (`SAME`, `UNSUPPORTED`, `DIFF` with one line per differing field;
  `pass/ISA/formats/isa_engine.md`); since milestone M4's C slice no engine stops `UNSUPPORTED`, and
  an ELF run that does fails;
- `control`: each perturbation of `A`'s view must be reported in its field;
- `runs`: whole runs, by each path a driver takes (`run`, `runStats`, `logRun`): the same end on
  both engines, counters that add up to the steps, the same commit log;
- `smc` (milestone M5b): the same whole runs on self-modifying programs (an instruction rewritten by
  SW, SH, SB, by a SW from another page, and, since M5c, by a SW that runs inside a block, after it
  ran), and each program's own check passes;
- `ckpt` (milestone M6): each self-test and random program cut after 1, half and all but one of its
  steps, saved by `A` (`lift-ckpt v1`), restored and run on by `B`: it ends as `A`'s whole run ends, the
  restored state saved again is the same bytes, and the checkpoint one byte short is refused.

Prints `PASS engine_lockstep_<mode>: <A> against <B>: ...` and exits 0, or `FAIL ...` and exits 1;
exits 2 on a usage error, an unknown engine included.

Built natively by `tests/engine_lockstep_test.sh` (build-opt.sh, `NO_DEFAULT_ROOTS=1`).
-/
import HDLProof.Run.Image
import LIFTRV32Sail.EngineLockstep

open LIFT LIFTRV32Sail LIFTRV32Sail.EngineLockstep

namespace EngineLockstepMain

def usage : String :=
  s!"usage: engine_lockstep <A> <B> (selftest | control | random [count:N] [steps:N] [seed:S] [body:N] | runs [count:N] [steps:N] [seed:S] [body:N] | smc | ckpt [count:N] [steps:N] [seed:S] [body:N] | <elf> [max:N]); engines: {", ".intercalate (engines.map (·.engine.name))}"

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

def getOpt (os : List (String × Nat)) (k : String) (d : Nat) : Nat := (os.find? (·.1 == k)).map (·.2) |>.getD d

/-- The mode on two engines. -/
def runMode {σ₁ σ₂ : Type} (E₁ : Engine σ₁) (E₂ : Engine σ₂) : List String → IO UInt32
  | ["selftest"] => selftest E₁ E₂
  | ["control"] => control E₁ E₂
  | ["smc"] => smc E₁ E₂
  | "random" :: rest =>
    match opts rest ["count", "steps", "seed", "body"] with
    | .ok os => random E₁ E₂ (getOpt os "count" 100) (getOpt os "steps" 2000) (getOpt os "seed" 1) (getOpt os "body" 1000)
    | .error e => do IO.eprintln s!"{e}\n{usage}"; return 2
  | "runs" :: rest =>
    match opts rest ["count", "steps", "seed", "body"] with
    | .ok os => runs E₁ E₂ (getOpt os "count" 20) (getOpt os "steps" 2000) (getOpt os "seed" 1) (getOpt os "body" 1000)
    | .error e => do IO.eprintln s!"{e}\n{usage}"; return 2
  | "ckpt" :: rest =>
    match opts rest ["count", "steps", "seed", "body"] with
    | .ok os => ckpt E₁ E₂ (getOpt os "count" 20) (getOpt os "steps" 2000) (getOpt os "seed" 1) (getOpt os "body" 1000)
    | .error e => do IO.eprintln s!"{e}\n{usage}"; return 2
  | path :: rest =>
    match opts rest ["max"] with
    | .error e => do IO.eprintln s!"{e}\n{usage}"; return 2
    | .ok os => do
      let b ← IO.FS.readBinFile path
      let img ← match HDLProof.Run.parseElf b with
        | .ok i => pure i
        | .error e => IO.eprintln s!"{path}: {e}"; return 2
      let o ← runImage E₁ E₂ ((path.splitOn "/").getLast!) img (HDLProof.Run.elfSymbol? b "tohost") (getOpt os "max" 1000000)
      report o
      return (if o.status == "SAME" then 0 else 1)
  | [] => do IO.eprintln usage; return 2

def main (args : List String) : IO UInt32 := do
  match args with
  | a :: b :: rest =>
    match selectEngine a, selectEngine b with
    | .ok e₁, .ok e₂ => runMode e₁.engine e₂.engine rest
    | .error e, _ | _, .error e => IO.eprintln s!"{e}\n{usage}"; return 2
  | _ => IO.eprintln usage; return 2

end EngineLockstepMain

def main (args : List String) : IO UInt32 := EngineLockstepMain.main args
