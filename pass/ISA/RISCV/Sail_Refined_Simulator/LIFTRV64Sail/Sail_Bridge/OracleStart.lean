/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the oracle's own start state

Route 1's RV32 `LIFTRV32Sail/Sail_Bridge/OracleStart.lean` at RV64. `Reset.lean` proves the start for any Sail state
whose registers are at their reset values (`RegsAtReset`) and whose RAM holds a given memory at every byte. This module
shows which state of `lift_oracle64` that is, and states the start for it:
- `initRegs_atReset`: the oracle's registers before the start sequence (`initRegs`: every register at its default)
  are at their reset values;
- `initMem_ram`: with the whole RAM filled (`fill` = `ramKiB` = 2,097,152 KiB, 2 GiB), every RAM byte of the oracle's
  start memory (`initMem`) is present and holds the byte of `Run.memOfImage`, the memory `lift_run64` starts from (the
  image's 4 KiB pages in a hash map, every other byte 0);
- `oracle_start_rel`: so the start sequence, run on `startState img ramKiB`, ends in a state related by `Rel` to
  `Run.start img tohost` (`RV64_Arch_Model.init` on the image, Sail's profile), for an image whose entry is even.

The two memories are built from the image's segments by the same loop (each segment's bytes in order, a later byte
over an earlier one); the proof follows both loops at once (`MemRel`): Sail's map holds, at every RAM byte, the page
table's byte.

The oracle as it runs by default fills only 64 KiB of RAM (`fill:64`): its start state lacks the other RAM bytes, and
`Rel` does not hold there. It is the same state on every byte it has. A run that reads only bytes it has behaves as
the run from the filled state; a run that reads another byte stops with an error in Sail's map. That last step is
tested, not proved.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Reset

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

namespace Start

/-! ## The memory: the two loaders as folds -/

/-- A segment's byte `i`, as both loaders read it: the file's byte, 0 past it (up to `memsz`). -/
def segB (seg : HDLProof.Run.Segment) (i : Nat) : UInt8 := if i < seg.bytes.size then seg.bytes.get! i else 0

/-- The zero page. -/
def zeroPage : ByteArray := ByteArray.mk (Array.replicate 4096 0)

/-- One byte into the page table, as `Run.pagesOfImage` writes it. -/
def pstep (pages : Std.HashMap Nat ByteArray) (a : Nat) (b : UInt8) : Std.HashMap Nat ByteArray :=
  pages.insert (a / 4096) ((pages.getD (a / 4096) zeroPage).set! (a % 4096) b)

/-- `Run.pagesOfImage`'s loop as a fold over the segments. -/
def pagesFold (l : List HDLProof.Run.Segment) (P : Std.HashMap Nat ByteArray) : Std.HashMap Nat ByteArray :=
  l.foldl (fun P seg => (List.range seg.memsz).foldl (fun P i => pstep P (seg.addr + i) (segB seg i)) P) P

/-- The segment loop of the oracle's `initMemAt` as a fold over the segments. -/
def memFold (l : List HDLProof.Run.Segment) (M : Std.ExtHashMap Nat (BitVec 8)) : Std.ExtHashMap Nat (BitVec 8) :=
  l.foldl (fun M seg => (List.range seg.memsz).foldl
    (fun M i => M.insert (seg.addr + i) (BitVec.ofNat 8 (segB seg i).toNat)) M) M

/-- The RAM fill of the oracle's `initMemAt`: `F` KiB of zeros from `base`. -/
def fillMem (base F : Nat) : Std.ExtHashMap Nat (BitVec 8) :=
  (List.range (F * 1024)).foldl (fun m i => m.insert (base + i) 0) ∅

theorem pagesOfImage_eq (img : HDLProof.Run.Image) :
    LIFTRV64Sail.Run.pagesOfImage img = pagesFold img.segments.toList ∅ := by
  simp only [LIFTRV64Sail.Run.pagesOfImage, Id.run, Std.Legacy.Range.forIn_eq_forIn_range', Std.Legacy.Range.size,
    Nat.sub_zero, Nat.add_sub_cancel, Nat.div_one, List.range'_eq_map_range, List.forIn_map, Nat.zero_add,
    List.forIn_pure_yield_eq_foldl, bind_pure, pure_bind, Array.forIn_pure_yield_eq_foldl, List.map_id', pagesFold,
    ← Array.foldl_toList]
  rfl

theorem initMemAt_eq (base : Nat) (img : HDLProof.Run.Image) (F : Nat) :
    LIFTRV64Sail.Sail_Oracle.initMemAt base img F = memFold img.segments.toList (fillMem base F) := by
  simp only [LIFTRV64Sail.Sail_Oracle.initMemAt, Id.run, Std.Legacy.Range.forIn_eq_forIn_range',
    Std.Legacy.Range.size, Nat.sub_zero, Nat.add_sub_cancel, Nat.div_one, List.range'_eq_map_range, List.forIn_map,
    Nat.zero_add, List.forIn_pure_yield_eq_foldl, bind_pure, pure_bind, Array.forIn_pure_yield_eq_foldl,
    List.map_id', memFold, fillMem, ← Array.foldl_toList]
  rfl

/-! ## The memory: the page table's bytes -/

/-- Every page of the table has 4096 bytes. -/
def PagesOK (pages : Std.HashMap Nat ByteArray) : Prop :=
  ∀ (p : Nat) (pg : ByteArray), pages[p]? = some pg → pg.size = 4096

theorem zeroPage_size : zeroPage.size = 4096 := by
  simp [zeroPage, ByteArray.size]

theorem getD_size {pages : Std.HashMap Nat ByteArray} (h : PagesOK pages) (p : Nat) :
    (pages.getD p zeroPage).size = 4096 := by
  unfold PagesOK at h
  rw [Std.HashMap.getD_eq_getD_getElem?]
  cases hp : pages[p]? with
  | some pg => exact h p pg hp
  | none => exact zeroPage_size

theorem pstep_ok {pages : Std.HashMap Nat ByteArray} (h : PagesOK pages) (a : Nat) (b : UInt8) :
    PagesOK (pstep pages a b) := by
  unfold PagesOK at h ⊢
  intro p pg hp
  unfold pstep at hp
  rw [Std.HashMap.getElem?_insert] at hp
  split at hp
  · cases hp
    rw [ByteArray.size_set!]
    exact getD_size h _
  · exact h p pg hp

theorem get!_set! (pg : ByteArray) (i j : Nat) (b : UInt8) (hi : i < pg.size) :
    (pg.set! i b).get! j = if i = j then b else pg.get! j := by
  cases pg with
  | mk d =>
    show (d.set! i b)[j]! = if i = j then b else d[j]!
    split
    · rename_i hij
      subst hij
      exact Array.getElem!_set!_self d i b hi
    · rename_i hij
      exact Array.getElem!_set!_ne d i j b hij

theorem zeroPage_get! (j : Nat) (hj : j < 4096) : zeroPage.get! j = 0 := by
  show (Array.replicate 4096 (0 : UInt8))[j]! = 0
  rw [getElem!_pos _ _ (by simpa using hj)]
  simp

/-- A byte into the page table, read back: the byte at its address, the table's byte elsewhere. -/
theorem memOfPages_pstep {pages : Std.HashMap Nat ByteArray} (h : PagesOK pages) (a : Nat) (b : UInt8) (k : Nat) :
    LIFTRV64Sail.Run.memOfPages (pstep pages a b) k =
      if k = a then BitVec.ofNat 8 b.toNat else LIFTRV64Sail.Run.memOfPages pages k := by
  unfold LIFTRV64Sail.Run.memOfPages pstep
  simp only [Std.HashMap.get?_eq_getElem?, Std.HashMap.getElem?_insert]
  by_cases hp : a / 4096 = k / 4096
  · have hb : (a / 4096 == k / 4096) = true := by simp [hp]
    simp only [hb, ite_true]
    rw [get!_set! _ _ _ _ (by rw [getD_size h]; omega)]
    by_cases hk : k = a
    · subst hk
      simp
    · have hm : a % 4096 ≠ k % 4096 := by omega
      simp only [hm, ite_false, hk, Std.HashMap.getD_eq_getD_getElem?, hp]
      cases pages[k / 4096]? with
      | some pg => rfl
      | none =>
        simp only [Option.getD_none]
        rw [zeroPage_get! _ (by omega)]
        rfl
  · have hb : (a / 4096 == k / 4096) = false := by simp [hp]
    have hk : k ≠ a := fun e => hp (e ▸ rfl)
    simp only [hb, Bool.false_eq_true, ite_false, hk]

/-- The page table and Sail's map agree on RAM: every RAM byte is in Sail's map, with the table's value. -/
def MemRel (P : Std.HashMap Nat ByteArray) (M : Std.ExtHashMap Nat (BitVec 8)) : Prop :=
  PagesOK P ∧ ∀ k, inRAM k → M.get? k = some (LIFTRV64Sail.Run.memOfPages P k)

theorem MemRel.step {P : Std.HashMap Nat ByteArray} {M : Std.ExtHashMap Nat (BitVec 8)} (h : MemRel P M)
    (a : Nat) (b : UInt8) : MemRel (pstep P a b) (M.insert a (BitVec.ofNat 8 b.toNat)) := by
  refine ⟨pstep_ok h.1 a b, fun k hk => ?_⟩
  rw [memOfPages_pstep h.1]
  simp only [Std.ExtHashMap.get?_eq_getElem?, Std.ExtHashMap.getElem?_insert]
  by_cases hka : k = a
  · subst hka
    simp
  · have hb : (a == k) = false := by simp [Ne.symm hka]
    simp only [hb, Bool.false_eq_true, ite_false, hka]
    have := h.2 k hk
    simpa [Std.ExtHashMap.get?_eq_getElem?] using this

theorem MemRel.seg (seg : HDLProof.Run.Segment) : ∀ (l : List Nat) (P : Std.HashMap Nat ByteArray)
    (M : Std.ExtHashMap Nat (BitVec 8)), MemRel P M →
    MemRel (l.foldl (fun P i => pstep P (seg.addr + i) (segB seg i)) P)
      (l.foldl (fun M i => M.insert (seg.addr + i) (BitVec.ofNat 8 (segB seg i).toNat)) M)
  | [], _, _, h => h
  | _ :: l, _, _, h => MemRel.seg seg l _ _ (h.step _ _)

theorem MemRel.segs : ∀ (l : List HDLProof.Run.Segment) (P : Std.HashMap Nat ByteArray)
    (M : Std.ExtHashMap Nat (BitVec 8)), MemRel P M → MemRel (pagesFold l P) (memFold l M)
  | [], _, _, h => h
  | seg :: l, P, M, h => by
    simp only [pagesFold, memFold, List.foldl_cons] at *
    exact MemRel.segs l _ _ (MemRel.seg seg _ P M h)

theorem ite_eq_left_of {α : Sort _} {c : Prop} [Decidable c] {x y : α} (h : c) : (if c then x else y) = x := by
  simp [h]

theorem ite_eq_right_of {α : Sort _} {c : Prop} [Decidable c] {x y : α} (h : ¬c) : (if c then x else y) = y := by
  simp [h]

/-- Inserting `v i` at `a + i` for `i < n`, read back at `k`. -/
theorem foldl_insert_range (a : Nat) (v : Nat → BitVec 8) (m : Std.ExtHashMap Nat (BitVec 8)) (k : Nat) :
    ∀ n, ((List.range n).foldl (fun m i => m.insert (a + i) (v i)) m).get? k =
      if a ≤ k ∧ k < a + n then some (v (k - a)) else m.get? k
  | 0 => by
    simp only [List.range_zero, List.foldl_nil]
    rw [ite_eq_right_of (by omega)]
  | n + 1 => by
    rw [List.range_succ, List.foldl_append]
    simp only [List.foldl_cons, List.foldl_nil, Std.ExtHashMap.get?_eq_getElem?, Std.ExtHashMap.getElem?_insert]
    have ih := foldl_insert_range a v m k n
    simp only [Std.ExtHashMap.get?_eq_getElem?] at ih
    by_cases hk : a + n = k
    · subst hk
      simp only [beq_self_eq_true, ite_true]
      rw [ite_eq_left_of (by omega), Nat.add_sub_cancel_left]
    · have : (a + n == k) = false := by simp [hk]
      simp only [this, Bool.false_eq_true, ite_false, ih]
      by_cases hc : a ≤ k ∧ k < a + n
      · rw [ite_eq_left_of hc, ite_eq_left_of (by omega)]
      · rw [ite_eq_right_of hc, ite_eq_right_of (by omega)]

end Start

open Start

/-- The number of KiB of RAM in this configuration (2 GiB): `lift_oracle64 fill:2097152` makes every RAM byte
present. -/
def ramKiB : Nat := 2097152

/-- At the start: the empty page table and the whole RAM filled with zeros. -/
theorem Start.MemRel.fill : MemRel ∅ (fillMem 0x80000000 ramKiB) := by
  refine ⟨by unfold PagesOK; intro p pg hp; simp at hp, fun k hk => ?_⟩
  unfold fillMem
  rw [foldl_insert_range 0x80000000 (fun _ => 0)]
  have hk' := hk
  simp only [inRAM, RV64_Arch_Model.plat_ram_base, RV64_Arch_Model.plat_ram_size] at hk'
  rw [ite_eq_left_of (by unfold ramKiB; omega)]
  simp [LIFTRV64Sail.Run.memOfPages]

/-- **The oracle's memory with the whole RAM filled**: every RAM byte of the oracle's start memory is present and
holds the byte of `Run.memOfImage`, the memory `lift_run64` starts from. -/
theorem initMem_ram (img : HDLProof.Run.Image) (k : Nat) (hk : inRAM k) :
    (LIFTRV64Sail.Sail_Oracle.initMem img ramKiB).get? k = some (LIFTRV64Sail.Run.memOfImage img k) := by
  have h := MemRel.segs img.segments.toList ∅ _ MemRel.fill
  rw [← pagesOfImage_eq, ← initMemAt_eq] at h
  exact h.2 k hk

/-! ## The registers -/

set_option maxRecDepth 100000 in
set_option maxHeartbeats 10000000 in
/-- **The oracle's registers** before the start sequence, with the fill from any `base` (`initRegs`, every register
at its default), are at their reset values. One lookup through `initRegs`'s 168 inserts per register `resetVal`
names. -/
theorem initRegs_atReset_at (base : Nat) (img : HDLProof.Run.Image) (F : Nat) :
    RegsAtReset (LIFTRV64Sail.Sail_Oracle.startStateAt base img F) := by
  intro r hr
  cases r <;> simp only [resetVal, ne_eq, not_true_eq_false] at hr ⊢ <;>
    simp only [LIFTRV64Sail.Sail_Oracle.startStateAt, LIFTRV64Sail.Sail_Oracle.initRegs,
      Std.ExtDHashMap.get?_insert, reduceCtorEq, beq_iff_eq, dite_false, dite_true,
      Std.ExtDHashMap.get?_insert_self] <;> rfl

/-- **The oracle's registers** before the start sequence (`initRegs`, every register at its default) are at their
reset values. -/
theorem initRegs_atReset (img : HDLProof.Run.Image) (F : Nat) :
    RegsAtReset (LIFTRV64Sail.Sail_Oracle.startState img F) :=
  initRegs_atReset_at 0x80000000 img F

/-! ## The start -/

/-- **The oracle's start, related to `lift_run64`'s.** Sail's start sequence, run on the oracle's start state with the
whole RAM filled (`startState img ramKiB`), succeeds and ends in a state related by `Rel` to `Run.start img tohost`
(`RV64_Arch_Model.init` on the image's memory, Sail's profile), when the image's entry is even. -/
theorem oracle_start_rel (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) :
    ∃ s1, LIFTRV64Sail.Sail_Oracle.startSeq img.entry tohost (LIFTRV64Sail.Sail_Oracle.startState img ramKiB) =
        .ok () s1 ∧ Rel (LIFTRV64Sail.Run.start img tohost) s1 := by
  obtain ⟨s1, h1, h2, -⟩ := startSeq_rel img.entry tohost (LIFTRV64Sail.Run.memOfImage img) _
    (initRegs_atReset img ramKiB) (fun k hk => initMem_ram img k hk) heven
  exact ⟨s1, h1, h2⟩

end LIFTRV64Sail.Sail_Bridge
