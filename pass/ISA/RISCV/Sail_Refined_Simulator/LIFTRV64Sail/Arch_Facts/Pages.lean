/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, facts of `RV64_Arch_Model` alone: the runner's page table

The program runner (`Run.run`, the loop `lift_run64` runs) keeps the machine's memory in a page table of 4 KiB pages
(`Run.lean`). Proved here (namespace `LIFTRV64Sail.Run`): every page holds 4096 bytes (`PagesOK`, `pagesOfImage_ok`),
and after `setPages` the table's bytes are the written ones on `[pa, pa + n)` and the old ones elsewhere
(`setPages_spec`: a `ByteArray` get after set, `Std.HashMap` get after insert).

Sail-free: `.build-proj.sh` builds it (through `LIFTRV64Sail.Audit`); the runner's fold (`Arch_Facts/Fold.lean`) and
the bridge use it.
-/
import LIFTRV64Sail.Run

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Run

/-! ## The page table -/

/-- Every page of the table holds 4096 bytes. -/
def PagesOK (pages : Std.HashMap Nat ByteArray) : Prop :=
  ∀ (p : Nat) (pg : ByteArray), pages[p]? = some pg → pg.size = 4096

/-- A fresh page: 4096 zero bytes. -/
abbrev freshPage : ByteArray := ByteArray.mk (Array.replicate 4096 0)

/-- One byte into the page table, as `pagesOfImage` and `setPages` put it. -/
def setByte (t : Std.HashMap Nat ByteArray) (a : Nat) (b : UInt8) : Std.HashMap Nat ByteArray :=
  t.insert (a / 4096) ((t.getD (a / 4096) freshPage).set! (a % 4096) b)

