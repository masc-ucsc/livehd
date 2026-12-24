/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: bytes of a word

A word read from a page (`rd32`) is its four bytes of `viewMem`, highest first, as `RV32_Arch_Model`'s
fetch and loads assemble them.
-/
import LIFTRV32Sail.Fast_Arch_Proof.Mem
import LIFTRV32Sail.Fast_Engine.Step
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine RV32_Arch_Model

theorem getLsbD8_ge (b : BitVec 8) (i : Nat) (h : 8 ≤ i) : b.getLsbD i = false := BitVec.getLsbD_of_ge b i h

theorem concat4 (b0 b1 b2 b3 : UInt8) :
    (b0.toUInt32 ||| (b1.toUInt32 <<< 8) ||| (b2.toUInt32 <<< 16) ||| (b3.toUInt32 <<< 24)).toBitVec =
      (b3.toBitVec ++ b2.toBitVec) ++ (b1.toBitVec ++ b0.toBitVec) := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_shiftLeft, UInt8.toBitVec_toUInt32, BitVec.getLsbD_or,
    BitVec.getLsbD_append, BitVec.getLsbD_setWidth]
  have e8 : (UInt32.toBitVec 8 % 32 : BitVec 32) = 8#32 := by decide
  have e16 : (UInt32.toBitVec 16 % 32 : BitVec 32) = 16#32 := by decide
  have e24 : (UInt32.toBitVec 24 % 32 : BitVec 32) = 24#32 := by decide
  simp only [e8, e16, e24, BitVec.shiftLeft_eq', BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth,
    BitVec.toNat_ofNat, hi, decide_true, Bool.true_and]
  have h8 : 8 % 2 ^ 32 = 8 := rfl
  have h16 : 16 % 2 ^ 32 = 16 := rfl
  have h24 : 24 % 2 ^ 32 = 24 := rfl
  simp only [h8, h16, h24]
  by_cases c1 : i < 8
  · simp [c1, show i < 16 by omega, show i < 24 by omega]
  · by_cases c2 : i < 16
    · simp [c1, c2, show i < 24 by omega, getLsbD8_ge _ i (by omega), show i - 8 < 32 by omega]
    · by_cases c3 : i < 24
      · simp [c1, c2, c3, getLsbD8_ge _ i (by omega), getLsbD8_ge _ (i - 8) (by omega),
          show i - 16 < 8 by omega, show i - 16 < 32 by omega]
      · simp [c1, c2, c3, getLsbD8_ge _ i (by omega), getLsbD8_ge _ (i - 8) (by omega),
          getLsbD8_ge _ (i - 16) (by omega), show ¬ (i - 16 < 8) by omega, show i - 16 - 8 = i - 24 by omega,
          show i - 24 < 32 by omega]

theorem readBytes_two (mem : LIFT.Mem) (a : Nat) : readBytes mem 2 a = mem (a + 1) ++ mem a := by
  apply BitVec.eq_of_toNat_eq
  simp [readBytes, BitVec.toNat_append]

theorem off_add_toNat (a : UInt32) (k : Nat) (hk : a.toNat % 4096 + k < 4096) :
    ((a &&& 0xFFF).toUSize + (OfNat.ofNat k : USize)).toNat = a.toNat % 4096 + k := by
  rw [USize.toNat_add, off_toNat, USize.toNat_ofNat]
  have h1 : k % 2 ^ System.Platform.numBits = k := Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le (by omega) two32_le_numBits)
  rw [h1]
  exact Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le (by omega) two32_le_numBits)

theorem byteAt_page (pages : Pages) (hp : PagesOK pages) (a : UInt32) (k : Nat) (hk : a.toNat % 4096 + k < 4096) :
    byteAt pages (a.toNat + k) = bget (pages[a.toNat / 4096]'(by rw [hp.1]; have := a.toNat_lt; unfold nPages; omega))
      (a.toNat % 4096 + k) := by
  rw [byteAt_eq]
  have e1 : (a.toNat + k) / 4096 = a.toNat / 4096 := by omega
  have e2 : (a.toNat + k) % 4096 = a.toNat % 4096 + k := by omega
  have hl : a.toNat / 4096 < pages.size := by rw [hp.1]; have := a.toNat_lt; unfold nPages; omega
  simp only [e1, e2, hl, ↓reduceDIte]

theorem pget_bget (p : ByteArray) (hp : p.size = 0 ∨ p.size = 4096) (o : USize) : pget p o = bget p o.toNat := by
  rw [pget_eq _ _ (by rcases hp with h | h <;> rw [h] <;> decide)]; rfl

/-- An aligned word's read is its four bytes of `viewMem`, the highest first. -/
theorem rd32_view (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 4 = 0) :
    (rd32 pages a).toBitVec =
      (viewMem pages (a.toNat + 3) ++ viewMem pages (a.toNat + 2)) ++
        (viewMem pages (a.toNat + 1) ++ viewMem pages a.toNat) := by
  have hlt := a.toNat_lt
  have hi : (a >>> 12).toUSize < pages.usize := by
    rw [lt_usize_iff _ _ (pages_size_lt _ hp), idx_toNat, hp.1]; unfold nPages; omega
  unfold rd32
  rw [dite_eq_left_of_eq_true (eq_true hi)]
  simp only [Array.uget, idx_toNat]
  have hq := hp.2 (a.toNat / 4096) (by rw [hp.1]; unfold nPages; omega)
  rw [pget_bget _ hq, pget_bget _ hq, pget_bget _ hq, pget_bget _ hq, off_toNat,
    off_add_toNat a 1 (by omega), off_add_toNat a 2 (by omega), off_add_toNat a 3 (by omega), concat4]
  unfold viewMem
  simp only [show a.toNat + 3 < 2 ^ 32 by omega, show a.toNat + 2 < 2 ^ 32 by omega,
    show a.toNat + 1 < 2 ^ 32 by omega, hlt, ↓reduceIte]
  rw [byteAt_page pages hp a 3 (by omega), byteAt_page pages hp a 2 (by omega), byteAt_page pages hp a 1 (by omega)]
  have : byteAt pages a.toNat = byteAt pages (a.toNat + 0) := rfl
  rw [this, byteAt_page pages hp a 0 (by omega)]
  simp only [Nat.add_zero]

end LIFTRV32Sail.Fast_Arch_Proof
