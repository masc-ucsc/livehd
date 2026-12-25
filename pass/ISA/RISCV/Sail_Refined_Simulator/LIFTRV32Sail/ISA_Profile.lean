/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the simulator profiles

Route 1 (`pass/ISA/RISCV/Sail_Refined_Simulator`) rewrites Sail's Lean RISC-V model into a fast
interpreter and proves it equal to Sail, instruction by instruction (`pass/ISA/README.md`). A
profile is what one run of that interpreter implements:

- `rv32imc` and `rv32i`: the RISC-V ISA as Sail's model defines it (`rv32imc` is the one route 1
  runs, proved against Sail). `rv32i` is the same model with the M and C extensions off at reset.

A core's own profile (its extensions, a trap that halts the hart, its reset pc) is a `Profile` value
defined where the core is verified, in a design repository, with its own reference and engine
(`LIFT.IsaEngine`).

Route 1's engines (`Engine.lean`) and `RV32_Arch_Model` implement one configuration, Sail's RV32IMC
(`rv32imc` here; `Sail/intake/configs/rv32imc_lift.json`), fixed in their code; no engine runs `rv32i`.
`RV32_Arch_Model` also takes the platform's memory map (`Machine.plat`; the configuration's by default, or
any `Platform` value).
-/

namespace LIFTRV32Sail

/-- What a trap does. -/
inductive TrapPolicy where
  /-- the RISC-V privileged spec, as Sail's model implements it (mepc, mcause, mtval, mtvec) -/
  | sail
  /-- a core without trap handling: commit with the trap flag set, then halt the hart -/
  | haltOnTrap
deriving Repr, DecidableEq

/-- What a misaligned load or store does. -/
inductive Misaligned where
  /-- raise the misaligned-access exception (as Spike does) -/
  | trap
  /-- perform it as several aligned accesses (one of Sail's options) -/
  | split
deriving Repr, DecidableEq

/-- The extensions beyond RV32I that a profile enables. -/
structure Extensions where
  m        : Bool
  c        : Bool
  zicsr    : Bool
  zicntr   : Bool
  zifencei : Bool
deriving Repr, DecidableEq

/-- One simulator profile. -/
structure Profile where
  name       : String
  ext        : Extensions
  misaligned : Misaligned
  trap       : TrapPolicy
  resetPc    : BitVec 32
deriving Repr

/-- RV32IMC with Zicsr, Zicntr and Zifencei, as Sail's model and Spike run it. -/
def rv32imc : Profile where
  name := "rv32imc"
  ext := { m := true, c := true, zicsr := true, zicntr := true, zifencei := true }
  misaligned := .trap
  trap := .sail
  resetPc := 0x80000000#32

/-- The same model with M and C off at reset (Sail reads them from `misa`). -/
def rv32i : Profile :=
  { rv32imc with name := "rv32i", ext := { rv32imc.ext with m := false, c := false } }

/-- The two Sail profiles differ only in M and C (and the name). -/
theorem rv32i_eq :
    rv32i.ext = { rv32imc.ext with m := false, c := false } ∧ rv32i.misaligned = rv32imc.misaligned ∧
      rv32i.trap = rv32imc.trap ∧ rv32i.resetPc = rv32imc.resetPc :=
  ⟨rfl, rfl, rfl, rfl⟩

end LIFTRV32Sail
