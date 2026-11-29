/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
import LeanSemanticPrimitives.SemanticPrimitives
import LeanSemanticPrimitives.Translation.FastBV
import LeanSemanticPrimitives.Translation.WholeArray

/- Faster compiled forms for the legacy fast model (findings Q and AC, plan item 5).

Every model lhd emits imports this module. Each `@[csimp] f_eq_fast : @f = @f_fast` makes the
compiler call `f_fast` where code compiled after it (the model, its trace driver) calls `f`. The
theorems are checked, so no compiled result changes; every definition and proof keeps `f`.

## Core `BitVec` without `2 ^ w` (plan item 5)

The model computes with core `BitVec`, which reduces modulo `2 ^ w` on most operations
(`BitVec.ofNat w n` is `n % 2 ^ w`; `add`, `sub`, `mul`, `neg`, `not`, `toInt`, `ofInt`,
`shiftLeft` and `sshiftRight` go through it or through `2 ^ w` directly). The runtime computes
`2 ^ w` with GMP on every call (`lean_nat_pow`), and `x <<< n` too (`lean_nat_shiftl`), so a
32-bit add allocated a big number. `sem_get_mask` was worse: `mask_indices` tests every bit of the
mask (`List.range w`, `Nat.testBit`, a GMP shift per bit of a wide mask) and `pack_low` builds the
result one bit at a time with a shift per bit. Measured by sampling the native legacy drivers
(gdb): `sem_get_mask` took 84% of VX_core's cycle and 75% of allops's, and `BitVec.ofNat` most of
the rest.

The fast forms below are the ones the other routes use for `BV` (`Translation/FastBV`: `modPow2`,
`maskOf`, `pow2Of`, `ltPow2`, the tables below 63 bits, `lowBitPos`), restated on core `BitVec`:
- `BitVec.ofNat`, `BitVec.ofInt`, `BitVec.toInt`, `bv_zext`, `bv_sext`: `modPow2`/`modNat`, the sign
  test by a table or `Nat.log2`, no power;
- `bitvec_nonzero`: `x.toNat != 0` (the definition builds `0#w`, a power, per call);
- `sem_get_mask`: on a mask that is one run of ones (every mask lhd emits), one shift and one
  `&&&`. The run is found from the mask (`maskRun`) and CHECKED against it; any other mask takes the
  definition. `sem_get_mask_fast` is inlined and its mask is a literal, so `maskRun mask` is a closed
  term: the compiler computes it once, at initialization, not per cycle;
- `BitVec.sshiftRight` and `sem_sra`: a shift of the value or of its complement;
- `+`, `-` (both), `*`, `~~~` and `<<<`: `modPow2`, `pow2Of`, `maskOf`; below 63 bits a shift left
  is a product by a tabled power (`shlNat`), which stays a scalar;
- `sem_udiv`, the whole-array `mem_load` and `mem_to_bus` (`WholeArray`);
- byte-enable writes: `masked_word_update` builds its mask one enable at a time, with BitVec
  shifts and subtractions per enable, and lhd's write masks have one enable per data BIT
  (`byte_w = 1`: 470 steps for a 470-bit word); `mem_write_be_fast` read it again at every read
  of the written word. With the fast forms above in place, that was 54% of VX_core's cycle.
  `beMask` computes the mask on `Nat` (with one-bit bytes, the enables themselves), once per write
  (`mem_write_mask` keeps it), and `mergeMasked` merges the words with two `&&&` and one `|||`.

Which call sites a lemma reaches: the compiler applies `@[csimp]` to a definition's own body
when it compiles it, and not to the bodies it inlines from other modules, which were compiled
before. So a function the model names (`bv_zext`, `sem_sra`, `BitVec.ofNat`, ...) gets its own
lemma; an operator gets one for its instance (`BitVec.instAdd`, ...), whose body names the
function, as well as one for the function; and a definition of SemanticPrimitives or WholeArray
whose compiled body calls a slow operation is restated here word for word (`rfl`), so that its
body is compiled after the lemmas (`mem_load_fast`, `byte_mask_word_fast`, ...).

Each fast form that branches is `@[noinline]`: inlined into the model's long let chains, every
`if` becomes a join point nested in the previous one (finding AC, below at `lmux`). The axiom gate
of every lemma here is `Translation/LegacyFastAudit` (`.build-proj.sh`).

## Byte-enable writes (finding Q)

`mem_write_be m a v bev byte_w` (SemanticPrimitives, pinned) is
`mem_write m a (masked_word_update (mem_read m a) v bev byte_w)`. Lean compiles
a definition whose result is a function with the result's argument as one more
parameter, so the compiled `mem_write_be` takes the read address `x` too and
evaluates `m a` AND `m x` on every read. A chain of k byte-enable writes then
reads the bottom image 2^k times: measured, 20 writes 2.6 s, and the legacy
model of a memory with masked writes got slower by about 1.4x per step.

