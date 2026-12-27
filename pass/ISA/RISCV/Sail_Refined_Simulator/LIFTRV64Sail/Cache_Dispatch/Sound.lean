/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the cache dispatch runs as the step dispatch, for any code with the contract

RV32's `Cache_Dispatch/Sound.lean` at RV64. Kernel-only, gated in `LIFTRV64Sail/Audit.lean`. The proof is stated once
for every instruction code with the contract (`Instruction_Code/Contract.lean`).

**The invariant `CacheOK code c pages k`:** every entry of the cache is the code's decoded instruction of the word
now at its physical address: for every 4-aligned key `a` (a physical address below 2^32), `cget code c a` is
`unknownOf code` (no entry) or `decodeOf code (rd32 pages a) k`.

**The simulation, one step against the code's step `stepOf code`:**
- `stepC_sim`: under `CacheOK`, a step of the cache dispatch is the code's step (`RC.forget` drops the cache and puts
  back `k`, which a fast step does not change). Both translate the pc and look at the same physical address
  `(xlF h pc).toUInt32`; by the contract's `exec_result` both run `ExecResult.elim` of one direct result: a hit's
  (the entry is the decoded word, by `CacheOK`, and is not the unknown one, so the result is not `miss`:
  `result_miss`), or on a miss the decoded word's (`missC`); `forget_elim` matches the ends of a step one by one.
- `stepC_ok`: every fast step keeps `CacheOK` for its new pages (`RC.cok`): a miss records the decoded word
  (`cacheOK_cset`), a store drops the entries of the two 4-byte slots of the 8-byte word it writes and changes no
  other word (`cacheOK_store`, from the contract's `store_ok`; the entry, or the miss's word, is a decoded
  instruction), every other arm keeps the cache and the pages. A slow step drops the whole cache, and the empty
  cache has `CacheOK` (`cacheOK_empty`).

**The run:** `loopC_eq`, by induction on the fuel, with `Fast_Engine`'s invariant kept by the contract's
`step_spec`; then `run_eq`: **`Cache_Dispatch.run code m n = Step_Dispatch.run code m n` for every state with
`Fast_Arch_Proof.Inv`**, and `runStats_run` (the counting run is the run).
-/
import LIFTRV64Sail.Cache_Dispatch.Step
import LIFTRV64Sail.Step_Dispatch.Sound

namespace LIFTRV64Sail.Cache_Dispatch

open LIFT LIFTRV LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Fast_Arch_Proof
  LIFTRV32Sail.Fast_Arch_Proof LIFTRV64Sail.Instruction_Code

variable {code : CodeKnob}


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

/-- Entry `j` of a page's array, `unknownOf code` when there is none. -/
def slotOf (code : CodeKnob) (p : Array (DecodedOf code)) (j : USize) : DecodedOf code :=
  if h : j < p.usize then p.uget j (ar_lt h) else unknownOf code

/-- The array of page entry `i`, `#[]` when there is none. -/
def pageOf (code : CodeKnob) (c : DC code) (i : USize) : Array (DecodedOf code) :=
  if h : i < c.usize then c.uget i (ar_lt h) else #[]

