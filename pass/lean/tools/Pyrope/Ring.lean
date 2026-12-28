import LeanSemanticPrimitives.SemanticPrimitives
import LeanSemanticPrimitives.Translation.OpSpec
import LeanSemanticPrimitives.Translation.LegacyMem

/-!
# Ring buffers in an exported model: masks, pointers and memories

A FIFO in a memory keeps a read and a write pointer of `b` bits that wrap (`wrap rd += 1`), a count,
and a memory of `2^b` entries. Its exported model writes the wrap as a mask of the low bits
(`sem_get_mask y (2^k - 1)`), compares the pointers and counts as bit vectors, and reads and writes
the memory as an `LMem` (`Translation/LegacyMem`). The facts a proof about it needs:

- `get_mask_low`: a mask whose value is `2^k - 1` keeps the low `k` bits (`setWidth k`): the
  model's wrap of a sum to `k` bits.
- `ring_add`: a pointer `rd` plus `j` wraps: `(rd + j).toNat = (rd.toNat + j) % 2^b`.
- `ring_slot_ne`: two slots `rd + j` and `rd + j'` of a ring with `j, j' < 2^b` differ when `j ≠ j'`:
  a write at the tail (`rd + n`) leaves every slot of the queue (`rd + j`, `j < n`) as it was.
- `count_diff`: the 32-bit difference of two counters that wrap is the count while it is below 2^32.
- `add_ofNat_inj`, `add_ofNat_add`: `a + j` and `a + j'` in a ring of `2^w` are the same only for the
  same `j` below `2^w`, and offsets add: a counter `del + n`, a pointer `rd + j`.

Pure Lean (no Mathlib).
-/

namespace Pyrope.Ring

/-- **The model's wrap**: a mask whose value is `2^k - 1` (`k` no wider than the mask) keeps the low
`k` bits. -/
theorem get_mask_low {w wm : Nat} (y : BitVec w) (m : BitVec wm) (k : Nat) (hk : k ≤ wm)
    (hm : m.toNat = 2 ^ k - 1) : (sem_get_mask y m : BitVec k) = y.setWidth k := by
  apply BitVec.eq_of_getLsbD_eq
  intro j hj
  have hbits : ∀ i, m.getLsbD i = (decide (0 ≤ i) && decide (i < 0 + k)) := by
    intro i
    rw [BitVec.getLsbD, hm, Nat.testBit_two_pow_sub_one]
    by_cases h : i < k
    · simp [h]
    · simp [h]
  rw [OpSpec.sem_get_mask_getLsbD, OpSpec.mask_indices_range _ hbits, OpSpec.range'_getElem?,
    BitVec.getLsbD_setWidth]
  simp [hj]

/-- A pointer of `b` bits plus `j` wraps around `2^b`. -/
theorem ring_add {b : Nat} (rd : BitVec b) (j : Nat) :
    (rd + BitVec.ofNat b j).toNat = (rd.toNat + j) % 2 ^ b := by
  rw [BitVec.toNat_add, BitVec.toNat_ofNat, Nat.add_mod, Nat.mod_mod, ← Nat.add_mod]

/-- Two slots of a ring at different distances below `2^b` from the same pointer differ. -/
theorem ring_slot_ne {b : Nat} (rd : BitVec b) (j j' : Nat) (hj : j < 2 ^ b) (hj' : j' < 2 ^ b)
    (hne : j ≠ j') : rd + BitVec.ofNat b j ≠ rd + BitVec.ofNat b j' := by
  intro h
  have h1 := congrArg BitVec.toNat h
  rw [ring_add, ring_add] at h1
  have := rd.isLt
  rcases Nat.lt_or_ge (rd.toNat + j) (2 ^ b) with a | a <;>
    rcases Nat.lt_or_ge (rd.toNat + j') (2 ^ b) with c | c
  · rw [Nat.mod_eq_of_lt a, Nat.mod_eq_of_lt c] at h1; omega
  · rw [Nat.mod_eq_of_lt a, Nat.mod_eq_sub_mod c, Nat.mod_eq_of_lt (by omega)] at h1; omega
  · rw [Nat.mod_eq_sub_mod a, Nat.mod_eq_of_lt (by omega), Nat.mod_eq_of_lt c] at h1; omega
  · rw [Nat.mod_eq_sub_mod a, Nat.mod_eq_of_lt (by omega), Nat.mod_eq_sub_mod c,
      Nat.mod_eq_of_lt (by omega)] at h1; omega

/-- **The count of two 32-bit counters that wrap**: `acc - del` as bit vectors is the number of
tokens in flight while it is below 2^32. -/
theorem count_diff (acc del : Nat) (h : del ≤ acc) (hc : acc - del < 2 ^ 32) :
    (BitVec.ofNat 32 acc - BitVec.ofNat 32 del).toNat = acc - del := by
  rw [BitVec.toNat_sub, BitVec.toNat_ofNat, BitVec.toNat_ofNat]
  have : (2 : Nat) ^ 32 = 4294967296 := by decide
  rw [this] at hc ⊢
  omega

/-- `a + j` and `a + j'` in a ring of `2^w` are the same only for the same `j` below `2^w`. -/
theorem add_ofNat_inj {w : Nat} (a : BitVec w) (j j' : Nat) (hj : j < 2 ^ w) (hj' : j' < 2 ^ w)
    (h : a + BitVec.ofNat w j = a + BitVec.ofNat w j') : j = j' := by
  have := congrArg BitVec.toNat h
  rw [ring_add, ring_add] at this
  have ha := a.isLt
  rcases Nat.lt_or_ge (a.toNat + j) (2 ^ w) with h1 | h1 <;>
    rcases Nat.lt_or_ge (a.toNat + j') (2 ^ w) with h2 | h2
  · rw [Nat.mod_eq_of_lt h1, Nat.mod_eq_of_lt h2] at this; omega
  · rw [Nat.mod_eq_of_lt h1, Nat.mod_eq_sub_mod h2, Nat.mod_eq_of_lt (by omega)] at this; omega
  · rw [Nat.mod_eq_sub_mod h1, Nat.mod_eq_of_lt (by omega), Nat.mod_eq_of_lt h2] at this; omega
  · rw [Nat.mod_eq_sub_mod h1, Nat.mod_eq_of_lt (by omega), Nat.mod_eq_sub_mod h2,
      Nat.mod_eq_of_lt (by omega)] at this; omega

/-- Offsets in a ring add. -/
theorem add_ofNat_add {w : Nat} (a : BitVec w) (j j' : Nat) :
    a + BitVec.ofNat w j + BitVec.ofNat w j' = a + BitVec.ofNat w (j + j') := by
  rw [BitVec.add_assoc, BitVec.ofNat_add]

end Pyrope.Ring