`mem_write_be_fast` reads the old word only at the address it writes (`m x`
with `x = a`), so a read calls the image below it ONCE. The `@[csimp]` lemma
swaps it in for compiled code only; every definition and proof keeps
`mem_write_be`. Measured: 100,000 writes 354 ms, same values. (Since plan item 5
it also computes the write's mask once, when the write is made; above.)

Mathlib-free: the legacy model's native driver (build-opt.sh) builds every module it imports.
-/

/-! ## Core `BitVec` operations -/

namespace LegacyFast

open FastBV

/-- `u < 2 ^ k`: a table comparison below 63 bits, `ltPow2` (`Nat.log2`) above. -/
@[inline] def ltP2 (u k : Nat) : Bool :=
  if h : k < pow2Tab.size then u < pow2Tab[k] else ltPow2 u k

theorem ltP2_iff (u k : Nat) : ltP2 u k = true ↔ u < 2 ^ k := by
  unfold ltP2; split
  · rename_i h; rw [pow2Tab_get _ h]; simp
  · exact ltPow2_iff u k

theorem msb_eq_not_ltP2 {w : Nat} (x : BitVec w) : x.msb = !(ltP2 x.toNat (w - 1)) := by
  rw [BitVec.msb_eq_decide]
  by_cases h : x.toNat < 2 ^ (w - 1)
  · have : ltP2 x.toNat (w - 1) = true := (ltP2_iff _ _).mpr h
    simp [this]; omega
  · have : ltP2 x.toNat (w - 1) = false := by
      cases hc : ltP2 x.toNat (w - 1)
      · rfl
      · exact absurd ((ltP2_iff _ _).mp hc) h
    simp [this]; omega

/-! ### ofNat -/

/-- `BitVec.ofNat w n`, by `modPow2` (a table mask below 63 bits; no power). -/
@[noinline] def ofNat_fast (w n : Nat) : BitVec w :=
  BitVec.ofNatLT (modPow2 w n) (by rw [modPow2_eq]; exact Nat.mod_lt _ (Nat.two_pow_pos w))

theorem ofNat_fast_eq (w n : Nat) : ofNat_fast w n = BitVec.ofNat w n := by
  apply BitVec.eq_of_toNat_eq; simp [ofNat_fast, modPow2_eq]

@[csimp] theorem ofNat_eq_fast : @BitVec.ofNat = @ofNat_fast := by
  funext w n; exact (ofNat_fast_eq w n).symm

/-! ### ofInt -/

/-- `BitVec.ofInt w i`, by `modNat` (a negative `i` as the complement of its magnitude). -/
@[noinline] def ofInt_fast (w : Nat) (i : Int) : BitVec w := BitVec.ofNatLT (modNat w i) (modNat_lt w i)

@[csimp] theorem ofInt_eq_fast : @BitVec.ofInt = @ofInt_fast := by
  funext w i
  apply BitVec.eq_of_toNat_eq
  simp only [ofInt_fast, BitVec.toNat_ofNatLT, BitVec.toNat_ofInt]
  have := emod_two_pow_eq w i
  rw [two_pow_int] at this
  rw [this, Int.toNat_natCast]

/-! ### toInt -/

/-- `BitVec.toInt`: the sign test by `ltP2`; a negative value as `Int.negSucc` of a `Nat`. -/
@[noinline] def toInt_fast {w : Nat} (x : BitVec w) : Int :=
  if ltP2 x.toNat (w - 1) then (x.toNat : Int) else Int.negSucc (maskOf w - x.toNat)

@[csimp] theorem toInt_eq_fast : @BitVec.toInt = @toInt_fast := by
  funext w x
  unfold toInt_fast
  rw [BitVec.toInt_eq_msb_cond, msb_eq_not_ltP2]
  have hx := x.isLt
  cases h : ltP2 x.toNat (w - 1)
  · simp only [Bool.not_false, ite_true, maskOf_eq, Bool.false_eq_true, ite_false]
    rw [Int.negSucc_eq]; omega
  · simp

/-! ### zext, sext -/

/-- `bv_zext`: the value itself when the width grows or stays, else `ofNat_fast`. -/
@[noinline] def bv_zext_fast {a b : Nat} (x : BitVec a) : BitVec b :=
  if h : a ≤ b then
    BitVec.ofNatLT x.toNat (Nat.lt_of_lt_of_le x.isLt (Nat.pow_le_pow_right (by decide) h))
  else ofNat_fast b x.toNat

@[csimp] theorem bv_zext_eq_fast : @bv_zext = @bv_zext_fast := by
  funext a b x
  unfold bv_zext bv_zext_fast
  split
  · rename_i h
    apply BitVec.eq_of_toNat_eq
    simp only [BitVec.toNat_ofNat, BitVec.toNat_ofNatLT]
    exact Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le x.isLt (Nat.pow_le_pow_right (by decide) h))
  · exact (ofNat_fast_eq _ _).symm

/-- `bv_sext`: a negative value widened is `2 ^ b - 2 ^ a + u` (`maskOf`); anything else is
`u % 2 ^ b` (a narrowing drops the sign bits). -/
@[noinline] def bv_sext_fast {a b : Nat} (x : BitVec a) : BitVec b :=
  if h : a ≤ b ∧ ltP2 x.toNat (a - 1) = false then
    BitVec.ofNatLT (maskOf b - (maskOf a - x.toNat)) (by
      rw [maskOf_eq, maskOf_eq]; have := Nat.two_pow_pos b; omega)
  else BitVec.ofNatLT (modPow2 b x.toNat) (by rw [modPow2_eq]; exact Nat.mod_lt _ (Nat.two_pow_pos b))

