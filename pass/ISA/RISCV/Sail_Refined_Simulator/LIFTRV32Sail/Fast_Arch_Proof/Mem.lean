/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: the pages

Reads and writes of `Fast_Engine`'s pages against `viewMem`, the memory `RV32_Arch_Model` sees. `PagesOK` says
every page is empty or full (4096 bytes) and the page table covers the 32-bit space. A byte write
(`wr8`) is `LIFT.Mem.write` on the view.
-/
import LIFTRV32Sail.Fast_Engine.Mem
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine

theorem two32_le_numBits : 2 ^ 32 ≤ 2 ^ System.Platform.numBits := by
  cases System.Platform.numBits_eq <;> simp [*]

theorem lt_usize_iff {α} (a : Array α) (i : USize) (h : a.size < 2 ^ 32) : i < a.usize ↔ i.toNat < a.size := by
  rw [USize.lt_iff_toNat_lt]
  simp only [Array.usize, Nat.toUSize_eq, USize.toNat_ofNat']
  rw [Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le h two32_le_numBits)]

theorem lt_busize_iff (a : ByteArray) (i : USize) (h : a.size < 2 ^ 32) : i < a.usize ↔ i.toNat < a.size := by
  rw [USize.lt_iff_toNat_lt]
  simp only [ByteArray.usize, Nat.toUSize_eq, USize.toNat_ofNat']
  rw [Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le h two32_le_numBits)]

theorem idx_toNat (a : UInt32) : (a >>> 12).toUSize.toNat = a.toNat / 4096 := by
  rw [UInt32.toNat_toUSize, UInt32.toNat_shiftRight]; simp [Nat.shiftRight_eq_div_pow]

theorem off_toNat (a : UInt32) : (a &&& 0xFFF).toUSize.toNat = a.toNat % 4096 := by
  rw [UInt32.toNat_toUSize, UInt32.toNat_and]
  have : (0xFFF : UInt32).toNat = 2 ^ 12 - 1 := rfl
  rw [this, Nat.and_two_pow_sub_one_eq_mod]

/-- Every page empty or full, and the right number of pages. -/
def PagesOK (pages : Pages) : Prop :=
  pages.size = nPages ∧ ∀ i (h : i < pages.size), pages[i].size = 0 ∨ pages[i].size = 4096

theorem pget_eq (p : ByteArray) (o : USize) (h : p.size < 2 ^ 32) :
    pget p o = if h : o.toNat < p.size then p[o.toNat] else 0 := by
  unfold pget
  by_cases ho : o.toNat < p.size
  · have : o < p.usize := (lt_busize_iff p o h).mpr ho
    simp only [this, ho, ↓reduceDIte]; rfl
  · have : ¬ o < p.usize := fun hh => ho ((lt_busize_iff p o h).mp hh)
    simp only [this, ho, ↓reduceDIte]

