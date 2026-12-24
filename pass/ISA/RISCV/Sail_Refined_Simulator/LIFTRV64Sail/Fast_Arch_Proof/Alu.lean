/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: the values of the ALU instructions

Each arm of the fast path computes its result on machine words (`UInt64`, and `UInt32` for the word forms); the
instruction's `ISem` term computes it on `BitVec`. This module proves them equal, one lemma per operation, in the form
the arms take (`(f a b).toBitVec = g a.toBitVec b.toBitVec`, `g` the term's expression): the R-type and I-type
operations, the shifts (6-bit amounts; 5-bit for the word forms), the comparisons, the word forms (the low words, the
32-bit result sign-extended), M and its word forms (the high products, the divisions and remainders with RISC-V's
results for a zero divisor and for the signed overflow).
-/
import LIFTRV64Sail.Fast_Arch_Proof.DecSpec

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine

/-! ## Shifts -/

theorem shl64_eq (a b : UInt64) : (a <<< b).toBitVec = a.toBitVec <<< (b.toBitVec.extractLsb' 0 6) := by
  rw [UInt64.toBitVec_shiftLeft, BitVec.shiftLeft_eq', BitVec.shiftLeft_eq', shamt6_toNat, BitVec.toNat_umod]; rfl

theorem shr64_eq (a b : UInt64) : (a >>> b).toBitVec = a.toBitVec >>> (b.toBitVec.extractLsb' 0 6) := by
  rw [UInt64.toBitVec_shiftRight, BitVec.ushiftRight_eq', BitVec.ushiftRight_eq', shamt6_toNat, BitVec.toNat_umod]; rfl

theorem sra64_eq' (a b : UInt64) : (sra64 a b).toBitVec = a.toBitVec.sshiftRight (b.toBitVec.extractLsb' 0 6).toNat := by
  rw [sra64_eq, shamt6_toNat]

/-- The immediate shift amount: `sh6Of w` as a 64-bit shift. -/
theorem sh6_toNat (w : UInt32) : (sh6Of w).toUInt64.toNat % 64 = (sh6F w).toNat := by
  show _ = (w.toBitVec.extractLsb 25 20).toNat
  rw [UInt32.toNat_toUInt64, sh6_eq, BitVec.toNat_setWidth, UInt32.toNat_toBitVec]

theorem slli_eq (a : UInt64) (w : UInt32) : (a <<< (sh6Of w).toUInt64).toBitVec = a.toBitVec <<< ((sh6F w).extractLsb' 0 6) := by
  rw [UInt64.toBitVec_shiftLeft, BitVec.shiftLeft_eq', BitVec.shiftLeft_eq', BitVec.toNat_umod, UInt64.toNat_toBitVec]
  congr 1
  rw [show (64 : BitVec 64).toNat = 64 from rfl, sh6_toNat, BitVec.extractLsb'_toNat]; simp

theorem srli_eq (a : UInt64) (w : UInt32) : (a >>> (sh6Of w).toUInt64).toBitVec = a.toBitVec >>> ((sh6F w).extractLsb' 0 6) := by
  rw [UInt64.toBitVec_shiftRight, BitVec.ushiftRight_eq', BitVec.ushiftRight_eq', BitVec.toNat_umod, UInt64.toNat_toBitVec]
  congr 1
  rw [show (64 : BitVec 64).toNat = 64 from rfl, sh6_toNat, BitVec.extractLsb'_toNat]; simp

theorem srai_eq (a : UInt64) (w : UInt32) :
    (sra64 a (sh6Of w).toUInt64).toBitVec = a.toBitVec.sshiftRight ((sh6F w).extractLsb' 0 6).toNat := by
  rw [sra64_eq, sh6_toNat, BitVec.extractLsb'_toNat]; simp

/-- The word shift amount: `rs2Of w` (5 bits). -/
theorem rs2_toNat (w : UInt32) : (rs2Of w).toNat % 32 = (rs2F w).toNat := by
  show _ = (w.toBitVec.extractLsb 24 20).toNat
  rw [rs2_eq, BitVec.toNat_setWidth, UInt32.toNat_toBitVec]

theorem slliw_eq (a : UInt64) (w : UInt32) :
    (sx (a.toUInt32 <<< rs2Of w)).toBitVec = ((a.toBitVec.extractLsb' 0 32) <<< (rs2F w)).signExtend 64 := by
  rw [sx_eq, LIFT.ISem.u32_shl, lo32_eq, BitVec.shiftLeft_eq', rs2_toNat]

theorem srliw_eq (a : UInt64) (w : UInt32) :
    (sx (a.toUInt32 >>> rs2Of w)).toBitVec = ((a.toBitVec.extractLsb' 0 32) >>> (rs2F w)).signExtend 64 := by
  rw [sx_eq, LIFT.ISem.u32_shr, lo32_eq, BitVec.ushiftRight_eq', rs2_toNat]

theorem sraiw_eq (a : UInt64) (w : UInt32) :
    (sx (sra32 a.toUInt32 (rs2Of w))).toBitVec = ((a.toBitVec.extractLsb' 0 32).sshiftRight (rs2F w).toNat).signExtend 64 := by
  rw [sx_eq, sra32_eq, lo32_eq, rs2_toNat]

theorem lo32_toNat (b : UInt64) : b.toUInt32.toNat % 32 = ((b.toBitVec.extractLsb' 0 32).extractLsb' 0 5).toNat := by
  rw [shamt5_toNat, UInt64.toNat_toUInt32]; omega

theorem sllw_eq (a b : UInt64) : (sx (a.toUInt32 <<< b.toUInt32)).toBitVec =
    ((a.toBitVec.extractLsb' 0 32) <<< ((b.toBitVec.extractLsb' 0 32).extractLsb' 0 5)).signExtend 64 := by
  rw [sx_eq, LIFT.ISem.u32_shl, lo32_eq, BitVec.shiftLeft_eq' (y := (b.toBitVec.extractLsb' 0 32).extractLsb' 0 5),
    lo32_toNat]

theorem srlw_eq (a b : UInt64) : (sx (a.toUInt32 >>> b.toUInt32)).toBitVec =
    ((a.toBitVec.extractLsb' 0 32) >>> ((b.toBitVec.extractLsb' 0 32).extractLsb' 0 5)).signExtend 64 := by
  rw [sx_eq, LIFT.ISem.u32_shr, lo32_eq, BitVec.ushiftRight_eq' (y := (b.toBitVec.extractLsb' 0 32).extractLsb' 0 5),
    lo32_toNat]

theorem sraw_eq (a b : UInt64) : (sx (sra32 a.toUInt32 b.toUInt32)).toBitVec =
    ((a.toBitVec.extractLsb' 0 32).sshiftRight ((b.toBitVec.extractLsb' 0 32).extractLsb' 0 5).toNat).signExtend 64 := by
  rw [sx_eq, sra32_eq, lo32_eq, lo32_toNat]

/-! ## Comparisons -/

theorem slt_eq (a b : UInt64) :
    (if slt64 a b then (1 : UInt64) else 0).toBitVec = (BitVec.ofBool (a.toBitVec.slt b.toBitVec)).setWidth 64 := by
  rw [bool64_eq, slt64_eq]

theorem sltu_eq (a b : UInt64) :
    (if a < b then (1 : UInt64) else 0).toBitVec = (BitVec.ofBool (a.toBitVec.ult b.toBitVec)).setWidth 64 := by
  rw [← ult64_eq]; by_cases h : a < b <;> simp [h] <;> rfl

/-! ## The word forms -/

/-- The low word of a sum of a double word and a sign-extended immediate. -/
theorem addiw_eq (a : UInt64) (w : UInt32) :
    (sx (a.toUInt32 + immI w)).toBitVec = ((a.toBitVec + (iF w).signExtend 64).extractLsb' 0 32).signExtend 64 := by
  rw [sx_eq, UInt32.toBitVec_add, lo32_eq, immI_eq]
  congr 1
  have hs : (iF w).signExtend 32 = ((iF w).signExtend 64).setWidth 32 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    simp only [BitVec.getLsbD_setWidth, BitVec.getLsbD_signExtend, hi, show i < 64 by omega, decide_true,
      Bool.true_and]
  show _ + (iF w).signExtend 32 = _
  rw [hs]
  apply BitVec.eq_of_toNat_eq
  simp only [BitVec.toNat_add, BitVec.toNat_setWidth, BitVec.extractLsb'_toNat, Nat.shiftRight_zero, Nat.reducePow]
  omega

theorem addw_eq (a b : UInt64) :
    (sx (a.toUInt32 + b.toUInt32)).toBitVec = (a.toBitVec.extractLsb' 0 32 + b.toBitVec.extractLsb' 0 32).signExtend 64 := by
  rw [sx_eq, UInt32.toBitVec_add, lo32_eq, lo32_eq]

theorem subw_eq (a b : UInt64) :
    (sx (a.toUInt32 - b.toUInt32)).toBitVec = (a.toBitVec.extractLsb' 0 32 - b.toBitVec.extractLsb' 0 32).signExtend 64 := by
  rw [sx_eq, UInt32.toBitVec_sub, lo32_eq, lo32_eq]

/-! ## M -/

theorem mulh_eq (a b : UInt64) : (mulh64 a b).toBitVec = LIFT.ISem.mulhss a.toBitVec b.toBitVec := by
  unfold mulh64; rw [UInt64.toBitVec_ofBitVec]
theorem mulhsu_eq (a b : UInt64) : (mulhsu64 a b).toBitVec = LIFT.ISem.mulhsu a.toBitVec b.toBitVec := by
  unfold mulhsu64; rw [UInt64.toBitVec_ofBitVec]
theorem mulhu_eq (a b : UInt64) : (mulhu64 a b).toBitVec = LIFT.ISem.mulhuu a.toBitVec b.toBitVec := by
  unfold mulhu64; rw [UInt64.toBitVec_ofBitVec]

theorem mulw_eq (a b : UInt64) :
    (sx (a.toUInt32 * b.toUInt32)).toBitVec = (a.toBitVec.extractLsb' 0 32 * b.toBitVec.extractLsb' 0 32).signExtend 64 := by
  rw [sx_eq, UInt32.toBitVec_mul, lo32_eq, lo32_eq]

theorem divw_eq (a b : UInt64) : (sx (div32 a.toUInt32 b.toUInt32)).toBitVec =
    (if b.toBitVec.extractLsb' 0 32 == 0#32 then 4294967295#32
      else (a.toBitVec.extractLsb' 0 32).sdiv (b.toBitVec.extractLsb' 0 32)).signExtend 64 := by
  rw [sx_eq, div32_eq, lo32_eq, lo32_eq]

theorem divuw_eq (a b : UInt64) : (sx (divu32 a.toUInt32 b.toUInt32)).toBitVec =
    (if b.toBitVec.extractLsb' 0 32 == 0#32 then 4294967295#32
      else (a.toBitVec.extractLsb' 0 32) / (b.toBitVec.extractLsb' 0 32)).signExtend 64 := by
  rw [sx_eq, divu32_eq, lo32_eq, lo32_eq]

theorem remw_eq (a b : UInt64) : (sx (rem32 a.toUInt32 b.toUInt32)).toBitVec =
    ((a.toBitVec.extractLsb' 0 32).srem (b.toBitVec.extractLsb' 0 32)).signExtend 64 := by
  rw [sx_eq, rem32_eq, lo32_eq, lo32_eq]

theorem remuw_eq (a b : UInt64) : (sx (remu32 a.toUInt32 b.toUInt32)).toBitVec =
    ((a.toBitVec.extractLsb' 0 32) % (b.toBitVec.extractLsb' 0 32)).signExtend 64 := by
  rw [sx_eq, remu32_eq, lo32_eq, lo32_eq]

end LIFTRV64Sail.Fast_Arch_Proof
