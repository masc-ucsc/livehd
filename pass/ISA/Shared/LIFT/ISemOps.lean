/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: Sail's spellings of `ISem`'s operators

Sail's generated Lean code computes some operators in its own way: a test of bit `i` is
`x[i] == 1`, a signed compare goes through `Int`, an arithmetic shift is a sign extension and an
extract, a product is taken on `Int` and truncated. The lemmas below say that each of these
spellings is one of `ISem`'s operators (`ISem.lean`). The reifier (`ISemReify.lean`) rewrites with
them before it reads a term, so that each `ISem` node it emits evaluates to the same Lean term.

None of these lemmas is about an ISA. Each is proved once, for every width where the statement
allows it, and has a gate line in `Audit.lean`. An ISA instance adds the few lemmas about its own
helper functions (RISC-V: `LIFTRV32Sail/ISemIface.lean`).
-/
import LIFT.ISem

namespace LIFT.ISem

/-- A one-bit value compared with 1 is the bit. -/
theorem ofBool_beq_one (b : Bool) : (BitVec.ofBool b == 1#1) = b := by
  cases b <;> rfl

/-- One extracted bit compared with 1 is that bit. -/
theorem extractLsb'_beq_one {w : Nat} (x : BitVec w) (i : Nat) : (x.extractLsb' i 1 == 1#1) = x.getLsbD i := by
  rw [Bool.eq_iff_iff, beq_iff_eq]
  constructor
  · intro h
    have := congrArg (fun y => y.getLsbD 0) h
    simpa using this
  · intro h
    apply BitVec.eq_of_getLsbD_eq
    intro j hj
    have : j = 0 := by omega
    subst this
    simp [h]

/-- A bit of `getElem!` is `getLsbD`. -/
theorem getElem!_eq_getLsbD' {w : Nat} (x : BitVec w) (i : Nat) : x[i]! = x.getLsbD i := by
  by_cases h : i < w
  · simp [h, BitVec.getLsbD_eq_getElem]
  · simp [h, BitVec.getLsbD_of_ge x i (by omega)]

/-- `≥` on the signed values is the negation of `slt`. -/
theorem decide_toInt_ge {w : Nat} (a b : BitVec w) : decide (a.toInt ≥ b.toInt) = !a.slt b := by
  simp only [BitVec.slt, ge_iff_le]
  by_cases h : b.toInt ≤ a.toInt
  · simp [h, Int.not_lt.mpr h]
  · simp [h, Int.lt_of_not_ge h]

/-- `≥` on the unsigned values is the negation of `ult`. -/
theorem decide_toNat_ge {w : Nat} (a b : BitVec w) : decide (a.toNat ≥ b.toNat) = !a.ult b := by
  simp only [BitVec.ult, ge_iff_le]
  by_cases h : b.toNat ≤ a.toNat
  · simp [h, Nat.not_lt.mpr h]
  · simp [h, Nat.lt_of_not_ge h]

/-- `<` on the signed values is `slt`. -/
theorem decide_toInt_lt {w : Nat} (a b : BitVec w) : decide (a.toInt < b.toInt) = a.slt b := rfl

/-- `<` on the unsigned values is `ult`. -/
theorem decide_toNat_lt {w : Nat} (a b : BitVec w) : decide (a.toNat < b.toNat) = a.ult b := rfl

/-- A divisibility test on the value is a test of the remainder by a constant (an alignment test). -/
theorem toNat_mod_beq_zero {w : Nat} (x : BitVec w) (n : Nat) (h : n < 2 ^ w) :
    (x.toNat % n == 0) = (x % BitVec.ofNat w n == 0#w) := by
  rw [Bool.eq_iff_iff, beq_iff_eq, beq_iff_eq, ← BitVec.toNat_inj, BitVec.toNat_umod, BitVec.toNat_ofNat,
    Nat.mod_eq_of_lt h]
  simp

/-- Sail's arithmetic shift right (its prelude's `shift_right_arith`: sign-extend by the amount,
then take the top bits) is `sshiftRight`, for every width and every amount. -/
theorem sail_shift_right_arith {n : Nat} (x : BitVec n) (s : Nat) :
    ((x.signExtend (n + s)).extractLsb (n - 1 + s) s).setWidth n = x.sshiftRight s := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb, BitVec.getLsbD_signExtend,
    BitVec.getLsbD_sshiftRight, hi, decide_true, Bool.true_and]
  simp only [decide_true, Bool.true_and, show s + i < n + s by omega, show ¬ (n ≤ i) by omega,
    decide_false, Bool.not_false]
  have h3 : i < n - 1 + s - s + 1 := by omega
  by_cases h2 : s + i < n
  · simp only [h2, ite_true, h3, decide_true, Bool.true_and]
  · simp only [h2, ite_false, h3, decide_true, Bool.true_and, BitVec.msb_eq_getLsbD_last]

