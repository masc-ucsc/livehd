/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `generated`: the 63 RV64I and M instruction kinds as plain functions

RV32's `Generated_Engine/Funs.lean` at RV64. `isem_gen` (`pass/ISA/Shared/LIFT/ISemGen.lean`) specializes the
compiler on each kind's term (`LIFTRV64Sail/ISemTerms.lean`, read off Sail's RV64 `execute`) for `Fast_Engine`'s
state (`fastIface`, `Generated_Engine/Iface.lean`) and emits, for each kind `NAME`:
- `gen_NAME {ρ} (f0 … : UInt32) (m : Fast_Engine.M) (s : CS) (k : Outcome ExceptionType 64 → CS → ρ)
  (kf : Unit → ρ) : ρ`, `@[inline]`: straight-line code on machine words (`rget`, `rd*`, `wr*`, `UInt32` and
  `UInt64` operations) in continuation style, taking the kind's fields in the order of the table, each a `UInt32`
  in the form `rvForm` gives its sort (an immediate as the decoder computes it: sign-extended to 32 bits, or the
  upper immediate in place; any other field, its low bits), and ending each branch in `k o s'` (or `kf ()` where an
  access declines), a register write handed over in `s'` as its pending write (register and value), not done;
- `gen_NAME.eq : gen_NAME f0 … m s k kf = compileRunK fastIface ρ fm sem_NAME (REnv.cons f0 …) m s k kf`, with `fm`
  the term's fields' forms, by `rfl`, checked by the kernel.

Nothing below is written by hand except the list of kinds. The kinds are the 63 the compiler compiles on this
target: RV64I's base integer instructions (with LD, LWU, SD and the word forms ADDIW, SLLIW, SRLIW, SRAIW, ADDW,
SUBW, SLLW, SRLW, SRAW), FENCE, M and its word forms (MULW, DIVW, DIVUW, REMW, REMUW). The loads compile only
because the target makes the TLB fill their terms start with (`wrcsr xlatRCsr`: `FIface.wrCsr`, `wrCsrF`); the
control below shows the fill's test in `gen_LD`. The AMOs, LR/SC (the reservation's CSR numbers, the fill for an
AMO's read and write), the CSR instructions (a CSR at a computed number) and the system instructions (the trap
return, the privilege, the TLB flush) are not compiled: `generated` runs them on `Fast_Engine`'s slow path, as
`fast` does.

At 64 bits the compiler computes several mixed-width operations with `BitVec`: the sign extension of an immediate
or of a 32-bit result to 64 bits, the extraction of a word's low 32 bits, a shift by a 6-bit amount, a bit test, the
signed compare and the high products. The functions are right (their meaning is the compiler's theorem), but 57 of
the 63 use `BitVec` arithmetic, which is much slower than `fast`'s arms on machine words; only ADD, SUB, XOR, OR,
AND, MUL, REM, REMU and FENCE are on machine words alone. `gen_ADDI` is, for example
(`#print LIFTRV64Sail.Generated_Engine.gen_ADDI`): `k .retire { npc := s.npc, x := s.regs, pages := s.pages,
w := true, rd := regIdx f2, v := rget s.regs (regIdx f1) + WK.u64.ofBV 64 (BitVec.signExtend 64 (WK.u32.abs 12 f0)) }`.
-/
import LIFT.ISemGen
import LIFTRV64Sail.Generated_Engine.Iface
import LIFTRV64Sail.ISemTerms

namespace LIFTRV64Sail.Generated_Engine

open LIFT.ISem LIFTRV64Sail.ISem

isem_gen fastIface forms rvForm unfolding rdMemF wrMemF LIFTRV64Sail.ISem.isemSig64 for
  sem_LUI sem_AUIPC sem_JAL sem_JALR sem_BEQ sem_BNE sem_BLT sem_BGE sem_BLTU sem_BGEU
  sem_LB sem_LH sem_LW sem_LD sem_LBU sem_LHU sem_LWU sem_SB sem_SH sem_SW sem_SD
  sem_ADDI sem_SLTI sem_SLTIU sem_XORI sem_ORI sem_ANDI sem_SLLI sem_SRLI sem_SRAI
  sem_ADD sem_SUB sem_SLL sem_SLT sem_SLTU sem_XOR sem_SRL sem_SRA sem_OR sem_AND
  sem_ADDIW sem_SLLIW sem_SRLIW sem_SRAIW sem_ADDW sem_SUBW sem_SLLW sem_SRLW sem_SRAW sem_FENCE
  sem_MUL sem_MULH sem_MULHSU sem_MULHU sem_DIV sem_DIVU sem_REM sem_REMU
  sem_MULW sem_DIVW sem_DIVUW sem_REMW sem_REMUW

/-! ## Controls

A term the compiler does not compile is refused, not emitted: CSRRW reads and writes a CSR at a computed number;
LR.D writes the reservation (`resValidCsr`, `resAddrCsr`), CSR numbers the target does not make. -/

/-- error: isem_gen: LIFTRV64Sail.ISem.sem_CSRRW is not compiled (its code is `none`) -/
#guard_msgs in
isem_gen fastIface forms rvForm unfolding rdMemF wrMemF LIFTRV64Sail.ISem.isemSig64 for sem_CSRRW

/-- error: isem_gen: LIFTRV64Sail.ISem.sem_LR_D is not compiled (its code is `none`) -/
#guard_msgs in
isem_gen fastIface forms rvForm unfolding rdMemF wrMemF LIFTRV64Sail.ISem.isemSig64 for sem_LR_D

/-! A load compiles only because the target makes the TLB fill its term starts with: `gen_LD` calls the fill
(`wrCsrF`, the test that the read's translation is Bare or a hit into RAM) before its read, a store (`gen_SD`, whose
term has no fill) does not, and on the same target without the fill (`wrCsr` none, the default) LD is refused. -/

/-- info: (true, false) -/
#guard_msgs in
#eval show Lean.MetaM (Bool × Bool) from do
  let uses (n : Lean.Name) : Lean.MetaM Bool :=
    return (← Lean.getConstInfo n).value!.getUsedConstants.contains ``wrCsrF
  return (← uses ``gen_LD, ← uses ``gen_SD)

namespace NoFill

/-- The target without the TLB fill. -/
@[inline] def fastIfaceNoFill : LIFT.ISem.FIface isemSig64 Arch_Model.ExceptionType Fast_Engine.M CS :=
  { fastIface with wrCsr := fun _ => none }

/-- error: isem_gen: LIFTRV64Sail.ISem.sem_LD is not compiled (its code is `none`) -/
#guard_msgs in
isem_gen fastIfaceNoFill forms rvForm unfolding fastIface rdMemF wrMemF LIFTRV64Sail.ISem.isemSig64 for sem_LD

end NoFill

end LIFTRV64Sail.Generated_Engine