theorem setPages_eq (pages : Std.HashMap Nat ByteArray) (mem : LIFT.Mem) (pa n : Nat) :
    setPages pages mem pa n =
      (List.range' 0 n).foldl (fun t i => setByte t (pa + i) (mem (pa + i)).toNat.toUInt8) pages := by
  simp [setPages, setByte]

theorem pagesOfImage_eq (img : HDLProof.Run.Image) :
    pagesOfImage img = img.segments.foldl (fun pages seg => (List.range' 0 seg.memsz).foldl
      (fun t i => setByte t (seg.addr + i) (if i < seg.bytes.size then seg.bytes.get! i else 0)) pages) {} := by
  simp [pagesOfImage, setByte]

theorem ba_size_set! (pg : ByteArray) (i : Nat) (b : UInt8) : (pg.set! i b).size = pg.size := by
  cases pg; simp [ByteArray.set!, ByteArray.size]

theorem ba_get!_set!_self (pg : ByteArray) (i : Nat) (b : UInt8) (h : i < pg.size) : (pg.set! i b).get! i = b := by
  cases pg with
  | mk bs =>
    simp only [ByteArray.set!, ByteArray.get!]
    exact Array.getElem!_set!_self bs i b h

theorem ba_get!_set!_ne (pg : ByteArray) (i j : Nat) (b : UInt8) (h : i ≠ j) : (pg.set! i b).get! j = pg.get! j := by
  cases pg with
  | mk bs =>
    simp only [ByteArray.set!, ByteArray.get!]
    exact Array.getElem!_set!_ne bs i j b h

theorem freshPage_size : freshPage.size = 4096 := by simp [ByteArray.size]

theorem freshPage_get! (i : Nat) : freshPage.get! i = 0 := by
  simp only [ByteArray.get!]
  by_cases h : i < 4096
  · simp [h]
  · simp [h]; rfl

theorem getD_size {t : Std.HashMap Nat ByteArray} (ht : PagesOK t) (p : Nat) : (t.getD p freshPage).size = 4096 := by
  rw [Std.HashMap.getD_eq_getD_getElem?]
  cases h : t[p]? with
  | none => exact freshPage_size
  | some pg => exact ht p pg h

theorem setByte_ok {t : Std.HashMap Nat ByteArray} (ht : PagesOK t) (a : Nat) (b : UInt8) : PagesOK (setByte t a b) := by
  intro p pg hp
  simp only [setByte, Std.HashMap.getElem?_insert] at hp
  split at hp
  · cases hp; rw [ba_size_set!, getD_size ht]
  · exact ht p pg hp

/-- The memory of a table, one byte. -/
theorem memOfPages_get (t : Std.HashMap Nat ByteArray) (k : Nat) :
    memOfPages t k = BitVec.ofNat 8 ((t.getD (k / 4096) freshPage).get! (k % 4096)).toNat := by
  simp only [memOfPages, Std.HashMap.get?_eq_getElem?, Std.HashMap.getD_eq_getD_getElem?]
  cases t[k / 4096]? with
  | none => simp [freshPage_get!]
  | some pg => rfl

theorem memOfPages_setByte {t : Std.HashMap Nat ByteArray} (ht : PagesOK t) (a : Nat) (b : UInt8) (k : Nat) :
    memOfPages (setByte t a b) k = if k = a then BitVec.ofNat 8 b.toNat else memOfPages t k := by
  rw [memOfPages_get, memOfPages_get]
  simp only [setByte, Std.HashMap.getD_insert]
  by_cases hp : a / 4096 = k / 4096
  · have hp' : (a / 4096 == k / 4096) = true := by simp [hp]
    simp only [hp', ite_true]
    by_cases hk : k = a
    · subst hk
      rw [ba_get!_set!_self _ _ _ (by rw [getD_size ht]; omega)]
      simp
    · have hne : a % 4096 ≠ k % 4096 := by omega
      rw [ba_get!_set!_ne _ _ _ _ hne, hp]
      simp [hk]
  · have hp' : (a / 4096 == k / 4096) = false := by simp [hp]
    have hk : k ≠ a := by intro h; subst h; exact hp rfl
    simp [hp', hk]

theorem bv8_roundtrip (x : BitVec 8) : BitVec.ofNat 8 x.toNat.toUInt8.toNat = x := by
  apply BitVec.eq_of_toNat_eq
  simp

/-- **The page table's bytes after `setPages`**: the bytes `[pa, pa + n)` of `mem`, the table's elsewhere; every page
still 4096 bytes. -/
theorem setPages_spec {pages : Std.HashMap Nat ByteArray} (hp : PagesOK pages) (mem : LIFT.Mem) (pa : Nat) :
    ∀ n, PagesOK (setPages pages mem pa n) ∧
      ∀ k, memOfPages (setPages pages mem pa n) k = if pa ≤ k ∧ k < pa + n then mem k else memOfPages pages k := by
  intro n
  induction n with
  | zero =>
    refine ⟨by simpa [setPages_eq] using hp, fun k => ?_⟩
    simp [setPages_eq]
    omega
  | succ n ih =>
    rw [setPages_eq, List.range'_1_concat, List.foldl_append, ← setPages_eq]
    simp only [List.foldl_cons, List.foldl_nil, Nat.zero_add]
    refine ⟨setByte_ok ih.1 _ _, fun k => ?_⟩
    rw [memOfPages_setByte ih.1, ih.2]
    by_cases hk : k = pa + n
    · subst hk; simp
    · simp only [hk, ite_false]
      by_cases hr : pa ≤ k ∧ k < pa + n
      · simp [hr, show pa ≤ k ∧ k < pa + (n + 1) from ⟨hr.1, by omega⟩]
      · have : ¬ (pa ≤ k ∧ k < pa + (n + 1)) := by omega
        simp [hr, this]

theorem foldl_ok (l : List Nat) (f : Nat → UInt8) (base : Nat) :
    ∀ t, PagesOK t → PagesOK (l.foldl (fun t i => setByte t (base + i) (f i)) t) := by
  induction l with
  | nil => intro t ht; exact ht
  | cons x xs ih => intro t ht; exact ih _ (setByte_ok ht _ _)

/-- **The image's page table has 4096-byte pages.** -/
theorem pagesOfImage_ok (img : HDLProof.Run.Image) : PagesOK (pagesOfImage img) := by
  rw [pagesOfImage_eq]
  rw [← Array.foldl_toList]
  generalize img.segments.toList = segs
  have h0 : PagesOK ({} : Std.HashMap Nat ByteArray) := by
    intro p pg h; simp at h
  revert h0
  generalize ({} : Std.HashMap Nat ByteArray) = t0
  induction segs generalizing t0 with
  | nil => intro h; exact h
  | cons seg segs ih =>
    intro h
    exact ih _ (foldl_ok _ _ _ _ h)

end LIFTRV64Sail.Run
