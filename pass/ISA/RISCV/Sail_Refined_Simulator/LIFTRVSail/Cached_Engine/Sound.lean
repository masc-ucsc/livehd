/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `cached`: its run is `Fast_Engine`'s (milestone M5b)

Kernel-only, gated in `LIFTRVSail/Audit.lean`.

**The invariant `CacheOK c pages k`:** every entry of the cache is `fastDecode` of the word now at
its pc, with `misa.M` from `k`: for every 4-aligned `pc`, `cget c pc` is `.slow` (no entry) or
`fastDecode (rd32 pages pc) (k.misa &&& 0x1000 != 0)`.

**The simulation, one step against `Fast_Engine.stepF`:**
- `stepC_sim`: under `CacheOK`, a step of `cached` is `Fast_Engine.stepF` (`RC.forget` drops the cache and
  puts back `k`, which a fast step does not change): a hit runs the arm of the instruction
  `fastDecode` gives, a miss decodes it (`missC`), and the arms are `Fast_Engine`'s (`execC_forget`, against
  `execF`, `Fast_Engine.stepF`'s own arms: `stepF_eq`, by `rfl`).
- `stepC_ok`: every fast step keeps `CacheOK` for its new pages (`RC.cok`): a miss records `fastDecode`
  of the word at the pc (`cacheOK_cset`), a store drops the entry of the word it writes and changes
  no other word (`cacheOK_store`, from `PagesOK`: `viewMem_wr8/16/32`, `rd32_view`), every other arm
  keeps the cache and the pages. A slow step drops the whole cache, and the empty cache has
  `CacheOK` (`cacheOK_empty`).

**The run:** `loopC_eq`, by induction on the fuel, with `Fast_Engine`'s invariant kept by `stepF_spec`;
then `run_eq`: **`Cached_Engine.run m n = Fast_Engine.run m n` for every state with `Fast_Arch_Proof.Inv`**, and
`runStats_run` (the counting run is the run). So `cached` has `fast`'s contract
(`EngineSound.lean`: `cachedEngine_sound`).

**`done` only after slow steps:** `stepF_next_k`: a step of `Fast_Engine.stepF` that ends on the fast path
(`.next`) leaves `k`, so HTIF's `done`, unchanged (`stepF_next_done`); the slow path is the only one
that can change it. That is why `loopC` tests `done` only after a slow step.
-/
import LIFTRVSail.Cached_Engine.Step
import LIFTRVSail.Fast_Arch_Proof.FastPath
import LIFTRVSail.Fast_Arch_Proof.Bytes
import LIFTRVSail.Fast_Arch_Proof.Store

namespace LIFTRVSail.Cached_Engine

open LIFT LIFTRV LIFTRVSail.Fast_Engine LIFTRVSail.Fast_Arch_Proof

/-! ## `Fast_Engine.stepF`'s arms on a decoded instruction -/

