/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: the start

`Fast_Engine.load img tohost` (`Fast_Engine/Log.lean`) is `ofArch` of `lift_run64`'s start machine (`Run.start`),
with the loader's pages (`pagesOf`: the segments' bytes written one at a time, bytes at and above 2^32 dropped) and
the runner's image memory (`Run.memOfImage`) at and above 2^32. Proved here, for every image:
- `pagesOf_spec`: the pages are in shape (`PagesOK`), and below 2^32 the byte at `k` is the image's: the byte of the
  last segment covering `k` (`imageByte?`), 0 where none covers it;
- `memOfImage_eq`: the runner's image memory (its page table, `Run.pagesOfImage`) holds the same byte at every
  address: both loaders write the segments' bytes in order (`fold_segments`);
- `view_load`: **the loaded state's view is `(Run.start img tohost, 0)`**, the start of the RV64 `RV64_Arch_Model`'s run;
- `load_inv`: the loaded state has the invariant.
-/
import LIFTRV64Sail.Fast_Arch_Proof.Slow
import LIFTRV64Sail.Fast_Engine.Log

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

/-! ## The image's bytes -/

/-- Byte `i` of a segment: its `i`-th file byte, or 0 past the file's bytes (BSS). -/
def segByte (seg : HDLProof.Run.Segment) (i : Nat) : UInt8 :=
  if h : i < seg.bytes.size then seg.bytes[i] else 0

/-- The segment covers address `k`: `addr ≤ k < addr + memsz`. -/
def covers (seg : HDLProof.Run.Segment) (k : Nat) : Prop := seg.addr ≤ k ∧ k < seg.addr + seg.memsz

instance (seg : HDLProof.Run.Segment) (k : Nat) : Decidable (covers seg k) :=
  inferInstanceAs (Decidable (_ ∧ _))

/-- One segment's say on address `k`, after the earlier segments said `acc`. -/
def segStep (k : Nat) (acc : Option UInt8) (seg : HDLProof.Run.Segment) : Option UInt8 :=
  if covers seg k then some (segByte seg (k - seg.addr)) else acc

/-- The byte a program image puts at address `k`: that of the last segment covering `k`; none when no segment
covers it. -/
def imageByte? (img : HDLProof.Run.Image) (k : Nat) : Option UInt8 :=
  img.segments.foldl (segStep k) none

/-- A fold of segments, in the shape of both loaders: after the segments, the byte at `k` is the last covering
segment's byte, else the start's (`byteOf`), provided each segment's writes put its bytes at the addresses it covers
and change nothing else (`hstep`). -/
theorem fold_segments {σ : Type} (byteOf : σ → Nat → UInt8) (ok : σ → Prop) (write : σ → HDLProof.Run.Segment → σ)
    (k : Nat) (hstep : ∀ s seg, ok s → ok (write s seg) ∧
      byteOf (write s seg) k = if covers seg k then segByte seg (k - seg.addr) else byteOf s k) :
    ∀ (l : List HDLProof.Run.Segment) (s : σ), ok s →
      ok (l.foldl write s) ∧ byteOf (l.foldl write s) k = (l.foldl (segStep k) none).getD (byteOf s k)
  | [], s, hs => ⟨hs, rfl⟩
  | seg :: l, s, hs => by
    obtain ⟨h1, h2⟩ := hstep s seg hs
    obtain ⟨h3, h4⟩ := fold_segments byteOf ok write k hstep l (write s seg) h1
    refine ⟨h3, ?_⟩
    simp only [List.foldl_cons]
    rw [h4, h2]
    -- the fold from `segStep k none seg` versus from `none`
    have key : ∀ (l : List HDLProof.Run.Segment) (acc : Option UInt8), l.foldl (segStep k) acc =
        match l.foldl (segStep k) none with | some b => some b | none => acc := by
      intro l
      induction l with
      | nil => intro acc; rfl
      | cons s l ih =>
        intro acc
        simp only [List.foldl_cons]
        rw [ih (segStep k acc s), ih (segStep k none s)]
        cases l.foldl (segStep k) none with
        | some b => rfl
        | none => by_cases hc : covers s k <;> simp [segStep, hc]
    rw [key l (segStep k none seg)]
    cases hl : l.foldl (segStep k) none with
    | some b => rfl
    | none => by_cases hc : covers seg k <;> simp [segStep, hc]

/-! ## The pages -/

/-- A `for` loop in `Id` whose body yields in both branches of an `if` is a fold. -/
theorem forIn_ite {β : Type} (l : List Nat) (b : β) (c : Nat → Prop) [DecidablePred c] (f : Nat → β → β) :
    forIn (m := Id) l b (fun i y => if c i then pure (ForInStep.yield (f i y)) else pure (ForInStep.yield y)) =
      pure (l.foldl (fun y i => if c i then f i y else y) b) := by
  induction l generalizing b with
  | nil => rfl
  | cons i l ih => by_cases h : c i <;> simp [List.forIn_cons, h, ih]

