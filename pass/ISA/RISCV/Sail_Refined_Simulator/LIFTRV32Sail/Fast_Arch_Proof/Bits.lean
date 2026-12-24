/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: instruction fields

The fields `Fast_Engine`'s decoder reads (`opOf`, `rdOf`, `f3Of`, `rs1Of`, `rs2Of`, `f7Of`) as the bit
ranges `RV32_Arch_Model`'s decoder reads (`BitVec.extractLsb`).
-/
import LIFTRV32Sail.Fast_Engine.Step
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine

/-- A field of a word: `(w >>> s) &&& (2^n - 1)` is the `n` bits from bit `s`. -/
theorem field_eq (w : UInt32) (s n : Nat) (hs : s < 32) (mask : UInt32) (hm : mask.toNat = 2 ^ n - 1) :
    (((w >>> (UInt32.ofNat s)) &&& mask).toBitVec.setWidth n) = w.toBitVec.extractLsb' s n := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.toNat_setWidth, BitVec.extractLsb'_toNat]
  rw [UInt32.toNat_toBitVec, UInt32.toNat_and, UInt32.toNat_shiftRight, hm, Nat.and_two_pow_sub_one_eq_mod]
  have : (UInt32.ofNat s).toNat % 32 = s := by
    rw [UInt32.toNat_ofNat', Nat.mod_eq_of_lt (show s < 2 ^ 32 by omega), Nat.mod_eq_of_lt hs]
  rw [this, UInt32.toNat_toBitVec, Nat.mod_mod]

theorem op_eq (w : UInt32) : w.toBitVec.extractLsb 6 0 = (opOf w).toBitVec.setWidth 7 := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.toNat_setWidth, BitVec.extractLsb_toNat]
  unfold opOf
  simp only [UInt32.toNat_toBitVec, UInt32.toNat_and]
  have : (0x7f : UInt32).toNat = 2 ^ 7 - 1 := rfl
  rw [this, Nat.and_two_pow_sub_one_eq_mod, Nat.mod_mod]; rfl

theorem rd_eq (w : UInt32) : w.toBitVec.extractLsb 11 7 = (rdOf w).toBitVec.setWidth 5 :=
  (field_eq w 7 5 (by decide) 31 rfl).symm
theorem f3_eq (w : UInt32) : w.toBitVec.extractLsb 14 12 = (f3Of w).toBitVec.setWidth 3 :=
  (field_eq w 12 3 (by decide) 7 rfl).symm
theorem rs1_eq (w : UInt32) : w.toBitVec.extractLsb 19 15 = (rs1Of w).toBitVec.setWidth 5 :=
  (field_eq w 15 5 (by decide) 31 rfl).symm
theorem rs2_eq (w : UInt32) : w.toBitVec.extractLsb 24 20 = (rs2Of w).toBitVec.setWidth 5 :=
  (field_eq w 20 5 (by decide) 31 rfl).symm

theorem f7_eq (w : UInt32) : w.toBitVec.extractLsb 31 25 = (f7Of w).toBitVec.setWidth 7 := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.toNat_setWidth, BitVec.extractLsb_toNat]
  unfold f7Of
  simp only [UInt32.toNat_toBitVec, UInt32.toNat_shiftRight]
  have := w.toNat_lt
  have h25 : (25 : UInt32).toNat % 32 = 25 := rfl
  rw [h25, Nat.shiftRight_eq_div_pow]

/-- The register fields are below 32. -/
theorem rdOf_lt (w : UInt32) : (rdOf w).toNat < 32 := by
  unfold rdOf; rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)
theorem rs1Of_lt (w : UInt32) : (rs1Of w).toNat < 32 := by
  unfold rs1Of; rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)
theorem rs2Of_lt (w : UInt32) : (rs2Of w).toNat < 32 := by
  unfold rs2Of; rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)

end LIFTRV32Sail.Fast_Arch_Proof