/-- Truncating a value to a width `v ≥ w`, then to `w`, is truncating it to `w`. -/
theorem setWidth_ofInt_of_le {w v : Nat} (h : w ≤ v) (A : Int) :
    (BitVec.ofInt v A).setWidth w = BitVec.ofInt w A := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.toNat_setWidth, BitVec.toNat_ofInt, BitVec.toNat_ofInt]
  have hv : (0 : Int) < ((2 ^ v : Nat) : Int) := by
    have : 0 < 2 ^ v := Nat.pow_pos (by decide); omega
  have hw : (0 : Int) < ((2 ^ w : Nat) : Int) := by
    have : 0 < 2 ^ w := Nat.pow_pos (by decide); omega
  have hdvd : ((2 ^ w : Nat) : Int) ∣ ((2 ^ v : Nat) : Int) := Int.natCast_dvd_natCast.mpr (Nat.pow_dvd_pow 2 h)
  apply Int.ofNat.inj
  show (((A % ((2 ^ v : Nat) : Int)).toNat % 2 ^ w : Nat) : Int) = (((A % ((2 ^ w : Nat) : Int)).toNat : Nat) : Int)
  rw [Int.natCast_emod, Int.toNat_of_nonneg (Int.emod_nonneg _ (by omega)),
    Int.toNat_of_nonneg (Int.emod_nonneg _ (by omega)), Int.emod_emod_of_dvd _ hdvd]

/-- The low `w` bits of a product taken on the signed values and truncated to any width `v ≥ w`
are the `w`-bit product. -/
theorem ofInt_mul_toInt_lo {w v : Nat} (h : w ≤ v) (a b : BitVec w) :
    (BitVec.ofInt v (a.toInt * b.toInt)).extractLsb' 0 w = a * b := by
  rw [← BitVec.setWidth_eq_extractLsb' h, setWidth_ofInt_of_le h, BitVec.ofInt_mul, BitVec.ofInt_toInt,
    BitVec.ofInt_toInt]

/-- The signed high product at the double width is `mulhss`. -/
theorem ofInt_mul_toInt_hi {w v : Nat} (h : v = 2 * w) (a b : BitVec w) :
    (BitVec.ofInt v (a.toInt * b.toInt)).extractLsb' w w = mulhss a b := by
  subst h; rfl

/-- The signed-by-unsigned high product at the double width is `mulhsu`. -/
theorem ofInt_mul_toInt_toNat_hi {w v : Nat} (h : v = 2 * w) (a b : BitVec w) :
    (BitVec.ofInt v (a.toInt * (b.toNat : Int))).extractLsb' w w = mulhsu a b := by
  subst h; rfl

/-- The unsigned high product at the double width is `mulhuu`. -/
theorem ofInt_mul_toNat_hi {w v : Nat} (h : v = 2 * w) (a b : BitVec w) :
    (BitVec.ofInt v ((a.toNat : Int) * (b.toNat : Int))).extractLsb' w w = mulhuu a b := by
  subst h; rfl

/-- `-1`, truncated to `w` bits, is all ones. -/
theorem ofInt_neg_one (w : Nat) : BitVec.ofInt w (-1) = BitVec.allOnes w := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.toNat_ofInt, BitVec.toNat_allOnes]
  have hp : 0 < 2 ^ w := Nat.pow_pos (by decide)
  have hn : (-1 : Int) = ((2 ^ w - 1 : Nat) : Int) + ((2 ^ w : Nat) : Int) * (-1) := by omega
  rw [hn, Int.add_mul_emod_self_left, Int.emod_eq_of_lt (by omega) (by omega)]
  simp

end LIFT.ISem
