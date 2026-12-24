/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: the bytes of a read

An aligned read from the pages (`rd8`, `rd16`, `rd32`, `rd64`: 1, 2, 4 or 8 bytes in one page) is `RV64_Arch_Model`'s
`readBytes` of the view (`viewMem64`), the lowest address in the lowest bits: `rd8_view`, `rd16_view`, `rd32_view`,
`rd64_view`. The proof goes bit by bit: bit `i` of `readBytes` is bit `i % 8` of the byte at `a + i / 8`
(`readBytes_getLsbD`), and the same holds of the bytes joined by shifts and ors (`or2_getLsbD`, `or4_getLsbD`,
`or8_getLsbD`).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Mem

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

/-! ## Bits of bytes joined -/

/-- **Bit `i` of `readBytes`** is bit `i % 8` of the byte at `a + i / 8`. -/
theorem readBytes_getLsbD (mem : LIFT.Mem) : ∀ (n a i : Nat), i < 8 * n →
    (RV64_Arch_Model.readBytes mem n a).getLsbD i = (mem (a + i / 8)).getLsbD (i % 8)
  | 0, _, _, h => absurd h (by omega)
  | n + 1, a, i, h => by
    simp only [RV64_Arch_Model.readBytes, BitVec.getLsbD_cast, BitVec.getLsbD_append]
    by_cases hi : i < 8
    · rw [ite_eq_left hi, Nat.div_eq_of_lt hi, Nat.mod_eq_of_lt hi, Nat.add_zero]
    · rw [ite_eq_right hi, readBytes_getLsbD mem n (a + 1) (i - 8) (by omega)]
      have e1 : a + 1 + (i - 8) / 8 = a + i / 8 := by omega
      have e2 : (i - 8) % 8 = i % 8 := by omega
      rw [e1, e2]

theorem or2_getLsbD (f : Nat → UInt8) (i : Nat) (hi : i < 16) :
    ((f 0).toUInt16 ||| ((f 1).toUInt16 <<< 8)).toBitVec.getLsbD i = (f (i / 8)).toBitVec.getLsbD (i % 8) := by
  simp only [UInt16.toBitVec_or, UInt16.toBitVec_shiftLeft, UInt8.toBitVec_toUInt16, BitVec.getLsbD_or,
    BitVec.shiftLeft_eq', BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth,
    show (UInt16.toBitVec 8 % 16).toNat = 8 from rfl]
  rcases (by omega : i / 8 = 0 ∨ i / 8 = 1) with h | h <;>
  (simp (disch := omega) only [dec_t, dec_f, BitVec.getLsbD_of_ge, Bool.true_and, Bool.false_and, Bool.and_false,
      Bool.or_false, Bool.false_or, Bool.not_true, Bool.not_false, Bool.and_true, h]
   congr 1; omega)

theorem or4_getLsbD (f : Nat → UInt8) (i : Nat) (hi : i < 32) :
    ((f 0).toUInt32 ||| ((f 1).toUInt32 <<< 8) ||| ((f 2).toUInt32 <<< 16) ||| ((f 3).toUInt32 <<< 24)).toBitVec.getLsbD i =
      (f (i / 8)).toBitVec.getLsbD (i % 8) := by
  simp only [UInt32.toBitVec_or, UInt32.toBitVec_shiftLeft, UInt8.toBitVec_toUInt32, BitVec.getLsbD_or,
    BitVec.shiftLeft_eq', BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth,
    show (UInt32.toBitVec 8 % 32).toNat = 8 from rfl, show (UInt32.toBitVec 16 % 32).toNat = 16 from rfl,
    show (UInt32.toBitVec 24 % 32).toNat = 24 from rfl]
  rcases (by omega : i / 8 = 0 ∨ i / 8 = 1 ∨ i / 8 = 2 ∨ i / 8 = 3) with h | h | h | h <;>
  (simp (disch := omega) only [dec_t, dec_f, BitVec.getLsbD_of_ge, Bool.true_and, Bool.false_and, Bool.and_false,
      Bool.or_false, Bool.false_or, Bool.not_true, Bool.not_false, Bool.and_true, h]
   congr 1; omega)

