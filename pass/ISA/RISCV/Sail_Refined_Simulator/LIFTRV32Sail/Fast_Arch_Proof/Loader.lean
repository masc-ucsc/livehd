/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: the loader

`Fast_Engine.pagesOf` (`Fast_Engine/Log.lean`) writes a program image into `Fast_Engine`'s pages, one byte at a time
(`writeBytesFrom`, `wr8`). This module proves, for every image:
- `pagesOf_ok`: the pages are well formed (`PagesOK`): every page is empty or 4,096 bytes long;
- `viewMem_pagesOf`: their view is `imageMem img`, the image's memory.

`imageMem img` is the memory a program image describes, as `RV32_Arch_Model` sees it. At an address `k`
below 2^32 it is the byte of the last segment that covers `k` (`imageByte?`), or 0 where no
segment covers `k`. A segment covers `[addr, addr + memsz)`; its bytes past the file's bytes are 0
(BSS). At and above 2^32 it is 0, as in every view of `Fast_Engine`'s pages.

So the start theorems need no assumption on the pages:
- `Fast_Engine.load_inv`: `Fast_Engine`'s loaded state has `Fast_Engine`'s invariant;
- `Fast_Engine.view_load`: its view is `RV32_Arch_Model.init` on `imageMem img`;
- `Fast_Engine.run_load`: `Fast_Engine.run` from the loaded state is `RV32_Arch_Model`'s driver loop from there
  (M2.3's `run_init` with `PagesOK` discharged).

Kernel-only, gated in `LIFTRV32Sail/Audit.lean`.
-/
import LIFTRV32Sail.Fast_Arch_Proof.ArchFast
import LIFTRV32Sail.Fast_Engine.Log
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine

/-! ## The image's memory -/

/-- Byte `i` of a segment: its `i`-th file byte, or 0 past the file's bytes (BSS). -/
def segByte (seg : HDLProof.Run.Segment) (i : Nat) : UInt8 :=
  if h : i < seg.bytes.size then seg.bytes[i] else 0

/-- The segment covers address `k`: `addr ≤ k < addr + memsz`. -/
def covers (seg : HDLProof.Run.Segment) (k : Nat) : Prop := seg.addr ≤ k ∧ k < seg.addr + seg.memsz

instance (seg : HDLProof.Run.Segment) (k : Nat) : Decidable (covers seg k) :=
  inferInstanceAs (Decidable (_ ∧ _))

/-- One segment's say on address `k`, after the earlier segments said `acc`: its byte when it
covers `k`, else `acc`. -/
def segStep (k : Nat) (acc : Option UInt8) (seg : HDLProof.Run.Segment) : Option UInt8 :=
  if covers seg k then some (segByte seg (k - seg.addr)) else acc

/-- The byte a program image puts at address `k`: that of the last segment covering `k`, in the
image's order; `none` when no segment covers `k`. -/
def imageByte? (img : HDLProof.Run.Image) (k : Nat) : Option UInt8 :=
  img.segments.foldl (segStep k) none

/-- The memory of a program image, as `RV32_Arch_Model` sees it: below 2^32, the image's byte, or 0 where
no segment covers the address; 0 at and above 2^32. -/
def imageMem (img : HDLProof.Run.Image) : LIFT.Mem :=
  fun k => if k < 2 ^ 32 then ((imageByte? img k).getD 0).toBitVec else 0

/-- The last segment wins: a fold from `acc` is the fold from `none`, or `acc` when no segment
of the list covers `k`. -/
theorem foldl_segStep (k : Nat) : ∀ (l : List HDLProof.Run.Segment) (acc : Option UInt8),
    l.foldl (segStep k) acc = match l.foldl (segStep k) none with
      | some b => some b
      | none => acc
  | [], acc => rfl
  | seg :: l, acc => by
    simp only [List.foldl_cons]
    rw [foldl_segStep k l (segStep k acc seg), foldl_segStep k l (segStep k none seg)]
    cases l.foldl (segStep k) none with
    | some b => rfl
    | none => by_cases hc : covers seg k <;> simp [segStep, hc]

/-! ## The memory written byte by byte -/

/-- `RV32_Arch_Model`'s memory after writing `f i` at `a + i` for each offset `i` of `l` in turn; offsets at
or above 2^32 are dropped (what `writeBytesFrom` does on the pages). -/
def memWrites (a : Nat) (f : Nat → UInt8) (l : List Nat) (m : LIFT.Mem) : LIFT.Mem :=
  l.foldl (fun m i => if a + i < 2 ^ 32 then m.write (a + i) (f i).toBitVec else m) m

theorem memWrites_append (a : Nat) (f : Nat → UInt8) (l₁ l₂ : List Nat) (m : LIFT.Mem) :
    memWrites a f (l₁ ++ l₂) m = memWrites a f l₂ (memWrites a f l₁ m) := by
  simp [memWrites, List.foldl_append]

/-- A write, read back at one address. -/
theorem write_apply (m : LIFT.Mem) (a k : Nat) (b : BitVec 8) :
    m.write a b k = if k = a then b else m k := rfl

theorem ite_t {α : Sort _} {c : Prop} [Decidable c] {x y : α} (h : c) : (if c then x else y) = x := by
  simp [h]

theorem ite_f {α : Sort _} {c : Prop} [Decidable c] {x y : α} (h : ¬c) : (if c then x else y) = y := by
  simp [h]

/-- Writing offsets `0 .. len - 1`: the byte at `k` is `f (k - a)` when `a ≤ k < a + len` and
`k < 2^32`, and unchanged otherwise. -/
theorem memWrites_range (a : Nat) (f : Nat → UInt8) (m : LIFT.Mem) (k : Nat) : ∀ len : Nat,
    memWrites a f (List.range len) m k =
      if a ≤ k ∧ k < a + len ∧ k < 2 ^ 32 then (f (k - a)).toBitVec else m k
  | 0 => by
    simp only [List.range_zero, memWrites, List.foldl_nil]
    rw [ite_f (by omega)]
  | len + 1 => by
    rw [List.range_succ, memWrites_append]
    have ih := memWrites_range a f m k len
    show (if a + len < 2 ^ 32 then (memWrites a f (List.range len) m).write (a + len) (f len).toBitVec
      else memWrites a f (List.range len) m) k = _
    by_cases hlt : a + len < 2 ^ 32
    · rw [ite_t hlt, write_apply]
      by_cases hk : k = a + len
      · rw [ite_t hk, ite_t (by omega)]
        subst hk
        rw [Nat.add_sub_cancel_left]
      · rw [ite_f hk, ih]
        by_cases hc : a ≤ k ∧ k < a + len ∧ k < 2 ^ 32
        · rw [ite_t hc, ite_t (by omega)]
        · rw [ite_f hc, ite_f (by omega)]
    · rw [ite_f hlt, ih]
      by_cases hc : a ≤ k ∧ k < a + len ∧ k < 2 ^ 32
      · rw [ite_t hc, ite_t (by omega)]
      · rw [ite_f hc, ite_f (by omega)]

/-- The segments of an image written one after the other, on `RV32_Arch_Model`'s memory. -/
def segsWrite (l : List HDLProof.Run.Segment) (m : LIFT.Mem) : LIFT.Mem :=
  l.foldl (fun m seg => memWrites seg.addr (segByte seg) (List.range seg.memsz) m) m

/-- After the segments, the byte at `k < 2^32` is the last covering segment's, else unchanged. -/
theorem segsWrite_apply (k : Nat) (hk : k < 2 ^ 32) : ∀ (l : List HDLProof.Run.Segment) (m : LIFT.Mem),
    segsWrite l m k = match l.foldl (segStep k) none with
      | some b => b.toBitVec
      | none => m k
  | [], m => rfl
  | seg :: l, m => by
    simp only [segsWrite, List.foldl_cons] at *
    have ih := segsWrite_apply k hk l (memWrites seg.addr (segByte seg) (List.range seg.memsz) m)
    simp only [segsWrite] at ih
    rw [ih, foldl_segStep k l (segStep k none seg)]
    cases l.foldl (segStep k) none with
    | some b => rfl
    | none =>
      simp only [memWrites_range, segStep]
      by_cases hc : covers seg k
      · rw [ite_t hc, ite_t ⟨hc.1, hc.2, hk⟩]
      · rw [ite_f hc, ite_f (fun h => hc ⟨h.1, h.2.1⟩)]

/-! ## The pages -/

theorem toUInt32_toNat_of_lt (n : Nat) (h : n < 2 ^ 32) : n.toUInt32.toNat = n := by
  rw [Nat.toUInt32, UInt32.toNat_ofNat', Nat.mod_eq_of_lt h]

/-- A `for` loop in `Id` whose body yields in both branches of an `if` is a fold. -/
theorem forIn_ite {β : Type} (l : List Nat) (b : β) (c : Nat → Prop) [DecidablePred c] (f : Nat → β → β) :
    forIn (m := Id) l b (fun i y => if c i then pure (ForInStep.yield (f i y)) else pure (ForInStep.yield y)) =
      pure (l.foldl (fun y i => if c i then f i y else y) b) := by
  induction l generalizing b with
  | nil => rfl
  | cons i l ih => by_cases h : c i <;> simp [List.forIn_cons, h, ih]

/-- `writeBytesFrom` as a fold over the offsets. -/
theorem writeBytesFrom_eq (pages : Pages) (a : Nat) (bs : ByteArray) (len : Nat) :
    writeBytesFrom pages a bs len = (List.range len).foldl (fun p i =>
      if a + i < 2 ^ 32 then wr8 p (a + i).toUInt32 (if h : i < bs.size then bs[i] else 0) else p) pages := by
  simp only [writeBytesFrom, Id.run, Std.Legacy.Range.forIn_eq_forIn_range', Std.Legacy.Range.size,
    Nat.sub_zero, Nat.add_sub_cancel, Nat.div_one, List.range'_eq_map_range, List.forIn_map, Nat.zero_add]
  rw [forIn_ite (List.range len) pages (fun i => a + i < 2 ^ 32)]
  rfl

/-- Byte writes keep the pages well formed, and are writes on the view. -/
theorem fold_wr8 (a : Nat) (f : Nat → UInt8) : ∀ (l : List Nat) (pages : Pages), PagesOK pages →
    PagesOK (l.foldl (fun p i => if a + i < 2 ^ 32 then wr8 p (a + i).toUInt32 (f i) else p) pages) ∧
      viewMem (l.foldl (fun p i => if a + i < 2 ^ 32 then wr8 p (a + i).toUInt32 (f i) else p) pages) =
        memWrites a f l (viewMem pages)
  | [], pages, hp => ⟨hp, rfl⟩
  | i :: l, pages, hp => by
    simp only [List.foldl_cons, memWrites]
    split
    · rename_i hlt
      have h1 := pagesOK_wr8 pages hp (a + i).toUInt32 (f i)
      have h2 := viewMem_wr8 pages hp (a + i).toUInt32 (f i)
      rw [toUInt32_toNat_of_lt _ hlt] at h2
      obtain ⟨ok, v⟩ := fold_wr8 a f l _ h1
      exact ⟨ok, by rw [v, h2]; rfl⟩
    · exact fold_wr8 a f l pages hp

/-- `pagesOf` as a fold over the segments. -/
theorem pagesOf_eq (img : HDLProof.Run.Image) :
    pagesOf img =
      img.segments.toList.foldl (fun p seg => writeBytesFrom p seg.addr seg.bytes seg.memsz) emptyPages := by
  rw [Array.foldl_toList]
  simp only [pagesOf, Id.run, Array.forIn_pure_yield_eq_foldl]
  rfl

theorem fold_segs : ∀ (l : List HDLProof.Run.Segment) (pages : Pages), PagesOK pages →
    PagesOK (l.foldl (fun p seg => writeBytesFrom p seg.addr seg.bytes seg.memsz) pages) ∧
      viewMem (l.foldl (fun p seg => writeBytesFrom p seg.addr seg.bytes seg.memsz) pages) =
        segsWrite l (viewMem pages)
  | [], pages, hp => ⟨hp, rfl⟩
  | seg :: l, pages, hp => by
    simp only [List.foldl_cons, segsWrite]
    rw [writeBytesFrom_eq]
    obtain ⟨ok1, v1⟩ := fold_wr8 seg.addr (segByte seg) (List.range seg.memsz) pages hp
    obtain ⟨ok2, v2⟩ := fold_segs l _ ok1
    exact ⟨ok2, v2.trans (congrArg (segsWrite l) v1)⟩

theorem viewMem_empty : viewMem emptyPages = fun _ => 0 := by
  funext k
  unfold viewMem byteAt emptyPages
  split
  · simp [Array.getElem_replicate]
  · rfl

/-- **The loader builds well-formed pages**, for every image. -/
theorem pagesOf_ok (img : HDLProof.Run.Image) : PagesOK (pagesOf img) := by
  rw [pagesOf_eq]
  exact (fold_segs _ _ pagesOK_empty).1

/-- **The loaded pages' view is the image's memory**, for every image. -/
theorem viewMem_pagesOf (img : HDLProof.Run.Image) : viewMem (pagesOf img) = imageMem img := by
  funext k
  by_cases hk : k < 2 ^ 32
  · have hv := congrFun (fold_segs img.segments.toList _ pagesOK_empty).2 k
    rw [← pagesOf_eq, viewMem_empty] at hv
    refine hv.trans ((segsWrite_apply k hk _ _).trans ?_)
    unfold imageMem imageByte?
    rw [ite_t hk, Array.foldl_toList]
    cases img.segments.foldl (segStep k) none <;> rfl
  · unfold viewMem imageMem
    simp only [hk, ↓reduceIte]

end LIFTRV32Sail.Fast_Arch_Proof

namespace LIFTRV32Sail.Fast_Engine
open LIFTRV32Sail LIFTRV Fast_Arch_Proof

/-- `Fast_Engine`'s loaded state has `Fast_Engine`'s invariant, for every image. -/
theorem load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) : Fast_Arch_Proof.Inv (load img tohost) :=
  init_inv _ _ _ (pagesOf_ok img)

/-- `Fast_Engine`'s loaded state is `RV32_Arch_Model.init` on the image's memory. -/
theorem view_load (img : HDLProof.Run.Image) (tohost : Option Nat) :
    view (load img tohost) =
      (RV32_Arch_Model.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec)) (imageMem img), 0) := by
  unfold load
  rw [view_init, viewMem_pagesOf]

/-- **`Fast_Engine.run` from a loaded image is `RV32_Arch_Model`'s driver loop from `RV32_Arch_Model.init` on the image's
memory**: M2.3's `run_init`, with no assumption on the pages. -/
theorem run_load (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (view (run (load img tohost) n).1, (run (load img tohost) n).2) =
      archRunN n
        (RV32_Arch_Model.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec)) (imageMem img), 0) := by
  unfold load
  rw [run_init _ _ _ (pagesOf_ok img), viewMem_pagesOf]

end LIFTRV32Sail.Fast_Engine
