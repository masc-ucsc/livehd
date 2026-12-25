/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: B, J and S immediates

`immB_eq`, `immJ_eq`, `immS_eq` and JALR's cleared bit 0 (`clear_bit0`). Each is proved one bit
position at a time (`bits32`), with no SAT solver.
-/
import LIFTRV32Sail.Fast_Arch_Proof.Imm
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine

theorem lt32_cases (i : Nat) (h : i < 32) : i = 0 ∨ i = 1 ∨ i = 2 ∨ i = 3 ∨ i = 4 ∨ i = 5 ∨ i = 6 ∨ i = 7 ∨ i = 8 ∨ i = 9 ∨ i = 10 ∨ i = 11 ∨ i = 12 ∨ i = 13 ∨ i = 14 ∨ i = 15 ∨ i = 16 ∨ i = 17 ∨ i = 18 ∨ i = 19 ∨ i = 20 ∨ i = 21 ∨ i = 22 ∨ i = 23 ∨ i = 24 ∨ i = 25 ∨ i = 26 ∨ i = 27 ∨ i = 28 ∨ i = 29 ∨ i = 30 ∨ i = 31 := by omega

/-- Split a goal on a bit index below 32 into the 32 positions. -/
macro "bits32" i:ident hi:ident : tactic => `(tactic| (rcases lt32_cases $i $hi with h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h <;> subst h))

/-- The B-format offset. -/
theorem immB_eq (w : UInt32) :
    (immB w).toBitVec = ((w.toBitVec.extractLsb 31 31 ++ w.toBitVec.extractLsb 7 7 ++ w.toBitVec.extractLsb 30 25 ++
      w.toBitVec.extractLsb 11 8 ++ 0#1).signExtend 32 : BitVec 32) := by
  unfold immB
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_and, UInt32.toBitVec_shiftLeft, UInt32.toBitVec_shiftRight]
  rw [show (19 : Int32) = (UInt32.ofNat 19).toInt32 from rfl, sshift_toBitVec w 19 (by decide)]
  rw [show ((4 : UInt32).toBitVec % 32 : BitVec 32) = 4#32 from by decide,
    show ((20 : UInt32).toBitVec % 32 : BitVec 32) = 20#32 from by decide,
    show ((7 : UInt32).toBitVec % 32 : BitVec 32) = 7#32 from by decide]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  bits32 i hi <;> simp only [BitVec.getLsbD_or, BitVec.getLsbD_and, BitVec.shiftLeft_eq', BitVec.ushiftRight_eq',
    BitVec.getLsbD_shiftLeft, BitVec.getLsbD_ushiftRight, BitVec.getLsbD_sshiftRight, BitVec.getLsbD_signExtend,
    BitVec.getLsbD_append, BitVec.getLsbD_extractLsb, BitVec.msb_eq_getLsbD_last, BitVec.getLsbD_zero,
    BitVec.toNat_ofNat] <;> simp (config := { decide := true })

/-- The bit tactic: 32 positions, each evaluated. -/
macro "bitsimp" : tactic => `(tactic| ((simp only [BitVec.getLsbD_or, BitVec.getLsbD_and, BitVec.shiftLeft_eq',
    BitVec.ushiftRight_eq', BitVec.getLsbD_shiftLeft, BitVec.getLsbD_ushiftRight, BitVec.getLsbD_sshiftRight,
    BitVec.getLsbD_signExtend, BitVec.getLsbD_append, BitVec.getLsbD_extractLsb, BitVec.msb_eq_getLsbD_last,
    BitVec.getLsbD_zero, BitVec.toNat_ofNat, BitVec.getLsbD_not, BitVec.getLsbD_setWidth]) <;> (try simp (config := { decide := true }))))

/-- The J-format offset. -/
theorem immJ_eq (w : UInt32) :
    (immJ w).toBitVec = ((w.toBitVec.extractLsb 31 31 ++ w.toBitVec.extractLsb 19 12 ++ w.toBitVec.extractLsb 20 20 ++
      w.toBitVec.extractLsb 30 25 ++ w.toBitVec.extractLsb 24 21 ++ 0#1).signExtend 32 : BitVec 32) := by
  unfold immJ
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_and, UInt32.toBitVec_shiftRight]
  rw [show (11 : Int32) = (UInt32.ofNat 11).toInt32 from rfl, sshift_toBitVec w 11 (by decide)]
  rw [show ((9 : UInt32).toBitVec % 32 : BitVec 32) = 9#32 from by decide,
    show ((20 : UInt32).toBitVec % 32 : BitVec 32) = 20#32 from by decide]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  bits32 i hi <;> bitsimp

/-- The S-format immediate. -/
theorem immS_eq (w : UInt32) :
    (immS w).toBitVec = ((w.toBitVec.extractLsb 31 25 ++ w.toBitVec.extractLsb 11 7).signExtend 32 : BitVec 32) := by
  unfold immS
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_and, UInt32.toBitVec_shiftRight]
  rw [show (20 : Int32) = (UInt32.ofNat 20).toInt32 from rfl, sshift_toBitVec w 20 (by decide)]
  rw [show ((7 : UInt32).toBitVec % 32 : BitVec 32) = 7#32 from by decide]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  bits32 i hi <;> bitsimp

/-- JALR's target: bit 0 cleared. -/
theorem clear_bit0 (v : UInt32) : RV32_Arch_Model.updateSubrange v.toBitVec 0 0 0#1 = (v &&& 0xFFFFFFFE).toBitVec := by
  unfold RV32_Arch_Model.updateSubrange
  rw [UInt32.toBitVec_and]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  bits32 i hi <;> bitsimp

end LIFTRV32Sail.Fast_Arch_Proof
