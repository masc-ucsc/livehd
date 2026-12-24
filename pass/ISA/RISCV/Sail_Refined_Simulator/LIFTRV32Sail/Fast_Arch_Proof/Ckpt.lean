/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: checkpoints restore what they saved (`lift-ckpt v1`, milestone M6)

`restore_save`: for every state with `Fast_Engine`'s invariant (`Inv`), `restore (save m) = .ok m`. So
a run resumed from a checkpoint is the run that was saved, exactly, on every engine whose state is `M`,
and the engine contract's `ckpt` field holds for them (`EngineSound.lean`).

The proof decodes the bytes `encode` writes, field by field: each number's bytes give the number back
(`decN_encN`), the registers' list gives the array back, and the pages: the written pages (4096 bytes
each), set into the empty pages at their indices, give the pages back, since every other page is empty
(`PagesOK`). The bounds of the HTIF window, which are not stored, are the invariant's `hb`.
-/
import LIFTRV32Sail.Fast_Engine.Ckpt
import LIFTRV32Sail.Fast_Arch_Proof.Slow

namespace LIFTRV32Sail.Fast_Arch_Proof

open LIFTRV LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Engine.Ckpt

/-! ## Numbers -/

theorem length_encN : ∀ (n v : Nat), (encN n v).length = n
  | 0, _ => rfl
  | n + 1, v => by simp [encN, length_encN n]

