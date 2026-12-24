/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: the pages

RV64's `Fast_Engine` keeps memory in RV32's pages (`LIFTRV32Sail/Fast_Engine/Mem.lean`), and `RV64_Arch_Model` sees them
through `viewMem64`: below 2^32 the pages, at and above 2^32 the machine's own memory (`Fast_Engine/State.lean`).
This module proves, on top of RV32's page lemmas (`LIFTRV32Sail/Fast_Arch_Proof/Mem.lean`: `PagesOK`, `byteAt_wr8`,
`pagesOK_wr8`):
- `viewMem64_lo`, `viewMem64_hi`, `viewMem64_viewMem64`: the view below and above 2^32;
- `byteAt_modPage`, `pagesOK_modPage`: a page replaced by a function of itself;
- `byteAt_wr16`, `byteAt_wr32`, `byteAt_wr64`: an aligned write of 2, 4 or 8 bytes changes exactly its bytes, to the
  value's bytes, lowest first;
- `wr8_view`, `wr16_view`, `wr32_view`, `wr64_view`: an aligned write is `RV64_Arch_Model`'s `writeBytes` on the view, and
  keeps the pages in shape (`writeBytes_apply`: what `writeBytes` leaves at each address);
- `copyBack_map`: the slow path's copy-back writes the given bytes below 2^32 and keeps the pages in shape.
-/
import LIFTRV32Sail.Fast_Arch_Proof.Mem
import LIFTRV64Sail.Fast_Engine.Step

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

/-! ## Deciding comparisons (for `simp` with a discharger) -/

theorem dec_t {p : Prop} [Decidable p] (h : p) : decide p = true := decide_eq_true h
theorem dec_f {p : Prop} [Decidable p] (h : ¬ p) : decide p = false := decide_eq_false h

/-! ## The view's memory -/

theorem viewMem64_lo (pages : Pages) (hi : LIFT.Mem) {a : Nat} (h : a < 2 ^ 32) :
    viewMem64 pages hi a = (byteAt pages a).toBitVec := by
  simp [viewMem64, h]

theorem viewMem64_hi (pages : Pages) (hi : LIFT.Mem) {a : Nat} (h : 2 ^ 32 ≤ a) : viewMem64 pages hi a = hi a := by
  simp [viewMem64, Nat.not_lt.mpr h]

/-- The view over a view: only the outer pages and the inner high memory count. -/
theorem viewMem64_viewMem64 (p p' : Pages) (hi : LIFT.Mem) : viewMem64 p' (viewMem64 p hi) = viewMem64 p' hi := by
  funext a
  by_cases h : a < 2 ^ 32
  · rw [viewMem64_lo _ _ h, viewMem64_lo _ _ h]
  · rw [viewMem64_hi _ _ (Nat.le_of_not_lt h), viewMem64_hi _ _ (Nat.le_of_not_lt h),
      viewMem64_hi _ _ (Nat.le_of_not_lt h)]

/-! ## Offsets in a page -/

theorem off_add_toNat64 (a : UInt32) (k : Nat) (hk : a.toNat % 4096 + k < 4096) :
    ((a &&& 0xFFF).toUSize + (OfNat.ofNat k : USize)).toNat = a.toNat % 4096 + k := by
  rw [USize.toNat_add, off_toNat, USize.toNat_ofNat]
  have h1 : k % 2 ^ System.Platform.numBits = k := Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le (by omega) two32_le_numBits)
  rw [h1]
  exact Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le (by omega) two32_le_numBits)

theorem page_lt (pages : Pages) (hp : PagesOK pages) (a : UInt32) : a.toNat / 4096 < pages.size := by
  rw [hp.1]; have := a.toNat_lt; unfold nPages; omega