@[csimp] theorem bv_sext_eq_fast : @bv_sext = @bv_sext_fast := by
  funext a b x
  have hs : bv_sext (b := b) x = x.signExtend b := rfl
  rw [hs]
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.toNat_signExtend, BitVec.toNat_setWidth, msb_eq_not_ltP2]
  have hx := x.isLt
  by_cases hab : a ≤ b
  · cases hl : ltP2 x.toNat (a - 1)
    · have hc : a ≤ b ∧ ltP2 x.toNat (a - 1) = false := ⟨hab, hl⟩
      simp only [bv_sext_fast, dite_eq_left hc, BitVec.toNat_ofNatLT, Bool.not_false, ite_true, maskOf_eq]
      have hle : 2 ^ a ≤ 2 ^ b := Nat.pow_le_pow_right (by decide) hab
      rw [Nat.mod_eq_of_lt (Nat.lt_of_lt_of_le hx hle)]
      omega
    · have hc : ¬ (a ≤ b ∧ ltP2 x.toNat (a - 1) = false) := by simp [hl]
      simp [bv_sext_fast, dite_eq_right hc, modPow2_eq]
  · have hc : ¬ (a ≤ b ∧ ltP2 x.toNat (a - 1) = false) := fun h => hab h.1
    have hle : 2 ^ b ≤ 2 ^ a := Nat.pow_le_pow_right (by decide) (by omega)
    simp only [bv_sext_fast, dite_eq_right hc, BitVec.toNat_ofNatLT, modPow2_eq]
    cases ltP2 x.toNat (a - 1) <;> simp <;> omega

/-! ### nonzero -/

/-- `bitvec_nonzero` without building `0#w`. -/
@[noinline] def bitvec_nonzero_fast {w : Nat} (x : BitVec w) : Bool := x.toNat != 0

@[csimp] theorem bitvec_nonzero_eq_fast : @bitvec_nonzero = @bitvec_nonzero_fast := by
  funext w x
  unfold bitvec_nonzero bitvec_nonzero_fast
  by_cases h : x.toNat = 0
  · have : x = 0#w := BitVec.eq_of_toNat_eq (by simp [h])
    simp [this]
  · have : x ≠ 0#w := fun e => h (by simp [e])
    simp [this, h]

/-! ### get_mask on a run of ones -/