/-- `Fast_Engine.stepF`'s arms on the decoded instruction `d` (its code after the guard, with `d` for
`fastDecode (rd32 pages pc) mOn`). -/
def execF (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) : R :=
    let nx := pc + 4
    let r (v : UInt32) (rd : UInt32) : R := fin nx (rset x rd v) pages minstret mcycle mtime mip cnt k
    let go (t : UInt32) : R :=
      if jumpOK k t then fin t x pages minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    match d with
    | .lui rd imm => r imm rd
    | .auipc rd imm => r (pc + imm) rd
    | .jal rd imm =>
      let t := pc + imm
      if jumpOK k t then fin t (rset x rd nx) pages minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .jalr rd rs1 imm =>
      let t := (rget x rs1 + imm) &&& 0xFFFFFFFE
      if jumpOK k t then fin t (rset x rd nx) pages minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .beq a b imm => if rget x a == rget x b then go (pc + imm) else fin nx x pages minstret mcycle mtime mip cnt k
    | .bne a b imm => if rget x a != rget x b then go (pc + imm) else fin nx x pages minstret mcycle mtime mip cnt k
    | .blt a b imm => if slt32 (rget x a) (rget x b) then go (pc + imm) else fin nx x pages minstret mcycle mtime mip cnt k
    | .bge a b imm => if slt32 (rget x a) (rget x b) then fin nx x pages minstret mcycle mtime mip cnt k else go (pc + imm)
    | .bltu a b imm => if rget x a < rget x b then go (pc + imm) else fin nx x pages minstret mcycle mtime mip cnt k
    | .bgeu a b imm => if rget x a < rget x b then fin nx x pages minstret mcycle mtime mip cnt k else go (pc + imm)
    | .lb rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then r (sext8 (rd8 pages ea)) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .lh rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then r (sext16 (rd16 pages ea)) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .lw rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 3 then r (rd32 pages ea) rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .lbu rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then r (rd8 pages ea).toUInt32 rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .lhu rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then r (rd16 pages ea).toUInt32 rd else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .sb a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then fin nx x (wr8 pages ea (rget x b).toUInt8) minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .sh a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then fin nx x (wr16 pages ea (rget x b)) minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .sw a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 3 then fin nx x (wr32 pages ea (rget x b)) minstret mcycle mtime mip cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k
    | .addi rd a imm => r (rget x a + imm) rd
    | .slti rd a imm => r (if slt32 (rget x a) imm then 1 else 0) rd
    | .sltiu rd a imm => r (if rget x a < imm then 1 else 0) rd
    | .xori rd a imm => r (rget x a ^^^ imm) rd
    | .ori rd a imm => r (rget x a ||| imm) rd
    | .andi rd a imm => r (rget x a &&& imm) rd
    | .slli rd a sh => r (rget x a <<< sh) rd
    | .srli rd a sh => r (rget x a >>> sh) rd
    | .srai rd a sh => r (sra32 (rget x a) sh) rd
    | .add rd a b => r (rget x a + rget x b) rd
    | .sub rd a b => r (rget x a - rget x b) rd
    | .sll rd a b => r (rget x a <<< rget x b) rd
    | .slt rd a b => r (if slt32 (rget x a) (rget x b) then 1 else 0) rd
    | .sltu rd a b => r (if rget x a < rget x b then 1 else 0) rd
    | .xor rd a b => r (rget x a ^^^ rget x b) rd
    | .srl rd a b => r (rget x a >>> rget x b) rd
    | .sra rd a b => r (sra32 (rget x a) (rget x b)) rd
    | .or rd a b => r (rget x a ||| rget x b) rd
    | .and rd a b => r (rget x a &&& rget x b) rd
    | .mul rd a b => r (rget x a * rget x b) rd
    | .mulh rd a b => r (mulh32 (rget x a) (rget x b)) rd
    | .mulhsu rd a b => r (mulhsu32 (rget x a) (rget x b)) rd
    | .mulhu rd a b => r (mulhu32 (rget x a) (rget x b)) rd
    | .div rd a b => r (div32 (rget x a) (rget x b)) rd
    | .divu rd a b => r (divu32 (rget x a) (rget x b)) rd
    | .rem rd a b => r (rem32 (rget x a) (rget x b)) rd
    | .remu rd a b => r (remu32 (rget x a) (rget x b)) rd
    | .fence => fin nx x pages minstret mcycle mtime mip cnt k
    | .slow => slowF pc x pages minstret mcycle mtime mip minc cnt k

/-- `Fast_Engine.stepF` is its guard, then its arms on `fastDecode`'s instruction, else the slow path. -/
theorem stepF_eq (pc : UInt32) (x : Array UInt32) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) :
    stepF pc x pages minstret mcycle mtime mip minc cnt k =
      if noIrq mip k && ramOK k pc 3 then
        execF (fastDecode (rd32 pages pc) (k.misa &&& 0x1000 != 0)) pc x pages minstret mcycle mtime mip minc cnt k
      else slowF pc x pages minstret mcycle mtime mip minc cnt k := rfl

/-! ## Fast steps leave `k`, so `done`, unchanged -/

theorem fin_next_k {pc : UInt32} {x : Array UInt32} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {cnt : Bool} {k : K} {pc' : UInt32} {x' : Array UInt32} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : fin pc x pages minstret mcycle mtime mip cnt k = .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    k' = k := by
  cases cnt
  · exact (R.next.inj h).2.2.2.2.2.2.2.2.2.symm
  · exact (R.next.inj h).2.2.2.2.2.2.2.2.2.symm

theorem slowF_ne_next {pc : UInt32} {x : Array UInt32} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Array UInt32} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K} :
    slowF pc x pages minstret mcycle mtime mip minc cnt k ≠ .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' := by
  unfold slowF
  split <;> intro h <;> cases h

theorem execF_next_k {d : DI} {pc : UInt32} {x : Array UInt32} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Array UInt32} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : execF d pc x pages minstret mcycle mtime mip minc cnt k = .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    k' = k := by
  cases d <;> simp only [execF] at h <;> (repeat' split at h) <;>
    first | exact fin_next_k h | exact absurd h slowF_ne_next

/-- **A step of `Fast_Engine` on the fast path leaves `k` unchanged**: `stepF` ends in `.next` only through
`fin`, which keeps `k`; the slow path ends in `.nextS` or `.stop`. -/
theorem stepF_next_k {pc : UInt32} {x : Array UInt32} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Array UInt32} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : stepF pc x pages minstret mcycle mtime mip minc cnt k = .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    k' = k := by
  rw [stepF_eq] at h
  split at h
  · exact execF_next_k h
  · exact absurd h slowF_ne_next

/-- **So a fast step cannot change HTIF's `done`**: testing it only after slow steps loses nothing. -/
theorem stepF_next_done {pc : UInt32} {x : Array UInt32} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Array UInt32} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : stepF pc x pages minstret mcycle mtime mip minc cnt k = .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    k'.htif.done = k.htif.done := by
  rw [stepF_next_k h]