theorem writeBytesFrom_eq (pages : Pages) (a : Nat) (bs : ByteArray) (len : Nat) :
    writeBytesFrom pages a bs len = (List.range len).foldl (fun p i =>
      if a + i < 2 ^ 32 then wr8 p (a + i).toUInt32 (if h : i < bs.size then bs[i] else 0) else p) pages := by
  simp only [writeBytesFrom, Id.run, Std.Legacy.Range.forIn_eq_forIn_range', Std.Legacy.Range.size,
    Nat.sub_zero, Nat.add_sub_cancel, Nat.div_one, List.range'_eq_map_range, List.forIn_map, Nat.zero_add]
  rw [forIn_ite (List.range len) pages (fun i => a + i < 2 ^ 32)]
  rfl

/-- Byte writes from `a`, read back below 2^32. -/
theorem fold_wr8 (a : Nat) (f : Nat → UInt8) (k : Nat) (hk : k < 2 ^ 32) : ∀ (len : Nat) (pages : Pages), PagesOK pages →
    PagesOK ((List.range len).foldl (fun p i => if a + i < 2 ^ 32 then wr8 p (a + i).toUInt32 (f i) else p) pages) ∧
      byteAt ((List.range len).foldl (fun p i => if a + i < 2 ^ 32 then wr8 p (a + i).toUInt32 (f i) else p) pages) k =
        if a ≤ k ∧ k < a + len then f (k - a) else byteAt pages k
  | 0, pages, hp => ⟨hp, by rw [ite_eq_right (by omega)]; rfl⟩
  | len + 1, pages, hp => by
    obtain ⟨ih1, ih2⟩ := fold_wr8 a f k hk len pages hp
    rw [List.range_succ, List.foldl_append]
    simp only [List.foldl_cons, List.foldl_nil]
    by_cases hlt : a + len < 2 ^ 32
    · rw [ite_eq_left hlt]
      refine ⟨pagesOK_wr8 _ ih1 _ _, ?_⟩
      rw [byteAt_wr8 _ ih1, toUInt32_toNat64 _ hlt, ih2]
      by_cases hka : k = a + len
      · subst hka; rw [ite_eq_left rfl, ite_eq_left (by omega)]; congr 1; omega
      · rw [ite_eq_right hka]
        by_cases hc : a ≤ k ∧ k < a + len
        · rw [ite_eq_left hc, ite_eq_left (by omega)]
        · rw [ite_eq_right hc, ite_eq_right (by omega)]
    · rw [ite_eq_right hlt]
      refine ⟨ih1, ?_⟩
      rw [ih2]
      by_cases hc : a ≤ k ∧ k < a + len
      · rw [ite_eq_left hc, ite_eq_left (by omega)]
      · rw [ite_eq_right hc, ite_eq_right (by omega)]

theorem pagesOf_eq (img : HDLProof.Run.Image) :
    pagesOf img =
      img.segments.toList.foldl (fun p seg => writeBytesFrom p seg.addr seg.bytes seg.memsz) emptyPages := by
  rw [Array.foldl_toList]
  simp only [pagesOf, Id.run, Array.forIn_pure_yield_eq_foldl]
  rfl

theorem pagesOK_empty64 : PagesOK emptyPages := by
  refine ⟨by simp [emptyPages], fun i h => ?_⟩
  left; simp [emptyPages]

theorem byteAt_empty (k : Nat) : byteAt emptyPages k = 0 := by
  unfold byteAt emptyPages
  split
  · simp [Array.getElem_replicate]
  · rfl

/-- **The loader's pages**: in shape, and below 2^32 the byte at `k` is the image's (0 where no segment covers it). -/
theorem pagesOf_spec (img : HDLProof.Run.Image) (k : Nat) (hk : k < 2 ^ 32) :
    PagesOK (pagesOf img) ∧ byteAt (pagesOf img) k = (imageByte? img k).getD 0 := by
  rw [pagesOf_eq]
  have := fold_segments byteAt PagesOK (fun p seg => writeBytesFrom p seg.addr seg.bytes seg.memsz) k
    (fun s seg hs => by
      rw [writeBytesFrom_eq]
      obtain ⟨h1, h2⟩ := fold_wr8 seg.addr (segByte seg) k hk seg.memsz s hs
      exact ⟨h1, h2⟩)
    img.segments.toList emptyPages pagesOK_empty64
  rw [byteAt_empty] at this
  unfold imageByte?
  rw [← Array.foldl_toList]
  exact this

/-! ## The runner's image memory -/

theorem range'_ok (base : Nat) (f : Nat → UInt8) (k : Nat) : ∀ (n : Nat) (t : Std.HashMap Nat ByteArray),
    Run.PagesOK t → Run.PagesOK ((List.range' 0 n).foldl (fun t i => Run.setByte t (base + i) (f i)) t) ∧
      Run.memOfPages ((List.range' 0 n).foldl (fun t i => Run.setByte t (base + i) (f i)) t) k =
        if base ≤ k ∧ k < base + n then BitVec.ofNat 8 (f (k - base)).toNat else Run.memOfPages t k
  | 0, t, ht => ⟨ht, by simp; omega⟩
  | n + 1, t, ht => by
    obtain ⟨ih1, ih2⟩ := range'_ok base f k n t ht
    rw [List.range'_1_concat, List.foldl_append]
    simp only [List.foldl_cons, List.foldl_nil, Nat.zero_add]
    refine ⟨Run.setByte_ok ih1 _ _, ?_⟩
    rw [Run.memOfPages_setByte ih1, ih2]
    by_cases hka : k = base + n
    · subst hka; rw [ite_eq_left rfl, ite_eq_left (by omega)]; congr 3; omega
    · rw [ite_eq_right hka]
      by_cases hc : base ≤ k ∧ k < base + n
      · rw [ite_eq_left hc, ite_eq_left (by omega)]
      · rw [ite_eq_right hc, ite_eq_right (by omega)]

theorem bv8_ofNat (b : UInt8) : BitVec.ofNat 8 b.toNat = b.toBitVec := by
  apply BitVec.eq_of_toNat_eq; simp

/-- **The runner's image memory** at `k` is the image's byte (0 where no segment covers it). -/
theorem memOfImage_eq (img : HDLProof.Run.Image) (k : Nat) :
    Run.memOfImage img k = ((imageByte? img k).getD 0).toBitVec := by
  unfold Run.memOfImage
  rw [Run.pagesOfImage_eq]
  have := fold_segments (fun t k => (Run.memOfPages t k).toNat.toUInt8) Run.PagesOK
    (fun pages seg => (List.range' 0 seg.memsz).foldl
      (fun t i => Run.setByte t (seg.addr + i) (if i < seg.bytes.size then seg.bytes.get! i else 0)) pages) k
    (fun s seg hs => by
      obtain ⟨h1, h2⟩ := range'_ok seg.addr (fun i => if i < seg.bytes.size then seg.bytes.get! i else 0) k
        seg.memsz s hs
      refine ⟨h1, ?_⟩
      show (Run.memOfPages _ k).toNat.toUInt8 =
        if covers seg k then segByte seg (k - seg.addr) else (Run.memOfPages s k).toNat.toUInt8
      rw [h2]
      by_cases hc : seg.addr ≤ k ∧ k < seg.addr + seg.memsz
      · have hc' : covers seg k := hc
        rw [ite_eq_left hc, ite_eq_left hc']
        simp only [segByte]
        split <;> rename_i hb <;> simp [hb, ByteArray.get!, ByteArray.getElem_eq_getElem_data]
      · have hc' : ¬ covers seg k := hc
        rw [ite_eq_right hc, ite_eq_right hc'])
    img.segments.toList {} (fun p pg h => by simp at h)
  unfold imageByte?
  simp only [← Array.foldl_toList]
  have e0 : (Run.memOfPages ({} : Std.HashMap Nat ByteArray) k).toNat.toUInt8 = 0 := by
    simp [Run.memOfPages]
  rw [e0] at this
  rw [← this.2]
  apply BitVec.eq_of_toNat_eq; simp

/-! ## The start -/

/-- **The loaded state's view is `lift_run64`'s start machine**, with the tick count 0, for every image. -/
theorem view_load (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : RV64_Arch_Model.Profile64 := {}) :
    view (load img tohost prof) = (Run.start img tohost prof, 0) := by
  unfold load
  apply view_ofArch _ _ _ _ rfl (by omega)
  funext k
  show viewMem64 (pagesOf img) (Run.memOfImage img) k = Run.memOfImage img k
  by_cases hk : k < 2 ^ 32
  · rw [viewMem64_lo _ _ hk, (pagesOf_spec img k hk).2, memOfImage_eq]
  · rw [viewMem64_hi _ _ (Nat.le_of_not_lt hk)]

/-- **The loaded state has the invariant**, for every image. -/
theorem load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : RV64_Arch_Model.Profile64 := {}) :
    Inv (load img tohost prof) :=
  ofArch_inv _ _ _ _ (pagesOf_spec img 0 (by decide)).1

end LIFTRV64Sail.Fast_Arch_Proof
