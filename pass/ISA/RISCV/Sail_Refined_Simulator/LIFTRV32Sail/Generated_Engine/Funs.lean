/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `generated`: the 46 RV32I and M instruction kinds as plain functions (milestone G3)

`isem_gen` (`pass/ISA/Shared/LIFT/ISemGen.lean`) specializes the compiler on each kind's term
(`ISemTerms.lean`) for `Fast_Engine`'s state (`fastIface`, `Generated_Engine/Iface.lean`) and emits, for each kind `NAME`:
- `gen_NAME {ρ} (f0 … : UInt32) (m : Fast_Engine.M) (s : CS) (k : Outcome ExceptionType 32 → CS → ρ)
  (kf : Unit → ρ) : ρ`, `@[inline]`: straight-line code on machine words (`rget`, `rd*`, `wr*`, `UInt32`
  operations) in continuation style, taking the kind's fields in the order of the table, each a
  `UInt32` in the form `rvForm` gives its sort (an immediate as the decoder computes it: sign-extended,
  or the upper immediate in place; any other field, its low bits), and ending each branch in `k o s'`
  (or `kf ()` where an access declines), a register write handed over in `s'` as its pending write
  (register and value), not done;
- `gen_NAME.eq : gen_NAME f0 … m s k kf = compileRunK fastIface ρ fm sem_NAME (REnv.cons f0 …) m s k kf`,
  with `fm` the term's fields' forms (`[.sext, .low, .low]` for ADDI), by `rfl`, checked by the kernel.

Nothing below is written by hand except the list of kinds. The kinds are the 46 the compiler compiles
(RV32I's base integer instructions and M); the 16 CSR and system kinds read or write CSRs at a
computed number and are not compiled: `generated` runs them on `Fast_Engine`'s slow path, as `fast` does.

`gen_ADDI` is, for example (`#print LIFTRV32Sail.Generated_Engine.gen_ADDI`):
`k .retire { npc := s.npc, x := s.regs, pages := s.pages, w := true, rd := regIdx f2,
v := rget s.regs (regIdx f1) + f0 }`; inlined in `generated`'s step from `start` (nothing pending: `s.regs`
is the registers), it hands `doneR` the register and the value, and `doneR` writes it.
-/
import LIFT.ISemGen
import LIFTRV32Sail.Generated_Engine.Iface
import LIFTRV32Sail.ISemTerms

namespace LIFTRV32Sail.Generated_Engine

open LIFT.ISem LIFTRV32Sail.ISem

isem_gen fastIface forms rvForm unfolding rdMemF wrMemF LIFTRV.isemSig for
  sem_LUI sem_AUIPC sem_JAL sem_JALR sem_BEQ sem_BNE sem_BLT sem_BGE sem_BLTU sem_BGEU
  sem_LB sem_LH sem_LW sem_LBU sem_LHU sem_SB sem_SH sem_SW
  sem_ADDI sem_SLTI sem_SLTIU sem_XORI sem_ORI sem_ANDI sem_SLLI sem_SRLI sem_SRAI
  sem_ADD sem_SUB sem_SLL sem_SLT sem_SLTU sem_XOR sem_SRL sem_SRA sem_OR sem_AND sem_FENCE
  sem_MUL sem_MULH sem_MULHSU sem_MULHU sem_DIV sem_DIVU sem_REM sem_REMU

/-! The control: a term the compiler does not compile (CSRRW reads and writes a CSR at a computed
number) is refused, not emitted. -/

/-- error: isem_gen: LIFTRV32Sail.ISem.sem_CSRRW is not compiled (its code is `none`) -/
#guard_msgs in
isem_gen fastIface forms rvForm unfolding rdMemF wrMemF LIFTRV.isemSig for sem_CSRRW

end LIFTRV32Sail.Generated_Engine