/-- A page replaced by `f` of itself, read back at one address. -/
theorem byteAt_modPage (pages : Pages) (hp : PagesOK pages) (a : UInt32) (f : ByteArray → ByteArray) (y : Nat) :
    byteAt (modPage pages (a >>> 12).toUSize f) y =
      if y / 4096 = a.toNat / 4096 then bget (f (fixPage (pages[a.toNat / 4096]'(page_lt pages hp a)))) (y % 4096)
      else byteAt pages y := by
  rw [modPage_eq _ _ _ (pages_size_lt _ hp) (idx_lt _ hp a), byteAt_set]
  simp only [idx_toNat]

/-- A page replaced by a full page keeps the pages in shape. -/
theorem pagesOK_modPage (pages : Pages) (hp : PagesOK pages) (a : UInt32) (f : ByteArray → ByteArray)
    (hf : ∀ q : ByteArray, q.size = 4096 → (f q).size = 4096) : PagesOK (modPage pages (a >>> 12).toUSize f) := by
  rw [modPage_eq _ _ _ (pages_size_lt _ hp) (idx_lt _ hp a)]
  exact pagesOK_set _ hp _ _ _ (hf _ (fixPage_size _))

/-- A byte of a full page after `pset`. -/
theorem bget_pset4096 (p : ByteArray) (hp : p.size = 4096) (o : USize) (v : UInt8) (j : Nat) :
    bget (pset p o v) j = if o.toNat = j ∧ j < 4096 then v else bget p j := by
  rw [bget_pset _ _ _ (by rw [hp]; decide), hp]

/-- The bytes of a page that is in the page array (`bget` of its page). -/
theorem bget_fix_eq (pages : Pages) (hp : PagesOK pages) (a : UInt32) (y : Nat) (hy : y / 4096 = a.toNat / 4096) :
    bget (fixPage (pages[a.toNat / 4096]'(page_lt pages hp a))) (y % 4096) = byteAt pages y := by
  rw [bget_fixPage _ (hp.2 _ _), byteAt_eq]
  have h1 : y / 4096 < pages.size := by rw [hy]; exact page_lt pages hp a
  rw [dite_eq_left_of_eq_true (eq_true h1)]
  simp only [hy]

/-! ## The bytes of a value -/

theorem u64_byte (v : UInt64) (s : UInt64) (k : Nat) (hs : s.toNat = k) (hk : k < 64) :
    ((v >>> s).toUInt8).toBitVec = v.toBitVec.extractLsb' k 8 := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [UInt64.toBitVec_toUInt8, UInt64.toBitVec_shiftRight, BitVec.getLsbD_setWidth,
    BitVec.getLsbD_extractLsb', BitVec.ushiftRight_eq', BitVec.getLsbD_ushiftRight]
  have e : (s.toBitVec % 64).toNat = k := by
    rw [BitVec.toNat_umod, UInt64.toNat_toBitVec, hs]; simp; omega
  rw [e]

theorem u32_byte (v : UInt32) (s : UInt32) (k : Nat) (hs : s.toNat = k) (hk : k < 32) :
    ((v >>> s).toUInt8).toBitVec = v.toBitVec.extractLsb' k 8 := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [UInt32.toBitVec_toUInt8, UInt32.toBitVec_shiftRight, BitVec.getLsbD_setWidth,
    BitVec.getLsbD_extractLsb', BitVec.ushiftRight_eq', BitVec.getLsbD_ushiftRight]
  have e : (s.toBitVec % 32).toNat = k := by
    rw [BitVec.toNat_umod, UInt32.toNat_toBitVec, hs]; simp; omega
  rw [e]

theorem u64_byte0 (v : UInt64) : (v.toUInt8).toBitVec = v.toBitVec.extractLsb' 0 8 := by
  rw [← u64_byte v 0 0 rfl (by decide)]; rfl

theorem u32_byte0 (v : UInt32) : (v.toUInt8).toBitVec = v.toBitVec.extractLsb' 0 8 := by
  rw [← u32_byte v 0 0 rfl (by decide)]; rfl

/-! ## Aligned writes, byte by byte -/

/-- **An aligned half-word write** changes its two bytes, to `v`'s low bytes. -/
theorem byteAt_wr16 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 2 = 0) (v : UInt32) (y : Nat) :
    (byteAt (wr16 pages a v) y).toBitVec =
      if a.toNat ≤ y ∧ y < a.toNat + 2 then v.toBitVec.extractLsb' (8 * (y - a.toNat)) 8
      else (byteAt pages y).toBitVec := by
  have hl := a.toNat_lt
  unfold wr16
  rw [byteAt_modPage _ hp]
  have hs := fixPage_size (pages[a.toNat / 4096]'(page_lt pages hp a))
  simp (disch := simp only [pset_size, hs]) only [bget_pset4096, off_toNat,
    off_add_toNat64 a 1 (by omega)]
  by_cases hpg : y / 4096 = a.toNat / 4096
  · rw [ite_eq_left hpg, bget_fix_eq _ hp _ _ hpg]
    rcases (by omega : y < a.toNat ∨ y = a.toNat ∨ y = a.toNat + 1 ∨ a.toNat + 2 ≤ y) with h | h | h | h
    · simp (disch := omega) only [ite_eq_right]
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u32_byte0]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left]
      rw [u32_byte v 8 8 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_right]
  · rw [ite_eq_right hpg, ite_eq_right (by omega)]

/-- **An aligned word write** changes its four bytes, to `v`'s bytes. -/
theorem byteAt_wr32 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 4 = 0) (v : UInt32) (y : Nat) :
    (byteAt (wr32 pages a v) y).toBitVec =
      if a.toNat ≤ y ∧ y < a.toNat + 4 then v.toBitVec.extractLsb' (8 * (y - a.toNat)) 8
      else (byteAt pages y).toBitVec := by
  have hl := a.toNat_lt
  unfold wr32
  rw [byteAt_modPage _ hp]
  have hs := fixPage_size (pages[a.toNat / 4096]'(page_lt pages hp a))
  simp (disch := simp only [pset_size, hs]) only [bget_pset4096, off_toNat,
    off_add_toNat64 a 1 (by omega), off_add_toNat64 a 2 (by omega), off_add_toNat64 a 3 (by omega)]
  by_cases hpg : y / 4096 = a.toNat / 4096
  · rw [ite_eq_left hpg, bget_fix_eq _ hp _ _ hpg]
    rcases (by omega : y < a.toNat ∨ y = a.toNat ∨ y = a.toNat + 1 ∨ y = a.toNat + 2 ∨ y = a.toNat + 3 ∨
      a.toNat + 4 ≤ y) with h | h | h | h | h | h
    · simp (disch := omega) only [ite_eq_right]
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u32_byte0]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u32_byte v 8 8 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u32_byte v 16 16 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left]
      rw [u32_byte v 24 24 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_right]
  · rw [ite_eq_right hpg, ite_eq_right (by omega)]