/-! ## The cache: a read depends only on the word -/

theorem pageIdx_toNat (a : UInt32) : (pageIdx a).toNat = (a.toNat / 4096 + (2 ^ 32 - 0x80000)) % 2 ^ 32 := by
  unfold pageIdx
  rw [UInt32.toNat_toUSize, UInt32.toNat_sub, UInt32.toNat_shiftRight]
  simp [Nat.shiftRight_eq_div_pow]
  omega

theorem slotIdx_toNat (a : UInt32) : (slotIdx a).toNat = a.toNat / 4 % 1024 := by
  unfold slotIdx
  rw [UInt32.toNat_toUSize, UInt32.toNat_and, UInt32.toNat_shiftRight]
  have : (1023 : UInt32).toNat = 2 ^ 10 - 1 := rfl
  rw [this, Nat.and_two_pow_sub_one_eq_mod]
  simp [Nat.shiftRight_eq_div_pow]

/-- Two addresses in the same word have the same entry. -/
theorem key_of_word {a b : UInt32} (h : a.toNat / 4 = b.toNat / 4) : pageIdx a = pageIdx b ∧ slotIdx a = slotIdx b := by
  have ha := a.toNat_lt; have hb := b.toNat_lt
  refine ⟨USize.toNat_inj.mp ?_, USize.toNat_inj.mp ?_⟩
  · rw [pageIdx_toNat, pageIdx_toNat]; omega
  · rw [slotIdx_toNat, slotIdx_toNat]; omega

/-- Two addresses with the same entry are in the same word. -/
theorem word_of_key {a b : UInt32} (h1 : pageIdx a = pageIdx b) (h2 : slotIdx a = slotIdx b) : a.toNat / 4 = b.toNat / 4 := by
  have ha := a.toNat_lt; have hb := b.toNat_lt
  have e1 := congrArg USize.toNat h1; have e2 := congrArg USize.toNat h2
  rw [pageIdx_toNat, pageIdx_toNat] at e1; rw [slotIdx_toNat, slotIdx_toNat] at e2
  omega

/-- Entry `j` of a page's array, `.slow` when there is none. -/
def slotOf (p : Array DI) (j : USize) : DI := if h : j < p.usize then p.uget j (ar_lt h) else .slow

/-- The array of page entry `i`, `#[]` when there is none. -/
def pageOf (c : DC) (i : USize) : Array DI := if h : i < c.usize then c.uget i (ar_lt h) else #[]

