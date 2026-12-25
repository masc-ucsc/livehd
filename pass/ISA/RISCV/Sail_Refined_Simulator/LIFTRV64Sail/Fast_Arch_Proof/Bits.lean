/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: fields, immediates and machine-word values

RV64's decoder (`Fast_Engine/Decode.lean`) reads RV32's fields, in machine words. This module relates them to the
bit ranges `RV64_Arch_Model.ext_decode` reads, and the step's machine-word operations to the `BitVec` operations of the
instructions' `ISem` terms:
- the fields: `op_eq`, `rd_eq`, `f3_eq`, `rs1_eq`, `rs2_eq`, `f7_eq`, `f6_eq`, `sh6_eq` (RV32's `Bits.lean`, with RV64's
  6-bit shift amount and funct6);
- the immediates: `immI_eq`, `immS_eq`, `immB_eq`, `immJ_eq` (each the sign extension of its bits to 32), `immU_eq`
  (RV32's `Imm.lean`, `Imm2.lean`), one bit position at a time (`bit32_cases`), with no SAT solver;
- the step's 64-bit values: `sx_eq` (a 32-bit value sign-extended), `sext_sext`, `slt64_eq`, `sra64_eq`, `sra32_eq`,
  the divisions and remainders (`div64_eq` … `remu32_eq`), each as the term's `BitVec` operation.
-/
import LIFTRV64Sail.Fast_Arch_Proof.FastStep
import LIFT.ISemCompile

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine

/-! ## Fields -/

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
theorem sh6_eq (w : UInt32) : w.toBitVec.extractLsb 25 20 = (sh6Of w).toBitVec.setWidth 6 :=
  (field_eq w 20 6 (by decide) 63 rfl).symm

theorem hi_eq (w : UInt32) (s n : Nat) (hs : s < 32) (hn : n = 32 - s) :
    (w >>> UInt32.ofNat s).toBitVec.setWidth n = w.toBitVec.extractLsb' s n := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.toNat_setWidth, BitVec.extractLsb'_toNat, UInt32.toNat_toBitVec, UInt32.toNat_shiftRight,
    UInt32.toNat_toBitVec]
  have : (UInt32.ofNat s).toNat % 32 = s := by
    rw [UInt32.toNat_ofNat', Nat.mod_eq_of_lt (show s < 2 ^ 32 by omega), Nat.mod_eq_of_lt hs]
  rw [this, Nat.shiftRight_eq_div_pow]

theorem f7_eq (w : UInt32) : w.toBitVec.extractLsb 31 25 = (f7Of w).toBitVec.setWidth 7 :=
  (hi_eq w 25 7 (by decide) rfl).symm
theorem f6_eq (w : UInt32) : w.toBitVec.extractLsb 31 26 = (f6Of w).toBitVec.setWidth 6 :=
  (hi_eq w 26 6 (by decide) rfl).symm

theorem op_lit (w : UInt32) (c : UInt32) (h : opOf w = c) : w.toBitVec.extractLsb 6 0 = c.toBitVec.setWidth 7 := by
  rw [op_eq, h]
theorem f3_lit (w : UInt32) (c : UInt32) (h : f3Of w = c) : w.toBitVec.extractLsb 14 12 = c.toBitVec.setWidth 3 := by
  rw [f3_eq, h]
theorem f7_lit (w : UInt32) (c : UInt32) (h : f7Of w = c) : w.toBitVec.extractLsb 31 25 = c.toBitVec.setWidth 7 := by
  rw [f7_eq, h]
theorem f6_lit (w : UInt32) (c : UInt32) (h : f6Of w = c) : w.toBitVec.extractLsb 31 26 = c.toBitVec.setWidth 6 := by
  rw [f6_eq, h]

/-- An opcode ending in 0b11 makes a word that is not compressed. -/
theorem low_of_op (w c : UInt32) (h : opOf w = c) (hc : c &&& 3 = 3) : w &&& 3 = 3 := by
  have e : (w &&& 0x7f) &&& 3 = c &&& 3 := by rw [← h]; rfl
  rw [hc] at e
  refine Eq.trans ?_ e
  apply UInt32.toBitVec_inj.mp
  simp only [UInt32.toBitVec_and, BitVec.and_assoc]
  congr 1

theorem f3Of_lt (w : UInt32) : (f3Of w).toNat < 8 := by
  unfold f3Of; rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)
theorem rs2Of_lt (w : UInt32) : (rs2Of w).toNat < 32 := by
  unfold rs2Of; rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)
theorem sh6Of_lt (w : UInt32) : (sh6Of w).toNat < 64 := by
  unfold sh6Of; rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)

/-! ## Immediates -/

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