theorem decN_encN : ∀ (n v : Nat) (l : List UInt8), decN n (encN n v ++ l) = some (v % 256 ^ n, l)
  | 0, v, l => by simp [encN, decN, Nat.mod_one]
  | n + 1, v, l => by
    simp only [encN, List.cons_append, decN, decN_encN n (v / 256) l, Option.map_some, UInt8.toNat_ofNat',
      Nat.reducePow, Option.some.injEq, Prod.mk.injEq, and_true]
    rw [Nat.pow_succ', Nat.mod_mul]

theorem decN_encN_lt {n v : Nat} (h : v < 256 ^ n) (l : List UInt8) : decN n (encN n v ++ l) = some (v, l) := by
  rw [decN_encN, Nat.mod_eq_of_lt h]

theorem takeN_append : ∀ (xs l : List UInt8), takeN xs.length (xs ++ l) = some (xs, l)
  | [], l => rfl
  | b :: xs, l => by simp [takeN, takeN_append xs l]

theorem dec32_enc32 (v : UInt32) (l : List UInt8) : dec32 (enc32 v ++ l) = some (v, l) := by
  simp only [dec32, enc32, decN_encN_lt (show v.toNat < 256 ^ 4 from v.toNat_lt_size), Option.map_some,
    Nat.toUInt32_eq, UInt32.ofNat_toNat]

theorem dec64_enc64 (v : UInt64) (l : List UInt8) : dec64 (enc64 v ++ l) = some (v, l) := by
  simp only [dec64, enc64, decN_encN_lt (show v.toNat < 256 ^ 8 from v.toNat_lt_size), Option.map_some,
    Nat.toUInt64_eq, UInt64.ofNat_toNat]

theorem decB_encB (b : Bool) (l : List UInt8) : decB (encB b ++ l) = some (b, l) := by
  cases b <;> simp [decB, encB, decN_encN_lt]

theorem decBV_encBV {w : Nat} (n : Nat) (v : BitVec w) (hw : 2 ^ w ≤ 256 ^ n) (l : List UInt8) :
    decBV w n (encBV n v ++ l) = some (v, l) := by
  simp only [decBV, encBV, decN_encN_lt (Nat.lt_of_lt_of_le v.isLt hw), Option.map_some, BitVec.ofNat_toNat,
    BitVec.setWidth_eq]

theorem decPriv_enc (p : Priv) (l : List UInt8) : decPriv (encN 1 (privByte p) ++ l) = some (p, l) := by
  cases p <;> simp [decPriv, privByte, decN_encN_lt]

/-! ## Lists and records -/

theorem decList_flatMap {α : Type} (p : List UInt8 → Option (α × List UInt8)) (e : α → List UInt8)
    (hp : ∀ a l, p (e a ++ l) = some (a, l)) :
    ∀ (xs : List α) (l : List UInt8), decList p xs.length (xs.flatMap e ++ l) = some (xs, l)
  | [], l => rfl
  | a :: xs, l => by
    simp only [List.length_cons, List.flatMap_cons, List.append_assoc, decList, hp, decList_flatMap p e hp xs l,
      Option.map_some]

theorem decHtif_encHtif (h : RV32_Arch_Model.Htif) (l : List UInt8) : decHtif (encHtif h ++ l) = some (h, l) := by
  obtain ⟨tb, tohost, done, exit_code, cmd_write, payload_writes⟩ := h
  have h64 : ∀ (v : BitVec 64) l, decBV 64 8 (encBV 8 v ++ l) = some (v, l) := fun v l => decBV_encBV 8 v (by decide) l
  have h34 : ∀ (v : BitVec 34) l, decBV 34 8 (encBV 8 v ++ l) = some (v, l) := fun v l => decBV_encBV 8 v (by decide) l
  have h1 : ∀ (v : BitVec 1) l, decBV 1 1 (encBV 1 v ++ l) = some (v, l) := fun v l => decBV_encBV 1 v (by decide) l
  have h4 : ∀ (v : BitVec 4) l, decBV 4 1 (encBV 1 v ++ l) = some (v, l) := fun v l => decBV_encBV 1 v (by decide) l
  have z0 : ∀ l, decN 1 (encN 1 0 ++ l) = some (0, l) := fun l => decN_encN_lt (by decide) l
  have z1 : ∀ l, decN 1 (encN 1 1 ++ l) = some (1, l) := fun l => decN_encN_lt (by decide) l
  cases tb <;> simp only [decHtif, encHtif, List.append_assoc, z0, z1, h34, h64, h1, h4, decB_encB,
      Option.map_some, Option.bind_eq_bind, Option.bind_some]

theorem decK_encK (k : K) (hb : (k.hlo, k.hhi) = hBounds k.htif.tohost_base) (l : List UInt8) :
    decK (encK k ++ l) = some (k, l) := by
  simp only [decK, encK, List.append_assoc, dec32_enc32, dec64_enc64, decPriv_enc, decHtif_encHtif,
    Option.bind_eq_bind, Option.bind_some]
  rw [← hb]

/-! ## The pages -/

/-- A written page's bytes, set at its index. -/
def setPage (pages acc : Pages) (i : Nat) : Pages := acc.setIfInBounds i pages[i]!

theorem decPagesAux_flatMap (pages : Pages) :
    ∀ (L : List Nat) (acc : Pages) (l : List UInt8), acc.size = nPages → (∀ i ∈ L, i < nPages) →
      (∀ i ∈ L, pages[i]!.size = 4096) →
      decPagesAux L.length acc (L.flatMap (encPage pages) ++ l) = some (L.foldl (setPage pages) acc, l)
  | [], acc, l, _, _, _ => rfl
  | i :: L, acc, l, hs, hi, hp => by
    have hi0 : i < nPages := hi i (List.mem_cons_self ..)
    have hlen : pages[i]!.data.toList.length = 4096 := by
      rw [Array.length_toList]; exact hp i (List.mem_cons_self ..)
    have h32 : i < 256 ^ 4 := Nat.lt_of_lt_of_le hi0 (by decide)
    have ht := takeN_append pages[i]!.data.toList (List.flatMap (encPage pages) L ++ l)
    rw [hlen] at ht
    simp only [List.length_cons, List.flatMap_cons, encPage, List.append_assoc, decPagesAux,
      decN_encN_lt h32, ht, hs, hi0, ↓reduceIte, List.foldl_cons]
    have e : (⟨pages[i]!.data.toList.toArray⟩ : ByteArray) = pages[i]! := by rw [Array.toArray_toList]
    rw [e]
    exact decPagesAux_flatMap pages L _ l (by simp [hs]) (fun j hj => hi j (List.mem_cons_of_mem _ hj))
      (fun j hj => hp j (List.mem_cons_of_mem _ hj))

theorem foldl_setPage (pages : Pages) :
    ∀ (L : List Nat) (acc : Pages) (j : Nat),
      (L.foldl (setPage pages) acc)[j]? = if j ∈ L then (if j < acc.size then some pages[j]! else none) else acc[j]?
  | [], acc, j => by simp
  | i :: L, acc, j => by
    rw [List.foldl_cons, foldl_setPage pages L, setPage, Array.size_setIfInBounds, Array.getElem?_setIfInBounds]
    by_cases hj : j ∈ L
    · simp [hj]
    · by_cases hij : i = j
      · subst hij; simp [hj]
      · simp [hj, hij, Ne.symm hij]

theorem bytes_empty {p : ByteArray} (h : p.size = 0) : p = ByteArray.empty := by
  obtain ⟨d⟩ := p
  simp only [ByteArray.size] at h
  rw [Array.eq_empty_of_size_eq_zero h]
  rfl

theorem foldl_written (pages : Pages) (hp : PagesOK pages) :
    (written pages).foldl (setPage pages) emptyPages = pages := by
  apply Array.ext_getElem?
  intro j
  rw [foldl_setPage]
  have hes : emptyPages.size = nPages := by simp [emptyPages]
  simp only [written, List.mem_filter, List.mem_range, beq_iff_eq, hes, hp.1]
  by_cases hj : j < nPages
  · have hjs : j < pages.size := hp.1 ▸ hj
    rw [getElem!_pos pages j hjs, getElem?_pos pages j hjs]
    by_cases h4 : pages[j].size = 4096
    · simp [hj, h4]
    · have h0 : pages[j].size = 0 := (hp.2 j hjs).resolve_right h4
      simp only [hj, h4, and_false, ↓reduceIte]
      rw [bytes_empty h0]
      simp [emptyPages, hj]
  · have hjs : ¬ j < pages.size := hp.1 ▸ hj
    simp [hj, hjs, emptyPages]

theorem decPages_encPages (pages : Pages) (hp : PagesOK pages) (l : List UInt8) :
    decPages (encPages pages ++ l) = some (pages, l) := by
  have hw : ∀ i ∈ written pages, i < nPages ∧ pages[i]!.size = 4096 := by
    intro i hi
    simp only [written, List.mem_filter, List.mem_range, beq_iff_eq] at hi
    exact ⟨hp.1 ▸ hi.1, hi.2⟩
  have h1 : (written pages).length ≤ nPages :=
    Nat.le_trans (List.length_filter_le _ _) (by simp [hp.1])
  have hlen : (written pages).length < 256 ^ 4 := Nat.lt_of_le_of_lt h1 (by unfold nPages; decide)
  simp only [decPages, encPages, List.append_assoc, decN_encN_lt hlen]
  rw [decPagesAux_flatMap pages _ _ _ (by simp [emptyPages]) (fun i hi => (hw i hi).1)
    (fun i hi => (hw i hi).2), foldl_written pages hp]

/-! ## A state -/

theorem decode_encode (m : M) (h : Inv m) : decode (encode m) = some m := by
  obtain ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ := m
  obtain ⟨hx0, hp, hb⟩ := h
  simp only at hx0 hp hb
  have hxl : x.toList.length = 33 := by simp
  have hhd : x.toList.head? = some 0 := by
    rw [List.head?_eq_getElem?, Vector.toList, Array.getElem?_toList, hx0]
  have e := decList_flatMap dec32 enc32 dec32_enc32 x.toList
  rw [hxl] at e
  have hv : (⟨x.toList.toArray, by simp⟩ : Regs) = x := by
    apply Vector.toArray_inj.mp; simp [Vector.toList]
  simp only [decode, encode, List.append_assoc, takeN_append, bne_self_eq_false, dec32_enc32, dec64_enc64,
    decB_encB, decK_encK k hb, decPages_encPages pages hp, e, hhd, hxl, Bool.false_eq_true, ↓reduceIte,
    ↓reduceDIte, decN_encN_lt (show 33 < 256 ^ 4 by decide), Option.bind_eq_bind, Option.bind_some, Vector.size,
    hv]

/-- **A checkpoint restores the state it saved**: for every state with `Fast_Engine`'s invariant,
`restore (save m) = .ok m`. -/
theorem restore_save (m : M) (h : Inv m) : restore (save m) = .ok m := by
  have hd : (save m).data.toList = encode m := rfl
  have hm : (encode m).take magic.length = magic := by
    simp only [encode, List.append_assoc]
    exact List.take_left
  simp only [restore, hd, hm, bne_self_eq_false, Bool.false_eq_true, ↓reduceIte, decode_encode m h]

end LIFTRV32Sail.Fast_Arch_Proof
