import LeanSemanticPrimitives.SemanticPrimitives
import LeanSemanticPrimitives.Translation.LegacyFast

/-!
# Facts about the exported model's operators

`U_next` and `U_comb` are let chains over the operators of `LeanSemanticPrimitives`
(`bv_zext`, `bool_to_bv1`, `bitvec_nonzero`, `sem_get_mask`, `lmux`, `flop_next`). A one-cycle fact
of a small unit (the steps of an invariant, a goal's bit) is closed by splitting its one- and
two-bit inputs and state into their values and simplifying. These lemmas make that work:
- `bv1_cases`, `bv2_cases`: every one-bit (two-bit) vector is one of its values.
- `bv_zext_self`: a zero extension to the same width is the identity, so values of any width
  stay symbolic through the model's casts.
- `one_or`, `or_one`, `zero_and`, `and_zero`, `one_and`, `and_one`: one-bit `|||` and `&&&` with a
  constant.

The tactic that closes such a fact, once the small values are split (see the worked examples in
`tests/examples`):

    simp (config := { decide := true }) [U_next, U_comb, flop_next, bool_to_bv1, bitvec_nonzero] at * <;>
      simp_all

`decide := true` evaluates the closed subterms (`sem_get_mask` of constants, the mux conditions on
constants) in the kernel; no `native_decide` or `bv_decide` is used.

Mathlib-free.
-/

namespace Pyrope.Bits

theorem bv1_cases (x : BitVec 1) : x = 0#1 ∨ x = 1#1 := by
  have h := x.isLt
  have : x.toNat = 0 ∨ x.toNat = 1 := by omega
  rcases this with h0 | h1
  · left; exact BitVec.eq_of_toNat_eq (by simp [h0])
  · right; exact BitVec.eq_of_toNat_eq (by simp [h1])

theorem bv2_cases (x : BitVec 2) : x = 0#2 ∨ x = 1#2 ∨ x = 2#2 ∨ x = 3#2 := by
  have h := x.isLt
  have : x.toNat = 0 ∨ x.toNat = 1 ∨ x.toNat = 2 ∨ x.toNat = 3 := by simp at h; omega
  rcases this with h0 | h1 | h2 | h3
  · left; exact BitVec.eq_of_toNat_eq (by simp [h0])
  · right; left; exact BitVec.eq_of_toNat_eq (by simp [h1])
  · right; right; left; exact BitVec.eq_of_toNat_eq (by simp [h2])
  · right; right; right; exact BitVec.eq_of_toNat_eq (by simp [h3])

@[simp] theorem bv_zext_self {w : Nat} (x : BitVec w) : (bv_zext x : BitVec w) = x := by
  simp [bv_zext]

@[simp] theorem one_or (x : BitVec 1) : 1#1 ||| x = 1#1 := by
  rcases bv1_cases x with rfl | rfl <;> decide

@[simp] theorem or_one (x : BitVec 1) : x ||| 1#1 = 1#1 := by
  rcases bv1_cases x with rfl | rfl <;> decide

@[simp] theorem zero_and (x : BitVec 1) : 0#1 &&& x = 0#1 := by
  rcases bv1_cases x with rfl | rfl <;> decide

@[simp] theorem and_zero (x : BitVec 1) : x &&& 0#1 = 0#1 := by
  rcases bv1_cases x with rfl | rfl <;> decide

@[simp] theorem one_and (x : BitVec 1) : 1#1 &&& x = x := by
  rcases bv1_cases x with rfl | rfl <;> decide

@[simp] theorem and_one (x : BitVec 1) : x &&& 1#1 = x := by
  rcases bv1_cases x with rfl | rfl <;> decide

end Pyrope.Bits