theorem or8_getLsbD (f : Nat → UInt8) (i : Nat) (hi : i < 64) :
    ((f 0).toUInt64 ||| ((f 1).toUInt64 <<< 8) ||| ((f 2).toUInt64 <<< 16) ||| ((f 3).toUInt64 <<< 24) |||
      ((f 4).toUInt64 <<< 32) ||| ((f 5).toUInt64 <<< 40) ||| ((f 6).toUInt64 <<< 48) |||
      ((f 7).toUInt64 <<< 56)).toBitVec.getLsbD i = (f (i / 8)).toBitVec.getLsbD (i % 8) := by
  simp only [UInt64.toBitVec_or, UInt64.toBitVec_shiftLeft, UInt8.toBitVec_toUInt64, BitVec.getLsbD_or,
    BitVec.shiftLeft_eq', BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth,
    show (UInt64.toBitVec 8 % 64).toNat = 8 from rfl, show (UInt64.toBitVec 16 % 64).toNat = 16 from rfl,
    show (UInt64.toBitVec 24 % 64).toNat = 24 from rfl, show (UInt64.toBitVec 32 % 64).toNat = 32 from rfl,
    show (UInt64.toBitVec 40 % 64).toNat = 40 from rfl, show (UInt64.toBitVec 48 % 64).toNat = 48 from rfl,
    show (UInt64.toBitVec 56 % 64).toNat = 56 from rfl]
  rcases (by omega : i / 8 = 0 ∨ i / 8 = 1 ∨ i / 8 = 2 ∨ i / 8 = 3 ∨ i / 8 = 4 ∨ i / 8 = 5 ∨ i / 8 = 6 ∨ i / 8 = 7)
    with h | h | h | h | h | h | h | h <;>
  (simp (disch := omega) only [dec_t, dec_f, BitVec.getLsbD_of_ge, Bool.true_and, Bool.false_and, Bool.and_false,
      Bool.or_false, Bool.false_or, Bool.not_true, Bool.not_false, Bool.and_true, h]
   congr 1; omega)

/-! ## The bytes of a read -/

theorem pget_bget64 (p : ByteArray) (hp : p.size = 0 ∨ p.size = 4096) (o : USize) : pget p o = bget p o.toNat := by
  rw [pget_eq _ _ (by rcases hp with h | h <;> rw [h] <;> decide)]; rfl