/-- **An aligned double-word write** changes its eight bytes, to `v`'s bytes. -/
theorem byteAt_wr64 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (ha : a.toNat % 8 = 0) (v : UInt64) (y : Nat) :
    (byteAt (wr64 pages a v) y).toBitVec =
      if a.toNat ≤ y ∧ y < a.toNat + 8 then v.toBitVec.extractLsb' (8 * (y - a.toNat)) 8
      else (byteAt pages y).toBitVec := by
  have hl := a.toNat_lt
  unfold wr64
  rw [byteAt_modPage _ hp]
  have hs := fixPage_size (pages[a.toNat / 4096]'(page_lt pages hp a))
  simp (disch := simp only [pset_size, hs]) only [bget_pset4096, off_toNat,
    off_add_toNat64 a 1 (by omega), off_add_toNat64 a 2 (by omega), off_add_toNat64 a 3 (by omega),
    off_add_toNat64 a 4 (by omega), off_add_toNat64 a 5 (by omega), off_add_toNat64 a 6 (by omega),
    off_add_toNat64 a 7 (by omega)]
  by_cases hpg : y / 4096 = a.toNat / 4096
  · rw [ite_eq_left hpg, bget_fix_eq _ hp _ _ hpg]
    rcases (by omega : y < a.toNat ∨ y = a.toNat ∨ y = a.toNat + 1 ∨ y = a.toNat + 2 ∨ y = a.toNat + 3 ∨
      y = a.toNat + 4 ∨ y = a.toNat + 5 ∨ y = a.toNat + 6 ∨ y = a.toNat + 7 ∨ a.toNat + 8 ≤ y)
      with h | h | h | h | h | h | h | h | h | h
    · simp (disch := omega) only [ite_eq_right]
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u64_byte0]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u64_byte v 8 8 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u64_byte v 16 16 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u64_byte v 24 24 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u64_byte v 32 32 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u64_byte v 40 40 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left, ite_eq_right]
      rw [u64_byte v 48 48 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_left]
      rw [u64_byte v 56 56 rfl (by decide)]; congr 1; omega
    · simp (disch := omega) only [ite_eq_right]
  · rw [ite_eq_right hpg, ite_eq_right (by omega)]

theorem pagesOK_wr16 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (v : UInt32) : PagesOK (wr16 pages a v) := by
  unfold wr16; exact pagesOK_modPage _ hp a _ fun q hq => by simp only [pset_size, hq]