theorem slotOf_empty (j : USize) : slotOf #[] j = .slow := by
  have : ¬ j < (#[] : Array DI).usize := fun h => by
    have := USize.lt_iff_toNat_lt.mp h; simp at this
  simp only [slotOf, this, ↓reduceDIte]

theorem cget_eq (c : DC) (a : UInt32) : cget c a = slotOf (pageOf c (pageIdx a)) (slotIdx a) := by
  by_cases h : pageIdx a < c.usize
  · simp only [cget, pageOf, slotOf, h, ↓reduceDIte]
  · simp only [cget, pageOf, h, ↓reduceDIte, slotOf_empty]

theorem cget_key {c : DC} {a b : UInt32} (h1 : pageIdx a = pageIdx b) (h2 : slotIdx a = slotIdx b) : cget c a = cget c b := by
  rw [cget_eq, cget_eq, h1, h2]

theorem slotOf_replicate (n : Nat) (j : USize) : slotOf (Array.replicate n DI.slow) j = .slow := by
  unfold slotOf
  split
  · simp [Array.uget]
  · rfl

theorem usize_uset {α : Type} (c : Array α) (i : USize) (v : α) (h : i.toNat < c.size) : (c.uset i v h).usize = c.usize := by
  simp [Array.usize]

theorem uget_uset {α : Type} (c : Array α) (i j : USize) (v : α) (h : i.toNat < c.size) (hj : j.toNat < (c.uset i v h).size) :
    (c.uset i v h).uget j hj = if j = i then v else c.uget j (by rw [Array.size_uset] at hj; exact hj) := by
  simp only [Array.uget, Array.uset_eq_set, Array.getElem_set]
  by_cases hji : j = i
  · subst hji; simp
  · have : i.toNat ≠ j.toNat := fun e => hji (USize.toNat_inj.mp e.symm)
    simp [this, hji]

theorem pageOf_uset (c : DC) (i : USize) (q : Array DI) (hi : i < c.usize) (i' : USize) :
    pageOf (c.uset i q (ar_lt hi)) i' = if i' = i then q else pageOf c i' := by
  have hu := usize_uset c i q (ar_lt hi)
  by_cases h' : i' < c.usize
  · have h'' : i' < (c.uset i q (ar_lt hi)).usize := hu ▸ h'
    simp only [pageOf, h', h'', ↓reduceDIte, uget_uset]
  · have h'' : ¬ i' < (c.uset i q (ar_lt hi)).usize := hu ▸ h'
    have hne : i' ≠ i := fun e => h' (e ▸ hi)
    simp only [pageOf, h', h'', ↓reduceDIte, hne, ↓reduceIte]

theorem slotOf_uset (p : Array DI) (j : USize) (v : DI) (hj : j < p.usize) (j' : USize) :
    slotOf (p.uset j v (ar_lt hj)) j' = if j' = j then v else slotOf p j' := by
  have hu := usize_uset p j v (ar_lt hj)
  by_cases h' : j' < p.usize
  · have h'' : j' < (p.uset j v (ar_lt hj)).usize := hu ▸ h'
    simp only [slotOf, h', h'', ↓reduceDIte, uget_uset]
  · have h'' : ¬ j' < (p.uset j v (ar_lt hj)).usize := hu ▸ h'
    have hne : j' ≠ j := fun e => h' (e ▸ hj)
    simp only [slotOf, h', h'', ↓reduceDIte, hne, ↓reduceIte]

/-- Growing the table keeps every page's array (a page entry past the old end has none either way). -/
theorem pageOf_grow (c : DC) (i i' : USize) : pageOf (grow c i) i' = pageOf c i' := by
  unfold grow
  split
  · rename_i hg
    obtain ⟨hg1, hg2⟩ := hg
    have hs : (c ++ Array.replicate (i.toNat + 1 - c.size) (#[] : Array DI)).size = i.toNat + 1 := by
      simp only [Array.size_append, Array.size_replicate]; omega
    have hs1 : (c ++ Array.replicate (i.toNat + 1 - c.size) (#[] : Array DI)).size < 2 ^ 32 := by omega
    have hs0 : c.size < 2 ^ 32 := by omega
    unfold pageOf
    by_cases h1 : i'.toNat < c.size
    · have e1 : i' < (c ++ Array.replicate (i.toNat + 1 - c.size) (#[] : Array DI)).usize :=
        (lt_usize_iff _ _ hs1).mpr (by omega)
      have e2 : i' < c.usize := (lt_usize_iff _ _ hs0).mpr h1
      simp only [e1, e2, ↓reduceDIte, Array.uget, Array.getElem_append, h1]
    · have e2 : ¬ i' < c.usize := fun h => h1 ((lt_usize_iff _ _ hs0).mp h)
      simp only [e2, ↓reduceDIte]
      split
      · simp only [Array.uget, Array.getElem_append, h1]; simp
      · rfl
  · rfl

theorem pageOf_modTable (c : DC) (i : USize) (f : Array DI → Array DI) (hi : i < c.usize) (i' : USize) :
    pageOf (modTable c i f) i' = if i' = i then f (pageOf c i) else pageOf c i' := by
  have hu := usize_uset c i #[] (ar_lt hi)
  have h2 : i < (c.uset i #[] (ar_lt hi)).usize := hu ▸ hi
  have hp : pageOf c i = c.uget i (ar_lt hi) := by simp only [pageOf, hi, ↓reduceDIte]
  simp only [modTable, hi, h2, ↓reduceDIte]
  rw [pageOf_uset _ _ _ h2, pageOf_uset _ _ _ hi, hp]
  split <;> rfl

theorem modTable_out (c : DC) (i : USize) (f : Array DI → Array DI) (hi : ¬ i < c.usize) : modTable c i f = c := by
  simp only [modTable, hi, ↓reduceDIte]

theorem pageOf_out (c : DC) (i : USize) (hi : ¬ i < c.usize) : pageOf c i = #[] := by
  simp only [pageOf, hi, ↓reduceDIte]

theorem slotOf_fillSlot (p : Array DI) (j j' : USize) (d : DI) :
    slotOf (fillSlot p j d) j' = .slow ∨ slotOf (fillSlot p j d) j' = slotOf p j' ∨
      (j' = j ∧ slotOf (fillSlot p j d) j' = d) := by
  unfold fillSlot
  by_cases hs : p.size = 1024
  · simp only [hs, ↓reduceIte]
    split
    · rename_i h; rw [slotOf_uset _ _ _ h]
      split
      · rename_i e; exact Or.inr (Or.inr ⟨e, rfl⟩)
      · exact Or.inr (Or.inl rfl)
    · exact Or.inr (Or.inl rfl)
  · simp only [hs, ↓reduceIte]
    split
    · rename_i h; rw [slotOf_uset _ _ _ h]
      split
      · rename_i e; exact Or.inr (Or.inr ⟨e, rfl⟩)
      · exact Or.inl (slotOf_replicate _ _)
    · exact Or.inl (slotOf_replicate _ _)

theorem slotOf_clearSlot (p : Array DI) (j j' : USize) :
    slotOf (clearSlot p j) j' = if j' = j then .slow else slotOf p j' := by
  unfold clearSlot
  split
  · rename_i h; rw [slotOf_uset _ _ _ h]
  · rename_i h
    split
    · rename_i e; subst e; simp only [slotOf, h, ↓reduceDIte]
    · rfl

/-- **A fill** sets the entry of its word, and keeps or drops every other entry. -/
theorem cget_cset (c : DC) (a : UInt32) (d : DI) (b : UInt32) :
    cget (cset c a d) b = .slow ∨ cget (cset c a d) b = cget c b ∨
      (pageIdx b = pageIdx a ∧ slotIdx b = slotIdx a ∧ cget (cset c a d) b = d) := by
  have hg : ∀ i', pageOf (grow c (pageIdx a)) i' = pageOf c i' := pageOf_grow c (pageIdx a)
  unfold cset
  by_cases hi : pageIdx a < (grow c (pageIdx a)).usize
  · rw [cget_eq, pageOf_modTable _ _ _ hi, hg, hg]
    split
    · rename_i e
      rcases slotOf_fillSlot (pageOf c (pageIdx a)) (slotIdx a) (slotIdx b) d with h | h | ⟨e2, h⟩
      · exact Or.inl h
      · right; left; rw [h, cget_eq, e]
      · exact Or.inr (Or.inr ⟨e, e2, h⟩)
    · right; left; rw [cget_eq]
  · rw [modTable_out _ _ _ hi, cget_eq, cget_eq, hg]
    exact Or.inr (Or.inl rfl)

/-- **Dropping an entry** drops that word's entry and keeps every other one. -/
theorem cget_cclear (c : DC) (a b : UInt32) :
    cget (cclear c a) b = if pageIdx b = pageIdx a ∧ slotIdx b = slotIdx a then .slow else cget c b := by
  unfold cclear
  by_cases hi : pageIdx a < c.usize
  · rw [cget_eq, pageOf_modTable _ _ _ hi, cget_eq]
    by_cases e1 : pageIdx b = pageIdx a
    · simp only [e1, ↓reduceIte, slotOf_clearSlot, true_and]
    · simp only [e1, ↓reduceIte, false_and]
  · rw [modTable_out _ _ _ hi]
    split
    · rename_i e; rw [cget_eq, e.1, pageOf_out _ _ hi, slotOf_empty]
    · rfl

/-- **After a store**: the entry of the stored word is gone, every other entry is kept. -/
theorem cget_cinval (c : DC) (a b : UInt32) :
    cget (cinval c a) b = if pageIdx b = pageIdx a ∧ slotIdx b = slotIdx a then .slow else cget c b := by
  unfold cinval
  split
  · rename_i h
    split
    · rename_i e; rw [cget_key e.1 e.2, h]
    · rfl
  · exact cget_cclear c a b

/-! ## The invariant -/

/-- **`CacheOK c pages k`: every entry is `fastDecode` of the word now at its pc**, with `misa.M` from
`k` (`.slow` is no entry). -/
def CacheOK (c : DC) (pages : Pages) (k : K) : Prop :=
  ∀ pc : UInt32, pc.toNat % 4 = 0 →
    cget c pc = .slow ∨ cget c pc = fastDecode (rd32 pages pc) (k.misa &&& 0x1000 != 0)

theorem cget_empty (a : UInt32) : cget #[] a = .slow := by
  rw [cget_eq, pageOf_out]
  · exact slotOf_empty _
  · intro h; have := USize.lt_iff_toNat_lt.mp h; simp at this

/-- The empty cache has `CacheOK`. -/
theorem cacheOK_empty (pages : Pages) (k : K) : CacheOK #[] pages k :=
  fun pc _ => Or.inl (cget_empty pc)

/-- **A fill keeps `CacheOK`**: the entry recorded at an aligned `pc` is `fastDecode` of its word. -/
theorem cacheOK_cset {c : DC} {pages : Pages} {k : K} {pc : UInt32} (hc : CacheOK c pages k)
    (ha : pc.toNat % 4 = 0) :
    CacheOK (cset c pc (fastDecode (rd32 pages pc) (k.misa &&& 0x1000 != 0))) pages k := by
  intro b hb
  rcases cget_cset c pc (fastDecode (rd32 pages pc) (k.misa &&& 0x1000 != 0)) b with h | h | ⟨e1, e2, h⟩
  · exact Or.inl h
  · rw [h]; exact hc b hb
  · have hw := word_of_key e1 e2
    have : b = pc := UInt32.toNat_inj.mp (by omega)
    subst this
    exact Or.inr h

/-- **A store keeps `CacheOK`**, with the entry of its word dropped (`cinval`): the new pages differ
from the old only in that word, so every other word reads the same. -/
theorem cacheOK_store {c : DC} {pages pages' : Pages} {k : K} {ea : UInt32}
    (hp : PagesOK pages) (hp' : PagesOK pages') (hc : CacheOK c pages k)
    (hv : ∀ y, y / 4 ≠ ea.toNat / 4 → viewMem pages' y = viewMem pages y) :
    CacheOK (cinval c ea) pages' k := by
  intro b hb
  rw [cget_cinval]
  split
  · exact Or.inl rfl
  · rename_i hk
    have hw : b.toNat / 4 ≠ ea.toNat / 4 := fun e => hk (key_of_word e)
    have hr : rd32 pages' b = rd32 pages b := by
      apply UInt32.toBitVec_inj.mp
      rw [rd32_view _ hp' _ hb, rd32_view _ hp _ hb, hv b.toNat (by omega), hv (b.toNat + 1) (by omega),
        hv (b.toNat + 2) (by omega), hv (b.toNat + 3) (by omega)]
    rw [hr]; exact hc b hb

theorem align_of_ramOK {k : K} {a mask : UInt32} (h : ramOK k a mask = true) : a &&& mask = 0 := by
  unfold ramOK at h
  simp only [Bool.and_eq_true, beq_iff_eq] at h
  exact h.1.1

theorem mod4_of_and3 {a : UInt32} (h : a &&& 3 = 0) : a.toNat % 4 = 0 := by
  have := congrArg UInt32.toNat h
  rw [UInt32.toNat_and] at this
  have e : (3 : UInt32).toNat = 2 ^ 2 - 1 := rfl
  rw [e, Nat.and_two_pow_sub_one_eq_mod] at this
  simpa using this

theorem mod2_of_and1 {a : UInt32} (h : a &&& 1 = 0) : a.toNat % 2 = 0 := by
  have := congrArg UInt32.toNat h
  rw [UInt32.toNat_and] at this
  have e : (1 : UInt32).toNat = 2 ^ 1 - 1 := rfl
  rw [e, Nat.and_two_pow_sub_one_eq_mod] at this
  simpa using this

/-- SB on the fast path keeps `CacheOK`. -/
theorem cacheOK_wr8 {c : DC} {pages : Pages} {k : K} {ea : UInt32} (v : UInt8)
    (hp : PagesOK pages) (hc : CacheOK c pages k) :
    CacheOK (cinval c ea) (wr8 pages ea v) k :=
  cacheOK_store hp (pagesOK_wr8 _ hp _ _) hc fun y hy => by
    rw [viewMem_wr8 _ hp]
    exact LIFT.Mem.write_other _ _ _ _ (by omega)

/-- SH on the fast path (2-aligned) keeps `CacheOK`. -/
theorem cacheOK_wr16 {c : DC} {pages : Pages} {k : K} {ea : UInt32} (v : UInt32)
    (hp : PagesOK pages) (hc : CacheOK c pages k) (h : ramOK k ea 1 = true) :
    CacheOK (cinval c ea) (wr16 pages ea v) k := by
  have ha := mod2_of_and1 (align_of_ramOK h)
  exact cacheOK_store hp (pagesOK_wr16 _ hp _ ha _) hc fun y hy => by
    rw [viewMem_wr16 _ hp _ ha]
    exact writeBytes_other _ _ _ _ _ (by omega)

/-- SW on the fast path (4-aligned) keeps `CacheOK`. -/
theorem cacheOK_wr32 {c : DC} {pages : Pages} {k : K} {ea : UInt32} (v : UInt32)
    (hp : PagesOK pages) (hc : CacheOK c pages k) (h : ramOK k ea 3 = true) :
    CacheOK (cinval c ea) (wr32 pages ea v) k := by
  have ha := mod4_of_and3 (align_of_ramOK h)
  exact cacheOK_store hp (pagesOK_wr32 _ hp _ ha _) hc fun y hy => by
    rw [viewMem_wr32 _ hp _ ha]
    exact writeBytes_other _ _ _ _ _ (by omega)


/-! ## One step against `Fast_Engine.stepF` -/

/-- A step's result as `Fast_Engine`'s: the cache dropped, and on a fast step `k` put back (a fast step does
not change it). -/
def RC.forget (k : K) : RC → R
  | .next pc x pages _ minstret mcycle mtime mip minc cnt => .next pc x pages minstret mcycle mtime mip minc cnt k
  | .slow r => r

/-- After a fast step, the cache agrees with the new pages (`CacheOK`); after a slow step there is
nothing to keep (the loop drops the cache). -/
def RC.cok (k : K) : RC → Prop
  | .next _ _ pages c _ _ _ _ _ _ => CacheOK c pages k
  | .slow _ => True

theorem forget_finC (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (cnt : Bool) (k : K) :
    (finC pc x pages c minstret mcycle mtime mip cnt k).forget k = fin pc x pages minstret mcycle mtime mip cnt k := by
  cases cnt <;> rfl

theorem cok_finC (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (cnt : Bool) (k : K) :
    (finC pc x pages c minstret mcycle mtime mip cnt k).cok k = CacheOK c pages k := by
  cases cnt <;> rfl

theorem forget_slow (k : K) (r : R) : (RC.slow r).forget k = r := rfl

theorem cok_slow (k : K) (r : R) : (RC.slow r).cok k = True := rfl

/-- **The arms**: `execC` on `d` is `Fast_Engine`'s arms on `d` once the cache is dropped (the arm `.slow` is
`miss`, which must be the slow path when `d` is `.slow`). -/
theorem execC_forget (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (miss : Unit → RC)
    (hm : d = .slow → (miss ()).forget k = slowF pc x pages minstret mcycle mtime mip minc cnt k) :
    (execC d pc x pages c minstret mcycle mtime mip minc cnt k miss).forget k =
      execF d pc x pages minstret mcycle mtime mip minc cnt k := by
  cases d <;> simp only [execC, execF, apply_ite (RC.forget k), forget_finC, forget_slow]
  exact hm rfl

/-- **The arms keep `CacheOK`**: a store drops the entry of its word, every other arm keeps the
cache and the pages. -/
theorem execC_cok (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (miss : Unit → RC)
    (hp : PagesOK pages) (hc : CacheOK c pages k) (hm : d = .slow → (miss ()).cok k) :
    (execC d pc x pages c minstret mcycle mtime mip minc cnt k miss).cok k := by
  cases d <;> simp only [execC] <;> (repeat' split) <;> (try simp only [cok_finC, cok_slow]) <;>
    first
    | with_reducible exact hc
    | exact True.intro
    | with_reducible exact hm rfl
    | with_reducible exact cacheOK_wr8 _ hp hc
    | with_reducible exact cacheOK_wr16 _ hp hc ‹_›
    | with_reducible exact cacheOK_wr32 _ hp hc ‹_›

theorem missC_forget (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) :
    (missC pc x pages c minstret mcycle mtime mip minc cnt k).forget k =
      execF (fastDecode (rd32 pages pc) (k.misa &&& 0x1000 != 0)) pc x pages minstret mcycle mtime mip minc cnt k := by
  unfold missC
  exact execC_forget _ _ _ _ _ _ _ _ _ _ _ _ _ fun _ => rfl

theorem missC_cok (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) (hp : PagesOK pages) (hc : CacheOK c pages k)
    (ha : pc.toNat % 4 = 0) :
    (missC pc x pages c minstret mcycle mtime mip minc cnt k).cok k := by
  unfold missC
  exact execC_cok _ _ _ _ _ _ _ _ _ _ _ _ _ hp (cacheOK_cset hc ha) fun _ => trivial

/-- **The simulation step: under `CacheOK`, a step of `cached` is a step of `Fast_Engine`** (`stepF`), the
cache dropped. A hit is `fastDecode`'s instruction by `CacheOK`; a miss decodes it. -/
theorem stepC_sim (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) (hc : CacheOK c pages k) :
    (stepC pc x pages c minstret mcycle mtime mip minc cnt k).forget k =
      stepF pc x pages minstret mcycle mtime mip minc cnt k := by
  rw [stepF_eq]
  unfold stepC
  split
  · rename_i hg
    have ha : pc.toNat % 4 = 0 := by
      simp only [Bool.and_eq_true] at hg; exact mod4_of_and3 (align_of_ramOK hg.2)
    by_cases hs : cget c pc = .slow
    · rw [hs]; exact missC_forget ..
    · rw [execC_forget _ _ _ _ _ _ _ _ _ _ _ _ _ fun h => absurd h hs]
      rw [(hc pc ha).resolve_left hs]
  · rfl

/-- **Every fast step keeps `CacheOK`** for its new pages. -/
theorem stepC_ok (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) (hp : PagesOK pages) (hc : CacheOK c pages k) :
    (stepC pc x pages c minstret mcycle mtime mip minc cnt k).cok k := by
  unfold stepC
  split
  · rename_i hg
    have ha : pc.toNat % 4 = 0 := by
      simp only [Bool.and_eq_true] at hg; exact mod4_of_and3 (align_of_ramOK hg.2)
    by_cases hs : cget c pc = .slow
    · rw [hs]; exact missC_cok _ _ _ _ _ _ _ _ _ _ _ hp hc ha
    · exact execC_cok _ _ _ _ _ _ _ _ _ _ _ _ _ hp hc fun h => absurd h hs
  · trivial

/-! ## The run -/

/-- **The loop is `Fast_Engine.loop`**, from a state with `Fast_Engine`'s invariant whose cache has `CacheOK`, once
HTIF's `done` has been tested (false). -/
theorem loopC_eq : ∀ (n : Nat) (m : M) (c : DC), Inv m → CacheOK c m.pages m.k → m.k.htif.done = false →
    loopC m.pc m.x m.pages c m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n =
      Fast_Engine.loop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
  | 0, _, _, _, _, _ => rfl
  | n + 1, m, c, hi, hc, hd => by
    have hsim := stepC_sim m.pc m.x m.pages c m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k hc
    have hok := stepC_ok m.pc m.x m.pages c m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k hi.pages hc
    have hspec := stepF_spec m hi
    rw [← hsim] at hspec
    simp only [loopC, Fast_Engine.loop, hd, Bool.false_eq_true, ↓reduceIte]
    rw [← hsim]
    generalize stepC m.pc m.x m.pages c m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k = r at hok hspec ⊢
    cases r with
    | next pc x pages c' minstret mcycle mtime mip minc cnt =>
      exact loopC_eq n ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, m.k⟩ c' hspec.1 hok hd
    | slow r =>
      simp only [forget_slow] at hspec ⊢
      cases r with
      | next pc x pages minstret mcycle mtime mip minc cnt k' =>
        have hi' : Inv ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k'⟩ := hspec.1
        cases n with
        | zero => simp [loopC, Fast_Engine.loop]
        | succ n' =>
          by_cases hd' : k'.htif.done = true
          · simp [hd', Fast_Engine.loop]
          · have hd'' : k'.htif.done = false := by simpa using hd'
            simp only [hd'', Bool.false_and, Bool.false_eq_true, ↓reduceIte]
            exact loopC_eq (n' + 1) ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k'⟩ #[] hi'
              (cacheOK_empty _ _) hd''
      | nextS pc x pages minstret mcycle mtime mip minc cnt k' =>
        have hi' : Inv ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k'⟩ := hspec.1
        cases n with
        | zero => simp [loopC, Fast_Engine.loop]
        | succ n' =>
          by_cases hd' : k'.htif.done = true
          · simp [hd', Fast_Engine.loop]
          · have hd'' : k'.htif.done = false := by simpa using hd'
            simp only [hd'', Bool.false_and, Bool.false_eq_true, ↓reduceIte]
            exact loopC_eq (n' + 1) ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k'⟩ #[] hi'
              (cacheOK_empty _ _) hd''
      | stop pc x pages minstret mcycle mtime mip minc cnt k' => rfl

/-- **`cached`'s run is `Fast_Engine`'s run**, from every state with `Fast_Engine`'s invariant. -/
theorem run_eq (m : M) (h : Inv m) (n : Nat) : Cached_Engine.run m n = Fast_Engine.run m n := by
  unfold Cached_Engine.run Fast_Engine.run
  cases n with
  | zero => simp [loopC, Fast_Engine.loop]
  | succ n =>
    by_cases hd : m.k.htif.done = true
    · simp [hd, Fast_Engine.loop]
    · have hd' : m.k.htif.done = false := by simpa using hd
      simp only [hd', Bool.false_and, Bool.false_eq_true, ↓reduceIte]
      exact loopC_eq (n + 1) m #[] h (cacheOK_empty _ _) hd'

/-- The counting loop runs as the loop: the same state, stop reason and steps left. -/
theorem loopCStats_loopC : ∀ (n : Nat) (pc : UInt32) (x : Array UInt32) (pages : Pages) (c : DC)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (slow : Nat),
    ((loopCStats pc x pages c minstret mcycle mtime mip minc cnt k slow n).1,
      (loopCStats pc x pages c minstret mcycle mtime mip minc cnt k slow n).2.1,
      (loopCStats pc x pages c minstret mcycle mtime mip minc cnt k slow n).2.2.1) =
      loopC pc x pages c minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, c, minstret, mcycle, mtime, mip, minc, cnt, k, slow => by
    simp only [loopCStats, loopC]
    cases stepC pc x pages c minstret mcycle mtime mip minc cnt k with
    | next pc x pages c minstret mcycle mtime mip minc cnt => exact loopCStats_loopC n _ _ _ _ _ _ _ _ _ _ _ _
    | slow r =>
      cases r with
      | next pc x pages minstret mcycle mtime mip minc cnt k =>
        simp only
        split
        · rfl
        · exact loopCStats_loopC n _ _ _ _ _ _ _ _ _ _ _ _
      | nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        simp only
        split
        · rfl
        · exact loopCStats_loopC n _ _ _ _ _ _ _ _ _ _ _ _
      | stop pc x pages minstret mcycle mtime mip minc cnt k => rfl

/-- `Cached_Engine.runStats` runs as `Cached_Engine.run`. -/
theorem runStats_run (m : M) (n : Nat) :
    ((Cached_Engine.runStats m n).1, (Cached_Engine.runStats m n).2.1, (Cached_Engine.runStats m n).2.2.1) = Cached_Engine.run m n := by
  unfold Cached_Engine.runStats Cached_Engine.run
  split
  · rfl
  · exact loopCStats_loopC n _ _ _ _ _ _ _ _ _ _ _ _

end LIFTRVSail.Cached_Engine
