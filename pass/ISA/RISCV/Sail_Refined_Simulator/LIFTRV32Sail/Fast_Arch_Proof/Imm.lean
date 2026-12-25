/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: I and U immediates

`immI_eq` (the I-format immediate is the sign extension of bits 31..20), `immU_eq`, and the bit
facts of the immediate shifts (bits 31..26 and bit 25 from funct7).
-/
import LIFTRV32Sail.Fast_Arch_Proof.Bits
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine

theorem sshift_toBitVec (w : UInt32) (s : Nat) (hs : s < 32) :
    (w.toInt32 >>> (UInt32.ofNat s).toInt32).toUInt32.toBitVec = w.toBitVec.sshiftRight s := by
  rw [Int32.toBitVec_toUInt32, Int32.toBitVec_shiftRight, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32]
  unfold BitVec.sshiftRight'
  congr 1
  have hlt : (UInt32.ofNat s).toBitVec.toNat = s := by
    rw [UInt32.toNat_toBitVec, UInt32.toNat_ofNat', Nat.mod_eq_of_lt (by omega)]
  have hm : (UInt32.ofNat s).toBitVec.msb = false := by
    rw [BitVec.msb_eq_decide]; simp only [decide_eq_false_iff_not, Nat.not_le]; omega
  have hm32 : (32#32 : BitVec 32).msb = false := by decide
  rw [BitVec.smod_eq]
  simp only [hm, show BitVec.msb (32 : BitVec 32) = false from hm32]
  show ((UInt32.ofNat s).toBitVec % 32).toNat = _
  rw [BitVec.toNat_umod, hlt]; simp; omega

/-- The I-format immediate. -/
theorem immI_eq (w : UInt32) : (immI w).toBitVec = (w.toBitVec.extractLsb 31 20).signExtend 32 := by
  unfold immI
  rw [show (20 : Int32) = (UInt32.ofNat 20).toInt32 from rfl, sshift_toBitVec w 20 (by decide)]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_sshiftRight, BitVec.getLsbD_signExtend, BitVec.getLsbD_extractLsb, hi,
    decide_true, Bool.true_and, show ¬ (32 ≤ i) by omega, decide_false, Bool.not_false]
  by_cases h : i < 12
  · simp [h, show 20 + i < 32 by omega]; try (congr 1; omega)
  · simp [h, show ¬ (20 + i < 32) by omega, BitVec.msb_eq_getLsbD_last]

/-- The U-format value. -/
theorem immU_eq (w : UInt32) :
    ((w.toBitVec.extractLsb 31 12 ++ 0x000#12).signExtend 32 : BitVec 32) = (w &&& 0xFFFFF000).toBitVec := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  have e : (0xFFFFF000 : UInt32).toBitVec = 0xFFFFF000#32 := rfl
  have hc : ∀ i < 32, (0xFFFFF000#32 : BitVec 32).getLsbD i = decide (12 ≤ i) := by decide
  rw [UInt32.toBitVec_and, e, BitVec.getLsbD_and, hc i hi]
  simp only [BitVec.getLsbD_signExtend, BitVec.getLsbD_append, BitVec.getLsbD_extractLsb, hi, decide_true,
    Bool.true_and]
  by_cases h : i < 12
  · simp [h, show ¬ (12 ≤ i) by omega]
  · simp [h, show 12 ≤ i by omega, show i - 12 < 31 - 12 + 1 by omega, show 12 + (i - 12) = i by omega]

/-- Bits 31..26 of a word, from its funct7 field. -/
theorem hi6_of_f7 (w : UInt32) : (w.toBitVec.extractLsb 31 26).toNat = (f7Of w).toNat / 2 := by
  rw [BitVec.extractLsb_toNat]
  unfold f7Of
  rw [UInt32.toNat_shiftRight, UInt32.toNat_toBitVec]
  have := w.toNat_lt
  have h25 : (25 : UInt32).toNat % 32 = 25 := rfl
  rw [h25, Nat.shiftRight_eq_div_pow, Nat.shiftRight_eq_div_pow]
  rw [Nat.div_div_eq_div_mul]
  omega

/-- Bit 25 of a word (bit 5 of the immediate shift amount), from its funct7 field. -/
theorem bit25_of_f7 (w : UInt32) :
    RV32_Arch_Model.access (w.toBitVec.extractLsb 25 20 : BitVec (25 - 20 + 1)) 5 = BitVec.ofBool ((f7Of w).toNat % 2 = 1) := by
  unfold RV32_Arch_Model.access
  have : (w.toBitVec.extractLsb 25 20 : BitVec (25 - 20 + 1))[5]! = w.toBitVec.getLsbD 25 := by
    simp
  rw [this]
  congr 1
  rw [← BitVec.testBit_toNat, Nat.testBit_eq_decide_div_mod_eq, UInt32.toNat_toBitVec]
  unfold f7Of
  rw [UInt32.toNat_shiftRight]
  have h25 : (25 : UInt32).toNat % 32 = 25 := rfl
  rw [h25, Nat.shiftRight_eq_div_pow]

end LIFTRV32Sail.Fast_Arch_Proof