theorem rd8_eq (pages : Pages) (hp : PagesOK pages) (a : UInt32) :
    rd8 pages a = byteAt pages a.toNat := by
  have ha := a.toNat_lt
  have hi : (a >>> 12).toUSize < pages.usize := by
    rw [lt_usize_iff _ _ (by rw [hp.1]; decide), idx_toNat, hp.1]; unfold nPages; omega
  have hi' : a.toNat / 4096 < pages.size := by rw [hp.1]; unfold nPages; omega
  unfold rd8 byteAt
  simp only [hi, hi', ↓reduceDIte]
  have hs : pages[a.toNat / 4096].size < 2 ^ 32 := by
    rcases hp.2 _ hi' with h | h <;> rw [h] <;> decide
  simp only [Array.uget, idx_toNat]
  rw [pget_eq _ _ (by simpa using hs), off_toNat]


/-- A page as the fast path writes it: itself when full, else zeros. -/
def fixPage (p : ByteArray) : ByteArray := if p.size == 4096 then p else zeroPage

/-- Byte `j` of a page, 0 past its end. -/
def bget (p : ByteArray) (j : Nat) : UInt8 := if h : j < p.size then p[j] else 0

theorem zeroPage_size : zeroPage.size = 4096 := by simp [zeroPage, ByteArray.size]

theorem fixPage_size (p : ByteArray) : (fixPage p).size = 4096 := by
  unfold fixPage; split <;> rename_i h
  · exact Nat.eq_of_beq_eq_true h
  · exact zeroPage_size

theorem bget_fixPage (p : ByteArray) (hp : p.size = 0 ∨ p.size = 4096) (j : Nat) :
    bget (fixPage p) j = bget p j := by
  rcases hp with hp | hp
  · have : fixPage p = zeroPage := by simp [fixPage, hp]
    rw [this]; unfold bget; simp only [hp, Nat.not_lt_zero, ↓reduceDIte]
    split
    · simp [zeroPage, ByteArray.getElem_eq_getElem_data]
    · rfl
  · have : fixPage p = p := by simp [fixPage, hp]
    rw [this]

theorem modPage_eq (pages : Pages) (i : USize) (f : ByteArray → ByteArray) (hs : pages.size < 2 ^ 32)
    (hi : i.toNat < pages.size) :
    modPage pages i f = pages.set i.toNat (f (fixPage pages[i.toNat])) hi := by
  unfold modPage
  have h1 : i < pages.usize := (lt_usize_iff _ _ hs).mpr hi
  rw [dite_eq_left_of_eq_true (eq_true h1)]
  have h2 : i < (pages.uset i ByteArray.empty (ar_lt h1)).usize := by
    rw [lt_usize_iff _ _ (by rw [Array.size_uset]; exact hs), Array.size_uset]; exact hi
  simp only
  rw [dite_eq_left_of_eq_true (eq_true h2)]
  simp only [Array.uset_eq_set, Array.set_set, Array.uget]
  rfl

theorem byteAt_eq (pages : Pages) (y : Nat) :
    byteAt pages y = bget (if h : y / 4096 < pages.size then pages[y / 4096] else .empty) (y % 4096) := by
  unfold byteAt bget
  split
  · rfl
  · have : ByteArray.empty.size = 0 := rfl
    rw [dite_eq_right_of_eq_false (eq_false (by rw [this]; omega))]

theorem byteAt_set (pages : Pages) (k : Nat) (q : ByteArray) (hk : k < pages.size) (y : Nat) :
    byteAt (pages.set k q hk) y = if y / 4096 = k then bget q (y % 4096) else byteAt pages y := by
  rw [byteAt_eq, byteAt_eq]
  by_cases hy : y / 4096 = k
  · subst hy
    have h1 : y / 4096 < (pages.set (y / 4096) q hk).size := by rw [Array.size_set]; exact hk
    rw [dite_eq_left_of_eq_true (eq_true h1), Array.getElem_set_self]
    split
    · rfl
    · exact absurd rfl ‹_›
  · simp only [hy, ↓reduceIte]
    by_cases h3 : y / 4096 < pages.size
    · have h1 : y / 4096 < (pages.set k q hk).size := by rw [Array.size_set]; exact h3
      rw [dite_eq_left_of_eq_true (eq_true h1), dite_eq_left_of_eq_true (eq_true h3), Array.getElem_set_ne _ _ (Ne.symm hy)]
    · have h1 : ¬ y / 4096 < (pages.set k q hk).size := by rw [Array.size_set]; exact h3
      rw [dite_eq_right_of_eq_false (eq_false h1), dite_eq_right_of_eq_false (eq_false h3)]

theorem bset_size (p : ByteArray) (i : Nat) (v : UInt8) (h : i < p.size) : (p.set i v h).size = p.size := by
  cases p; simp [ByteArray.set, ByteArray.size]

theorem bset_getElem (p : ByteArray) (i : Nat) (v : UInt8) (h : i < p.size) (j : Nat) (hj : j < (p.set i v h).size)
    (hj' : j < p.size) : (p.set i v h)[j] = if i = j then v else p[j] := by
  cases p
  simp only [ByteArray.set, ByteArray.getElem_eq_getElem_data]
  rw [Array.getElem_set]

theorem bget_set (p : ByteArray) (i : Nat) (v : UInt8) (h : i < p.size) (j : Nat) :
    bget (p.set i v h) j = if i = j then v else bget p j := by
  unfold bget
  by_cases hj : j < p.size
  · have hj' : j < (p.set i v h).size := by rw [bset_size]; exact hj
    rw [dite_eq_left_of_eq_true (eq_true hj'), dite_eq_left_of_eq_true (eq_true hj), bset_getElem _ _ _ _ _ hj' hj]
  · have hj' : ¬ j < (p.set i v h).size := by rw [bset_size]; exact hj
    have : i ≠ j := by intro e; subst e; exact hj h
    rw [dite_eq_right_of_eq_false (eq_false hj'), dite_eq_right_of_eq_false (eq_false hj)]
    simp [this]

theorem pset_size (p : ByteArray) (o : USize) (v : UInt8) : (pset p o v).size = p.size := by
  unfold pset; split
  · cases p; simp [ByteArray.uset, ByteArray.size]
  · rfl

theorem bget_pset (p : ByteArray) (o : USize) (v : UInt8) (h : p.size < 2 ^ 32) (j : Nat) :
    bget (pset p o v) j = if o.toNat = j ∧ j < p.size then v else bget p j := by
  unfold pset
  by_cases ho : o.toNat < p.size
  · have : o < p.usize := (lt_busize_iff p o h).mpr ho
    rw [dite_eq_left_of_eq_true (eq_true this)]
    have e : p.uset o v (ar_lt this |> fun _ => ba_lt this) = p.set o.toNat v ho := by cases p; rfl
    rw [e, bget_set]
    by_cases hoj : o.toNat = j
    · subst hoj; simp [ho]
    · simp [hoj]
  · have : ¬ o < p.usize := fun hh => ho ((lt_busize_iff p o h).mp hh)
    rw [dite_eq_right_of_eq_false (eq_false this)]
    by_cases hoj : o.toNat = j
    · subst hoj; simp [ho]
    · simp [hoj]


theorem pagesOK_set (pages : Pages) (hp : PagesOK pages) (k : Nat) (q : ByteArray) (hk : k < pages.size)
    (hq : q.size = 4096) : PagesOK (pages.set k q hk) := by
  refine ⟨by rw [Array.size_set]; exact hp.1, fun i hi => ?_⟩
  rw [Array.getElem_set]
  split
  · exact .inr hq
  · exact hp.2 i (by rw [Array.size_set] at hi; exact hi)

theorem pages_size_lt (pages : Pages) (hp : PagesOK pages) : pages.size < 2 ^ 32 := by
  rw [hp.1]; decide

theorem idx_lt (pages : Pages) (hp : PagesOK pages) (a : UInt32) : (a >>> 12).toUSize.toNat < pages.size := by
  rw [idx_toNat, hp.1]; have := a.toNat_lt; unfold nPages; omega

theorem byteAt_wr8 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (v : UInt8) (y : Nat) :
    byteAt (wr8 pages a v) y = if y = a.toNat then v else byteAt pages y := by
  unfold wr8
  rw [modPage_eq _ _ _ (pages_size_lt _ hp) (idx_lt _ hp a), byteAt_set]
  generalize hq : pages[(a >>> 12).toUSize.toNat]'(idx_lt _ hp a) = p
  have hpok : p.size = 0 ∨ p.size = 4096 := hq ▸ hp.2 _ _
  have hfix := fixPage_size p
  rw [bget_pset _ _ _ (by rw [hfix]; decide), hfix, off_toNat, bget_fixPage _ hpok]
  have ha := a.toNat_lt
  have hk := idx_toNat a
  by_cases hy : y = a.toNat
  · subst hy
    have h4 : a.toNat % 4096 < 4096 := Nat.mod_lt _ (by decide)
    simp only [hk, h4, and_self, ↓reduceIte]
  · simp only [hy, ↓reduceIte]
    split
    · rename_i hyk
      have : ¬ (a.toNat % 4096 = y % 4096 ∧ y % 4096 < 4096) := by omega
      simp only [this, ↓reduceIte]
      rw [byteAt_eq]
      have hk' : y / 4096 < pages.size := by rw [hyk]; exact idx_lt _ hp a
      rw [dite_eq_left_of_eq_true (eq_true hk')]
      subst hq
      simp only [hyk]
    · rfl

theorem pagesOK_wr8 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (v : UInt8) : PagesOK (wr8 pages a v) := by
  unfold wr8
  rw [modPage_eq _ _ _ (pages_size_lt _ hp) (idx_lt _ hp a)]
  exact pagesOK_set _ hp _ _ _ (by rw [pset_size, fixPage_size])

theorem viewMem_wr8 (pages : Pages) (hp : PagesOK pages) (a : UInt32) (v : UInt8) :
    viewMem (wr8 pages a v) = (viewMem pages).write a.toNat v.toBitVec := by
  funext y
  unfold viewMem LIFT.Mem.write
  rw [byteAt_wr8 _ hp]
  have := a.toNat_lt
  by_cases hy : y = a.toNat
  · subst hy; simp [this]
  · simp [hy]

end LIFTRV32Sail.Fast_Arch_Proof
