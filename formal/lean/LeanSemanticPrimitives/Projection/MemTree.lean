/-
# Memory images as balanced trees: the tree, its walk and its update

A memory image's words can sit at the leaves of a balanced binary tree instead of a cons chain
(`ObjectLanguageSemantics`: `memTreeTag`, `MemTree.get`, `MemTree.set`, `MemTree.bld`). A read
or a write then walks `h` levels, the tree's height, where a chain costs the whole table.

This module proves what the primitives and the codec need about the tree itself:

* `height_ge`: a tree of height `MemTree.height n` has room for `n` words;
* `get_bld`: the walk to word `x` of `bld g pad h` finds `g x` (`pad` past the words);
* `set_bld`: replacing word `x` of `bld g pad h` is `bld` of the updated words;
* `bldA_eq`: the array builder (`bldA`, which compiled code runs) builds `bld`'s tree.

`g` gives the words by index: `some` for the words `0 .. n-1`, `none` past them (`Pref`).
Mathlib-free; the axioms are audited at the end.
-/
import LeanSemanticPrimitives.Projection.ObjectLanguageSemantics
import LeanSemanticPrimitives.Projection.AxiomGate

namespace Projection
namespace MemTree

/-- `g` holds a prefix of the indices: once an index has no word, no later one has. -/
def Pref (g : Nat → Option Val) : Prop := ∀ j k, j ≤ k → g j = none → g k = none

theorem pref_even {g : Nat → Option Val} (h : Pref g) : Pref (fun k => g (2 * k)) :=
  fun j k hjk hj => h (2 * j) (2 * k) (by omega) hj

theorem pref_odd {g : Nat → Option Val} (h : Pref g) : Pref (fun k => g (2 * k + 1)) :=
  fun j k hjk hj => h (2 * j + 1) (2 * k + 1) (by omega) hj

/-- A tree of height `height n` has room for `n` words. -/
theorem height_ge (n : Nat) : n ≤ 2 ^ height n := by
  unfold height
  split
  · rename_i h; simp; omega
  · have := Nat.lt_log2_self (n := n - 1)
    omega

@[simp] theorem get_zero (t : Val) (x : Nat) : get t x 0 = t := by
  cases t <;> rfl

/-- A leaf that is not a node ends the walk. -/
theorem get_leaf {t : Val} (ht : ∀ l r, t ≠ .cons l r) (x h : Nat) : get t x h = t := by
  cases h with
  | zero => exact get_zero t x
  | succ h =>
    cases t with
    | cons l r => exact absurd rfl (ht l r)
    | _ => rfl

theorem set_leaf {t : Val} (ht : ∀ l r, t ≠ .cons l r) (x : Nat) (v : Val) (h : Nat) :
    set t x v (h + 1) = t := by
  cases t with
  | cons l r => exact absurd rfl (ht l r)
  | _ => rfl

private theorem two_mul_half_even {x : Nat} (h : x % 2 = 0) : 2 * (x / 2) = x := by omega
private theorem two_mul_half_odd {x : Nat} (h : ¬ x % 2 = 0) : 2 * (x / 2) + 1 = x := by omega

/-- **The walk finds the word.** In a tree built by `bld` from words `g` (a prefix), the walk to
word `x` (below `2 ^ h`) finds `g x`, or the pad past the words. -/
theorem get_bld {pad : Val} (hpad : ∀ l r, pad ≠ .cons l r) :
    ∀ (h : Nat) (g : Nat → Option Val) (x : Nat), Pref g → x < 2 ^ h →
      get (bld g pad h) x h = (g x).getD pad
  | 0, g, x, _, hx => by
    have : x = 0 := by simp at hx; omega
    subst this; rw [get_zero]; rfl
  | h + 1, g, x, hg, hx => by
    unfold bld
    cases hg0 : g 0 with
    | none =>
      simp only
      rw [get_leaf hpad, hg 0 x (Nat.zero_le _) hg0]
      rfl
    | some v0 =>
      simp only [get]
      have hx2 : x / 2 < 2 ^ h := by rw [Nat.pow_succ] at hx; omega
      split
      · rename_i he
        rw [get_bld hpad h _ (x / 2) (pref_even hg) hx2, two_mul_half_even he]
      · rename_i ho
        rw [get_bld hpad h _ (x / 2) (pref_odd hg) hx2, two_mul_half_odd ho]

/-- The words `g` with word `x` replaced by `v`. -/
def upd (g : Nat → Option Val) (x : Nat) (v : Val) : Nat → Option Val :=
  fun k => if k = x then some v else g k