theorem byteAt_page64 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (k : Nat) (hk : a.toNat % 4096 + k < 4096) :
    bget (pages[a.toNat / 4096]'(page_lt pages hp a)) (a.toNat % 4096 + k) = byteAt pages (a.toNat + k) := by
  rw [byteAt_eq]
  have e1 : (a.toNat + k) / 4096 = a.toNat / 4096 := by omega
  have e2 : (a.toNat + k) % 4096 = a.toNat % 4096 + k := by omega
  simp only [e1, e2, page_lt pages hp a, ↓reduceDIte]

theorem byteAt_page0 (pages : Pages) (hp : PagesOK pages) (a : UInt32) :
    bget (pages[a.toNat / 4096]'(page_lt pages hp a)) (a.toNat % 4096) = byteAt pages a.toNat := by
  have h := byteAt_page64 pages hp a 0 (by omega)
  simp only [Nat.add_zero] at h
  exact h

theorem idx_usize_lt (pages : Pages) (hp : PagesOK pages) (a : UInt32) : (a >>> 12).toUSize < pages.usize := by
  rw [lt_usize_iff _ _ (pages_size_lt _ hp), idx_toNat]; exact page_lt pages hp a

theorem rd16_bytes (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 2 = 0) :
    rd16 pages a = (byteAt pages a.toNat).toUInt16 ||| ((byteAt pages (a.toNat + 1)).toUInt16 <<< 8) := by
  have hl := a.toNat_lt
  unfold rd16
  rw [dite_eq_left_of_eq_true (eq_true (idx_usize_lt pages hp a))]
  simp only [Array.uget, idx_toNat]
  have hq := hp.2 (a.toNat / 4096) (page_lt pages hp a)
  rw [pget_bget64 _ hq, pget_bget64 _ hq, off_toNat, off_add_toNat64 a 1 (by omega),
    byteAt_page64 pages hp a 1 (by omega), byteAt_page0 pages hp a]

theorem rd32_bytes (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 4 = 0) :
    rd32 pages a = (byteAt pages a.toNat).toUInt32 ||| ((byteAt pages (a.toNat + 1)).toUInt32 <<< 8) |||
      ((byteAt pages (a.toNat + 2)).toUInt32 <<< 16) ||| ((byteAt pages (a.toNat + 3)).toUInt32 <<< 24) := by
  have hl := a.toNat_lt
  unfold rd32
  rw [dite_eq_left_of_eq_true (eq_true (idx_usize_lt pages hp a))]
  simp only [Array.uget, idx_toNat]
  have hq := hp.2 (a.toNat / 4096) (page_lt pages hp a)
  rw [pget_bget64 _ hq, pget_bget64 _ hq, pget_bget64 _ hq, pget_bget64 _ hq, off_toNat,
    off_add_toNat64 a 1 (by omega), off_add_toNat64 a 2 (by omega), off_add_toNat64 a 3 (by omega),
    byteAt_page64 pages hp a 1 (by omega), byteAt_page64 pages hp a 2 (by omega),
    byteAt_page64 pages hp a 3 (by omega), byteAt_page0 pages hp a]

theorem rd64_bytes (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 8 = 0) :
    rd64 pages a = (byteAt pages a.toNat).toUInt64 ||| ((byteAt pages (a.toNat + 1)).toUInt64 <<< 8) |||
      ((byteAt pages (a.toNat + 2)).toUInt64 <<< 16) ||| ((byteAt pages (a.toNat + 3)).toUInt64 <<< 24) |||
      ((byteAt pages (a.toNat + 4)).toUInt64 <<< 32) ||| ((byteAt pages (a.toNat + 5)).toUInt64 <<< 40) |||
      ((byteAt pages (a.toNat + 6)).toUInt64 <<< 48) ||| ((byteAt pages (a.toNat + 7)).toUInt64 <<< 56) := by
  have hl := a.toNat_lt
  unfold rd64
  rw [dite_eq_left_of_eq_true (eq_true (idx_usize_lt pages hp a))]
  simp only [Array.uget, idx_toNat]
  have hq := hp.2 (a.toNat / 4096) (page_lt pages hp a)
  simp only [pget_bget64 _ hq]
  rw [off_toNat, off_add_toNat64 a 1 (by omega), off_add_toNat64 a 2 (by omega), off_add_toNat64 a 3 (by omega),
    off_add_toNat64 a 4 (by omega), off_add_toNat64 a 5 (by omega), off_add_toNat64 a 6 (by omega),
    off_add_toNat64 a 7 (by omega),
    byteAt_page64 pages hp a 1 (by omega), byteAt_page64 pages hp a 2 (by omega),
    byteAt_page64 pages hp a 3 (by omega), byteAt_page64 pages hp a 4 (by omega),
    byteAt_page64 pages hp a 5 (by omega), byteAt_page64 pages hp a 6 (by omega),
    byteAt_page64 pages hp a 7 (by omega), byteAt_page0 pages hp a]

/-! ## Reads on the view: `RV64_Arch_Model`'s `readBytes` -/

theorem rd8_view (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (a : UInt32) :
    (rd8 pages a).toBitVec = RV64_Arch_Model.readBytes (viewMem64 pages hi) 1 a.toNat := by
  have hl := a.toNat_lt
  apply BitVec.eq_of_getLsbD_eq; intro i hi'
  rw [readBytes_getLsbD _ 1 _ _ (by omega), viewMem64_lo _ _ (by omega), rd8_eq _ hp, Nat.div_eq_of_lt hi',
    Nat.mod_eq_of_lt hi', Nat.add_zero]

/-- **An aligned half-word read** is `readBytes` of the view. -/
theorem rd16_view (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (a : UInt32) (ha : a.toNat % 2 = 0) :
    (rd16 pages a).toBitVec = RV64_Arch_Model.readBytes (viewMem64 pages hi) 2 a.toNat := by
  have hl := a.toNat_lt
  apply BitVec.eq_of_getLsbD_eq; intro i hi'
  rw [readBytes_getLsbD _ 2 _ _ (by omega), viewMem64_lo _ _ (by omega), rd16_bytes _ hp _ ha]
  have h := or2_getLsbD (fun k => byteAt pages (a.toNat + k)) i hi'
  simp only [Nat.add_zero] at h
  exact h

/-- **An aligned word read** is `readBytes` of the view. -/
theorem rd32_view (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (a : UInt32) (ha : a.toNat % 4 = 0) :
    (rd32 pages a).toBitVec = RV64_Arch_Model.readBytes (viewMem64 pages hi) 4 a.toNat := by
  have hl := a.toNat_lt
  apply BitVec.eq_of_getLsbD_eq; intro i hi'
  rw [readBytes_getLsbD _ 4 _ _ (by omega), viewMem64_lo _ _ (by omega), rd32_bytes _ hp _ ha]
  have h := or4_getLsbD (fun k => byteAt pages (a.toNat + k)) i hi'
  simp only [Nat.add_zero] at h
  exact h

/-- **An aligned double-word read** is `readBytes` of the view. -/
theorem rd64_view (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (a : UInt32) (ha : a.toNat % 8 = 0) :
    (rd64 pages a).toBitVec = RV64_Arch_Model.readBytes (viewMem64 pages hi) 8 a.toNat := by
  have hl := a.toNat_lt
  apply BitVec.eq_of_getLsbD_eq; intro i hi'
  rw [readBytes_getLsbD _ 8 _ _ (by omega), viewMem64_lo _ _ (by omega), rd64_bytes _ hp _ ha]
  have h := or8_getLsbD (fun k => byteAt pages (a.toNat + k)) i hi'
  simp only [Nat.add_zero] at h
  exact h

/-- The two parcels of a word read are its halves: the word is the high parcel joined to the low one, as the fetch
assembles it. -/
theorem readBytes_two_two (mem : LIFT.Mem) (a : Nat) :
    RV64_Arch_Model.readBytes mem 4 a = (RV64_Arch_Model.readBytes mem 2 (a + 2) ++ RV64_Arch_Model.readBytes mem 2 a) := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  rw [readBytes_getLsbD _ 4 _ _ (by omega), BitVec.getLsbD_append]
  by_cases h : i < 16
  · rw [ite_eq_left h, readBytes_getLsbD _ 2 _ _ (by omega)]
  · rw [ite_eq_right h, readBytes_getLsbD _ 2 _ _ (by omega)]
    have e1 : a + 2 + (i - 16) / 8 = a + i / 8 := by omega
    have e2 : (i - 16) % 8 = i % 8 := by omega
    rw [e1, e2]

end LIFTRV64Sail.Fast_Arch_Proof