theorem pagesOK_wr32 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (v : UInt32) : PagesOK (wr32 pages a v) := by
  unfold wr32; exact pagesOK_modPage _ hp a _ fun q hq => by simp only [pset_size, hq]

theorem pagesOK_wr64 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (v : UInt64) : PagesOK (wr64 pages a v) := by
  unfold wr64; exact pagesOK_modPage _ hp a _ fun q hq => by simp only [pset_size, hq]

/-! ## Aligned writes on the view: `RV64_Arch_Model`'s `writeBytes` -/

/-- **What `writeBytes` leaves at each address**: the value's byte `k - a` on `[a, a + n)`, the old byte elsewhere. -/
theorem writeBytes_apply : ∀ (n : Nat) (mem : LIFT.Mem) (a : Nat) (v : BitVec (8 * n)) (k : Nat),
    RV64_Arch_Model.writeBytes mem a n v k = if a ≤ k ∧ k < a + n then v.extractLsb' (8 * (k - a)) 8 else mem k
  | 0, mem, a, v, k => by simp only [RV64_Arch_Model.writeBytes]; rw [ite_eq_right (by omega)]
  | n + 1, mem, a, v, k => by
    simp only [RV64_Arch_Model.writeBytes]
    rw [writeBytes_apply n]
    by_cases h1 : a + 1 ≤ k ∧ k < a + 1 + n
    · rw [ite_eq_left h1, ite_eq_left (by omega)]
      apply BitVec.eq_of_getLsbD_eq; intro i hi
      simp only [BitVec.getLsbD_extractLsb']
      rw [dec_t hi, dec_t (by omega : 8 * (k - (a + 1)) + i < 8 * n)]
      simp only [Bool.true_and]
      congr 1; omega
    · rw [ite_eq_right h1]
      by_cases h2 : k = a
      · subst h2
        rw [ite_eq_left (by omega)]
        simp [LIFT.Mem.write]
      · rw [ite_eq_right (by omega)]
        simp [LIFT.Mem.write, h2]

theorem wr8_view (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (a : UInt32) (v : UInt8) :
    PagesOK (wr8 pages a v) ∧
      viewMem64 (wr8 pages a v) hi = RV64_Arch_Model.writeBytes (viewMem64 pages hi) a.toNat 1 v.toBitVec := by
  refine ⟨pagesOK_wr8 _ hp _ _, funext fun y => ?_⟩
  rw [writeBytes_apply]
  have hl := a.toNat_lt
  by_cases hy : y < 2 ^ 32
  · rw [viewMem64_lo _ _ hy, byteAt_wr8 _ hp]
    by_cases h : y = a.toNat
    · subst h; rw [ite_eq_left rfl, ite_eq_left (by omega)]
      apply BitVec.eq_of_getLsbD_eq; intro i hi; simp [BitVec.getLsbD_extractLsb', hi]
    · rw [ite_eq_right h, ite_eq_right (by omega), viewMem64_lo _ _ hy]
  · rw [viewMem64_hi _ _ (by omega), ite_eq_right (by omega), viewMem64_hi _ _ (by omega)]

theorem wr16_view (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (a : UInt32) (ha : a.toNat % 2 = 0)
    (v : UInt32) :
    PagesOK (wr16 pages a v) ∧
      viewMem64 (wr16 pages a v) hi = RV64_Arch_Model.writeBytes (viewMem64 pages hi) a.toNat 2 (v.toBitVec.setWidth 16) := by
  refine ⟨pagesOK_wr16 _ hp _ _, funext fun y => ?_⟩
  rw [writeBytes_apply]
  have hl := a.toNat_lt
  by_cases hy : y < 2 ^ 32
  · rw [viewMem64_lo _ _ hy, byteAt_wr16 _ hp _ ha]
    by_cases h : a.toNat ≤ y ∧ y < a.toNat + 2
    · rw [ite_eq_left h, ite_eq_left h]
      apply BitVec.eq_of_getLsbD_eq; intro i hi
      simp only [BitVec.getLsbD_extractLsb', BitVec.getLsbD_setWidth]
      rw [dec_t (by omega : 8 * (y - a.toNat) + i < 16)]; rfl
    · rw [ite_eq_right h, ite_eq_right h, viewMem64_lo _ _ hy]
  · rw [viewMem64_hi _ _ (by omega), ite_eq_right (by omega), viewMem64_hi _ _ (by omega)]

theorem wr32_view (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (a : UInt32) (ha : a.toNat % 4 = 0)
    (v : UInt32) :
    PagesOK (wr32 pages a v) ∧
      viewMem64 (wr32 pages a v) hi = RV64_Arch_Model.writeBytes (viewMem64 pages hi) a.toNat 4 v.toBitVec := by
  refine ⟨pagesOK_wr32 _ hp _ _, funext fun y => ?_⟩
  rw [writeBytes_apply]
  have hl := a.toNat_lt
  by_cases hy : y < 2 ^ 32
  · rw [viewMem64_lo _ _ hy, byteAt_wr32 _ hp _ ha]
    by_cases h : a.toNat ≤ y ∧ y < a.toNat + 4
    · rw [ite_eq_left h, ite_eq_left h]
    · rw [ite_eq_right h, ite_eq_right h, viewMem64_lo _ _ hy]
  · rw [viewMem64_hi _ _ (by omega), ite_eq_right (by omega), viewMem64_hi _ _ (by omega)]

theorem wr64_view (pages : Pages) (hp : PagesOK pages) (hi : LIFT.Mem) (a : UInt32) (ha : a.toNat % 8 = 0)
    (v : UInt64) :
    PagesOK (wr64 pages a v) ∧
      viewMem64 (wr64 pages a v) hi = RV64_Arch_Model.writeBytes (viewMem64 pages hi) a.toNat 8 v.toBitVec := by
  refine ⟨pagesOK_wr64 _ hp _ _, funext fun y => ?_⟩
  rw [writeBytes_apply]
  have hl := a.toNat_lt
  by_cases hy : y < 2 ^ 32
  · rw [viewMem64_lo _ _ hy, byteAt_wr64 _ hp _ ha]
    by_cases h : a.toNat ≤ y ∧ y < a.toNat + 8
    · rw [ite_eq_left h, ite_eq_left h]
    · rw [ite_eq_right h, ite_eq_right h, viewMem64_lo _ _ hy]
  · rw [viewMem64_hi _ _ (by omega), ite_eq_right (by omega), viewMem64_hi _ _ (by omega)]

/-! ## The slow path's copy-back -/

theorem toUInt32_toNat64 (a : Nat) (h : a < 2 ^ 32) : a.toUInt32.toNat = a := by
  rw [Nat.toUInt32_eq, UInt32.toNat_ofNat']; exact Nat.mod_eq_of_lt h

theorem copyBack_cons (pages : Pages) (w : Nat × UInt8) (ws : List (Nat × UInt8)) :
    copyBack pages (w :: ws) = copyBack (if w.1 < 2 ^ 32 then wr8 pages w.1.toUInt32 w.2 else pages) ws := rfl

/-- **The copy-back** of `g`'s bytes at the addresses `fp`: those below 2^32 are written, the pages stay in shape. -/
theorem copyBack_map (fp : List Nat) (g : Nat → UInt8) (pages : Pages) (hp : PagesOK pages) :
    PagesOK (copyBack pages (fp.map fun x => (x, g x))) ∧
    ∀ y, byteAt (copyBack pages (fp.map fun x => (x, g x))) y =
      if y ∈ fp ∧ y < 2 ^ 32 then g y else byteAt pages y := by
  induction fp generalizing pages with
  | nil => exact ⟨hp, fun y => by simp [copyBack]⟩
  | cons x xs ih =>
    simp only [List.map_cons, copyBack_cons]
    by_cases hx : x < 2 ^ 32
    · simp only [hx, ↓reduceIte]
      obtain ⟨h1, h2⟩ := ih (wr8 pages x.toUInt32 (g x)) (pagesOK_wr8 _ hp _ _)
      refine ⟨h1, fun y => ?_⟩
      rw [h2, byteAt_wr8 _ hp, toUInt32_toNat64 _ hx]
      by_cases hyx : y = x
      · subst hyx; by_cases hm : y ∈ xs <;> simp [hm, hx]
      · simp [hyx]
    · simp only [hx, ↓reduceIte]
      obtain ⟨h1, h2⟩ := ih pages hp
      refine ⟨h1, fun y => ?_⟩
      rw [h2]
      by_cases hyx : y = x
      · subst hyx; simp [hx]
      · simp [hyx]

end LIFTRV64Sail.Fast_Arch_Proof