theorem slotOf_empty (j : USize) : slotOf code #[] j = unknownOf code := by
  have : ¬ j < (#[] : Array (DecodedOf code)).usize := fun h => by
    have := USize.lt_iff_toNat_lt.mp h; simp at this
  simp only [slotOf, this, ↓reduceDIte]

theorem cget_eq (c : DC code) (a : UInt32) : cget code c a = slotOf code (pageOf code c (pageIdx a)) (slotIdx a) := by
  by_cases h : pageIdx a < c.usize
  · simp only [cget, pageOf, slotOf, h, ↓reduceDIte]
  · simp only [cget, pageOf, h, ↓reduceDIte, slotOf_empty]

theorem cget_key {c : DC code} {a b : UInt32} (h1 : pageIdx a = pageIdx b) (h2 : slotIdx a = slotIdx b) :
    cget code c a = cget code c b := by
  rw [cget_eq, cget_eq, h1, h2]

theorem slotOf_replicate (n : Nat) (j : USize) : slotOf code (Array.replicate n (unknownOf code)) j = unknownOf code := by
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

theorem pageOf_uset (c : DC code) (i : USize) (q : Array (DecodedOf code)) (hi : i < c.usize) (i' : USize) :
    pageOf code (c.uset i q (ar_lt hi)) i' = if i' = i then q else pageOf code c i' := by
  have hu := usize_uset c i q (ar_lt hi)
  by_cases h' : i' < c.usize
  · have h'' : i' < (c.uset i q (ar_lt hi)).usize := hu ▸ h'
    simp only [pageOf, h', h'', ↓reduceDIte, uget_uset]
  · have h'' : ¬ i' < (c.uset i q (ar_lt hi)).usize := hu ▸ h'
    have hne : i' ≠ i := fun e => h' (e ▸ hi)
    simp only [pageOf, h', h'', ↓reduceDIte, hne, ↓reduceIte]

theorem slotOf_uset (p : Array (DecodedOf code)) (j : USize) (v : DecodedOf code) (hj : j < p.usize) (j' : USize) :
    slotOf code (p.uset j v (ar_lt hj)) j' = if j' = j then v else slotOf code p j' := by
  have hu := usize_uset p j v (ar_lt hj)
  by_cases h' : j' < p.usize
  · have h'' : j' < (p.uset j v (ar_lt hj)).usize := hu ▸ h'
    simp only [slotOf, h', h'', ↓reduceDIte, uget_uset]
  · have h'' : ¬ j' < (p.uset j v (ar_lt hj)).usize := hu ▸ h'
    have hne : j' ≠ j := fun e => h' (e ▸ hj)
    simp only [slotOf, h', h'', ↓reduceDIte, hne, ↓reduceIte]

/-- Growing the table keeps every page's array (a page entry past the old end has none either way). -/
theorem pageOf_grow (c : DC code) (i i' : USize) : pageOf code (grow code c i) i' = pageOf code c i' := by
  unfold grow
  split
  · rename_i hg
    obtain ⟨hg1, hg2⟩ := hg
    have hs : (c ++ Array.replicate (i.toNat + 1 - c.size) (#[] : Array (DecodedOf code))).size = i.toNat + 1 := by
      simp only [Array.size_append, Array.size_replicate]; omega
    have hs1 : (c ++ Array.replicate (i.toNat + 1 - c.size) (#[] : Array (DecodedOf code))).size < 2 ^ 32 := by omega
    have hs0 : c.size < 2 ^ 32 := by omega
    unfold pageOf
    by_cases h1 : i'.toNat < c.size
    · have e1 : i' < (c ++ Array.replicate (i.toNat + 1 - c.size) (#[] : Array (DecodedOf code))).usize :=
        (lt_usize_iff _ _ hs1).mpr (by omega)
      have e2 : i' < c.usize := (lt_usize_iff _ _ hs0).mpr h1
      simp only [e1, e2, ↓reduceDIte, Array.uget, Array.getElem_append, h1]
    · have e2 : ¬ i' < c.usize := fun h => h1 ((lt_usize_iff _ _ hs0).mp h)
      simp only [e2, ↓reduceDIte]
      split
      · simp only [Array.uget, Array.getElem_append, h1]; simp
      · rfl
  · rfl

theorem pageOf_modTable (c : DC code) (i : USize) (f : Array (DecodedOf code) → Array (DecodedOf code))
    (hi : i < c.usize) (i' : USize) :
    pageOf code (modTable code c i f) i' = if i' = i then f (pageOf code c i) else pageOf code c i' := by
  have hu := usize_uset c i #[] (ar_lt hi)
  have h2 : i < (c.uset i #[] (ar_lt hi)).usize := hu ▸ hi
  have hp : pageOf code c i = c.uget i (ar_lt hi) := by simp only [pageOf, hi, ↓reduceDIte]
  simp only [modTable, hi, h2, ↓reduceDIte]
  rw [pageOf_uset _ _ _ h2, pageOf_uset _ _ _ hi, hp]
  split <;> rfl

theorem modTable_out (c : DC code) (i : USize) (f : Array (DecodedOf code) → Array (DecodedOf code))
    (hi : ¬ i < c.usize) : modTable code c i f = c := by
  simp only [modTable, hi, ↓reduceDIte]

theorem pageOf_out (c : DC code) (i : USize) (hi : ¬ i < c.usize) : pageOf code c i = #[] := by
  simp only [pageOf, hi, ↓reduceDIte]

theorem slotOf_fillSlot (p : Array (DecodedOf code)) (j j' : USize) (d : DecodedOf code) :
    slotOf code (fillSlot code p j d) j' = unknownOf code ∨ slotOf code (fillSlot code p j d) j' = slotOf code p j' ∨
      (j' = j ∧ slotOf code (fillSlot code p j d) j' = d) := by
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

theorem slotOf_clearSlot (p : Array (DecodedOf code)) (j j' : USize) :
    slotOf code (clearSlot code p j) j' = if j' = j then unknownOf code else slotOf code p j' := by
  unfold clearSlot
  split
  · rename_i h; rw [slotOf_uset _ _ _ h]
  · rename_i h
    split
    · rename_i e; subst e; simp only [slotOf, h, ↓reduceDIte]
    · rfl

/-- **A fill** sets the entry of its word, and keeps or drops every other entry. -/
theorem cget_cset (c : DC code) (a : UInt32) (d : DecodedOf code) (b : UInt32) :
    cget code (cset code c a d) b = unknownOf code ∨ cget code (cset code c a d) b = cget code c b ∨
      (pageIdx b = pageIdx a ∧ slotIdx b = slotIdx a ∧ cget code (cset code c a d) b = d) := by
  have hg : ∀ i', pageOf code (grow code c (pageIdx a)) i' = pageOf code c i' := pageOf_grow c (pageIdx a)
  unfold cset
  by_cases hi : pageIdx a < (grow code c (pageIdx a)).usize
  · rw [cget_eq, pageOf_modTable _ _ _ hi, hg, hg]
    split
    · rename_i e
      rcases slotOf_fillSlot (pageOf code c (pageIdx a)) (slotIdx a) (slotIdx b) d with h | h | ⟨e2, h⟩
      · exact Or.inl h
      · right; left; rw [h, cget_eq, e]
      · exact Or.inr (Or.inr ⟨e, e2, h⟩)
    · right; left; rw [cget_eq]
  · rw [modTable_out _ _ _ hi, cget_eq, cget_eq, hg]
    exact Or.inr (Or.inl rfl)

/-- **Dropping an entry** drops that word's entry and keeps every other one. -/
theorem cget_cclear (c : DC code) (a b : UInt32) :
    cget code (cclear code c a) b =
      if pageIdx b = pageIdx a ∧ slotIdx b = slotIdx a then unknownOf code else cget code c b := by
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


/-! ## The two slots of a store's 8-byte word -/

theorem slot0_toNat (ea : UInt64) : (slot0 ea).toNat = ea.toNat % 2 ^ 32 / 8 * 8 := by
  unfold slot0
  rw [UInt32.toNat_shiftLeft, UInt32.toNat_shiftRight, UInt64.toNat_toUInt32]
  simp only [Nat.shiftLeft_eq, Nat.shiftRight_eq_div_pow]
  have : (ea.toNat % 2 ^ 32) / 2 ^ (3 % 32) * 2 ^ (3 % 32) < 2 ^ 32 := by
    have := Nat.mod_lt ea.toNat (show 0 < 2 ^ 32 by decide)
    have := Nat.div_mul_le_self (ea.toNat % 2 ^ 32) (2 ^ (3 % 32))
    omega
  simp only [show (3 : UInt32).toNat % 32 = 3 from rfl] at this ⊢
  rw [Nat.mod_eq_of_lt this]

theorem slot1_toNat (ea : UInt64) : (slot0 ea + 4).toNat = (slot0 ea).toNat + 4 := by
  have h := slot0_toNat ea
  have := Nat.mod_lt ea.toNat (show 0 < 2 ^ 32 by decide)
  rw [UInt32.toNat_add, h, show (4 : UInt32).toNat = 4 from rfl]
  apply Nat.mod_eq_of_lt
  omega

/-- **After a store at the physical address `ea`**: the entries of the two 4-byte slots of `ea`'s 8-byte word are
gone, every other entry is kept. -/
theorem cget_cinval (hc : Contract code) (c : DC code) (ea : UInt64) (b : UInt32) :
    cget code (cinval code c ea) b =
      if (pageIdx b = pageIdx (slot0 ea) ∧ slotIdx b = slotIdx (slot0 ea)) ∨
          (pageIdx b = pageIdx (slot0 ea + 4) ∧ slotIdx b = slotIdx (slot0 ea + 4)) then unknownOf code
      else cget code c b := by
  unfold cinval
  dsimp only
  split
  · rename_i h
    simp only [Bool.and_eq_true] at h
    have h0 := (hc.isUnknown_iff _).mp h.1
    have h1 := (hc.isUnknown_iff _).mp h.2
    split
    · rename_i e
      rcases e with e | e
      · rw [cget_key e.1 e.2, h0]
      · rw [cget_key e.1 e.2, h1]
    · rfl
  · rw [cget_cclear, cget_cclear]
    by_cases e1 : pageIdx b = pageIdx (slot0 ea + 4) ∧ slotIdx b = slotIdx (slot0 ea + 4)
    · rw [ite_eq_left e1, ite_eq_left (Or.inr e1)]
    · rw [ite_eq_right e1]
      by_cases e0 : pageIdx b = pageIdx (slot0 ea) ∧ slotIdx b = slotIdx (slot0 ea)
      · rw [ite_eq_left e0, ite_eq_left (Or.inl e0)]
      · rw [ite_eq_right e0, ite_eq_right (fun e => e.elim e0 e1)]

/-- A 4-aligned address in the 8-byte word of `ea` has the key of one of its two slots. -/
theorem key_of_dword {b : UInt32} {ea : UInt64} (hb : b.toNat % 4 = 0) (h : b.toNat / 8 = ea.toNat / 8) :
    (pageIdx b = pageIdx (slot0 ea) ∧ slotIdx b = slotIdx (slot0 ea)) ∨
      (pageIdx b = pageIdx (slot0 ea + 4) ∧ slotIdx b = slotIdx (slot0 ea + 4)) := by
  have hb32 := b.toNat_lt
  have h0 := slot0_toNat ea
  have h1 := slot1_toNat ea
  have he : ea.toNat % 2 ^ 32 = ea.toNat := Nat.mod_eq_of_lt (by omega)
  rw [he] at h0
  rcases (by omega : b.toNat % 8 = 0 ∨ b.toNat % 8 = 4) with hm | hm
  · left; exact key_of_word (by omega)
  · right; exact key_of_word (by omega)

theorem cget_empty (a : UInt32) : cget code #[] a = unknownOf code := by
  rw [cget_eq, pageOf_out]
  · exact slotOf_empty _
  · intro h; have := USize.lt_iff_toNat_lt.mp h; simp at this

/-! ## The invariant -/

/-- **`CacheOK code c pages k`: every entry is the code's decoded instruction of the word now at its physical
address** (`unknownOf code` is no entry). -/
def CacheOK (code : CodeKnob) (c : DC code) (pages : Pages) (k : K) : Prop :=
  ∀ a : UInt32, a.toNat % 4 = 0 →
    cget code c a = unknownOf code ∨ cget code c a = decodeOf code (rd32 pages a) k

/-- The empty cache has `CacheOK`. -/
theorem cacheOK_empty (pages : Pages) (k : K) : CacheOK code #[] pages k :=
  fun a _ => Or.inl (cget_empty a)

/-- **A fill keeps `CacheOK`**: the entry recorded at an aligned key `a` is the decoded word. -/
theorem cacheOK_cset {c : DC code} {pages : Pages} {k : K} {a : UInt32} (hc : CacheOK code c pages k)
    (ha : a.toNat % 4 = 0) :
    CacheOK code (cset code c a (decodeOf code (rd32 pages a) k)) pages k := by
  intro b hb
  rcases cget_cset c a (decodeOf code (rd32 pages a) k) b with h | h | ⟨e1, e2, h⟩
  · exact Or.inl h
  · rw [h]; exact hc b hb
  · have hw := word_of_key e1 e2
    have : b = a := UInt32.toNat_inj.mp (by omega)
    subst this
    exact Or.inr h

/-- **A store keeps `CacheOK`**, with the entries of its 8-byte word dropped (`cinval`): the new pages differ from
the old only in that word, so every other word reads the same. -/
theorem cacheOK_store (hcon : Contract code) {c : DC code} {pages pages' : Pages} {k : K} {ea : UInt64}
    (hp : PagesOK pages) (hp' : PagesOK pages') (hc : CacheOK code c pages k)
    (hv : ∀ y, y / 8 ≠ ea.toNat / 8 → byteAt pages' y = byteAt pages y) :
    CacheOK code (cinval code c ea) pages' k := by
  intro b hb
  rw [cget_cinval hcon]
  split
  · exact Or.inl rfl
  · rename_i hk
    have hw : b.toNat / 8 ≠ ea.toNat / 8 := fun e => hk (key_of_dword hb e)
    have hr : rd32 pages' b = rd32 pages b := by
      rw [rd32_bytes _ hp' _ hb, rd32_bytes _ hp _ hb, hv b.toNat (by omega), hv (b.toNat + 1) (by omega),
        hv (b.toNat + 2) (by omega), hv (b.toNat + 3) (by omega)]
    rw [hr]; exact hc b hb

/-! ## One step against the code's step -/

/-- A step's result as `Fast_Engine`'s: the cache dropped, and on a fast step `k` put back (a fast step does not
change it). -/
def RC.forget (k : K) : RC code → R
  | .next pc x pages _ minstret mcycle mtime mip minc cnt => .next pc x pages minstret mcycle mtime mip minc cnt k
  | .slow r => r

/-- After a fast step, the cache agrees with the new pages (`CacheOK`); after a slow step there is nothing to keep
(the loop drops the cache). -/
def RC.cok (k : K) : RC code → Prop
  | .next _ _ pages c _ _ _ _ _ _ => CacheOK code c pages k
  | .slow _ => True

theorem forget_finC (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (minstret mcycle mtime mip : UInt64)
    (cnt : Bool) (k : K) :
    (finC code pc x pages c minstret mcycle mtime mip cnt k).forget k = fin pc x pages minstret mcycle mtime mip cnt k := by
  cases cnt <;> rfl

theorem cok_finC (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code) (minstret mcycle mtime mip : UInt64)
    (cnt : Bool) (k : K) :
    (finC code pc x pages c minstret mcycle mtime mip cnt k).cok k = CacheOK code c pages k := by
  cases cnt <;> rfl

/-- **The ends of a step, one by one**: the cache's ends of a step on a direct result are the code's step's once
the cache is dropped (the `miss` end is `miss`, which must be the slow path when the result is `miss`). -/
theorem forget_elim (r : ExecResult) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (miss : Unit → RC code)
    (hm : r = .miss → (miss ()).forget k = slowF pc x pages minstret mcycle mtime mip minc cnt k) :
    (r.elim (fun _ => finC code (pc + 4) x pages c minstret mcycle mtime mip cnt k)
        (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (fun t => finC code t x pages c minstret mcycle mtime mip cnt k)
        (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
        (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)) miss).forget k =
      r.elim (fun _ => fin (pc + 4) x pages minstret mcycle mtime mip cnt k)
        (fun rd v => fin (pc + 4) (rset x rd v) pages minstret mcycle mtime mip cnt k)
        (fun t => fin t x pages minstret mcycle mtime mip cnt k)
        (fun t rd v => fin t (rset x rd v) pages minstret mcycle mtime mip cnt k)
        (fun pages' _ => fin (pc + 4) x pages' minstret mcycle mtime mip cnt k)
        (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
        (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k) := by
  cases r <;> simp only [ExecResult.elim, forget_finC]
  · rfl
  · exact hm rfl

/-- **The ends of a step keep `CacheOK`**: a store drops the entries of its 8-byte word (from what the contract's
`store_ok` says of it, `hst`), every other end keeps the cache and the pages. -/
theorem cok_elim (hcon : Contract code) (r : ExecResult) (pc : UInt64) (x : Regs) (pages : Pages)
    (c : DC code) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (miss : Unit → RC code)
    (hp : PagesOK pages) (hc : CacheOK code c pages k)
    (hst : ∀ pages' ea, r = .store pages' ea →
      PagesOK pages' ∧ ∀ y, y / 8 ≠ ea.toNat / 8 → byteAt pages' y = byteAt pages y)
    (hm : r = .miss → (miss ()).cok k) :
    (r.elim (fun _ => finC code (pc + 4) x pages c minstret mcycle mtime mip cnt k)
        (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (fun t => finC code t x pages c minstret mcycle mtime mip cnt k)
        (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
        (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
        (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)) miss).cok k := by
  cases r <;> simp only [ExecResult.elim, cok_finC]
  · exact hc
  · exact hc
  · exact hc
  · exact hc
  · rename_i pages' ea
    obtain ⟨hp', hv⟩ := hst pages' ea rfl
    exact cacheOK_store hcon hp hp' hc hv
  · exact True.intro
  · exact hm rfl

theorem missC_forget (hcon : Contract code) (pc : UInt64) (a : UInt32) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) :
    (missC code pc a x pages c minstret mcycle mtime mip minc cnt k).forget k =
      (resultOf code (decodeOf code (rd32 pages a) k) pc x pages k).elim
        (fun _ => fin (pc + 4) x pages minstret mcycle mtime mip cnt k)
        (fun rd v => fin (pc + 4) (rset x rd v) pages minstret mcycle mtime mip cnt k)
        (fun t => fin t x pages minstret mcycle mtime mip cnt k)
        (fun t rd v => fin t (rset x rd v) pages minstret mcycle mtime mip cnt k)
        (fun pages' _ => fin (pc + 4) x pages' minstret mcycle mtime mip cnt k)
        (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k)
        (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k) := by
  unfold missC
  rw [hcon.exec_result]
  exact forget_elim _ _ _ _ _ _ _ _ _ _ _ _ _ fun _ => rfl

theorem missC_cok (hcon : Contract code) (pc : UInt64) (a : UInt32) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (hp : PagesOK pages)
    (hc : CacheOK code c pages k) (ha : a.toNat % 4 = 0) :
    (missC code pc a x pages c minstret mcycle mtime mip minc cnt k).cok k := by
  unfold missC
  rw [hcon.exec_result]
  exact cok_elim hcon _ _ _ _ _ _ _ _ _ _ _ _ _ hp (cacheOK_cset hc ha)
    (fun pages' ea h => hcon.store_ok _ _ _ _ _ _ _ h hp) fun _ => trivial

/-- **The simulation step: under `CacheOK`, a step of the cache dispatch is the code's step**, the cache dropped.
A hit is the decoded word's instruction by `CacheOK`; a miss decodes it. -/
theorem stepC_sim (hcon : Contract code) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (hc : CacheOK code c pages k) :
    (stepC code pc x pages c minstret mcycle mtime mip minc cnt k).forget k =
      stepOf code pc x pages minstret mcycle mtime mip minc cnt k := by
  rw [hcon.stepOf_eq]
  unfold stepC
  dsimp only
  split
  · split
    · rename_i hr
      have ha := key_mod4_of_ramOK hr
      rw [hcon.exec_result]
      by_cases hs : cget code c (xlF k.hot pages pc).toUInt32 = unknownOf code
      · rw [hs, (hcon.result_miss _ _ _ _ _).mpr rfl]
        exact missC_forget hcon ..
      · have hd := (hc _ ha).resolve_left hs
        rw [hd]
        exact forget_elim _ _ _ _ _ _ _ _ _ _ _ _ _ fun hr' =>
          absurd ((hcon.result_miss _ _ _ _ _).mp hr') (hd ▸ hs)
    · rfl
  · rfl

/-- **Every fast step keeps `CacheOK`** for its new pages. -/
theorem stepC_ok (hcon : Contract code) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (hp : PagesOK pages)
    (hc : CacheOK code c pages k) :
    (stepC code pc x pages c minstret mcycle mtime mip minc cnt k).cok k := by
  unfold stepC
  dsimp only
  split
  · split
    · rename_i hr
      have ha := key_mod4_of_ramOK hr
      rw [hcon.exec_result]
      apply cok_elim hcon _ _ _ _ _ _ _ _ _ _ _ _ _ hp hc
      · intro pages' ea hst
        rcases hc _ ha with hs | hs
        · rw [hs, (hcon.result_miss _ _ _ _ _).mpr rfl] at hst
          cases hst
        · rw [hs] at hst
          exact hcon.store_ok _ _ _ _ _ _ _ hst hp
      · intro _
        exact missC_cok hcon _ _ _ _ _ _ _ _ _ _ _ _ hp hc ha
    · trivial
  · trivial

/-! ## The run -/

/-- **The loop is the step dispatch's loop**, from a state with `Fast_Engine`'s invariant whose cache has
`CacheOK`, once HTIF's `done` has been tested (false). -/
theorem loopC_eq (hcon : Contract code) : ∀ (n : Nat) (m : M) (c : DC code), Inv m → CacheOK code c m.pages m.k →
    m.k.hot.done = false →
    loopC code m.pc m.x m.pages c m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n =
      Step_Dispatch.loop code m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
  | 0, _, _, _, _, _ => rfl
  | n + 1, m, c, hi, hc, hd => by
    have hsim := stepC_sim hcon m.pc m.x m.pages c m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k hc
    have hok := stepC_ok hcon m.pc m.x m.pages c m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k hi.pages hc
    have hspec := hcon.step_spec m hi
    rw [← hsim] at hspec
    simp only [loopC, Step_Dispatch.loop, hd, Bool.false_eq_true, ↓reduceIte]
    rw [← hsim]
    generalize stepC code m.pc m.x m.pages c m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k = r at hok hspec ⊢
    cases r with
    | next pc x pages c' minstret mcycle mtime mip minc cnt =>
      exact loopC_eq hcon n ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, m.k⟩ c' hspec.1 hok hd
    | slow r =>
      simp only [RC.forget] at hspec ⊢
      cases r with
      | next pc x pages minstret mcycle mtime mip minc cnt k' =>
        have hi' : Inv ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k'⟩ := hspec.1
        cases n with
        | zero => simp [loopC, Step_Dispatch.loop]
        | succ n' =>
          by_cases hd' : k'.hot.done = true
          · simp [hd', Step_Dispatch.loop]
          · have hd'' : k'.hot.done = false := by simpa using hd'
            simp only [hd'', Bool.false_and, Bool.false_eq_true, ↓reduceIte]
            exact loopC_eq hcon (n' + 1) ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k'⟩ #[] hi'
              (cacheOK_empty _ _) hd''
      | nextS pc x pages minstret mcycle mtime mip minc cnt k' =>
        have hi' : Inv ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k'⟩ := hspec.1
        cases n with
        | zero => simp [loopC, Step_Dispatch.loop]
        | succ n' =>
          by_cases hd' : k'.hot.done = true
          · simp [hd', Step_Dispatch.loop]
          · have hd'' : k'.hot.done = false := by simpa using hd'
            simp only [hd'', Bool.false_and, Bool.false_eq_true, ↓reduceIte]
            exact loopC_eq hcon (n' + 1) ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k'⟩ #[] hi'
              (cacheOK_empty _ _) hd''

/-- **The cache dispatch's run is the step dispatch's run**, from every state with `Fast_Engine`'s invariant, for
every code with the contract. -/
theorem run_eq (hcon : Contract code) (m : M) (h : Inv m) (n : Nat) :
    Cache_Dispatch.run code m n = Step_Dispatch.run code m n := by
  unfold Cache_Dispatch.run Step_Dispatch.run
  cases n with
  | zero => simp [loopC, Step_Dispatch.loop]
  | succ n =>
    by_cases hd : m.k.hot.done = true
    · simp [hd, Step_Dispatch.loop]
    · have hd' : m.k.hot.done = false := by simpa using hd
      simp only [hd', Bool.false_and, Bool.false_eq_true, ↓reduceIte]
      exact loopC_eq hcon (n + 1) m #[] h (cacheOK_empty _ _) hd'

/-- The counting loop runs as the loop: the same state, stop reason and steps left. -/
theorem loopCStats_loopC : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) (slow : Nat),
    ((loopCStats code pc x pages c minstret mcycle mtime mip minc cnt k slow n).1,
      (loopCStats code pc x pages c minstret mcycle mtime mip minc cnt k slow n).2.1,
      (loopCStats code pc x pages c minstret mcycle mtime mip minc cnt k slow n).2.2.1) =
      loopC code pc x pages c minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, c, minstret, mcycle, mtime, mip, minc, cnt, k, slow => by
    simp only [loopCStats, loopC]
    cases stepC code pc x pages c minstret mcycle mtime mip minc cnt k with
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

/-- The counting run runs as the run. -/
theorem runStats_run (m : M) (n : Nat) :
    ((Cache_Dispatch.runStats code m n).1, (Cache_Dispatch.runStats code m n).2.1,
      (Cache_Dispatch.runStats code m n).2.2.1) = Cache_Dispatch.run code m n := by
  unfold Cache_Dispatch.runStats Cache_Dispatch.run
  split
  · rfl
  · exact loopCStats_loopC n _ _ _ _ _ _ _ _ _ _ _ _

end LIFTRV64Sail.Cache_Dispatch