/-- **The I-format immediate**: bits 31..20, sign-extended. -/
theorem immI_eq (w : UInt32) : (immI w).toBitVec = (w.toBitVec.extractLsb 31 20).signExtend 32 := by
  unfold immI
  rw [show (20 : Int32) = (UInt32.ofNat 20).toInt32 from rfl, sshift_toBitVec w 20 (by decide)]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_sshiftRight, BitVec.getLsbD_signExtend, BitVec.getLsbD_extractLsb, hi,
    decide_true, Bool.true_and, show ¬ (32 ≤ i) by omega, decide_false, Bool.not_false]
  by_cases h : i < 12
  · simp [h, show 20 + i < 32 by omega]; try (congr 1; omega)
  · simp [h, show ¬ (20 + i < 32) by omega, BitVec.msb_eq_getLsbD_last]

/-- **The U-format value**: bits 31..12, then 12 zeros. -/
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

theorem lt32_cases (i : Nat) (h : i < 32) : i = 0 ∨ i = 1 ∨ i = 2 ∨ i = 3 ∨ i = 4 ∨ i = 5 ∨ i = 6 ∨ i = 7 ∨ i = 8 ∨
    i = 9 ∨ i = 10 ∨ i = 11 ∨ i = 12 ∨ i = 13 ∨ i = 14 ∨ i = 15 ∨ i = 16 ∨ i = 17 ∨ i = 18 ∨ i = 19 ∨ i = 20 ∨
    i = 21 ∨ i = 22 ∨ i = 23 ∨ i = 24 ∨ i = 25 ∨ i = 26 ∨ i = 27 ∨ i = 28 ∨ i = 29 ∨ i = 30 ∨ i = 31 := by omega

/-- Split a goal on a bit index below 32 into the 32 positions. -/
macro "bit32_cases" i:ident hi:ident : tactic => `(tactic| (rcases lt32_cases $i $hi with
  h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h|h <;> subst h))

/-- The bit tactic: one position, evaluated. -/
macro "bit32_simp" : tactic => `(tactic| ((simp only [BitVec.getLsbD_or, BitVec.getLsbD_and, BitVec.shiftLeft_eq',
    BitVec.ushiftRight_eq', BitVec.getLsbD_shiftLeft, BitVec.getLsbD_ushiftRight, BitVec.getLsbD_sshiftRight,
    BitVec.getLsbD_signExtend, BitVec.getLsbD_append, BitVec.getLsbD_extractLsb, BitVec.msb_eq_getLsbD_last,
    BitVec.getLsbD_zero, BitVec.toNat_ofNat, BitVec.getLsbD_not, BitVec.getLsbD_setWidth]) <;>
    (try simp (config := { decide := true }))))

/-- **The B-format offset.** -/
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
  bit32_cases i hi <;> bit32_simp

