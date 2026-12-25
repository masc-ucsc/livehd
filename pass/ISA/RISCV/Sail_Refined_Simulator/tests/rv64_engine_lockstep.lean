/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# rv64_engine_lockstep: any two of LIFT's RV64 engines, step by step (no Sail)

    rv64_engine_lockstep <A> <B> selftest
    rv64_engine_lockstep <A> <B> control
    rv64_engine_lockstep <A> <B> smc
    rv64_engine_lockstep <A> <B> random [count:N] [steps:N] [seed:S] [body:N]
    rv64_engine_lockstep <A> <B> runs [count:N] [steps:N] [seed:S] [body:N]
    rv64_engine_lockstep <A> <B> <elf>... [max:N]

`<A>` and `<B>` name engines as `lift_run64 engine:<name>` does (`selectEngine`, `LIFTRV64Sail/Engine.lean`: `arch`,
or a knob spelling: `fast`, `generated`, `fast+cache`, `generated+cache`, `fast+block`, `generated+block`, `cache`,
`block`, ...); an unknown name, the old words `gen` and `cached` included, is refused. The harness is
`LIFTRV64Sail/EngineLockstep.lean`; `A` is the engine under test (its memory is read at the end), `B` the one whose
view gives each step's pc, instruction and store bytes. The self-tests and random programs are
`LIFTRV64Sail/Sail_Oracle/Programs.lean`'s, assembled in Lean at run time.

- `selftest`, `random`, `<elf>...`: one line per program, in the format of every lockstep of route 1 (`SAME`, or
  `DIFF` with one line per differing field; `pass/ISA/formats/isa_engine.md`); the ELF files are run in turn, each
  for at most `max` steps (default 1000000), with HTIF at their `tohost` symbol;
- `control`: each perturbation of `A`'s view must be reported in its field, each broken copy of `A` (its counters,
  its commit lines, its run one step short) by the comparison of whole runs, and the copies of `A` that break an
  RV64 detail (the ADDW arm's result zero-extended; the TLB kept across SFENCE.VMA: the software TLB for the knob
  engines, Sail's TLB for `arch`) step by step in the field they break;
- `smc`: whole runs of the self-modifying programs (an instruction rewritten after it ran, by SW, SH, SB, one SD
  rewriting two, a SW from another page, a SW inside a block, a SW through another virtual page under Sv39): the
  same on both engines, and each program's own check passes;
- `runs`: whole runs, by each path a driver takes (`run`, `runStats`, `logRun`): the same end on both engines,
  counters that add up to the steps, the same commit log.

Prints `PASS rv64_engine_lockstep_<mode>: <A> against <B>: ...` and exits 0, or `FAIL ...` and exits 1; exits 2 on a
usage error, an unknown engine included.

Built natively by `tests/rv64_engine_lockstep_test.sh` (build-opt.sh, `NO_DEFAULT_ROOTS=1`).
-/
import HDLProof.Run.Image
import LIFTRV64Sail.EngineLockstep

open LIFT LIFTRV64Sail LIFTRV64Sail.EngineLockstep

namespace RV64EngineLockstepMain

/-- An engine with its state type and the copies of it that break an RV64 detail (for `control`). -/
structure Under where
  σ      : Type
  engine : Engine σ
  broken : List (String × String × ByteArray × Engine σ)

def engineNames : String := ", ".intercalate (engines.map (·.engine.name))

/-- The engine of a name, as `lift_run64 engine:<name>` selects it (`selectEngine`: `arch`, or a knob engine by any
knob spelling), with its broken copies; or the selector's message naming the engines there are. -/
def lookup (name : String) : Except String Under :=
  match selectEngine name, Knobs.parse name with
  | .error e, _ => .error e
  | .ok _, some kn => .ok ⟨_, knobEngine kn, brokenFast (knobEngine kn)⟩
  | .ok _, none => .ok ⟨_, archEngine, brokenArch⟩

def usage : String :=
  s!"usage: rv64_engine_lockstep <A> <B> (selftest | control | smc | random [count:N] [steps:N] [seed:S] [body:N] | runs [count:N] [steps:N] [seed:S] [body:N] | <elf>... [max:N]); engines: {engineNames}"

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
def runMode (u₁ u₂ : Under) : List String → IO UInt32
  | ["selftest"] => selftest u₁.engine u₂.engine
  | ["control"] => control u₁.engine u₂.engine u₁.broken
  | ["smc"] => smc u₁.engine u₂.engine
  | "random" :: rest =>
    match opts rest ["count", "steps", "seed", "body"] with
    | .ok os =>
      random u₁.engine u₂.engine (getOpt os "count" 100) (getOpt os "steps" 3000) (getOpt os "seed" 1)
        (getOpt os "body" 1000)
    | .error e => do IO.eprintln s!"{e}\n{usage}"; return 2
  | "runs" :: rest =>
    match opts rest ["count", "steps", "seed", "body"] with
    | .ok os =>
      runs u₁.engine u₂.engine (getOpt os "count" 20) (getOpt os "steps" 3000) (getOpt os "seed" 1)
        (getOpt os "body" 1000)
    | .error e => do IO.eprintln s!"{e}\n{usage}"; return 2
  | [] => do IO.eprintln usage; return 2
  | args =>
    let paths := args.filter (!·.startsWith "max:")
    match opts (args.filter (·.startsWith "max:")) ["max"] with
    | .error e => do IO.eprintln s!"{e}\n{usage}"; return 2
    | .ok os =>
      if paths.isEmpty then do IO.eprintln usage; return 2
      else elfs u₁.engine u₂.engine paths (getOpt os "max" 1000000)

def main (args : List String) : IO UInt32 := do
  match args with
  | a :: b :: rest =>
    match lookup a, lookup b with
    | .ok u₁, .ok u₂ => runMode u₁ u₂ rest
    | .error e, _ | _, .error e => IO.eprintln s!"{e}\n{usage}"; return 2
  | _ => IO.eprintln usage; return 2

end RV64EngineLockstepMain

def main (args : List String) : IO UInt32 := RV64EngineLockstepMain.main args