theorem pref_upd {g : Nat → Option Val} (hg : Pref g) {x : Nat} (hx : (g x).isSome) (v : Val) :
    Pref (upd g x v) := by
  intro j k hjk hj
  unfold upd at hj ⊢
  by_cases hjx : j = x
  · simp [hjx] at hj
  · simp only [hjx, ite_false] at hj
    by_cases hkx : k = x
    · subst hkx
      have := hg j k hjk hj
      rw [this] at hx; simp at hx
    · simp only [hkx, ite_false]; exact hg j k hjk hj

/-- **The update is the tree of the updated words.** Replacing word `x` (one the tree holds) of a
tree `bld` built is `bld` of the words with word `x` replaced. -/
theorem set_bld {pad : Val} :
    ∀ (h : Nat) (g : Nat → Option Val) (x : Nat) (v : Val), Pref g → x < 2 ^ h → (g x).isSome →
      set (bld g pad h) x v h = bld (upd g x v) pad h
  | 0, g, x, v, _, hx, _ => by
    have : x = 0 := by simp at hx; omega
    subst this
    simp [set, bld, upd]
  | h + 1, g, x, v, hg, hx, hs => by
    have hx2 : x / 2 < 2 ^ h := by rw [Nat.pow_succ] at hx; omega
    -- the tree holds word 0, since it holds word x
    have hg0 : (g 0).isSome := by
      cases h0 : g 0 with
      | none => rw [hg 0 x (Nat.zero_le _) h0] at hs; simp at hs
      | some _ => rfl
    have hu0 : (upd g x v 0).isSome := by
      unfold upd; split <;> simp_all
    obtain ⟨w0, hw0⟩ := Option.isSome_iff_exists.mp hg0
    obtain ⟨u0, hu0'⟩ := Option.isSome_iff_exists.mp hu0
    unfold bld
    rw [hw0, hu0']
    simp only [set]
    split
    · rename_i he
      have hl : (fun k => upd g x v (2 * k)) = upd (fun k => g (2 * k)) (x / 2) v := by
        funext k
        unfold upd
        by_cases hk : k = x / 2
        · subst hk; rw [two_mul_half_even he]; simp
        · have : ¬ 2 * k = x := by omega
          simp [hk, this]
      have hr : (fun k => upd g x v (2 * k + 1)) = (fun k => g (2 * k + 1)) := by
        funext k
        unfold upd
        have : ¬ 2 * k + 1 = x := by omega
        simp [this]
      rw [hl, hr, set_bld h _ (x / 2) v (pref_even hg) hx2 (by rw [two_mul_half_even he]; exact hs)]
    · rename_i ho
      have hl : (fun k => upd g x v (2 * k)) = (fun k => g (2 * k)) := by
        funext k
        unfold upd
        have : ¬ 2 * k = x := by omega
        simp [this]
      have hr : (fun k => upd g x v (2 * k + 1)) = upd (fun k => g (2 * k + 1)) (x / 2) v := by
        funext k
        unfold upd
        by_cases hk : k = x / 2
        · subst hk; rw [two_mul_half_odd ho]; simp
        · have : ¬ 2 * k + 1 = x := by omega
          simp [hk, this]
      rw [hl, hr, set_bld h _ (x / 2) v (pref_odd hg) hx2 (by rw [two_mul_half_odd ho]; exact hs)]

/-- **The array builder builds the specification's tree.** -/
theorem bldA_eq (a : Array Val) (pad : Val) :
    ∀ (h s st : Nat), bldA a pad s st h = bld (fun k => a[s + st * k]?) pad h
  | 0, s, st => by
    simp [bldA, bld, Array.getD_eq_getD_getElem?]
  | h + 1, s, st => by
    unfold bldA bld
    simp only [Nat.mul_zero, Nat.add_zero]
    by_cases hs : s < a.size
    · simp only [hs, ite_true, Array.getElem?_eq_getElem hs]
      rw [bldA_eq a pad h s (2 * st), bldA_eq a pad h (s + st) (2 * st)]
      congr 1
      · congr 1; funext k; congr 2
        rw [Nat.mul_assoc, Nat.mul_left_comm]
      · congr 1; funext k; congr 1
        rw [Nat.mul_add, Nat.mul_one, Nat.mul_assoc, Nat.mul_left_comm st 2 k]
        omega
    · simp only [hs, ite_false, Array.getElem?_eq_none (Nat.le_of_not_lt hs)]

end MemTree
end Projection

#audit_axioms Projection.MemTree.height_ge
#audit_axioms Projection.MemTree.get_bld
#audit_axioms Projection.MemTree.set_bld
#audit_axioms Projection.MemTree.bldA_eq