/-- **The J-format offset.** -/
theorem immJ_eq (w : UInt32) :
    (immJ w).toBitVec = ((w.toBitVec.extractLsb 31 31 ++ w.toBitVec.extractLsb 19 12 ++ w.toBitVec.extractLsb 20 20 ++
      w.toBitVec.extractLsb 30 25 ++ w.toBitVec.extractLsb 24 21 ++ 0#1).signExtend 32 : BitVec 32) := by
  unfold immJ
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_and, UInt32.toBitVec_shiftRight]
  rw [show (11 : Int32) = (UInt32.ofNat 11).toInt32 from rfl, sshift_toBitVec w 11 (by decide)]
  rw [show ((9 : UInt32).toBitVec % 32 : BitVec 32) = 9#32 from by decide,
    show ((20 : UInt32).toBitVec % 32 : BitVec 32) = 20#32 from by decide]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  bit32_cases i hi <;> bit32_simp

/-- **The S-format immediate.** -/
theorem immS_eq (w : UInt32) :
    (immS w).toBitVec = ((w.toBitVec.extractLsb 31 25 ++ w.toBitVec.extractLsb 11 7).signExtend 32 : BitVec 32) := by
  unfold immS
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_and, UInt32.toBitVec_shiftRight]
  rw [show (20 : Int32) = (UInt32.ofNat 20).toInt32 from rfl, sshift_toBitVec w 20 (by decide)]
  rw [show ((7 : UInt32).toBitVec % 32 : BitVec 32) = 7#32 from by decide]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  bit32_cases i hi <;> bit32_simp

/-! ## 64-bit values -/

/-- A 32-bit value sign-extended to 64 bits (`sx`). -/
theorem sx_eq (v : UInt32) : (sx v).toBitVec = v.toBitVec.signExtend 64 := by
  unfold sx; rw [Int64.toBitVec_toUInt64, Int32.toBitVec_toInt64, UInt32.toBitVec_toInt32]

theorem sext8_eq (b : UInt8) : (sext8 b).toBitVec = b.toBitVec.signExtend 64 := by
  unfold sext8; rw [Int64.toBitVec_toUInt64, Int8.toBitVec_toInt64, UInt8.toBitVec_toInt8]
theorem sext16_eq (b : UInt16) : (sext16 b).toBitVec = b.toBitVec.signExtend 64 := by
  unfold sext16; rw [Int64.toBitVec_toUInt64, Int16.toBitVec_toInt64, UInt16.toBitVec_toInt16]

/-- Sign extension to 32 bits, then to 64, is sign extension to 64. -/
theorem sext_sext {n : Nat} (x : BitVec n) (hn : n ≤ 32) : (x.signExtend 32).signExtend 64 = x.signExtend 64 := by
  apply BitVec.eq_of_toInt_eq
  rw [BitVec.toInt_signExtend_of_le (by omega), BitVec.toInt_signExtend_of_le hn,
    BitVec.toInt_signExtend_of_le (by omega)]

/-- The I-format immediate as the step uses it: `sx (immI w)` is bits 31..20 sign-extended to 64. -/
theorem sx_immI (w : UInt32) : (sx (immI w)).toBitVec = (w.toBitVec.extractLsb 31 20).signExtend 64 := by
  rw [sx_eq, immI_eq, sext_sext _ (by decide)]
theorem sx_immS (w : UInt32) :
    (sx (immS w)).toBitVec = ((w.toBitVec.extractLsb 31 25 ++ w.toBitVec.extractLsb 11 7).signExtend 64 : BitVec 64) := by
  rw [sx_eq, immS_eq, sext_sext _ (by decide)]
theorem sx_immB (w : UInt32) :
    (sx (immB w)).toBitVec = ((w.toBitVec.extractLsb 31 31 ++ w.toBitVec.extractLsb 7 7 ++ w.toBitVec.extractLsb 30 25 ++
      w.toBitVec.extractLsb 11 8 ++ 0#1).signExtend 64 : BitVec 64) := by
  rw [sx_eq, immB_eq, sext_sext _ (by decide)]
theorem sx_immJ (w : UInt32) :
    (sx (immJ w)).toBitVec = ((w.toBitVec.extractLsb 31 31 ++ w.toBitVec.extractLsb 19 12 ++ w.toBitVec.extractLsb 20 20 ++
      w.toBitVec.extractLsb 30 25 ++ w.toBitVec.extractLsb 24 21 ++ 0#1).signExtend 64 : BitVec 64) := by
  rw [sx_eq, immJ_eq, sext_sext _ (by decide)]
theorem sx_immU (w : UInt32) :
    (sx (w &&& 0xFFFFF000)).toBitVec = ((w.toBitVec.extractLsb 31 12 ++ 0x000#12).signExtend 64 : BitVec 64) := by
  rw [sx_eq, ← immU_eq, sext_sext _ (by decide)]

/-- `slt64` is the signed comparison. -/
theorem slt64_eq (a b : UInt64) : slt64 a b = a.toBitVec.slt b.toBitVec := by
  unfold slt64
  have := @Int64.lt_iff_toBitVec_slt a.toInt64 b.toInt64
  rw [UInt64.toBitVec_toInt64, UInt64.toBitVec_toInt64] at this
  cases h : a.toBitVec.slt b.toBitVec
  · simp only [h, Bool.false_eq_true, iff_false] at this; simp [this]
  · simp only [h, iff_true] at this; simp [this]

/-- `sra64` is the arithmetic shift by the low 6 bits. -/
theorem sra64_eq (a b : UInt64) : (sra64 a b).toBitVec = a.toBitVec.sshiftRight (b.toNat % 64) := by
  unfold sra64
  rw [Int64.toBitVec_toUInt64, Int64.toBitVec_shiftRight, UInt64.toBitVec_toInt64, UInt64.toBitVec_toInt64]
  unfold BitVec.sshiftRight'
  congr 1
  have h1 : (b &&& 63).toNat = b.toNat % 64 := by
    rw [UInt64.toNat_and]; have : (63 : UInt64).toNat = 2 ^ 6 - 1 := rfl; rw [this, Nat.and_two_pow_sub_one_eq_mod]
  have hm : (b &&& 63).toBitVec.msb = false := by
    rw [BitVec.msb_eq_decide]; simp only [decide_eq_false_iff_not, Nat.not_le]
    rw [UInt64.toNat_toBitVec, h1]; omega
  have hm64 : (64#64 : BitVec 64).msb = false := by decide
  rw [BitVec.smod_eq]
  simp only [hm, show BitVec.msb (64 : BitVec 64) = false from hm64]
  show ((b &&& 63).toBitVec % 64).toNat = _
  rw [BitVec.toNat_umod, UInt64.toNat_toBitVec, h1]
  simp

/-- `sra32` is the arithmetic shift by the low 5 bits (the compiler's `ashr32`). -/
theorem sra32_eq (a b : UInt32) : (sra32 a b).toBitVec = a.toBitVec.sshiftRight (b.toNat % 32) :=
  LIFT.ISem.ashr32_eq a b

theorem div64_eq (a b : UInt64) :
    (div64 a b).toBitVec = if b.toBitVec == 0#64 then 18446744073709551615#64 else a.toBitVec.sdiv b.toBitVec := by
  unfold div64
  rw [show (b.toBitVec == 0#64) = (b == 0) from by rw [LIFT.ISem.u64_beq]; rfl]
  split
  · rfl
  · rw [Int64.toBitVec_toUInt64, Int64.toBitVec_div, UInt64.toBitVec_toInt64, UInt64.toBitVec_toInt64]

theorem divu64_eq (a b : UInt64) :
    (divu64 a b).toBitVec = if b.toBitVec == 0#64 then 18446744073709551615#64 else a.toBitVec / b.toBitVec := by
  unfold divu64
  rw [show (b.toBitVec == 0#64) = (b == 0) from by rw [LIFT.ISem.u64_beq]; rfl]
  split
  · rfl
  · rw [UInt64.toBitVec_div]

theorem rem64_eq (a b : UInt64) : (rem64 a b).toBitVec = a.toBitVec.srem b.toBitVec := by
  unfold rem64
  split
  · rename_i h; rw [beq_iff_eq] at h; subst h; simp
  · rw [Int64.toBitVec_toUInt64, Int64.toBitVec_mod, UInt64.toBitVec_toInt64, UInt64.toBitVec_toInt64]

theorem remu64_eq (a b : UInt64) : (remu64 a b).toBitVec = a.toBitVec % b.toBitVec := by
  unfold remu64
  split
  · rename_i h; rw [beq_iff_eq] at h; subst h; simp
  · rw [UInt64.toBitVec_mod]

theorem div32_eq (a b : UInt32) :
    (div32 a b).toBitVec = if b.toBitVec == 0#32 then 4294967295#32 else a.toBitVec.sdiv b.toBitVec := by
  unfold div32
  rw [show (b.toBitVec == 0#32) = (b == 0) from by rw [LIFT.ISem.u32_beq]; rfl]
  split
  · rfl
  · rw [Int32.toBitVec_toUInt32, Int32.toBitVec_div, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32]

theorem divu32_eq (a b : UInt32) :
    (divu32 a b).toBitVec = if b.toBitVec == 0#32 then 4294967295#32 else a.toBitVec / b.toBitVec := by
  unfold divu32
  rw [show (b.toBitVec == 0#32) = (b == 0) from by rw [LIFT.ISem.u32_beq]; rfl]
  split
  · rfl
  · rw [UInt32.toBitVec_div]

theorem rem32_eq (a b : UInt32) : (rem32 a b).toBitVec = a.toBitVec.srem b.toBitVec := by
  unfold rem32
  split
  · rename_i h; rw [beq_iff_eq] at h; subst h; simp
  · rw [Int32.toBitVec_toUInt32, Int32.toBitVec_mod, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32]

theorem remu32_eq (a b : UInt32) : (remu32 a b).toBitVec = a.toBitVec % b.toBitVec := by
  unfold remu32
  split
  · rename_i h; rw [beq_iff_eq] at h; subst h; simp
  · rw [UInt32.toBitVec_mod]

/-- The low word of a double word. -/
theorem lo32_eq (a : UInt64) : a.toUInt32.toBitVec = a.toBitVec.extractLsb' 0 32 := by
  rw [UInt64.toBitVec_toUInt32]
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp [BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb', hi]

/-- A 0/1 value: `zext 64 (ofBool c)`. -/
theorem bool64_eq (c : Bool) : (if c then (1 : UInt64) else 0).toBitVec = (BitVec.ofBool c).setWidth 64 := by
  cases c <;> rfl

/-- The unsigned comparison. -/
theorem ult64_eq (a b : UInt64) : decide (a < b) = a.toBitVec.ult b.toBitVec := LIFT.ISem.u64_ult a b

/-- A shift amount of the step: the low 6 bits of a 64-bit value. -/
theorem shamt6_toNat (b : UInt64) : (b.toBitVec.extractLsb' 0 6).toNat = b.toNat % 64 := by
  rw [BitVec.extractLsb'_toNat]; simp

theorem shamt5_toNat (b : UInt64) : ((b.toBitVec.extractLsb' 0 32).extractLsb' 0 5).toNat = b.toNat % 32 := by
  rw [BitVec.extractLsb'_toNat, BitVec.extractLsb'_toNat]
  simp only [Nat.shiftRight_zero, UInt64.toNat_toBitVec]
  rw [show (2 : Nat) ^ 5 = 32 from rfl, show (2 : Nat) ^ 32 = 4294967296 from rfl]
  omega

end LIFTRV64Sail.Fast_Arch_Proof