theorem mask_indices_contig {mw : Nat} (m : BitVec mw) (s L : Nat)
    (hm : m.toNat = (2 ^ L - 1) * 2 ^ s) (hle : s + L ≤ mw) :
    mask_indices m = List.range' s L := by
  have key : ∀ i, m.getLsbD i = decide (s ≤ i ∧ i < s + L) := by
    intro i
    simp only [BitVec.getLsbD, hm, Nat.testBit_mul_two_pow, Nat.testBit_two_pow_sub_one]
    by_cases h1 : s ≤ i <;> by_cases h2 : i < s + L <;> simp [h1, h2] <;> omega
  have e1 : List.range' 0 s ++ List.range' s L = List.range' 0 (s + L) := by
    have := @List.range'_append 0 s L 1
    simpa using this
  have e2 : List.range' 0 (s + L) ++ List.range' (s + L) (mw - (s + L)) = List.range' 0 mw := by
    have := @List.range'_append 0 (s + L) (mw - (s + L)) 1
    simp only [Nat.zero_add, Nat.one_mul] at this
    rw [this]
    congr 1
    omega
  unfold mask_indices
  rw [List.range_eq_range', ← e2, ← e1, List.filter_append, List.filter_append]
  have f1 : (List.range' 0 s).filter (fun i => m.getLsbD i) = [] := by
    rw [List.filter_eq_nil_iff]; intro i hi
    simp only [List.mem_range'_1] at hi; simp [key]; omega
  have f2 : (List.range' s L).filter (fun i => m.getLsbD i) = List.range' s L := by
    rw [List.filter_eq_self]; intro i hi
    simp only [List.mem_range'_1] at hi; simp [key]; omega
  have f3 : (List.range' (s + L) (mw - (s + L))).filter (fun i => m.getLsbD i) = [] := by
    rw [List.filter_eq_nil_iff]; intro i hi
    simp only [List.mem_range'_1] at hi; simp [key]; omega
  rw [f1, f2, f3, List.nil_append, List.append_nil]

theorem pack_low_range' {a b : Nat} (x : BitVec a) (s L : Nat) :
    pack_low (b := b) x (List.range' s L).reverse = BitVec.ofNat b ((x.toNat >>> s) % 2 ^ L) := by
  induction L with
  | zero =>
    apply BitVec.eq_of_toNat_eq
    simp [pack_low, Nat.mod_one]
  | succ L ih =>
    rw [List.range'_concat, List.reverse_append]
    simp only [Nat.one_mul, List.reverse_cons, List.reverse_nil, List.nil_append, List.cons_append]
    rw [pack_low]
    simp only [List.length_reverse, List.length_range', ih]
    apply BitVec.eq_of_getLsbD_eq
    intro i hi
    by_cases hb : x.getLsbD (s + L) = true
    · rw [ite_eq_left hb]
      simp only [BitVec.getLsbD_or, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_ofNat,
        Nat.testBit_mod_two_pow, Nat.testBit_shiftRight]
      simp only [BitVec.getLsbD] at hb
      by_cases h1 : i = L
      · subst h1; simp [hi, hb]; omega
      · by_cases h2 : i < L
        · simp [hi, h2]; omega
        · have : ¬ i < L + 1 := by omega
          have h1L : Nat.testBit 1 (i - L) = false := Nat.testBit_lt_two_pow
            (Nat.lt_of_lt_of_le (Nat.one_lt_two_pow (by omega)) (Nat.le_refl _))
          simp [hi, h2, this, h1L]
    · rw [ite_eq_right hb]
      simp only [BitVec.getLsbD_ofNat, Nat.testBit_mod_two_pow, Nat.testBit_shiftRight]
      simp only [BitVec.getLsbD, Bool.not_eq_true] at hb
      by_cases h1 : i = L
      · subst h1; simp [hb]
      · by_cases h2 : i < L
        · have : i < L + 1 := by omega
          simp [h2, this]
        · have : ¬ i < L + 1 := by omega
          simp [h2, this]

/-- A get_mask mask, analysed once: when `ok`, the mask is the run `(2 ^ L - 1) * 2 ^ s` and fits
its width, and `low` is `2 ^ L - 1`. -/
structure MaskRun where
  s : Nat
  low : Nat
  ok : Bool

def maskRun {m : Nat} (mask : BitVec m) : MaskRun :=
  let M := mask.toNat
  let s := lowBitPos M
  let L := Nat.log2 ((M >>> s) + 1)
  { s := s, low := 2 ^ L - 1, ok := decide (s + L ≤ m ∧ M = (2 ^ L - 1) * 2 ^ s) }

/-- `sem_get_mask x mask` given `maskRun mask`: one shift and one `&&&` when the mask is a run,
else the definition. -/
@[noinline] def getMaskBy {a m b : Nat} (r : MaskRun) (x : BitVec a) (mask : BitVec m) : BitVec b :=
  if r.ok then BitVec.ofNatLT (modPow2 b ((x.toNat >>> r.s) &&& r.low))
    (by rw [modPow2_eq]; exact Nat.mod_lt _ (Nat.two_pow_pos b))
  else sem_get_mask x mask

/-- Inlined, so that at a call site with a literal mask `maskRun mask` is a closed term, computed
once. No branch here (the branch is in `getMaskBy`), so inlining adds no join point. -/
@[inline] def sem_get_mask_fast {a m b : Nat} (x : BitVec a) (mask : BitVec m) : BitVec b :=
  getMaskBy (maskRun mask) x mask

@[csimp] theorem sem_get_mask_eq_fast : @sem_get_mask = @sem_get_mask_fast := by
  funext a m b x mask
  unfold sem_get_mask_fast getMaskBy
  split
  · rename_i h
    simp only [maskRun, decide_eq_true_eq] at h
    obtain ⟨hle, heq⟩ := h
    apply BitVec.eq_of_toNat_eq
    unfold sem_get_mask
    rw [mask_indices_contig mask _ _ heq hle, pack_low_range']
    simp only [maskRun, BitVec.toNat_ofNatLT, BitVec.toNat_ofNat, modPow2_eq, Nat.and_two_pow_sub_one_eq_mod]
  · rfl

/-! ### arithmetic shift right -/

/-- `BitVec.sshiftRight`: a nonnegative value shifted right, or the complement of the shifted
complement (`sshiftRight_eq_of_msb_true`). -/
@[noinline] def sshiftRight_fast {w : Nat} (x : BitVec w) (s : Nat) : BitVec w :=
  if ltP2 x.toNat (w - 1) then
    BitVec.ofNatLT (x.toNat >>> s) (Nat.lt_of_le_of_lt (Nat.shiftRight_le _ _) x.isLt)
  else
    BitVec.ofNatLT (maskOf w - ((maskOf w - x.toNat) >>> s)) (by
      rw [maskOf_eq]; exact Nat.lt_of_le_of_lt (Nat.sub_le _ _) (Nat.sub_lt (Nat.two_pow_pos w) Nat.one_pos))

@[csimp] theorem sshiftRight_eq_fast : @BitVec.sshiftRight = @sshiftRight_fast := by
  funext w x s
  unfold sshiftRight_fast
  cases h : ltP2 x.toNat (w - 1)
  · have hm : x.msb = true := by rw [msb_eq_not_ltP2, h]; rfl
    rw [BitVec.sshiftRight_eq_of_msb_true hm]
    apply BitVec.eq_of_toNat_eq
    simp only [BitVec.toNat_not, BitVec.toNat_ushiftRight, BitVec.toNat_ofNatLT, maskOf_eq, Bool.false_eq_true,
      ite_false]
  · have hm : x.msb = false := by rw [msb_eq_not_ltP2, h]; rfl
    rw [BitVec.sshiftRight_eq_of_msb_false hm]
    apply BitVec.eq_of_toNat_eq
    simp [BitVec.toNat_ushiftRight]

/-- `sem_sra` is one call, which the compiler inlines from SemanticPrimitives with core's
`sshiftRight` in it; this restatement, compiled after `sshiftRight_eq_fast`, calls
`sshiftRight_fast`. -/
def sem_sra_fast {w n : Nat} (x : BitVec w) (shamt : BitVec n) : BitVec w :=
  x.sshiftRight shamt.toNat

@[csimp] theorem sem_sra_eq_fast : @sem_sra = @sem_sra_fast := rfl

/-! ### add, sub, mul, neg, not -/

@[noinline] def add_fast {n : Nat} (x y : BitVec n) : BitVec n :=
  BitVec.ofNatLT (modPow2 n (x.toNat + y.toNat)) (by rw [modPow2_eq]; exact Nat.mod_lt _ (Nat.two_pow_pos n))

@[csimp] theorem add_eq_fast : @BitVec.add = @add_fast := by
  funext n x y; apply BitVec.eq_of_toNat_eq
  show (x + y).toNat = _
  simp [add_fast, modPow2_eq]

@[reducible] def instAdd_fast {n : Nat} : Add (BitVec n) := ⟨add_fast⟩

@[csimp] theorem instAdd_eq_fast : @BitVec.instAdd = @instAdd_fast := by
  funext n
  show (⟨BitVec.add⟩ : Add (BitVec n)) = ⟨add_fast⟩
  rw [add_eq_fast]

/-- Binary `-`: `x - y` when it does not wrap, else `modPow2`. -/
@[noinline] def sub_fast {n : Nat} (x y : BitVec n) : BitVec n :=
  if h : y.toNat ≤ x.toNat then BitVec.ofNatLT (x.toNat - y.toNat) (by have := x.isLt; omega)
  else BitVec.ofNatLT (modPow2 n (pow2Of n - y.toNat + x.toNat))
    (by rw [modPow2_eq]; exact Nat.mod_lt _ (Nat.two_pow_pos n))

@[csimp] theorem sub_eq_fast : @BitVec.sub = @sub_fast := by
  funext n x y; apply BitVec.eq_of_toNat_eq
  show (x - y).toNat = _
  unfold sub_fast
  split
  · rename_i h
    simp only [BitVec.toNat_sub, BitVec.toNat_ofNatLT]
    have hy := y.isLt; have hx := x.isLt
    rw [show 2 ^ n - y.toNat + x.toNat = 2 ^ n + (x.toNat - y.toNat) by omega, Nat.add_mod_left,
      Nat.mod_eq_of_lt (by omega)]
  · simp [modPow2_eq, pow2Of_eq, BitVec.toNat_sub]

@[reducible] def instSub_fast {n : Nat} : Sub (BitVec n) := ⟨sub_fast⟩

@[csimp] theorem instSub_eq_fast : @BitVec.instSub = @instSub_fast := by
  funext n
  show (⟨BitVec.sub⟩ : Sub (BitVec n)) = ⟨sub_fast⟩
  rw [sub_eq_fast]

@[noinline] def mul_fast {n : Nat} (x y : BitVec n) : BitVec n :=
  BitVec.ofNatLT (modPow2 n (x.toNat * y.toNat)) (by rw [modPow2_eq]; exact Nat.mod_lt _ (Nat.two_pow_pos n))

@[csimp] theorem mul_eq_fast : @BitVec.mul = @mul_fast := by
  funext n x y; apply BitVec.eq_of_toNat_eq
  show (x * y).toNat = _
  simp [mul_fast, modPow2_eq]

@[reducible] def instMul_fast {n : Nat} : Mul (BitVec n) := ⟨mul_fast⟩

@[csimp] theorem instMul_eq_fast : @BitVec.instMul = @instMul_fast := by
  funext n
  show (⟨BitVec.mul⟩ : Mul (BitVec n)) = ⟨mul_fast⟩
  rw [mul_eq_fast]

/-- Unary `-`: `2 ^ n - x` from the table, no remainder. -/
@[noinline] def neg_fast {n : Nat} (x : BitVec n) : BitVec n :=
  if h : x.toNat = 0 then BitVec.ofNatLT 0 (Nat.two_pow_pos n)
  else BitVec.ofNatLT (pow2Of n - x.toNat) (by rw [pow2Of_eq]; have := Nat.two_pow_pos n; omega)

@[csimp] theorem neg_eq_fast : @BitVec.neg = @neg_fast := by
  funext n x; apply BitVec.eq_of_toNat_eq
  show (-x).toNat = _
  unfold neg_fast
  split
  · rename_i h; simp [BitVec.toNat_neg, h]
  · rename_i h
    simp only [BitVec.toNat_neg, BitVec.toNat_ofNatLT, pow2Of_eq]
    exact Nat.mod_eq_of_lt (by have := Nat.two_pow_pos n; omega)

@[reducible] def instNeg_fast {n : Nat} : Neg (BitVec n) := ⟨neg_fast⟩

@[csimp] theorem instNeg_eq_fast : @BitVec.instNeg = @instNeg_fast := by
  funext n
  show (⟨BitVec.neg⟩ : Neg (BitVec n)) = ⟨neg_fast⟩
  rw [neg_eq_fast]

@[noinline] def not_fast {w : Nat} (x : BitVec w) : BitVec w :=
  BitVec.ofNatLT (maskOf w - x.toNat) (by rw [maskOf_eq]; have := Nat.two_pow_pos w; omega)

@[csimp] theorem not_eq_fast : @BitVec.not = @not_fast := by
  funext w x; apply BitVec.eq_of_toNat_eq
  show (~~~x).toNat = _
  simp [not_fast, maskOf_eq, BitVec.toNat_not]

@[reducible] def instComplement_fast {w : Nat} : Complement (BitVec w) := ⟨not_fast⟩

@[csimp] theorem instComplement_eq_fast : @BitVec.instComplement = @instComplement_fast := by
  funext w
  show (⟨BitVec.not⟩ : Complement (BitVec w)) = ⟨not_fast⟩
  rw [not_eq_fast]

/-! ### shift left -/

/-- `(x <<< n) % 2 ^ w` with no `2 ^ w`: 0 past the width; below 63 bits the low `w - n` bits
times `2 ^ n` from the table (a product below `2 ^ w`, a scalar); wider, the low `w - n` bits
shifted. -/
@[inline] def shlNat (w x n : Nat) : Nat :=
  if hn : w ≤ n then 0
  else if h : w < maskTab.size then
    (x &&& maskTab[w - n]'(by omega)) * pow2Tab[n]'(by rw [pow2Tab_size]; rw [maskTab_size] at h; omega)
  else modPow2 (w - n) x <<< n

theorem shlNat_eq (w x n : Nat) : shlNat w x n = (x <<< n) % 2 ^ w := by
  unfold shlNat
  split
  · rename_i hn
    rw [Nat.shiftLeft_eq, Nat.mod_eq_zero_of_dvd]
    exact Nat.dvd_mul_left_of_dvd (Nat.pow_dvd_pow 2 hn) _
  · rename_i hn
    split
    · rename_i h
      rw [and_maskTab _ _ (by omega), pow2Tab_get, Nat.shiftLeft_eq, mul_two_pow_mod _ _ _ (by omega)]
    · rw [modPow2_eq, Nat.shiftLeft_eq, Nat.shiftLeft_eq, mul_two_pow_mod _ _ _ (by omega)]

end LegacyFast

/-! ## Shift left -/

/-- `x <<< n` (`BitVec.shiftLeft`) without building `x.toNat <<< n` when `n ≥ w`. Core computes
`BitVec.ofNat w (x.toNat <<< n)`, which first allocates a natural number of about `n` bits, and
the fast model shifts by run-time amounts as wide as their operands: VX_core shifts a 24-bit 1 by
a 32-bit `count - 1`, which is 2^32 - 1 at `count = 0`, so a step built a 512 MB number and took
4.4 s (2.2 GB resident). The result is 0 there, so nothing needs computing. Below that, `shlNat`:
no `2 ^ w` and, below 63 bits, no `lean_nat_shiftl` (GMP even for a scalar). The `@[csimp]` lemmas
swap it in for compiled code only, both for `BitVec.shiftLeft` and for the `<<<` instance, which
names `BitVec.shiftLeft` inside the instance and is not reached by the first lemma. -/
@[noinline] def shiftLeft_fast {w : Nat} (x : BitVec w) (n : Nat) : BitVec w :=
  BitVec.ofNatLT (LegacyFast.shlNat w x.toNat n) (by
    rw [LegacyFast.shlNat_eq]; exact Nat.mod_lt _ (Nat.two_pow_pos w))

@[csimp] theorem shiftLeft_eq_fast : @BitVec.shiftLeft = @shiftLeft_fast := by
  funext w x n; apply BitVec.eq_of_toNat_eq
  show (x <<< n).toNat = _
  simp [shiftLeft_fast, LegacyFast.shlNat_eq, BitVec.toNat_shiftLeft]

/-- The `<<<` instance with `shiftLeft_fast`. -/
@[reducible] def instHShiftLeft_fast {w : Nat} : HShiftLeft (BitVec w) Nat (BitVec w) := ⟨shiftLeft_fast⟩

@[csimp] theorem instHShiftLeftNat_eq_fast : @BitVec.instHShiftLeftNat = @instHShiftLeft_fast := by
  funext w
  show (⟨BitVec.shiftLeft⟩ : HShiftLeft (BitVec w) Nat (BitVec w)) = ⟨shiftLeft_fast⟩
  rw [shiftLeft_eq_fast]

/-! ## Division, whole-array memories, byte-enable masks -/

namespace LegacyFast

open FastBV

/-! ### unsigned division -/

/-- `sem_udiv` without building `0#w`. -/
@[noinline] def sem_udiv_fast {w : Nat} (a b : BitVec w) : BitVec w :=
  if b.toNat = 0 then BitVec.ofNatLT 0 (Nat.two_pow_pos w) else a.udiv b

@[csimp] theorem sem_udiv_eq_fast : @sem_udiv = @sem_udiv_fast := by
  funext w a b
  unfold sem_udiv sem_udiv_fast
  by_cases h : b.toNat = 0
  · have : b = 0#w := BitVec.eq_of_toNat_eq (by simp [h])
    simp only [this, ite_true, BitVec.toNat_ofNat, Nat.zero_mod]
    apply BitVec.eq_of_toNat_eq; simp
  · have : b ≠ 0#w := fun e => h (by simp [e])
    simp [this, h]

/-! ### whole-array memories -/

/-- `mem_load`, restated after `ofNat_eq_fast` so that its compiled closure calls `ofNat_fast`. -/
def mem_load_fast {a d bw : Nat} (m : BitVec a → BitVec d) (bus : BitVec bw) (n : Nat) :
    BitVec a → BitVec d :=
  fun x => if x.toNat < n then BitVec.ofNat d (bus.toNat >>> (x.toNat * d)) else m x

@[csimp] theorem mem_load_eq_fast : @mem_load = @mem_load_fast := rfl

/-- `mem_pack` without `2 ^ a`, `% 2 ^ e` and `2 ^ (k * e)` computed at run time. -/
def mem_pack_fast {a d : Nat} (e : Nat) (m : BitVec a → BitVec d) : Nat → Nat
  | 0 => 0
  | k + 1 => mem_pack_fast e m k +
      (if ltP2 k a then modPow2 e (m (BitVec.ofNat a k)).toNat else 0) * pow2Of (k * e)

theorem mem_pack_fast_eq {a d : Nat} (e : Nat) (m : BitVec a → BitVec d) (k : Nat) :
    mem_pack_fast e m k = mem_pack e m k := by
  induction k with
  | zero => rfl
  | succ k ih =>
    simp only [mem_pack_fast, mem_pack, ih, modPow2_eq, pow2Of_eq]
    congr 2
    by_cases h : k < 2 ^ a
    · simp [h, (ltP2_iff k a).mpr h]
    · have : ltP2 k a = false := by
        cases hc : ltP2 k a
        · rfl
        · exact absurd ((ltP2_iff _ _).mp hc) h
      simp [h, this]

/-- `mem_to_bus` on `mem_pack_fast`. -/
def mem_to_bus_fast {a d : Nat} (m : BitVec a → BitVec d) (n w : Nat) : BitVec w :=
  BitVec.ofNat w (mem_pack_fast (w / n) m n)

@[csimp] theorem mem_to_bus_eq_fast : @mem_to_bus = @mem_to_bus_fast := by
  funext a d m n w
  simp [mem_to_bus, mem_to_bus_fast, mem_pack_fast_eq]

/-! ### byte-enable writes -/

/-- `byte_mask_word`, word for word: compiled here, its `<<<`, `-` and `#` are the fast forms
(`beMask` calls it once per write). -/
def byte_mask_word_fast (byte_w byte_idx : Nat) {d : Nat} : BitVec d :=
  let w := (1#d <<< byte_w) - 1#d
  w <<< (byte_idx * byte_w)

@[csimp] theorem byte_mask_word_eq_fast : @byte_mask_word = @byte_mask_word_fast := rfl

theorem byte_mask_word_shift (byte_w i d : Nat) :
    byte_mask_word byte_w i (d := d) = byte_mask_word byte_w 0 (d := d) <<< (i * byte_w) := by
  simp [byte_mask_word]

theorem testBit_one_mod (d i : Nat) : ((1 % 2 ^ d) * 2 ^ i % 2 ^ d) = 2 ^ i % 2 ^ d := by
  cases d with
  | zero => simp [Nat.mod_one]
  | succ d => rw [Nat.mod_eq_of_lt (Nat.one_lt_two_pow (by omega)), Nat.one_mul]

/-- The bits of `b` below `n`, cut to `d` bits, one at a time: what `byte_enable_mask` computes
with one-bit bytes. -/
theorem fold_bits (b d n : Nat) :
    (List.range n).foldl (fun acc i => if b.testBit i then acc ||| 2 ^ i % 2 ^ d else acc) 0
      = b % 2 ^ n % 2 ^ d := by
  induction n with
  | zero => simp [Nat.mod_one]
  | succ n ih =>
    rw [List.range_succ, List.foldl_append, ih]
    simp only [List.foldl_cons, List.foldl_nil]
    apply Nat.eq_of_testBit_eq
    intro j
    by_cases hb : b.testBit n = true
    · simp only [hb, ite_true, Nat.testBit_or, Nat.testBit_mod_two_pow, Nat.testBit_two_pow]
      by_cases hj : j = n
      · subst hj; simp [hb]
      · by_cases hjn : j < n
        · have : j < n + 1 := by omega
          simp [hjn, this, Ne.symm hj]
        · have : ¬ j < n + 1 := by omega
          simp [hjn, this, Ne.symm hj]
    · simp only [hb, Bool.false_eq_true, ite_false, Nat.testBit_mod_two_pow]
      by_cases hj : j = n
      · subst hj; simp [hb]
      · by_cases hjn : j < n
        · have : j < n + 1 := by omega
          simp [hjn, this]
        · have : ¬ j < n + 1 := by omega
          simp [hjn, this]

/-- `byte_enable_mask bev byte_w` on `Nat`: with one-bit bytes the enables themselves (one
`modPow2`); else a loop over the enables, each byte's mask a shift of byte 0's. -/
@[noinline] def beMask (d : Nat) {be : Nat} (bev : BitVec be) (byte_w : Nat) : Nat :=
  if byte_w = 1 then modPow2 d bev.toNat
  else
    let low := (byte_mask_word byte_w 0 (d := d)).toNat
    (List.range be).foldl (fun acc i => if bev.toNat.testBit i then acc ||| shlNat d low (i * byte_w) else acc) 0

theorem beMask_general (d : Nat) {be : Nat} (bev : BitVec be) (byte_w : Nat) :
    (List.range be).foldl (fun acc i => if bev.toNat.testBit i then
        acc ||| shlNat d (byte_mask_word byte_w 0 (d := d)).toNat (i * byte_w) else acc) 0
      = (byte_enable_mask bev byte_w (d := d)).toNat := by
  unfold byte_enable_mask
  have h0 : (0 : Nat) = (0#d).toNat := by simp
  conv => lhs; arg 2; rw [h0]
  apply List.foldl_hom
  intro acc i
  by_cases hb : bev.getLsbD i = true
  · have hb' : bev.toNat.testBit i = true := hb
    simp only [hb, hb', ite_true, BitVec.toNat_or]
    rw [byte_mask_word_shift byte_w i d, BitVec.toNat_shiftLeft, shlNat_eq]
  · have hb' : bev.toNat.testBit i = false := by simpa [BitVec.getLsbD] using hb
    simp only [hb', Bool.false_eq_true, ite_false]
    rw [ite_eq_right hb]

theorem beMask_eq (d : Nat) {be : Nat} (bev : BitVec be) (byte_w : Nat) :
    beMask d bev byte_w = (byte_enable_mask bev byte_w (d := d)).toNat := by
  unfold beMask
  split
  · rename_i h
    subst h
    rw [← beMask_general]
    have hl : (byte_mask_word 1 0 (d := d)).toNat = 1 % 2 ^ d := by
      cases d with
      | zero => have := (byte_mask_word 1 0 (d := 0)).isLt; simp at this; simp [this]
      | succ d =>
        simp [byte_mask_word, BitVec.toNat_sub, BitVec.toNat_shiftLeft]
        have hp : 2 ≤ 2 ^ (d + 1) := Nat.le_self_pow (by omega) 2
        rw [show 2 ^ (d + 1) - 1 + 2 = 2 ^ (d + 1) + 1 by omega, Nat.add_mod_left]
        exact Nat.mod_eq_of_lt (by omega)
    simp only [hl, shlNat_eq, Nat.shiftLeft_eq, Nat.mul_one, testBit_one_mod]
    rw [fold_bits, Nat.mod_eq_of_lt bev.isLt, modPow2_eq]
  · exact beMask_general d bev byte_w

/-- The word a byte-enable write leaves: `old` outside the mask `M`, `new` inside. -/
@[noinline] def mergeMasked {d : Nat} (old new : BitVec d) (M : Nat) : BitVec d :=
  BitVec.ofNatLT ((old.toNat &&& (maskOf d - M)) ||| (new.toNat &&& M))
    (Nat.or_lt_two_pow (Nat.and_lt_two_pow _ old.isLt |> fun h => by rw [Nat.and_comm]; exact h)
      (by rw [Nat.and_comm]; exact Nat.and_lt_two_pow _ new.isLt))

theorem masked_word_update_merge {d be : Nat} (old new : BitVec d) (bev : BitVec be) (byte_w : Nat) :
    masked_word_update old new bev byte_w = mergeMasked old new (beMask d bev byte_w) := by
  apply BitVec.eq_of_toNat_eq
  simp only [masked_word_update, mergeMasked, BitVec.toNat_or, BitVec.toNat_and, BitVec.toNat_not,
    BitVec.toNat_ofNatLT, beMask_eq, maskOf_eq]

def masked_word_update_fast {d be : Nat} (old new : BitVec d) (bev : BitVec be) (byte_w : Nat) :
    BitVec d :=
  mergeMasked old new (beMask d bev byte_w)

@[csimp] theorem masked_word_update_eq_fast : @masked_word_update = @masked_word_update_fast := by
  funext d be old new bev byte_w
  exact masked_word_update_merge old new bev byte_w

/-- A byte-enable write with its mask computed: a read at the written address merges the word
below with `M`. -/
def mem_write_mask {addr data : Nat} (m : BitVec addr → BitVec data) (a : BitVec addr)
    (v : BitVec data) (M : Nat) : BitVec addr → BitVec data :=
  fun x => if x = a then mergeMasked (m x) v M else m x

end LegacyFast

/-! ## Byte-enable writes (finding Q) -/

/-- `mem_write_be`, reading the old word only at the written address, with the write's mask
computed once (`beMask`) when the write is made, not at every read. `macro_inline`: the model's
call becomes `mem_write_mask m a v (beMask ..)` before it is compiled, so the mask is computed
there and the closure (`mem_write_mask`, partly applied) keeps it. An ordinary definition whose
result is a function is compiled with that function's argument as one more parameter, and an
`@[inline]` one is inlined in that form: the mask would be computed inside the closure, at every
read (seen in the generated C). There is no branch here (it is in `mem_write_mask`), so the
inlined call adds no join point. -/
@[macro_inline] def mem_write_be_fast {addr data be : Nat} (m : (BitVec addr) → (BitVec data))
    (a : BitVec addr) (v : BitVec data) (bev : BitVec be) (byte_w : Nat) :
    (BitVec addr) → (BitVec data) :=
  LegacyFast.mem_write_mask m a v (LegacyFast.beMask data bev byte_w)

@[csimp] theorem mem_write_be_eq_fast : @mem_write_be = @mem_write_be_fast := by
  funext addr data be m a v bev byte_w x
  unfold mem_write_be mem_write_be_fast LegacyFast.mem_write_mask mem_write mem_read
  by_cases h : x = a
  · subst h; simp [LegacyFast.masked_word_update_merge]
  · simp [h]

universe u

/-- A mux as a CALL, not an inline `if` (finding AC). Lean's compiler turns each
`if` inside a long chain of live lets into a join point nested in the previous
one: a 10,000-let `next` with 3,863 of them (VX_operands) did not compile in
36 min; the same body with every mux written as `lmux` compiled in under 2 s.
`noinline` keeps it a call. The condition is a `Bool`, never a `Prop` with a
`Decidable` instance: the compiler inlines that instance at every call (for a
Bool condition `c`, `Decidable (c = true)` is a `match` on `c`), which puts one
branch per mux back into the body (measured: the VX_operands build was again in
the same LCNF pass after 77 min). Both arms are values the model computes anyway
(a let, a memory read of a total function, a division that is total in Lean), so
evaluating them eagerly changes no result -- in a let chain. Only the fast
model's let chain uses `lmux`: where each node is its own function of the inputs
and state (the bridge model), evaluating both arms calls the operands' functions
again, which is exponential, so those keep the `if`. `lmux_eq` unfolds it to the
`if` it names; `lmux_beq` turns the emitter's `==` tests into `if x = y`. -/
@[noinline] def lmux {α : Sort u} (c : Bool) (a b : α) : α := if c then a else b

@[simp] theorem lmux_eq {α : Sort u} (c : Bool) (a b : α) :
    lmux c a b = if c then a else b := rfl

@[simp] theorem lmux_beq {α : Sort u} {β : Type} [BEq β] [LawfulBEq β] [DecidableEq β] (x y : β) (a b : α) :
    lmux (x == y) a b = if x = y then a else b := by
  unfold lmux; by_cases h : x = y <;> simp [h]
