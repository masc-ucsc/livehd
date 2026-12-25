/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: the `ISem` terms of the compressed instructions (milestone M4: C)

Each of Sail's RV32 `execute_C_*` calls a base `execute_*` on transformed fields (`execute_C_ADDI imm
rsd` is `execute_ITYPE (sign_extend imm) rsd rsd ADDI`), and `RV32_Arch_Model.execute_C_*` is written the same way.
So the term of a compressed instruction `c` is the term of its base instruction `RV32_Arch_Model.expandC c`, on
the transformed fields: a row of `semOf`'s table (`ISemTerms.lean`) that already exists. The
compressed kinds add no row to `semOf`: it is unchanged, and so are the functions `generated` compiles
from it. (Since milestone G5a each compressed kind also has a term of its own, read off Sail's `execute_C_*`,
in a second dispatch `semOfC`, and `RV32_Arch_Model.execute` runs that one: `semOfC.sound`, `RV32_Arch_Model/Exec.lean`;
the theorems below hold through `execute_expandC`.)

- `semOf_expandC_isSome`: every compressed instruction's base instruction has a row (the 27 kinds:
  C.NOP's base instruction is FENCE.I and `C_ILLEGAL`'s is ILLEGAL, the instructions whose `execute`
  is the same constant);
- `execute_C_eq_isem`: `RV32_Arch_Model.execute` on a compressed instruction is that row's term run on `RV32_Arch_Model`'s
  machine (`execute_expandC`, then `semOf.sound`), for every machine and every field value.
-/
import LIFTRV32Sail.RV32_Arch_Model.Exec

namespace LIFTRV32Sail.ISem

open LIFT.ISem LIFTRV32Sail.RV32_Arch_Model

/-- Every compressed instruction's base instruction is a row of `semOf`'s table. -/
theorem semOf_expandC_isSome (c : Instr) (hc : isC c = true) : (semOf (expandC c)).isSome = true := by
  cases c
  all_goals first | (cases hc; done) | rfl

/-- **G1 for the compressed instructions.** `RV32_Arch_Model.execute` on a compressed instruction is the `ISem`
term of its base instruction (`expandC`) run on `RV32_Arch_Model`'s machine: the outcome as Sail's
`ExecutionResult`, and the same machine. -/
theorem execute_C_eq_isem {c : Instr} {x : Inst LIFTRV.isemSig ExceptionType} (h : semOf (expandC c) = some x)
    (m : Machine) : execute m c = archRun x.t x.env m := by
  rw [execute_expandC]
  exact semOf.sound h m

end LIFTRV32Sail.ISem
