/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: the compiler from `ISem` terms to machine-word code, and its theorem (milestone G3)

`ISem` (`ISem.lean`) gives a term its meaning on any state with an interface, over `BitVec`. This
module compiles a term to code over machine words, for any ISA, and proves once, for every term, that
the code computes what the term means.

**Values.** A width `w` has a kind (`WK.of w`): `u32` for `w ≤ 32`, `u64` for `32 < w ≤ 64`, `bv` above.
A value of width `w` is a `Word w`: a `UInt32`, a `UInt64` or a `BitVec w`. A `UInt32` or `UInt64`
stands for its low `w` bits (`WK.abs`), so a 12-bit field arrives as the decoder's `UInt32` with no
conversion, and at the kind's full width (32, 64) the word is the value.

**Operators.** One function per operator: the machine operation at the kind's full width (`UInt32`
and `UInt64` addition, division, `Int32` and `Int64` compare and division, the high products, the
arithmetic shift, ...), at every width of the kind where it is exact on the low bits (addition, product,
the bitwise operators), the natural mixed-width forms, within a kind and between `UInt32` and `UInt64`
(sign extension by two shifts or by the machine's 32-to-64-bit one, zero extension by a mask or a
conversion, extraction by a shift and a truncation to the low word, a bit test, a shift by a 5-bit amount
at 32 bits and by a 6-bit one at 64), concatenation within `u32`; the `BitVec` operation otherwise
(`WK.ofBV` of the operation on `WK.abs`). The 64-bit signed compare, arithmetic shift and high products
are `W64`'s (the high products from the four products of the 32-bit halves), so a term over 64-bit
registers with 32-bit fields compiles to `UInt32` and `UInt64` operations only. One lemma per operator
(`WK.*_abs`, and `*_eq` for the helpers): the word's value is the operation on the values. The widths in
a closed term are literals, so the width tests fold away when the compiler is specialized
(`ISemGen.lean`).

**Target.** `FIface S C χ τ`: how compiled code reads a context `χ` (the state before the instruction)
and reads and changes a state `τ`, in machine words. A memory access may decline (`none`: not a plain
access), and `rdCsr` says which CSRs the target reads (`none`: not compiled). `FIface.Sound F I V Ok`
gives one lemma per operation: on states with `Ok`, the operation is `I`'s on the view `V`.

**The compiler.** `compileE`, `compileS`, `compileRun`. `compileS t` is `none` when `t` has a
constructor the compiler does not compile (the CSR reads at computed numbers, the CSR writes but those
at a literal number the target makes (`FIface.wrCsr`, none by default), the trap return, the privilege,
the CSR access check, a CSR the target does not read): the caller runs such a term some other way. The
code it gives returns `none` when a memory access or a CSR write the target makes declines.

**The theorem** (`compileRun_sound`), by induction on `Expr` and `Stmt`: when the code returns an
outcome and a state, the term run on the view gives the same outcome and the view of that state.

**Field forms** (`FForm`): what the engine promises about each field's word beyond its low bits, fixed
when the compiler is specialized, so the code can use a value the decoder has already computed. A
field of form `sext` is the field sign-extended to the word (an immediate a decoder sign-extends): its
sign extension to 32 bits is the word itself. A field of form `shl v` is the field shifted up by `v`
bits, zeros below (an upper immediate as a decoder places it): the field is the word shifted down
(`FForm.val`; the theorem's fields are `REnv.absF`), and its concatenation with `v` low bits is the
word or-ed with them. The promise is the theorem's hypothesis (`REnv.Holds`), which the engine proves
for the words it passes; a field of form `low` promises nothing.

**Continuation style** (`compileK`, `compileRunK`): the same code ending in a call of a continuation,
`k o s'` for the outcome and the state after or `kf ()` when an access declines, so that no outcome or
state is built where the branches of a term join (a caller that inlines it passes its own continuation,
and each branch ends in it). Its meaning is the direct code's (`compileK_eq`, `compileRunK_eq`).
-/
import LIFT.ISem

namespace LIFT.ISem

/-! ## Machine words -/

/-- The machine kind of a width. -/
inductive WK where
  | u32
  | u64
  | bv
  deriving DecidableEq, Repr

/-- The kind of width `w`: `u32` up to 32, `u64` up to 64, `bv` above. -/
def WK.of (w : Nat) : WK := if w ≤ 32 then .u32 else if w ≤ 64 then .u64 else .bv

/-- The Lean type of a kind's values of width `w`. -/
@[reducible] def WK.T : WK → Nat → Type
  | .u32, _ => UInt32
  | .u64, _ => UInt64
  | .bv, w => BitVec w

/-- A value of width `w`, in machine words. -/
abbrev Word (w : Nat) : Type := (WK.of w).T w

/-- The widths a kind holds. -/
def WK.Fits : WK → Nat → Prop
  | .u32, w => w ≤ 32
  | .u64, w => w ≤ 64
  | .bv, _ => True

theorem WK.of_fits (w : Nat) : (WK.of w).Fits w := by
  unfold WK.of
  split
  · simpa [WK.Fits]
  · split
    · simpa [WK.Fits]
    · trivial

/-- The value a word stands for: its low `w` bits. -/
def WK.abs : (k : WK) → (w : Nat) → k.T w → BitVec w
  | .u32, w, a => (a : UInt32).toBitVec.setWidth w
  | .u64, w, a => (a : UInt64).toBitVec.setWidth w
  | .bv, _, a => a

/-- A value as a word. -/
def WK.ofBV : (k : WK) → (w : Nat) → BitVec w → k.T w
  | .u32, _, x => UInt32.ofBitVec (x.setWidth 32)
  | .u64, _, x => UInt64.ofBitVec (x.setWidth 64)
  | .bv, _, x => x

theorem WK.abs_ofBV : ∀ (k : WK) (w : Nat), k.Fits w → ∀ x : BitVec w, k.abs w (k.ofBV w x) = x
  | .u32, _, h, x => by
    simp only [WK.abs, WK.ofBV, UInt32.toBitVec_ofBitVec]
    exact (BitVec.setWidth_setWidth_of_le x h).trans (BitVec.setWidth_eq x)
  | .u64, _, h, x => by
    simp only [WK.abs, WK.ofBV, UInt64.toBitVec_ofBitVec]
    exact (BitVec.setWidth_setWidth_of_le x h).trans (BitVec.setWidth_eq x)
  | .bv, _, _, _ => rfl

/-- The value of a word of width `w`. -/
abbrev Word.abs {w : Nat} (a : Word w) : BitVec w := (WK.of w).abs w a

theorem abs_u32 (a : UInt32) : WK.abs .u32 32 a = a.toBitVec := BitVec.setWidth_eq _
theorem abs_u64 (a : UInt64) : WK.abs .u64 64 a = a.toBitVec := BitVec.setWidth_eq _

/-! ## Machine helpers that core does not name -/

/-- Signed less-than. -/
@[inline] def slt32 (a b : UInt32) : Bool := a.toInt32 < b.toInt32
/-- Arithmetic shift right by the low 5 bits of `s`. -/
@[inline] def ashr32 (a s : UInt32) : UInt32 := (a.toInt32 >>> (s &&& 31).toInt32).toUInt32
/-- The high word of the signed product. -/
@[inline] def mulhss32 (a b : UInt32) : UInt32 :=
  ((a.toInt32.toInt64 * b.toInt32.toInt64).toUInt64 >>> 32).toUInt32
/-- The high word of the signed × unsigned product. -/
@[inline] def mulhsu32 (a b : UInt32) : UInt32 :=
  ((a.toInt32.toInt64 * b.toUInt64.toInt64).toUInt64 >>> 32).toUInt32
/-- The high word of the unsigned product. -/
@[inline] def mulhuu32 (a b : UInt32) : UInt32 := ((a.toUInt64 * b.toUInt64) >>> 32).toUInt32
/-- Sign extension from bit `w - 1` to 32 bits (`0 < w ≤ 32`): up, then arithmetically down. -/
@[inline] def sext32 (w : Nat) (a : UInt32) : UInt32 :=
  ashr32 (a <<< UInt32.ofNat (32 - w)) (UInt32.ofNat (32 - w))

theorem slt32_eq (a b : UInt32) : slt32 a b = a.toBitVec.slt b.toBitVec := by
  unfold slt32
  have := @Int32.lt_iff_toBitVec_slt a.toInt32 b.toInt32
  rw [UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32] at this
  cases h : a.toBitVec.slt b.toBitVec
  · simp only [h, Bool.false_eq_true, iff_false] at this; simp [this]
  · simp only [h, iff_true] at this; simp [this]

theorem ashr32_eq (a b : UInt32) : (ashr32 a b).toBitVec = a.toBitVec.sshiftRight (b.toNat % 32) := by
  unfold ashr32
  rw [Int32.toBitVec_toUInt32, Int32.toBitVec_shiftRight, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32]
  unfold BitVec.sshiftRight'
  congr 1
  have h1 : (b &&& 31).toNat = b.toNat % 32 := by
    rw [UInt32.toNat_and]; have : (31 : UInt32).toNat = 2 ^ 5 - 1 := rfl; rw [this, Nat.and_two_pow_sub_one_eq_mod]
  have hm : (b &&& 31).toBitVec.msb = false := by
    rw [BitVec.msb_eq_decide]; simp only [decide_eq_false_iff_not, Nat.not_le]
    rw [UInt32.toNat_toBitVec, h1]; omega
  have hm32 : (32#32 : BitVec 32).msb = false := by decide
  rw [BitVec.smod_eq]
  simp only [hm, show BitVec.msb (32 : BitVec 32) = false from hm32]
  show ((b &&& 31).toBitVec % 32).toNat = _
  rw [BitVec.toNat_umod, UInt32.toNat_toBitVec, h1]
  simp

theorem ofInt_toInt_sext64 (a : BitVec 32) : BitVec.ofInt 64 a.toInt = a.signExtend 64 := by
  apply BitVec.eq_of_toInt_eq
  rw [BitVec.toInt_ofInt, BitVec.toInt_signExtend_of_le (by decide)]
  have h1 := BitVec.le_toInt a
  have h2 := @BitVec.toInt_lt 32 a
  apply Int.bmod_eq_of_le <;> simp at * <;> omega

theorem ofInt_natCast_zext64 (a : BitVec 32) : BitVec.ofInt 64 (a.toNat : Int) = a.setWidth 64 := by
  rw [BitVec.ofInt_natCast]
  apply BitVec.eq_of_toNat_eq
  simp [BitVec.toNat_setWidth]

theorem extract_hi32 (x : BitVec 64) : x.extractLsb' 32 32 = (x >>> 32).setWidth 32 := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.extractLsb'_toNat, BitVec.toNat_setWidth, BitVec.toNat_ushiftRight]

theorem ushr64_32 (x : BitVec 64) : x >>> ((32 : UInt64).toBitVec % 64) = x >>> 32 := by
  rw [BitVec.ushiftRight_eq']; rfl

theorem mulhss32_eq (a b : UInt32) : (mulhss32 a b).toBitVec = mulhss a.toBitVec b.toBitVec := by
  unfold mulhss32 mulhss
  rw [show 2 * 32 = 64 from rfl, BitVec.ofInt_mul, ofInt_toInt_sext64, ofInt_toInt_sext64, extract_hi32]
  rw [UInt64.toBitVec_toUInt32, UInt64.toBitVec_shiftRight, Int64.toBitVec_toUInt64, Int64.toBitVec_mul,
    Int32.toBitVec_toInt64, Int32.toBitVec_toInt64, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32, ushr64_32]

theorem mulhsu32_eq (a b : UInt32) : (mulhsu32 a b).toBitVec = mulhsu a.toBitVec b.toBitVec := by
  unfold mulhsu32 mulhsu
  rw [show 2 * 32 = 64 from rfl, BitVec.ofInt_mul, ofInt_toInt_sext64, ofInt_natCast_zext64, extract_hi32]
  rw [UInt64.toBitVec_toUInt32, UInt64.toBitVec_shiftRight, Int64.toBitVec_toUInt64, Int64.toBitVec_mul,
    Int32.toBitVec_toInt64, UInt64.toBitVec_toInt64, UInt32.toBitVec_toInt32, UInt32.toBitVec_toUInt64, ushr64_32]

theorem mulhuu32_eq (a b : UInt32) : (mulhuu32 a b).toBitVec = mulhuu a.toBitVec b.toBitVec := by
  unfold mulhuu32 mulhuu
  rw [show 2 * 32 = 64 from rfl, BitVec.ofInt_mul, ofInt_natCast_zext64, ofInt_natCast_zext64, extract_hi32]
  rw [UInt64.toBitVec_toUInt32, UInt64.toBitVec_shiftRight, UInt64.toBitVec_mul, UInt32.toBitVec_toUInt64,
    UInt32.toBitVec_toUInt64, ushr64_32]

theorem sext32_eq (w : Nat) (hw0 : 0 < w) (hw : w ≤ 32) (a : UInt32) :
    (sext32 w a).toBitVec = (a.toBitVec.setWidth w).signExtend 32 := by
  unfold sext32
  have hs : (UInt32.ofNat (32 - w)).toNat = 32 - w := by
    rw [UInt32.toNat_ofNat']; exact Nat.mod_eq_of_lt (by omega)
  rw [ashr32_eq, hs, Nat.mod_eq_of_lt (by omega), UInt32.toBitVec_shiftLeft]
  have hsb : ((UInt32.ofNat (32 - w)).toBitVec % 32) = BitVec.ofNat 32 (32 - w) := by
    apply BitVec.eq_of_toNat_eq
    rw [BitVec.toNat_umod, UInt32.toNat_toBitVec, hs, show (32 : BitVec 32).toNat = 32 from rfl]
    simp only [BitVec.toNat_ofNat]
    rw [Nat.mod_eq_of_lt (by omega : 32 - w < 32), Nat.mod_eq_of_lt (by omega : 32 - w < 2 ^ 32)]
  rw [hsb, BitVec.shiftLeft_eq', BitVec.toNat_ofNat, Nat.mod_eq_of_lt (by omega : 32 - w < 2 ^ 32)]
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [BitVec.getLsbD_sshiftRight, BitVec.getLsbD_signExtend, BitVec.msb_eq_getLsbD_last,
    BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth]
  by_cases h1 : i < w
  · have h2 : 32 - w + i < 32 := by omega
    have h3 : ¬ (32 - w + i < 32 - w) := by omega
    simp [h1, h2, h3, hi, show 32 - w + i - (32 - w) = i by omega]
  · have h2 : ¬ (32 - w + i < 32) := by omega
    simp [h1, h2, hi, show 32 - 1 - (32 - w) = w - 1 by omega, show w - 1 < w by omega,
      show ¬ (32 - 1 < 32 - w) by omega]

/-! ## The 64-bit machine helpers

The machine forms of the operators at 64 bits that core does not name. They are in their own namespace
(`W64.slt`, `W64.mulhss`, ...), so that they do not clash with the helpers of the same names an engine defines
for itself. The high products are computed from the four products of the 32-bit halves (each fits in 64 bits);
the signed ones subtract the other operand from the unsigned high word when an operand is negative. -/

namespace W64

/-- Sign extension of a 32-bit word to 64 bits. -/
@[inline] def sx (a : UInt32) : UInt64 := a.toInt32.toInt64.toUInt64
/-- Signed less-than. -/
@[inline] def slt (a b : UInt64) : Bool := a.toInt64 < b.toInt64
/-- Arithmetic shift right by the low 6 bits of `s`. -/
@[inline] def ashr (a s : UInt64) : UInt64 := (a.toInt64 >>> (s &&& 63).toInt64).toUInt64
/-- Sign extension from bit `w - 1` to 64 bits (`0 < w ≤ 64`): up, then arithmetically down. -/
@[inline] def sext (w : Nat) (a : UInt64) : UInt64 :=
  ashr (a <<< UInt64.ofNat (64 - w)) (UInt64.ofNat (64 - w))
/-- The high word of the unsigned product, from the four products of the 32-bit halves (each fits in 64 bits):
the high product, the high halves of the two cross products, and the carry out of the middle column. -/
@[inline] def mulhuu (a b : UInt64) : UInt64 :=
  let a0 := a &&& 0xFFFFFFFF
  let a1 := a >>> 32
  let b0 := b &&& 0xFFFFFFFF
  let b1 := b >>> 32
  let p01 := a0 * b1
  let p10 := a1 * b0
  let mid := ((a0 * b0) >>> 32) + (p01 &&& 0xFFFFFFFF) + (p10 &&& 0xFFFFFFFF)
  a1 * b1 + (p01 >>> 32) + (p10 >>> 32) + (mid >>> 32)
/-- The high word of the signed × unsigned product: the unsigned one, less `b` when `a` is negative. -/
@[inline] def mulhsu (a b : UInt64) : UInt64 := mulhuu a b - (if a >>> 63 != 0 then b else 0)
/-- The high word of the signed product: the unsigned one, less `b` when `a` is negative, less `a` when `b` is. -/
@[inline] def mulhss (a b : UInt64) : UInt64 :=
  mulhuu a b - (if a >>> 63 != 0 then b else 0) - (if b >>> 63 != 0 then a else 0)

theorem sx_eq (a : UInt32) : (sx a).toBitVec = a.toBitVec.signExtend 64 := by
  unfold sx
  rw [Int64.toBitVec_toUInt64, Int32.toBitVec_toInt64, UInt32.toBitVec_toInt32]

theorem slt_eq (a b : UInt64) : slt a b = a.toBitVec.slt b.toBitVec := by
  unfold slt
  have := @Int64.lt_iff_toBitVec_slt a.toInt64 b.toInt64
  rw [UInt64.toBitVec_toInt64, UInt64.toBitVec_toInt64] at this
  cases h : a.toBitVec.slt b.toBitVec
  · simp only [h, Bool.false_eq_true, iff_false] at this; simp [this]
  · simp only [h, iff_true] at this; simp [this]

theorem ashr_eq (a b : UInt64) : (ashr a b).toBitVec = a.toBitVec.sshiftRight (b.toNat % 64) := by
  unfold ashr
  rw [Int64.toBitVec_toUInt64, Int64.toBitVec_shiftRight, UInt64.toBitVec_toInt64, UInt64.toBitVec_toInt64]
  unfold BitVec.sshiftRight'
  congr 1
  have h1 : (b &&& 63).toNat = b.toNat % 64 := by
    rw [UInt64.toNat_and]; have : (63 : UInt64).toNat = 2 ^ 6 - 1 := rfl; rw [this, Nat.and_two_pow_sub_one_eq_mod]
  have hm : (b &&& 63).toBitVec.msb = false := by
    rw [BitVec.msb_eq_decide]; simp only [decide_eq_false_iff_not, Nat.not_le]
    rw [UInt64.toNat_toBitVec, h1]; omega
  have hm64 : (64#64 : BitVec 64).msb = false := by decide
  rw [BitVec.smod_eq]
  simp only [hm, show BitVec.msb (64 : BitVec 64) = false from hm64]
  show ((b &&& 63).toBitVec % 64).toNat = _
  rw [BitVec.toNat_umod, UInt64.toNat_toBitVec, h1]
  simp

theorem shl_eq (a b : UInt64) : (a <<< b).toBitVec = a.toBitVec <<< (b.toNat % 64) := by
  rw [UInt64.toBitVec_shiftLeft, BitVec.shiftLeft_eq', BitVec.toNat_umod, UInt64.toNat_toBitVec]; rfl

theorem shr_eq (a b : UInt64) : (a >>> b).toBitVec = a.toBitVec >>> (b.toNat % 64) := by
  rw [UInt64.toBitVec_shiftRight, BitVec.ushiftRight_eq', BitVec.toNat_umod, UInt64.toNat_toBitVec]; rfl

theorem sext_eq (w : Nat) (hw0 : 0 < w) (hw : w ≤ 64) (a : UInt64) :
    (sext w a).toBitVec = (a.toBitVec.setWidth w).signExtend 64 := by
  unfold sext
  have hs : (UInt64.ofNat (64 - w)).toNat = 64 - w := by
    rw [UInt64.toNat_ofNat']; exact Nat.mod_eq_of_lt (by omega)
  rw [ashr_eq, hs, Nat.mod_eq_of_lt (by omega), shl_eq, hs, Nat.mod_eq_of_lt (by omega)]
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [BitVec.getLsbD_sshiftRight, BitVec.getLsbD_signExtend, BitVec.msb_eq_getLsbD_last,
    BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth]
  by_cases h1 : i < w
  · have h2 : 64 - w + i < 64 := by omega
    have h3 : ¬ (64 - w + i < 64 - w) := by omega
    simp [h1, h2, h3, hi, show 64 - w + i - (64 - w) = i by omega]
  · have h2 : ¬ (64 - w + i < 64) := by omega
    simp [h1, h2, hi, show 64 - 1 - (64 - w) = w - 1 by omega, show w - 1 < w by omega,
      show ¬ (64 - 1 < 64 - w) by omega]

theorem lt64 {x y : Nat} (hx : x < 2 ^ 32) (hy : y < 2 ^ 32) : x * y < 2 ^ 64 :=
  calc x * y < 2 ^ 32 * 2 ^ 32 := Nat.mul_lt_mul'' hx hy
    _ = 2 ^ 64 := rfl

theorem lt128 {x y : Nat} (hx : x < 2 ^ 64) (hy : y < 2 ^ 64) : x * y < 2 ^ 128 :=
  calc x * y < 2 ^ 64 * 2 ^ 64 := Nat.mul_lt_mul'' hx hy
    _ = 2 ^ 128 := rfl

/-- The high word's value: the product's bits 64 to 127. -/
theorem mulhuu_toNat (a b : UInt64) : (mulhuu a b).toNat = a.toNat * b.toNat / 2 ^ 64 := by
  unfold mulhuu
  simp only [UInt64.toNat_add, UInt64.toNat_mul, UInt64.toNat_and, UInt64.toNat_shiftRight]
  have hm : (0xFFFFFFFF : UInt64).toNat = 2 ^ 32 - 1 := rfl
  have h32 : (32 : UInt64).toNat % 64 = 32 := rfl
  rw [hm, h32]
  simp only [Nat.and_two_pow_sub_one_eq_mod, Nat.shiftRight_eq_div_pow]
  generalize ha : a.toNat = A
  generalize hb : b.toNat = B
  have hA : A < 2 ^ 64 := ha ▸ a.toNat_lt
  have hB : B < 2 ^ 64 := hb ▸ b.toNat_lt
  have ea := Nat.div_add_mod A (2 ^ 32)
  have eb := Nat.div_add_mod B (2 ^ 32)
  have ha0 := Nat.mod_lt A (show 2 ^ 32 > 0 by decide)
  have hb0 := Nat.mod_lt B (show 2 ^ 32 > 0 by decide)
  generalize A / 2 ^ 32 = a1 at ea ⊢
  generalize A % 2 ^ 32 = a0 at ea ha0 ⊢
  generalize B / 2 ^ 32 = b1 at eb ⊢
  generalize B % 2 ^ 32 = b0 at eb hb0 ⊢
  subst ea eb
  have ha1 : a1 < 2 ^ 32 := by omega
  have hb1 : b1 < 2 ^ 32 := by omega
  have l11 : a1 * b1 < 2 ^ 64:= lt64 ha1 hb1
  have l01 : a0 * b1 < 2 ^ 64:= lt64 ha0 hb1
  have l10 : a1 * b0 < 2 ^ 64:= lt64 ha1 hb0
  have l00 : a0 * b0 < 2 ^ 64:= lt64 ha0 hb0
  have e : (2 ^ 32 * a1 + a0) * (2 ^ 32 * b1 + b0) =
      2 ^ 64 * (a1 * b1) + 2 ^ 32 * (a0 * b1) + 2 ^ 32 * (a1 * b0) + a0 * b0 := by
    simp only [Nat.add_mul, Nat.mul_add]
    rw [show 2 ^ 32 * a1 * (2 ^ 32 * b1) = 2 ^ 64 * (a1 * b1) by
          rw [Nat.mul_assoc, Nat.mul_left_comm a1, ← Nat.mul_assoc, Nat.mul_comm a1],
        show 2 ^ 32 * a1 * b0 = 2 ^ 32 * (a1 * b0) from Nat.mul_assoc _ _ _,
        show a0 * (2 ^ 32 * b1) = 2 ^ 32 * (a0 * b1) by rw [Nat.mul_left_comm]]
    omega
  have hP := lt128 hA hB
  rw [e] at hP ⊢
  omega

theorem mulhuu_eq (a b : UInt64) : (mulhuu a b).toBitVec = LIFT.ISem.mulhuu a.toBitVec b.toBitVec := by
  apply BitVec.eq_of_toNat_eq
  unfold LIFT.ISem.mulhuu
  rw [UInt64.toNat_toBitVec, mulhuu_toNat, BitVec.extractLsb'_toNat, ← Int.natCast_mul, BitVec.ofInt_natCast,
    BitVec.toNat_ofNat, UInt64.toNat_toBitVec, UInt64.toNat_toBitVec, Nat.shiftRight_eq_div_pow]
  have hP := lt128 a.toNat_lt b.toNat_lt
  rw [show 2 * 64 = 128 from rfl]
  omega

theorem sign_eq (a : UInt64) : (a >>> 63 != 0) = decide (2 ^ 63 ≤ a.toNat) := by
  have e : (a >>> 63).toNat = a.toNat / 2 ^ 63 := by
    rw [UInt64.toNat_shiftRight, show (63 : UInt64).toNat % 64 = 63 from rfl, Nat.shiftRight_eq_div_pow]
  have hl := a.toNat_lt
  rw [Bool.eq_iff_iff, bne_iff_ne, ne_eq, decide_eq_true_iff, ← UInt64.toNat_inj, e]
  show ¬ a.toNat / 2 ^ 63 = 0 ↔ _
  omega

theorem toNat_cond (c : Bool) (x : UInt64) : (if c then x else 0).toNat = if c then x.toNat else 0 := by
  cases c <;> rfl

theorem ofInt_toInt_sext128 (a : BitVec 64) : BitVec.ofInt 128 a.toInt = a.signExtend 128 := by
  apply BitVec.eq_of_toInt_eq
  rw [BitVec.toInt_ofInt, BitVec.toInt_signExtend_of_le (by decide)]
  have h1 := BitVec.le_toInt a
  have h2 := @BitVec.toInt_lt 64 a
  apply Int.bmod_eq_of_le <;> simp at * <;> omega

theorem mulhss_eq (a b : UInt64) : (mulhss a b).toBitVec = LIFT.ISem.mulhss a.toBitVec b.toBitVec := by
  apply BitVec.eq_of_toNat_eq
  unfold mulhss LIFT.ISem.mulhss
  rw [show 2 * 64 = 128 from rfl, BitVec.ofInt_mul, ofInt_toInt_sext128, ofInt_toInt_sext128,
    BitVec.extractLsb'_toNat, BitVec.toNat_mul, BitVec.toNat_signExtend, BitVec.toNat_signExtend,
    BitVec.toNat_setWidth, BitVec.toNat_setWidth, UInt64.toNat_toBitVec, UInt64.toNat_sub, UInt64.toNat_sub,
    mulhuu_toNat, sign_eq, sign_eq, toNat_cond, toNat_cond, BitVec.msb_eq_decide, BitVec.msb_eq_decide]
  simp only [UInt64.toNat_toBitVec, Nat.shiftRight_eq_div_pow]
  have hA := a.toNat_lt
  have hB := b.toNat_lt
  generalize a.toNat = A at *
  generalize b.toNat = B at *
  have hP := lt128 hA hB
  rw [Nat.mod_eq_of_lt (show A < 2 ^ 128 by omega), Nat.mod_eq_of_lt (show B < 2 ^ 128 by omega),
    show 64 - 1 = 63 from rfl]
  by_cases ha : 2 ^ 63 ≤ A <;> by_cases hb : 2 ^ 63 ≤ B <;>
    simp only [ha, hb, decide_true, decide_false, ite_true, ite_false, Bool.false_eq_true, Nat.add_zero,
      Nat.add_mul, Nat.mul_add] <;> omega

theorem ofInt_natCast_zext128 (a : BitVec 64) : BitVec.ofInt 128 (a.toNat : Int) = a.setWidth 128 := by
  rw [BitVec.ofInt_natCast]
  apply BitVec.eq_of_toNat_eq
  simp [BitVec.toNat_setWidth]

theorem mulhsu_eq (a b : UInt64) : (mulhsu a b).toBitVec = LIFT.ISem.mulhsu a.toBitVec b.toBitVec := by
  apply BitVec.eq_of_toNat_eq
  unfold mulhsu LIFT.ISem.mulhsu
  rw [show 2 * 64 = 128 from rfl, BitVec.ofInt_mul, ofInt_toInt_sext128, ofInt_natCast_zext128,
    BitVec.extractLsb'_toNat, BitVec.toNat_mul, BitVec.toNat_signExtend,
    BitVec.toNat_setWidth, BitVec.toNat_setWidth, UInt64.toNat_toBitVec, UInt64.toNat_sub,
    mulhuu_toNat, sign_eq, toNat_cond, BitVec.msb_eq_decide]
  simp only [UInt64.toNat_toBitVec, Nat.shiftRight_eq_div_pow]
  have hA := a.toNat_lt
  have hB := b.toNat_lt
  generalize a.toNat = A at *
  generalize b.toNat = B at *
  have hP := lt128 hA hB
  rw [Nat.mod_eq_of_lt (show A < 2 ^ 128 by omega), Nat.mod_eq_of_lt (show B < 2 ^ 128 by omega),
    show 64 - 1 = 63 from rfl]
  by_cases ha : 2 ^ 63 ≤ A <;>
    simp only [ha, decide_true, decide_false, ite_true, ite_false, Bool.false_eq_true, Nat.add_zero,
      Nat.add_mul] <;> omega

end W64

theorem mask64_toNat (a : UInt64) (w : Nat) (hw : w < 64) :
    (a &&& UInt64.ofNat (2 ^ w - 1)).toNat = a.toNat % 2 ^ w := by
  rw [UInt64.toNat_and, UInt64.toNat_ofNat']
  have : 2 ^ w - 1 < 2 ^ 64 := by
    have := Nat.pow_lt_pow_right (a := 2) (by decide) hw; omega
  rw [Nat.mod_eq_of_lt this, Nat.and_two_pow_sub_one_eq_mod]

theorem setWidth_signExtend_of_le {w : Nat} (x : BitVec w) (v n : Nat) (hv : v ≤ n) :
    (x.signExtend n).setWidth v = x.signExtend v := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_setWidth, BitVec.getLsbD_signExtend]
  simp [hi, show i < n by omega]

/-- Sign extension through a wider width is sign extension. -/
theorem signExtend_signExtend_of_le {w m : Nat} (x : BitVec w) (h : w ≤ m) (n : Nat) :
    (x.signExtend m).signExtend n = x.signExtend n := by
  by_cases hn : m ≤ n
  · apply BitVec.eq_of_toInt_eq
    rw [BitVec.toInt_signExtend_of_le hn, BitVec.toInt_signExtend_of_le h,
      BitVec.toInt_signExtend_of_le (by omega)]
  · rw [BitVec.signExtend_eq_setWidth_of_le _ (by omega), setWidth_signExtend_of_le _ n m (by omega)]

/-! ## The operators on words, and their lemmas -/

/-- A binary operator that is exact on the low bits (addition, product, and, or, xor): the machine
operation at every width of the kind. -/
@[inline] def WK.low2 (g : (w : Nat) → BitVec w → BitVec w → BitVec w) (f32 : UInt32 → UInt32 → UInt32)
    (f64 : UInt64 → UInt64 → UInt64) : (k : WK) → (w : Nat) → k.T w → k.T w → k.T w
  | .u32, _, a, b => f32 a b
  | .u64, _, a, b => f64 a b
  | .bv, w, a, b => g w a b

theorem WK.low2_abs {g : (w : Nat) → BitVec w → BitVec w → BitVec w} {f32 : UInt32 → UInt32 → UInt32}
    {f64 : UInt64 → UInt64 → UInt64}
    (h32 : ∀ w, w ≤ 32 → ∀ a b : UInt32,
      (f32 a b).toBitVec.setWidth w = g w (a.toBitVec.setWidth w) (b.toBitVec.setWidth w))
    (h64 : ∀ w, w ≤ 64 → ∀ a b : UInt64,
      (f64 a b).toBitVec.setWidth w = g w (a.toBitVec.setWidth w) (b.toBitVec.setWidth w)) :
    ∀ (k : WK) (w : Nat), k.Fits w → ∀ a b, k.abs w (WK.low2 g f32 f64 k w a b) = g w (k.abs w a) (k.abs w b)
  | .u32, w, hw, a, b => h32 w hw a b
  | .u64, w, hw, a, b => h64 w hw a b
  | .bv, _, _, _, _ => rfl

/-- A unary operator exact on the low bits (not). -/
@[inline] def WK.low1 (g : (w : Nat) → BitVec w → BitVec w) (f32 : UInt32 → UInt32) (f64 : UInt64 → UInt64) :
    (k : WK) → (w : Nat) → k.T w → k.T w
  | .u32, _, a => f32 a
  | .u64, _, a => f64 a
  | .bv, w, a => g w a

theorem WK.low1_abs {g : (w : Nat) → BitVec w → BitVec w} {f32 : UInt32 → UInt32} {f64 : UInt64 → UInt64}
    (h32 : ∀ w, w ≤ 32 → ∀ a : UInt32, (f32 a).toBitVec.setWidth w = g w (a.toBitVec.setWidth w))
    (h64 : ∀ w, w ≤ 64 → ∀ a : UInt64, (f64 a).toBitVec.setWidth w = g w (a.toBitVec.setWidth w)) :
    ∀ (k : WK) (w : Nat), k.Fits w → ∀ a, k.abs w (WK.low1 g f32 f64 k w a) = g w (k.abs w a)
  | .u32, w, hw, a => h32 w hw a
  | .u64, w, hw, a => h64 w hw a
  | .bv, _, _, _ => rfl

/-- A binary operator: the machine operation at the kind's full width (32, 64), else the `BitVec`
operation. -/
@[inline] def WK.full2 (g : (w : Nat) → BitVec w → BitVec w → BitVec w) (f32 : UInt32 → UInt32 → UInt32)
    (f64 : UInt64 → UInt64 → UInt64) : (k : WK) → (w : Nat) → k.T w → k.T w → k.T w
  | .u32, w, a, b => if w = 32 then f32 a b else WK.ofBV .u32 w (g w (WK.abs .u32 w a) (WK.abs .u32 w b))
  | .u64, w, a, b => if w = 64 then f64 a b else WK.ofBV .u64 w (g w (WK.abs .u64 w a) (WK.abs .u64 w b))
  | .bv, w, a, b => g w a b

theorem WK.full2_abs {g : (w : Nat) → BitVec w → BitVec w → BitVec w} {f32 : UInt32 → UInt32 → UInt32}
    {f64 : UInt64 → UInt64 → UInt64}
    (h32 : ∀ a b : UInt32, (f32 a b).toBitVec = g 32 a.toBitVec b.toBitVec)
    (h64 : ∀ a b : UInt64, (f64 a b).toBitVec = g 64 a.toBitVec b.toBitVec) :
    ∀ (k : WK) (w : Nat), k.Fits w → ∀ a b, k.abs w (WK.full2 g f32 f64 k w a b) = g w (k.abs w a) (k.abs w b)
  | .u32, w, hw, a, b => by
    simp only [WK.full2]; split
    · subst_vars; rw [abs_u32, abs_u32, abs_u32, h32]
    · exact WK.abs_ofBV .u32 w hw _
  | .u64, w, hw, a, b => by
    simp only [WK.full2]; split
    · subst_vars; rw [abs_u64, abs_u64, abs_u64, h64]
    · exact WK.abs_ofBV .u64 w hw _
  | .bv, _, _, _, _ => rfl

/-- A comparison: the machine compare at the kind's full width, else the `BitVec` one. -/
@[inline] def WK.cmp (g : (w : Nat) → BitVec w → BitVec w → Bool) (f32 : UInt32 → UInt32 → Bool)
    (f64 : UInt64 → UInt64 → Bool) : (k : WK) → (w : Nat) → k.T w → k.T w → Bool
  | .u32, w, a, b => if w = 32 then f32 a b else g w (WK.abs .u32 w a) (WK.abs .u32 w b)
  | .u64, w, a, b => if w = 64 then f64 a b else g w (WK.abs .u64 w a) (WK.abs .u64 w b)
  | .bv, w, a, b => g w a b

theorem WK.cmp_abs {g : (w : Nat) → BitVec w → BitVec w → Bool} {f32 : UInt32 → UInt32 → Bool}
    {f64 : UInt64 → UInt64 → Bool}
    (h32 : ∀ a b : UInt32, f32 a b = g 32 a.toBitVec b.toBitVec)
    (h64 : ∀ a b : UInt64, f64 a b = g 64 a.toBitVec b.toBitVec) :
    ∀ (k : WK) (w : Nat) (a b : k.T w), WK.cmp g f32 f64 k w a b = g w (k.abs w a) (k.abs w b)
  | .u32, w, a, b => by
    simp only [WK.cmp]; split
    · subst_vars; rw [abs_u32, abs_u32, h32]
    · rfl
  | .u64, w, a, b => by
    simp only [WK.cmp]; split
    · subst_vars; rw [abs_u64, abs_u64, h64]
    · rfl
  | .bv, _, _, _ => rfl

/-- A shift of `a` (width `w`) by the value of `b` (width `v`): the machine shift when `w = 32` and
`v = 5`, or when `w = 64` and `v = 6` with the amount in a `UInt32` (the machine shift takes the amount's
low 5 or 6 bits, which here are all of it), else the `BitVec` shift. -/
@[inline] def WK.shift (g : (w : Nat) → BitVec w → Nat → BitVec w) (f32 : UInt32 → UInt32 → UInt32)
    (f64 : UInt64 → UInt64 → UInt64) : (k : WK) → (w : Nat) → (kb : WK) → (v : Nat) → k.T w → kb.T v → k.T w
  | .u32, w, .u32, v, a, b =>
    if w = 32 ∧ v = 5 then f32 a b else WK.ofBV .u32 w (g w (WK.abs .u32 w a) (WK.abs .u32 v b).toNat)
  | .u64, w, .u32, v, a, b =>
    if w = 64 ∧ v = 6 then f64 a (b : UInt32).toUInt64
    else WK.ofBV .u64 w (g w (WK.abs .u64 w a) (WK.abs .u32 v b).toNat)
  | k, w, kb, v, a, b => k.ofBV w (g w (k.abs w a) (kb.abs v b).toNat)

theorem WK.shift_abs {g : (w : Nat) → BitVec w → Nat → BitVec w} {f32 : UInt32 → UInt32 → UInt32}
    {f64 : UInt64 → UInt64 → UInt64}
    (h32 : ∀ a b : UInt32, (f32 a b).toBitVec = g 32 a.toBitVec (b.toNat % 32))
    (h64 : ∀ a b : UInt64, (f64 a b).toBitVec = g 64 a.toBitVec (b.toNat % 64)) :
    ∀ (k : WK) (w : Nat) (kb : WK) (v : Nat), k.Fits w → ∀ a b,
      k.abs w (WK.shift g f32 f64 k w kb v a b) = g w (k.abs w a) (kb.abs v b).toNat := by
  intro k w kb v hw a b
  cases k <;> cases kb <;> simp only [WK.shift] <;> try exact WK.abs_ofBV _ w hw _
  · split
    · rename_i h; obtain ⟨rfl, rfl⟩ := h
      rw [abs_u32, abs_u32, h32]; congr 1
    · exact WK.abs_ofBV _ w hw _
  · split
    · rename_i h; obtain ⟨rfl, rfl⟩ := h
      rw [abs_u64, abs_u64, h64]; congr 1
    · exact WK.abs_ofBV _ w hw _

/-- Zero extension (or truncation) from width `w` to `v`: the word itself (converted between `UInt32` and
`UInt64`) when `v ≤ w`, else the word masked to `w` bits (no mask from a full `UInt32`). -/
@[inline] def WK.zext : (k : WK) → (w : Nat) → (kv : WK) → (v : Nat) → k.T w → kv.T v
  | .u32, w, .u32, v, a => if v ≤ w then a else (a : UInt32) &&& UInt32.ofNat (2 ^ w - 1)
  | .u32, w, .u64, v, a =>
    if v ≤ w ∨ 32 ≤ w then (a : UInt32).toUInt64 else ((a : UInt32) &&& UInt32.ofNat (2 ^ w - 1)).toUInt64
  | .u64, w, .u32, v, a =>
    if v ≤ w then (a : UInt64).toUInt32 else (a : UInt64).toUInt32 &&& UInt32.ofNat (2 ^ w - 1)
  | .u64, w, .u64, v, a => if v ≤ w then a else (a : UInt64) &&& UInt64.ofNat (2 ^ w - 1)
  | k, w, kv, v, a => kv.ofBV v ((k.abs w a).setWidth v)

theorem mask_toNat (a : UInt32) (w : Nat) (hw : w < 32) :
    (a &&& UInt32.ofNat (2 ^ w - 1)).toNat = a.toNat % 2 ^ w := by
  rw [UInt32.toNat_and, UInt32.toNat_ofNat']
  have : 2 ^ w - 1 < 2 ^ 32 := by
    have := Nat.pow_lt_pow_right (a := 2) (by decide) hw; omega
  rw [Nat.mod_eq_of_lt this, Nat.and_two_pow_sub_one_eq_mod]

theorem WK.zext_abs : ∀ (k : WK) (w : Nat) (kv : WK) (v : Nat), k.Fits w → kv.Fits v → ∀ a,
    kv.abs v (WK.zext k w kv v a) = (k.abs w a).setWidth v := by
  intro k w kv v hw hv a
  cases k <;> cases kv <;> simp only [WK.zext] <;> try exact WK.abs_ofBV _ v hv _
  all_goals simp only [WK.Fits] at hw hv
  · split
    · rename_i h; simp only [WK.abs]; rw [BitVec.setWidth_setWidth_of_le _ h]
    · rename_i h
      apply BitVec.eq_of_toNat_eq
      simp only [WK.abs, BitVec.toNat_setWidth, UInt32.toNat_toBitVec]
      rw [mask_toNat a w (by omega)]
  · apply BitVec.eq_of_toNat_eq
    simp only [WK.abs, BitVec.toNat_setWidth, UInt64.toNat_toBitVec, UInt32.toNat_toBitVec]
    split
    · rename_i h
      rw [UInt32.toNat_toUInt64]
      rcases h with h | h
      · rw [Nat.mod_mod_of_dvd _ (Nat.pow_dvd_pow 2 h)]
      · rw [Nat.mod_eq_of_lt (show a.toNat < 2 ^ w from Nat.lt_of_lt_of_le a.toNat_lt (Nat.pow_le_pow_right
          (by decide) h))]
    · rename_i h
      rw [UInt32.toNat_toUInt64, mask_toNat a w (by omega)]
  · apply BitVec.eq_of_toNat_eq
    simp only [WK.abs, BitVec.toNat_setWidth, UInt64.toNat_toBitVec, UInt32.toNat_toBitVec]
    split
    · rename_i h
      rw [UInt64.toNat_toUInt32, Nat.mod_mod_of_dvd _ (Nat.pow_dvd_pow 2 hv),
        Nat.mod_mod_of_dvd _ (Nat.pow_dvd_pow 2 h)]
    · rename_i h
      rw [mask_toNat _ w (by omega), UInt64.toNat_toUInt32,
        Nat.mod_mod_of_dvd _ (Nat.pow_dvd_pow 2 (by omega : w ≤ 32))]
  · split
    · rename_i h; simp only [WK.abs]; rw [BitVec.setWidth_setWidth_of_le _ h]
    · rename_i h
      apply BitVec.eq_of_toNat_eq
      simp only [WK.abs, BitVec.toNat_setWidth, UInt64.toNat_toBitVec]
      rw [mask64_toNat a w (by omega)]

/-- Sign extension (or truncation) from width `w` to `v`: the word itself (converted between `UInt32` and
`UInt64`) when `v ≤ w`, else two shifts (`sext32`, `W64.sext`), and from a `UInt32` to a `UInt64` the machine
sign extension of the 32-bit word (`W64.sx`, after `sext32` below 32 bits). -/
@[inline] def WK.sext : (k : WK) → (w : Nat) → (kv : WK) → (v : Nat) → k.T w → kv.T v
  | .u32, w, .u32, v, a =>
    if v ≤ w then a else if 0 < w then sext32 w a else WK.ofBV .u32 v ((WK.abs .u32 w a).signExtend v)
  | .u32, w, .u64, v, a =>
    if v ≤ w then (a : UInt32).toUInt64 else if 32 ≤ w then W64.sx a
    else if 0 < w then W64.sx (sext32 w a) else WK.ofBV .u64 v ((WK.abs .u32 w a).signExtend v)
  | .u64, w, .u32, v, a =>
    if v ≤ w then (a : UInt64).toUInt32 else if 0 < w then sext32 w (a : UInt64).toUInt32
    else WK.ofBV .u32 v ((WK.abs .u64 w a).signExtend v)
  | .u64, w, .u64, v, a =>
    if v ≤ w then a else if 0 < w then W64.sext w a else WK.ofBV .u64 v ((WK.abs .u64 w a).signExtend v)
  | k, w, kv, v, a => kv.ofBV v ((k.abs w a).signExtend v)

theorem setWidth_signExtend32 {w : Nat} (x : BitVec w) (v : Nat) (hv : v ≤ 32) :
    (x.signExtend 32).setWidth v = x.signExtend v := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_setWidth, BitVec.getLsbD_signExtend]
  simp [hi, show i < 32 by omega]

theorem WK.sext_abs : ∀ (k : WK) (w : Nat) (kv : WK) (v : Nat), k.Fits w → kv.Fits v → ∀ a,
    kv.abs v (WK.sext k w kv v a) = (k.abs w a).signExtend v := by
  intro k w kv v hw hv a
  cases k <;> cases kv <;> simp only [WK.sext] <;> try exact WK.abs_ofBV _ v hv _
  all_goals simp only [WK.Fits] at hw hv
  · split
    · rename_i h; simp only [WK.abs]
      rw [BitVec.signExtend_eq_setWidth_of_le _ h, BitVec.setWidth_setWidth_of_le _ h]
    · split
      · rename_i _ h0
        simp only [WK.abs]; rw [sext32_eq w h0 hw, setWidth_signExtend32 _ v hv]
      · exact WK.abs_ofBV .u32 v hv _
  · split
    · rename_i h; simp only [WK.abs]
      rw [UInt32.toBitVec_toUInt64, BitVec.setWidth_setWidth_of_le _ hv,
        BitVec.signExtend_eq_setWidth_of_le _ h, BitVec.setWidth_setWidth_of_le _ h]
    · split
      · rename_i _ h32
        have : w = 32 := by omega
        subst this
        simp only [WK.abs]; rw [W64.sx_eq, setWidth_signExtend_of_le _ v 64 hv, BitVec.setWidth_eq]
      · split
        · rename_i _ _ h0
          simp only [WK.abs]
          rw [W64.sx_eq, sext32_eq w h0 hw, setWidth_signExtend_of_le _ v 64 hv,
            signExtend_signExtend_of_le _ hw]
        · exact WK.abs_ofBV .u64 v hv _
  · split
    · rename_i h; simp only [WK.abs]
      rw [UInt64.toBitVec_toUInt32, BitVec.setWidth_setWidth_of_le _ hv,
        BitVec.signExtend_eq_setWidth_of_le _ h, BitVec.setWidth_setWidth_of_le _ h]
    · split
      · rename_i h h0
        simp only [WK.abs]
        rw [sext32_eq w h0 (by omega), setWidth_signExtend32 _ v hv, UInt64.toBitVec_toUInt32,
          BitVec.setWidth_setWidth_of_le _ (by omega : w ≤ 32)]
      · exact WK.abs_ofBV .u32 v hv _
  · split
    · rename_i h; simp only [WK.abs]
      rw [BitVec.signExtend_eq_setWidth_of_le _ h, BitVec.setWidth_setWidth_of_le _ h]
    · split
      · rename_i _ h0
        simp only [WK.abs]; rw [W64.sext_eq w h0 hw, setWidth_signExtend_of_le _ v 64 hv]
      · exact WK.abs_ofBV .u64 v hv _

/-- `len` bits from bit `start`: inside the value, a shift (none from bit 0), and from a `UInt64` to a `UInt32`
its low word. -/
@[inline] def WK.extract : (k : WK) → (w : Nat) → (start len : Nat) → (kl : WK) → k.T w → kl.T len
  | .u32, w, start, len, .u32, a =>
    if start + len ≤ w then (if start = 0 then a else (a : UInt32) >>> UInt32.ofNat start)
    else WK.ofBV .u32 len ((WK.abs .u32 w a).extractLsb' start len)
  | .u64, w, start, len, .u32, a =>
    if start + len ≤ w then
      (if start = 0 then (a : UInt64).toUInt32 else ((a : UInt64) >>> UInt64.ofNat start).toUInt32)
    else WK.ofBV .u32 len ((WK.abs .u64 w a).extractLsb' start len)
  | .u64, w, start, len, .u64, a =>
    if start + len ≤ w then (if start = 0 then a else (a : UInt64) >>> UInt64.ofNat start)
    else WK.ofBV .u64 len ((WK.abs .u64 w a).extractLsb' start len)
  | k, w, start, len, kl, a => kl.ofBV len ((k.abs w a).extractLsb' start len)

theorem WK.extract_abs : ∀ (k : WK) (w start len : Nat) (kl : WK), k.Fits w → kl.Fits len → ∀ a,
    kl.abs len (WK.extract k w start len kl a) = (k.abs w a).extractLsb' start len := by
  intro k w start len kl hw hl a
  cases k <;> cases kl <;> simp only [WK.extract] <;> try exact WK.abs_ofBV _ len hl _
  all_goals simp only [WK.Fits] at hw hl
  rotate_left
  · split
    · rename_i h
      apply BitVec.eq_of_getLsbD_eq; intro i hi
      split
      · subst_vars
        simp only [WK.abs, BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb', UInt64.toBitVec_toUInt32]
        simp [hi, show i < w by omega, show i < 32 by omega]
      · have hs : start < 64 := by omega
        have e : (UInt64.ofNat start).toNat % 64 = start := by
          rw [UInt64.toNat_ofNat', Nat.mod_eq_of_lt (by omega : start < 2 ^ 64), Nat.mod_eq_of_lt hs]
        simp only [WK.abs, BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb', UInt64.toBitVec_toUInt32,
          W64.shr_eq, e, BitVec.getLsbD_ushiftRight]
        simp [hi, show start + i < w by omega, show i < 32 by omega]
    · exact WK.abs_ofBV .u32 len hl _
  · split
    · rename_i h
      apply BitVec.eq_of_getLsbD_eq; intro i hi
      split
      · subst_vars
        simp only [WK.abs, BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb']
        simp [hi, show i < w by omega]
      · have hs : start < 64 := by omega
        have e : (UInt64.ofNat start).toNat % 64 = start := by
          rw [UInt64.toNat_ofNat', Nat.mod_eq_of_lt (by omega : start < 2 ^ 64), Nat.mod_eq_of_lt hs]
        simp only [WK.abs, BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb', W64.shr_eq, e,
          BitVec.getLsbD_ushiftRight]
        simp [hi, show start + i < w by omega]
    · exact WK.abs_ofBV .u64 len hl _
  split
  · rename_i h
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    split
    · subst_vars
      simp only [WK.abs, BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb']
      simp [hi, show i < w by omega]
    · rename_i h0
      have hs : start < 32 := by omega
      simp only [WK.abs, BitVec.getLsbD_setWidth, BitVec.getLsbD_extractLsb', UInt32.toBitVec_shiftRight]
      have e : ((UInt32.ofNat start).toBitVec % 32) = BitVec.ofNat 32 start := by
        apply BitVec.eq_of_toNat_eq
        rw [BitVec.toNat_umod, UInt32.toNat_toBitVec, UInt32.toNat_ofNat',
          show (32 : BitVec 32).toNat = 32 from rfl]
        simp only [BitVec.toNat_ofNat]
        rw [Nat.mod_eq_of_lt (by omega : start < 2 ^ 32), Nat.mod_eq_of_lt hs]
      rw [e, BitVec.ushiftRight_eq', BitVec.toNat_ofNat, Nat.mod_eq_of_lt (by omega : start < 2 ^ 32),
        BitVec.getLsbD_ushiftRight]
      simp [hi, show start + i < w by omega]
  · exact WK.abs_ofBV .u32 len hl _

/-- Concatenation (`a` high, `b` low): within `u32`, a shift and an or, when the result fits and `a`
has bits. -/
@[inline] def WK.concat : (ka : WK) → (w : Nat) → (kb : WK) → (v : Nat) → (kr : WK) → ka.T w → kb.T v →
    kr.T (w + v)
  | .u32, w, .u32, v, .u32, a, b =>
    if w + v ≤ 32 ∧ 0 < w then ((a : UInt32) <<< UInt32.ofNat v) ||| ((b : UInt32) &&& UInt32.ofNat (2 ^ v - 1))
    else WK.ofBV .u32 (w + v) (WK.abs .u32 w a ++ WK.abs .u32 v b)
  | ka, w, kb, v, kr, a, b => kr.ofBV (w + v) (ka.abs w a ++ kb.abs v b)

theorem WK.concat_abs : ∀ (ka : WK) (w : Nat) (kb : WK) (v : Nat) (kr : WK), kr.Fits (w + v) → ∀ a b,
    kr.abs (w + v) (WK.concat ka w kb v kr a b) = ka.abs w a ++ kb.abs v b := by
  intro ka w kb v kr hr a b
  cases ka <;> cases kb <;> cases kr <;> simp only [WK.concat] <;> try exact WK.abs_ofBV _ _ hr _
  split
  · rename_i h; obtain ⟨h1, h2⟩ := h
    have hv : v < 32 := by omega
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    have e : ((UInt32.ofNat v).toBitVec % 32) = BitVec.ofNat 32 v := by
      apply BitVec.eq_of_toNat_eq
      rw [BitVec.toNat_umod, UInt32.toNat_toBitVec, UInt32.toNat_ofNat',
        show (32 : BitVec 32).toNat = 32 from rfl]
      simp only [BitVec.toNat_ofNat]
      rw [Nat.mod_eq_of_lt (by omega : v < 2 ^ 32), Nat.mod_eq_of_lt hv]
    have hm : ∀ j, (UInt32.ofNat (2 ^ v - 1)).toBitVec.getLsbD j = decide (j < v) := by
      intro j
      have : (UInt32.ofNat (2 ^ v - 1)).toBitVec = (BitVec.allOnes v).setWidth 32 := by
        apply BitVec.eq_of_toNat_eq
        rw [UInt32.toNat_toBitVec, UInt32.toNat_ofNat', BitVec.toNat_setWidth, BitVec.toNat_allOnes]
      rw [this, BitVec.getLsbD_setWidth, BitVec.getLsbD_allOnes]
      by_cases hj : j < v
      · simp [hj, show j < 32 by omega]
      · simp [hj]
    simp only [WK.abs, BitVec.getLsbD_setWidth, UInt32.toBitVec_or, UInt32.toBitVec_and,
      UInt32.toBitVec_shiftLeft, e, BitVec.shiftLeft_eq', BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt (show v < 2 ^ 32 by omega), BitVec.getLsbD_or, BitVec.getLsbD_and,
      BitVec.getLsbD_shiftLeft, BitVec.getLsbD_append, hm]
    by_cases hiv : i < v
    · simp [hi, hiv, show i < 32 by omega]
    · simp [hi, hiv, show i < 32 by omega, show i - v < w by omega]
  · exact WK.abs_ofBV _ _ hr _

/-- A Boolean as a 1-bit word. -/
@[inline] def WK.ofBool : (k : WK) → Bool → k.T 1
  | .u32, b => if b then (1 : UInt32) else 0
  | k, b => k.ofBV 1 (BitVec.ofBool b)

theorem WK.ofBool_abs : ∀ (k : WK), k.Fits 1 → ∀ b, k.abs 1 (WK.ofBool k b) = BitVec.ofBool b := by
  intro k hk b
  cases k <;> simp only [WK.ofBool] <;> try exact WK.abs_ofBV _ 1 hk _
  cases b <;> rfl

/-- Bit `i`: within `u32` or `u64`, a shift and a test of the low bit. -/
@[inline] def WK.bit (i : Nat) : (k : WK) → (w : Nat) → k.T w → Bool
  | .u32, w, a => if i < w then ((a : UInt32) >>> UInt32.ofNat i) &&& 1 != 0 else false
  | .u64, w, a => if i < w then ((a : UInt64) >>> UInt64.ofNat i) &&& 1 != 0 else false
  | k, w, a => (k.abs w a).getLsbD i

theorem and1_ne0 (x : UInt32) : (x &&& 1 != 0) = decide (x.toNat % 2 = 1) := by
  have h1 : (x &&& 1).toNat = x.toNat % 2 := by
    rw [UInt32.toNat_and, show (1 : UInt32).toNat = 1 from rfl, Nat.and_one_is_mod]
  rcases Nat.mod_two_eq_zero_or_one x.toNat with h | h
  · have : x &&& 1 = 0 := UInt32.toNat_inj.mp (by rw [h1, h]; rfl)
    rw [this, h]; rfl
  · have : x &&& 1 = 1 := UInt32.toNat_inj.mp (by rw [h1, h]; rfl)
    rw [this, h]; rfl

theorem and1_ne0_64 (x : UInt64) : (x &&& 1 != 0) = decide (x.toNat % 2 = 1) := by
  have h1 : (x &&& 1).toNat = x.toNat % 2 := by
    rw [UInt64.toNat_and, show (1 : UInt64).toNat = 1 from rfl, Nat.and_one_is_mod]
  rcases Nat.mod_two_eq_zero_or_one x.toNat with h | h
  · have : x &&& 1 = 0 := UInt64.toNat_inj.mp (by rw [h1, h]; rfl)
    rw [this, h]; rfl
  · have : x &&& 1 = 1 := UInt64.toNat_inj.mp (by rw [h1, h]; rfl)
    rw [this, h]; rfl

theorem WK.bit_abs (i : Nat) : ∀ (k : WK) (w : Nat), k.Fits w → ∀ a, WK.bit i k w a = (k.abs w a).getLsbD i := by
  intro k w hw a
  cases k <;> simp only [WK.bit]
  · simp only [WK.Fits] at hw
    simp only [WK.abs, BitVec.getLsbD_setWidth]
    split
    · rename_i h
      have hi : i < 32 := by omega
      rw [and1_ne0, UInt32.toNat_shiftRight, UInt32.toNat_ofNat', Nat.mod_eq_of_lt (by omega : i < 2 ^ 32),
        Nat.mod_eq_of_lt hi, BitVec.getLsbD, UInt32.toNat_toBitVec, Nat.testBit_eq_decide_div_mod_eq,
        Nat.shiftRight_eq_div_pow]
      simp [h]
    · rename_i h; simp [h]
  · simp only [WK.Fits] at hw
    simp only [WK.abs, BitVec.getLsbD_setWidth]
    split
    · rename_i h
      have hi : i < 64 := by omega
      rw [and1_ne0_64, UInt64.toNat_shiftRight, UInt64.toNat_ofNat', Nat.mod_eq_of_lt (by omega : i < 2 ^ 64),
        Nat.mod_eq_of_lt hi, BitVec.getLsbD, UInt64.toNat_toBitVec, Nat.testBit_eq_decide_div_mod_eq,
        Nat.shiftRight_eq_div_pow]
      simp [h]
    · rename_i h; simp [h]

/-! ## The machine forms of the remaining operators -/

theorem u32_beq (a b : UInt32) : (a == b) = (a.toBitVec == b.toBitVec) := by
  by_cases h : a = b
  · subst h; rw [beq_self_eq_true, beq_self_eq_true]
  · have : a.toBitVec ≠ b.toBitVec := fun e => h (UInt32.toBitVec_inj.mp e)
    rw [beq_eq_false_iff_ne.mpr h, beq_eq_false_iff_ne.mpr this]

theorem u64_beq (a b : UInt64) : (a == b) = (a.toBitVec == b.toBitVec) := by
  by_cases h : a = b
  · subst h; rw [beq_self_eq_true, beq_self_eq_true]
  · have : a.toBitVec ≠ b.toBitVec := fun e => h (UInt64.toBitVec_inj.mp e)
    rw [beq_eq_false_iff_ne.mpr h, beq_eq_false_iff_ne.mpr this]

theorem u32_ult (a b : UInt32) : decide (a < b) = a.toBitVec.ult b.toBitVec := by
  rw [Bool.eq_iff_iff, decide_eq_true_iff, BitVec.ult_iff_lt, UInt32.lt_iff_toBitVec_lt]

theorem u64_ult (a b : UInt64) : decide (a < b) = a.toBitVec.ult b.toBitVec := by
  rw [Bool.eq_iff_iff, decide_eq_true_iff, BitVec.ult_iff_lt, UInt64.lt_iff_toBitVec_lt]

theorem u32_shl (a b : UInt32) : (a <<< b).toBitVec = a.toBitVec <<< (b.toNat % 32) := by
  rw [UInt32.toBitVec_shiftLeft, BitVec.shiftLeft_eq', BitVec.toNat_umod, UInt32.toNat_toBitVec]; rfl

theorem u32_shr (a b : UInt32) : (a >>> b).toBitVec = a.toBitVec >>> (b.toNat % 32) := by
  rw [UInt32.toBitVec_shiftRight, BitVec.ushiftRight_eq', BitVec.toNat_umod, UInt32.toNat_toBitVec]; rfl

/-! ## Values of every sort, and the fields -/

/-- The machine form of a value of sort `t`. -/
@[reducible] def Rep : Ty → Type
  | .bv w => Word w
  | .bool => Bool

/-- The value a machine form stands for. -/
def Rep.abs : {t : Ty} → Rep t → t.denote
  | .bv w, a => (WK.of w).abs w a
  | .bool, b => b

/-- The fields and the loaded values, in machine form. -/
inductive REnv : List Ty → Type where
  | nil : REnv []
  | cons {t : Ty} {Γ : List Ty} : Rep t → REnv Γ → REnv (t :: Γ)

def REnv.get : {Γ : List Ty} → {t : Ty} → REnv Γ → Var Γ t → Rep t
  | _, _, .cons v _, .here => v
  | _, _, .cons _ e, .there x => e.get x

/-- The values the fields stand for. -/
def REnv.abs : {Γ : List Ty} → REnv Γ → Env Γ
  | _, .nil => .nil
  | _, .cons v e => .cons (Rep.abs v) e.abs

theorem REnv.abs_get : ∀ {Γ : List Ty} {t : Ty} (e : REnv Γ) (x : Var Γ t), Rep.abs (e.get x) = e.abs.get x
  | _, _, .cons _ _, .here => rfl
  | _, _, .cons _ e, .there x => REnv.abs_get e x

/-! ## What the engine promises about a field -/

/-- A `UInt32` that is its low `w` bits sign-extended to 32 bits. -/
def WK.SExt : (k : WK) → (w : Nat) → k.T w → Prop
  | .u32, w, a => (a : UInt32).toBitVec = ((a : UInt32).toBitVec.setWidth w).signExtend 32
  | .u64, _, _ => True
  | .bv, _, _ => True

/-- A `UInt32` whose low `v` bits are zero. -/
def WK.ShlZ : (k : WK) → (w v : Nat) → k.T w → Prop
  | .u32, _, v, a => (a : UInt32) &&& UInt32.ofNat (2 ^ v - 1) = 0
  | .u64, _, _, _ => True
  | .bv, _, _, _ => True

/-- The word shifted down by `v` bits (the field of a word of form `shl v`). -/
@[inline] def WK.shr : (k : WK) → (w v : Nat) → k.T w → k.T w
  | .u32, _, v, a => (a : UInt32) >>> UInt32.ofNat v
  | .u64, w, v, a => WK.ofBV .u64 w (WK.abs .u64 w a >>> v)
  | .bv, _, v, a => a >>> v

/-- Sign extension of a word that is already sign-extended (`WK.SExt`): to 32 bits within `u32`, the
word itself; from a `UInt32` to a `UInt64`, the machine sign extension of the word (`W64.sx`); else `WK.sext`. -/
@[inline] def WK.sextS (k : WK) (w : Nat) (kv : WK) (v : Nat) (a : k.T w) : kv.T v :=
  match k, kv, a with
  | .u32, .u32, a => if v = 32 then (a : UInt32) else WK.sext .u32 w .u32 v a
  | .u32, .u64, a => W64.sx a
  | k, kv, a => WK.sext k w kv v a

theorem WK.sextS_abs : ∀ (k : WK) (w : Nat) (kv : WK) (v : Nat), k.Fits w → kv.Fits v → ∀ a, WK.SExt k w a →
    kv.abs v (WK.sextS k w kv v a) = (k.abs w a).signExtend v := by
  intro k w kv v hw hv a ha
  cases k <;> cases kv <;> simp only [WK.sextS] <;> try exact WK.sext_abs _ _ _ _ hw hv a
  · split
    · rename_i h; subst h
      simp only [WK.abs]
      rw [BitVec.setWidth_eq]; exact ha
    · exact WK.sext_abs _ _ _ _ hw hv a
  · simp only [WK.SExt] at ha
    simp only [WK.Fits] at hw hv
    simp only [WK.abs]
    rw [W64.sx_eq, setWidth_signExtend_of_le _ v 64 hv, congrArg (BitVec.signExtend v) ha,
      signExtend_signExtend_of_le _ hw]

/-- Concatenation with a high part of form `shl v` (its word is the part shifted up by `v`, zeros
below): within `u32` at 32 bits, the word or-ed with the low part's `v` bits; else `WK.concat` of the
part (`WK.shr`). -/
@[inline] def WK.concatS (ka : WK) (w : Nat) (kb : WK) (v : Nat) (kr : WK) (a : ka.T w) (b : kb.T v) :
    kr.T (w + v) :=
  match ka, kb, kr, a, b with
  | .u32, .u32, .u32, a, b =>
    if w + v = 32 then (a : UInt32) ||| ((b : UInt32) &&& UInt32.ofNat (2 ^ v - 1))
    else WK.concat .u32 w .u32 v .u32 (WK.shr .u32 w v a) b
  | ka, kb, kr, a, b => WK.concat ka w kb v kr (WK.shr ka w v a) b

theorem testBit_mask32 (v i : Nat) (hv : v ≤ 32) (hi : i < 32) :
    (UInt32.ofNat (2 ^ v - 1)).toBitVec.getLsbD i = decide (i < v) := by
  have hlt : 2 ^ v - 1 < 2 ^ 32 := by
    have := Nat.pow_le_pow_right (n := 2) (by decide) hv; omega
  rw [UInt32.toBitVec_ofNat', BitVec.getLsbD_ofNat, Nat.testBit_two_pow_sub_one]
  simp [hi]

theorem WK.concatS_abs : ∀ (ka : WK) (w : Nat) (kb : WK) (v : Nat) (kr : WK), ka.Fits w → kb.Fits v →
    kr.Fits (w + v) → ∀ a b, WK.ShlZ ka w v a →
    kr.abs (w + v) (WK.concatS ka w kb v kr a b) = ka.abs w (WK.shr ka w v a) ++ kb.abs v b := by
  intro ka w kb v kr _ _ hr a b ha
  cases ka <;> cases kb <;> cases kr <;> simp only [WK.concatS] <;> try exact WK.concat_abs _ _ _ _ _ hr _ _
  split
  · rename_i h
    have hv : v ≤ 32 := by omega
    simp only [WK.ShlZ] at ha
    have hz : ∀ i, i < v → a.toBitVec.getLsbD i = false := by
      intro i hi
      have e := congrArg (fun x : UInt32 => x.toBitVec.getLsbD i) ha
      simp only [UInt32.toBitVec_and, BitVec.getLsbD_and] at e
      rw [testBit_mask32 v i hv (by omega)] at e
      simpa [hi] using e
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    simp only [WK.abs, WK.shr, BitVec.getLsbD_setWidth, BitVec.getLsbD_append, UInt32.toBitVec_or,
      UInt32.toBitVec_and, BitVec.getLsbD_or, BitVec.getLsbD_and, u32_shr]
    rw [testBit_mask32 v i hv (by omega)]
    by_cases hiv : i < v
    · simp [hiv, hz i hiv, show i < w + v by omega]
    · have e : v % 32 = v := Nat.mod_eq_of_lt (by omega)
      simp [hiv, BitVec.getLsbD_ushiftRight, show i - v < w by omega, show i < w + v by omega, e,
        show v + (i - v) = i by omega]
  · exact WK.concat_abs _ _ _ _ _ hr _ _

/-- What the engine promises about a field's word beyond its low bits; one per field, fixed when the
compiler is specialized. -/
inductive FForm where
  /-- nothing: the field is the word's low bits -/
  | low
  /-- the field sign-extended to the word (`WK.SExt`): an immediate a decoder sign-extends -/
  | sext
  /-- the field shifted up by `v` bits, zeros below (`WK.ShlZ`): an upper immediate in place -/
  | shl (v : Nat)
  deriving DecidableEq, Repr

/-- The form of field `x` (by position; `low` past the list's end). -/
def formOf : List FForm → {Γ : List Ty} → {t : Ty} → Var Γ t → FForm
  | f :: _, _, _, .here => f
  | _ :: fm, _, _, .there x => formOf fm x
  | [], _, _, _ => .low

/-- A field's word keeps its form's promise. -/
def FForm.Holds : FForm → {t : Ty} → Rep t → Prop
  | .low, _, _ => True
  | .sext, .bv w, a => WK.SExt (WK.of w) w a
  | .shl v, .bv w, a => WK.ShlZ (WK.of w) w v a
  | _, .bool, _ => True

/-- The field's word in the compiler's own form (its low bits are the field): the word shifted down
for `shl v`, else the word. -/
def FForm.val : FForm → {t : Ty} → Rep t → Rep t
  | .shl v, .bv w, a => WK.shr (WK.of w) w v a
  | _, _, a => a

/-- Every field's word keeps its form's promise. -/
def REnv.Holds : List FForm → {Γ : List Ty} → REnv Γ → Prop
  | f :: fm, _, .cons v e => f.Holds v ∧ REnv.Holds fm e
  | _, _, _ => True

theorem REnv.Holds.get : ∀ {fm : List FForm} {Γ : List Ty} {t : Ty} {env : REnv Γ}, env.Holds fm →
    ∀ x : Var Γ t, (formOf fm x).Holds (env.get x)
  | _ :: _, _, _, .cons _ _, h, .here => h.1
  | _ :: _, _, _, .cons _ _, h, .there x => REnv.Holds.get h.2 x
  | [], _, _, _, _, _ => trivial

/-- The fields' values, through their forms. -/
def REnv.absF : List FForm → {Γ : List Ty} → REnv Γ → Env Γ
  | f :: fm, _, .cons v e => .cons (Rep.abs (f.val v)) (REnv.absF fm e)
  | _ :: _, _, .nil => .nil
  | [], _, e => e.abs

theorem REnv.absF_get : ∀ {fm : List FForm} {Γ : List Ty} {t : Ty} (env : REnv Γ) (x : Var Γ t),
    Rep.abs ((formOf fm x).val (env.get x)) = (env.absF fm).get x
  | _ :: _, _, _, .cons _ _, .here => rfl
  | _ :: _, _, _, .cons _ e, .there x => REnv.absF_get e x
  | [], _, _, e, x => REnv.abs_get e x

/-! ## The target -/

/-- How compiled code reads the context `χ` (the state before the instruction) and reads and changes
a state `τ`, in machine words. `rdMem` and `wrMem` return `none` for an access the target does not do
directly; `rdCsr c` is `none` for a CSR it does not read (decided when compiling). -/
structure FIface (S : Sig) (C : Type) (χ τ : Type) where
  pc    : χ → τ → Word S.xlen
  npc   : χ → τ → Word S.xlen
  setPc : χ → τ → Word S.xlen → τ
  rdReg : χ → τ → Word S.rw → Word S.xlen
  wrReg : χ → τ → Word S.rw → Word S.xlen → τ
  rdMem : χ → τ → (n : Nat) → Word S.xlen → Option (Word (8 * n))
  wrMem : χ → τ → (n : Nat) → Word S.xlen → Word (8 * n) → Option τ
  rdCsr : BitVec S.cw → Option (χ → τ → Word S.xlen)
  /-- a write to the CSR `n` that a term names by a literal (`wrcsr (const n) v`), when the target makes it in
  machine words (`none`, the default: not compiled); the write may decline (`none`), as a memory access may. An
  ISA keeps effects `ISem` has no statement for at CSR numbers no instruction reaches (RISC-V RV64: the TLB fill
  of a translation before a read), and a target that can make such an effect directly names it here. -/
  wrCsr : BitVec S.cw → Option (χ → τ → Word S.xlen → Option τ) := fun _ => none

/-- **The interface lemmas**: on states with `Ok`, each operation of `F` is `I`'s on the view `V`
(one lemma per operation). -/
structure FIface.Sound {S : Sig} {C χ τ σ : Type} (F : FIface S C χ τ) (I : Iface S C σ) (V : χ → τ → σ)
    (Ok : χ → τ → Prop) : Prop where
  pc    : ∀ {c s}, Ok c s → Word.abs (F.pc c s) = I.pc (V c s)
  npc   : ∀ {c s}, Ok c s → Word.abs (F.npc c s) = I.npc (V c s)
  setPc : ∀ {c s} (v : Word S.xlen), Ok c s →
    Ok c (F.setPc c s v) ∧ V c (F.setPc c s v) = I.setPc (V c s) (Word.abs v)
  rdReg : ∀ {c s} (r : Word S.rw), Ok c s → Word.abs (F.rdReg c s r) = I.rdReg (V c s) (Word.abs r)
  wrReg : ∀ {c s} (r : Word S.rw) (v : Word S.xlen), Ok c s →
    Ok c (F.wrReg c s r v) ∧ V c (F.wrReg c s r v) = I.wrReg (V c s) (Word.abs r) (Word.abs v)
  rdMem : ∀ {c s} (n : Nat) (a : Word S.xlen) (v : Word (8 * n)), Ok c s → F.rdMem c s n a = some v →
    I.rdMem (V c s) n (Word.abs a) = .ok (Word.abs v)
  wrMem : ∀ {c s} (n : Nat) (a : Word S.xlen) (v : Word (8 * n)) (s' : τ), Ok c s →
    F.wrMem c s n a v = some s' → Ok c s' ∧ I.wrMem (V c s) n (Word.abs a) (Word.abs v) = (none, V c s')
  rdCsr : ∀ {c s} (n : BitVec S.cw) (f : χ → τ → Word S.xlen), Ok c s → F.rdCsr n = some f →
    Word.abs (f c s) = I.rdCsr (V c s) n
  /-- a CSR write the target makes is `I`'s on the view; vacuous for a target without one (the default proof) -/
  wrCsr : ∀ {c s} (n : BitVec S.cw) (f : χ → τ → Word S.xlen → Option τ) (v : Word S.xlen) (s' : τ), Ok c s →
    F.wrCsr n = some f → f c s v = some s' → Ok c s' ∧ V c s' = I.wrCsr (V c s) n (Word.abs v) := by
    intro _ _ _ _ _ _ _ h; cases h

/-! ## The compiler -/

/-- The value of an expression that is a literal (`const k`), else `none`: how the compiler finds the CSR number
of a `wrcsr` at compile time. -/
def Expr.litBits? {S : Sig} {Γ : List Ty} {w : Nat} : Expr S Γ (.bv w) → Option (BitVec w)
  | .const k => some k
  | _ => none

theorem Expr.litBits?_eval {S : Sig} {C σ : Type} {I : Iface S C σ} {Γ : List Ty} {w : Nat} (env : Env Γ) (s : σ) :
    ∀ (e : Expr S Γ (.bv w)) (k : BitVec w), e.litBits? = some k → e.eval I env s = k := by
  intro e k h
  cases e <;> simp_all [Expr.litBits?, Expr.eval]

/-- Both results, or `none`. -/
@[inline] def opt2 {α β γ : Type} (x : Option α) (y : Option β) (f : α → β → γ) : Option γ :=
  match x, y with
  | some a, some b => some (f a b)
  | _, _ => none

/-- All three results, or `none`. -/
@[inline] def opt3 {α β γ δ : Type} (x : Option α) (y : Option β) (z : Option γ) (f : α → β → γ → δ) :
    Option δ :=
  match x, y, z with
  | some a, some b, some c => some (f a b c)
  | _, _, _ => none

theorem opt2_some {α β γ : Type} {x : Option α} {y : Option β} {f : α → β → γ} {r : γ}
    (h : opt2 x y f = some r) : ∃ a b, x = some a ∧ y = some b ∧ f a b = r := by
  unfold opt2 at h; split at h
  · exact ⟨_, _, rfl, rfl, Option.some.inj h⟩
  · simp at h

theorem opt3_some {α β γ δ : Type} {x : Option α} {y : Option β} {z : Option γ} {f : α → β → γ → δ} {r : δ}
    (h : opt3 x y z f = some r) : ∃ a b c, x = some a ∧ y = some b ∧ z = some c ∧ f a b c = r := by
  unfold opt3 at h; split at h
  · exact ⟨_, _, _, rfl, rfl, rfl, Option.some.inj h⟩
  · simp at h

theorem map_some {α β : Type} {x : Option α} {f : α → β} {r : β} (h : x.map f = some r) :
    ∃ a, x = some a ∧ f a = r := by
  cases x with
  | none => simp at h
  | some a => exact ⟨a, rfl, Option.some.inj h⟩

/-- The field `x` when `e` is the field `x` and its form is `sext`. -/
def sextVar? {S : Sig} {Γ : List Ty} (fm : List FForm) : {t : Ty} → Expr S Γ t → Option (Var Γ t)
  | _, .var x => match formOf fm x with
    | .sext => some x
    | _ => none
  | _, _ => none

theorem sextVar?_some {S : Sig} {Γ : List Ty} {fm : List FForm} {t : Ty} {e : Expr S Γ t} {x : Var Γ t}
    (h : sextVar? fm e = some x) : e = .var x ∧ formOf fm x = .sext := by
  cases e
  case var y =>
    simp only [sextVar?] at h
    split at h
    · rename_i hy; simp only [Option.some.injEq] at h; subst h; exact ⟨rfl, hy⟩
    · simp at h
  all_goals simp [sextVar?] at h

/-- The field `x` when `e` is the field `x` and its form is `shl v`. -/
def shlVar? {S : Sig} {Γ : List Ty} (fm : List FForm) (v : Nat) : {t : Ty} → Expr S Γ t → Option (Var Γ t)
  | _, .var x => match formOf fm x with
    | .shl v' => if v' = v then some x else none
    | _ => none
  | _, _ => none

theorem shlVar?_some {S : Sig} {Γ : List Ty} {fm : List FForm} {v : Nat} {t : Ty} {e : Expr S Γ t}
    {x : Var Γ t} (h : shlVar? fm v e = some x) : e = .var x ∧ formOf fm x = .shl v := by
  cases e
  case var y =>
    simp only [shlVar?] at h
    split at h
    · rename_i v' hy
      split at h
      · rename_i hv; subst hv; simp only [Option.some.injEq] at h; subst h; exact ⟨rfl, hy⟩
      · simp at h
    · simp at h
  all_goals simp [shlVar?] at h

/-- An expression as code: given the fields, the context and the state before the instruction, its
value in machine form. `none` for a constructor it does not compile. `fm`: the fields' forms. -/
def compileE {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) (fm : List FForm) {Γ : List Ty} :
    {t : Ty} → Expr S Γ t → Option (REnv Γ → χ → τ → Rep t)
  | _, .var x => some fun env _ _ => (formOf fm x).val (env.get x)
  | _, @Expr.const _ _ w k => some fun _ _ _ => (WK.of w).ofBV w k
  | _, .bconst b => some fun _ _ _ => b
  | _, .pc => some fun _ c s => F.pc c s
  | _, .npc => some fun _ c s => F.npc c s
  | _, .reg r => (compileE F fm r).map fun fr env c s => F.rdReg c s (fr env c s)
  | _, .csr n => (F.rdCsr n).map fun f _ c s => f c s
  | _, @Expr.add _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x + y) (· + ·) (· + ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.sub _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x - y) (· - ·) (· - ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.mul _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x * y) (· * ·) (· * ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.and _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x &&& y) (· &&& ·) (· &&& ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.or _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x ||| y) (· ||| ·) (· ||| ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.xor _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x ^^^ y) (· ^^^ ·) (· ^^^ ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.not _ _ w a => (compileE F fm a).map fun fa env c s =>
    WK.low1 (fun _ x => ~~~x) (~~~·) (~~~·) (WK.of w) w (fa env c s)
  | _, @Expr.udiv _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x / y) (· / ·) (· / ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.urem _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x % y) (· % ·) (· % ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.sdiv _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x.sdiv y) (fun p q => (p.toInt32 / q.toInt32).toUInt32)
      (fun p q => (p.toInt64 / q.toInt64).toUInt64) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.srem _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x.srem y) (fun p q => (p.toInt32 % q.toInt32).toUInt32)
      (fun p q => (p.toInt64 % q.toInt64).toUInt64) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.mulhss _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.full2 (fun _ x y => mulhss x y) mulhss32 W64.mulhss
      (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.mulhsu _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.full2 (fun _ x y => mulhsu x y) mulhsu32 W64.mulhsu
      (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.mulhuu _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.full2 (fun _ x y => mulhuu x y) mulhuu32 W64.mulhuu
      (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.shl _ _ w v a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.shift (fun _ x n => x <<< n) (· <<< ·) (· <<< ·) (WK.of w) w (WK.of v) v (fa env c s) (fb env c s)
  | _, @Expr.lshr _ _ w v a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.shift (fun _ x n => x >>> n) (· >>> ·) (· >>> ·) (WK.of w) w (WK.of v) v (fa env c s) (fb env c s)
  | _, @Expr.ashr _ _ w v a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.shift (fun _ x n => x.sshiftRight n) ashr32 W64.ashr (WK.of w) w (WK.of v) v (fa env c s) (fb env c s)
  | _, @Expr.zext _ _ w v a => (compileE F fm a).map fun fa env c s =>
    WK.zext (WK.of w) w (WK.of v) v (fa env c s)
  | _, @Expr.sext _ _ w v a => match sextVar? fm a with
    | some x => some fun env _ _ => WK.sextS (WK.of w) w (WK.of v) v (env.get x)
    | none => (compileE F fm a).map fun fa env c s => WK.sext (WK.of w) w (WK.of v) v (fa env c s)
  | _, @Expr.extract _ _ w start len a => (compileE F fm a).map fun fa env c s =>
    WK.extract (WK.of w) w start len (WK.of len) (fa env c s)
  | _, @Expr.concat _ _ w v a b => match shlVar? fm v a with
    | some x => (compileE F fm b).map fun fb env c s =>
      WK.concatS (WK.of w) w (WK.of v) v (WK.of (w + v)) (env.get x) (fb env c s)
    | none => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
      WK.concat (WK.of w) w (WK.of v) v (WK.of (w + v)) (fa env c s) (fb env c s)
  | _, .ofBool b => (compileE F fm b).map fun fb env c s => WK.ofBool (WK.of 1) (fb env c s)
  | _, @Expr.eq _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.cmp (fun _ x y => x == y) (· == ·) (· == ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.ult _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.cmp (fun _ x y => x.ult y) (fun p q => decide (p < q)) (fun p q => decide (p < q)) (WK.of w) w
      (fa env c s) (fb env c s)
  | _, @Expr.slt _ _ w a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s =>
    WK.cmp (fun _ x y => x.slt y) slt32 W64.slt (WK.of w) w
      (fa env c s) (fb env c s)
  | _, @Expr.bit _ _ w i a => (compileE F fm a).map fun fa env c s => WK.bit i (WK.of w) w (fa env c s)
  | _, .band a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s => fa env c s && fb env c s
  | _, .bor a b => opt2 (compileE F fm a) (compileE F fm b) fun fa fb env c s => fa env c s || fb env c s
  | _, .bnot a => (compileE F fm a).map fun fa env c s => !fa env c s
  | _, .ite b x y => opt3 (compileE F fm b) (compileE F fm x) (compileE F fm y) fun fb fx fy env c s =>
    if fb env c s then fx env c s else fy env c s
  | _, .priv => none
  | _, .csrOK _ _ => none

/-- A statement as code: given the fields, the context, the state before the instruction and the
current state, the outcome and the state after, or `none` when a memory access declines. The outer
`none`: a constructor it does not compile. -/
def compileS {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) (fm : List FForm) :
    {Γ : List Ty} → Stmt S C Γ → Option (REnv Γ → χ → τ → τ → Option (Outcome C S.xlen × τ))
  | _, .ret => some fun _ _ _ s => some (.retire, s)
  | _, .trap e v => (compileE F fm v).map fun fv env c s0 s => some (.trap e (Word.abs (fv env c s0)), s)
  | _, .wreg r v k => opt3 (compileE F fm r) (compileE F fm v) (compileS F fm k) fun fr fv fk env c s0 s =>
    fk env c s0 (F.wrReg c s (fr env c s0) (fv env c s0))
  | _, .setpc v k => opt2 (compileE F fm v) (compileS F fm k) fun fv fk env c s0 s =>
    fk env c s0 (F.setPc c s (fv env c s0))
  | _, .wcsr _ _ _ => none
  | _, .ite b x y => opt3 (compileE F fm b) (compileS F fm x) (compileS F fm y) fun fb fx fy env c s0 s =>
    if fb env c s0 then fx env c s0 s else fy env c s0 s
  | _, .load n a k => opt2 (compileE F fm a) (compileS F (.low :: fm) k) fun fa fk env c s0 s =>
    match F.rdMem c s n (fa env c s0) with
    | some v => fk (.cons v env) c s0 s
    | none => none
  | _, .store n a v k => opt3 (compileE F fm a) (compileE F fm v) (compileS F fm k) fun fa fv fk env c s0 s =>
    match F.wrMem c s n (fa env c s0) (fv env c s0) with
    | some s' => fk env c s0 s'
    | none => none
  | _, .rdcsr _ _ => none
  | _, .wrcsr n v k =>
    match n.litBits? with
    | some cn =>
      match F.wrCsr cn with
      | some fw => opt2 (compileE F fm v) (compileS F fm k) fun fv fk env c s0 s =>
        match fw c s (fv env c s0) with
        | some s' => fk env c s0 s'
        | none => none
      | none => none
    | none => none
  | _, .xret _ => none
  | _, .illegal => some fun _ _ _ s => some (.illegal, s)
  | _, .wait => some fun _ _ _ s => some (.wait, s)
  | _, .trapAt e a => (compileE F fm a).map fun fa env c s0 s => some (.trapAt e (Word.abs (fa env c s0)), s)

/-- One instruction as code, from the state `s` with the fields `env` and the context `c`: the
outcome and the state after, or `none` (not compiled, or an access the target declines). -/
@[inline] def compileRun {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) (fm : List FForm) {Γ : List Ty}
    (t : Stmt S C Γ) (env : REnv Γ) (c : χ) (s : τ) : Option (Outcome C S.xlen × τ) :=
  match compileS F fm t with
  | some f => f env c s s
  | none => none

/-- A statement as code in continuation style: given the fields, the context, the state before the
instruction, the current state, a continuation `k` for the outcome and the state after, and `kf` for an
access the target declines, the code ends in a call of `k` or `kf`. The outer `none`: as `compileS`. -/
def compileK {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) (ρ : Type) (fm : List FForm) :
    {Γ : List Ty} → Stmt S C Γ →
      Option (REnv Γ → χ → τ → τ → (Outcome C S.xlen → τ → ρ) → (Unit → ρ) → ρ)
  | _, .ret => some fun _ _ _ s k _ => k .retire s
  | _, .trap e v => (compileE F fm v).map fun fv env c s0 s k _ => k (.trap e (Word.abs (fv env c s0))) s
  | _, .wreg r v t => opt3 (compileE F fm r) (compileE F fm v) (compileK F ρ fm t) fun fr fv ft env c s0 s k kf =>
    ft env c s0 (F.wrReg c s (fr env c s0) (fv env c s0)) k kf
  | _, .setpc v t => opt2 (compileE F fm v) (compileK F ρ fm t) fun fv ft env c s0 s k kf =>
    ft env c s0 (F.setPc c s (fv env c s0)) k kf
  | _, .wcsr _ _ _ => none
  | _, .ite b x y => opt3 (compileE F fm b) (compileK F ρ fm x) (compileK F ρ fm y) fun fb fx fy env c s0 s k kf =>
    if fb env c s0 then fx env c s0 s k kf else fy env c s0 s k kf
  | _, .load n a t => opt2 (compileE F fm a) (compileK F ρ (.low :: fm) t) fun fa ft env c s0 s k kf =>
    match F.rdMem c s n (fa env c s0) with
    | some v => ft (.cons v env) c s0 s k kf
    | none => kf ()
  | _, .store n a v t => opt3 (compileE F fm a) (compileE F fm v) (compileK F ρ fm t) fun fa fv ft env c s0 s k kf =>
    match F.wrMem c s n (fa env c s0) (fv env c s0) with
    | some s' => ft env c s0 s' k kf
    | none => kf ()
  | _, .rdcsr _ _ => none
  | _, .wrcsr n v t =>
    match n.litBits? with
    | some cn =>
      match F.wrCsr cn with
      | some fw => opt2 (compileE F fm v) (compileK F ρ fm t) fun fv ft env c s0 s k kf =>
        match fw c s (fv env c s0) with
        | some s' => ft env c s0 s' k kf
        | none => kf ()
      | none => none
    | none => none
  | _, .xret _ => none
  | _, .illegal => some fun _ _ _ s k _ => k .illegal s
  | _, .wait => some fun _ _ _ s k _ => k .wait s
  | _, .trapAt e a => (compileE F fm a).map fun fa env c s0 s k _ => k (.trapAt e (Word.abs (fa env c s0))) s

/-- One instruction as code in continuation style, from the state `s`: `k` of the outcome and the
state after, or `kf ()` (not compiled, or an access the target declines). -/
@[inline] def compileRunK {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) (ρ : Type) (fm : List FForm)
    {Γ : List Ty} (t : Stmt S C Γ) (env : REnv Γ) (c : χ) (s : τ) (k : Outcome C S.xlen → τ → ρ)
    (kf : Unit → ρ) : ρ :=
  match compileK F ρ fm t with
  | some f => f env c s s k kf
  | none => kf ()

/-- Direct-style code with continuations: `k` of what it returns, `kf ()` on `none`. -/
@[inline] def toK {S : Sig} {C χ τ ρ : Type} {Γ : List Ty}
    (f : REnv Γ → χ → τ → τ → Option (Outcome C S.xlen × τ)) :
    REnv Γ → χ → τ → τ → (Outcome C S.xlen → τ → ρ) → (Unit → ρ) → ρ :=
  fun env c s0 s k kf =>
    match f env c s0 s with
    | some (o, s') => k o s'
    | none => kf ()

/-! ## The theorem -/

section Sound

variable {S : Sig} {C χ τ σ : Type} {F : FIface S C χ τ} {I : Iface S C σ} {V : χ → τ → σ}
  {Ok : χ → τ → Prop}

/-- Every expression the compiler compiles: its code's value is the expression's value on the view. -/
theorem compileE_sound (hF : F.Sound I V Ok) {c : χ} {s : τ} (hs : Ok c s) {Γ : List Ty} (env : REnv Γ)
    {fm : List FForm} (hfm : env.Holds fm) :
    ∀ {t : Ty} (e : Expr S Γ t) (f : REnv Γ → χ → τ → Rep t), compileE F fm e = some f →
      Rep.abs (f env c s) = e.eval I (env.absF fm) (V c s) := by
  intro t e
  induction e with
  | var x => intro f h; simp only [compileE, Option.some.injEq] at h; subst h; exact REnv.absF_get env x
  | const k => intro f h; simp only [compileE, Option.some.injEq] at h; subst h; exact WK.abs_ofBV _ _ (WK.of_fits _) k
  | bconst b => intro f h; simp only [compileE, Option.some.injEq] at h; subst h; rfl
  | pc => intro f h; simp only [compileE, Option.some.injEq] at h; subst h; exact hF.pc hs
  | npc => intro f h; simp only [compileE, Option.some.injEq] at h; subst h; exact hF.npc hs
  | reg r ih =>
    intro f h; obtain ⟨fr, hr, rfl⟩ := map_some h
    refine (hF.rdReg (fr env c s) hs).trans ?_
    show I.rdReg (V c s) (Rep.abs (fr env c s)) = _
    rw [ih fr hr]; rfl
  | csr n =>
    intro f h; obtain ⟨g, hg, rfl⟩ := map_some h
    exact hF.rdCsr n g hs hg
  | add a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.low2_abs (fun w hw a b => by rw [UInt32.toBitVec_add, BitVec.setWidth_add _ _ hw])
      (fun w hw a b => by rw [UInt64.toBitVec_add, BitVec.setWidth_add _ _ hw]) _ _ (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) + Rep.abs (fb env c s) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | sub a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs (fun a b => UInt32.toBitVec_sub) (fun a b => UInt64.toBitVec_sub) _ _
      (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) - Rep.abs (fb env c s) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | mul a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.low2_abs (fun w hw a b => by rw [UInt32.toBitVec_mul, BitVec.setWidth_mul _ _ hw])
      (fun w hw a b => by rw [UInt64.toBitVec_mul, BitVec.setWidth_mul _ _ hw]) _ _ (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) * Rep.abs (fb env c s) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | and a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.low2_abs (fun w _ a b => by rw [UInt32.toBitVec_and, BitVec.setWidth_and])
      (fun w _ a b => by rw [UInt64.toBitVec_and, BitVec.setWidth_and]) _ _ (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) &&& Rep.abs (fb env c s) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | or a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.low2_abs (fun w _ a b => by rw [UInt32.toBitVec_or, BitVec.setWidth_or])
      (fun w _ a b => by rw [UInt64.toBitVec_or, BitVec.setWidth_or]) _ _ (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) ||| Rep.abs (fb env c s) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | xor a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.low2_abs (fun w _ a b => by rw [UInt32.toBitVec_xor, BitVec.setWidth_xor])
      (fun w _ a b => by rw [UInt64.toBitVec_xor, BitVec.setWidth_xor]) _ _ (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) ^^^ Rep.abs (fb env c s) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | not a iha =>
    intro f h; obtain ⟨fa, ha, rfl⟩ := map_some h
    refine (WK.low1_abs (fun w hw a => by rw [UInt32.toBitVec_not, BitVec.setWidth_not hw])
      (fun w hw a => by rw [UInt64.toBitVec_not, BitVec.setWidth_not hw]) _ _ (WK.of_fits _) _).trans ?_
    show ~~~Rep.abs (fa env c s) = _
    rw [iha fa ha]; rfl
  | udiv a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs (fun a b => UInt32.toBitVec_div) (fun a b => UInt64.toBitVec_div) _ _
      (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) / Rep.abs (fb env c s) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | urem a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs (fun a b => UInt32.toBitVec_mod) (fun a b => UInt64.toBitVec_mod) _ _
      (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) % Rep.abs (fb env c s) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | sdiv a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs (fun a b => by
        rw [Int32.toBitVec_toUInt32, Int32.toBitVec_div, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32])
      (fun a b => by
        rw [Int64.toBitVec_toUInt64, Int64.toBitVec_div, UInt64.toBitVec_toInt64, UInt64.toBitVec_toInt64])
      _ _ (WK.of_fits _) _ _).trans ?_
    show (Rep.abs (fa env c s)).sdiv (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | srem a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs (fun a b => by
        rw [Int32.toBitVec_toUInt32, Int32.toBitVec_mod, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32])
      (fun a b => by
        rw [Int64.toBitVec_toUInt64, Int64.toBitVec_mod, UInt64.toBitVec_toInt64, UInt64.toBitVec_toInt64])
      _ _ (WK.of_fits _) _ _).trans ?_
    show (Rep.abs (fa env c s)).srem (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | mulhss a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs mulhss32_eq W64.mulhss_eq _ _ (WK.of_fits _) _ _).trans ?_
    show mulhss (Rep.abs (fa env c s)) (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | mulhsu a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs mulhsu32_eq W64.mulhsu_eq _ _ (WK.of_fits _) _ _).trans ?_
    show mulhsu (Rep.abs (fa env c s)) (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | mulhuu a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs mulhuu32_eq W64.mulhuu_eq _ _ (WK.of_fits _) _ _).trans ?_
    show mulhuu (Rep.abs (fa env c s)) (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | shl a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.shift_abs u32_shl W64.shl_eq _ _ _ _ (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) <<< (Rep.abs (fb env c s)).toNat = _
    rw [iha fa ha, ihb fb hb]; exact BitVec.shiftLeft_eq'.symm
  | lshr a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.shift_abs u32_shr W64.shr_eq _ _ _ _ (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) >>> (Rep.abs (fb env c s)).toNat = _
    rw [iha fa ha, ihb fb hb]; exact (BitVec.ushiftRight_eq' _ _).symm
  | ashr a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.shift_abs ashr32_eq W64.ashr_eq _ _ _ _ (WK.of_fits _) _ _).trans ?_
    show (Rep.abs (fa env c s)).sshiftRight (Rep.abs (fb env c s)).toNat = _
    rw [iha fa ha, ihb fb hb]; rfl
  | zext v a iha =>
    intro f h; obtain ⟨fa, ha, rfl⟩ := map_some h
    refine (WK.zext_abs _ _ _ _ (WK.of_fits _) (WK.of_fits _) _).trans ?_
    show (Rep.abs (fa env c s)).setWidth v = _
    rw [iha fa ha]; rfl
  | sext v a iha =>
    intro f h
    simp only [compileE] at h
    split at h
    · rename_i x hx
      simp only [Option.some.injEq] at h; subst h
      obtain ⟨rfl, hz⟩ := sextVar?_some hx
      have hc := hfm.get x
      have hv := REnv.absF_get (fm := fm) env x
      rw [hz] at hc hv
      refine (WK.sextS_abs _ _ _ _ (WK.of_fits _) (WK.of_fits _) _ hc).trans ?_
      have hv' : Rep.abs (env.get x) = (env.absF fm).get x := hv
      show (Rep.abs (env.get x)).signExtend v = _
      rw [hv']; rfl
    · obtain ⟨fa, ha, rfl⟩ := map_some h
      refine (WK.sext_abs _ _ _ _ (WK.of_fits _) (WK.of_fits _) _).trans ?_
      show (Rep.abs (fa env c s)).signExtend v = _
      rw [iha fa ha]; rfl
  | extract start len a iha =>
    intro f h; obtain ⟨fa, ha, rfl⟩ := map_some h
    refine (WK.extract_abs _ _ _ _ _ (WK.of_fits _) (WK.of_fits _) _).trans ?_
    show (Rep.abs (fa env c s)).extractLsb' start len = _
    rw [iha fa ha]; rfl
  | concat a b iha ihb =>
    intro f h
    simp only [compileE] at h
    split at h
    · rename_i x hx
      obtain ⟨fb, hb, rfl⟩ := map_some h
      obtain ⟨rfl, hz⟩ := shlVar?_some hx
      have hc := hfm.get x
      have hv := REnv.absF_get (fm := fm) env x
      rw [hz] at hc hv
      refine (WK.concatS_abs _ _ _ _ _ (WK.of_fits _) (WK.of_fits _) (WK.of_fits _) _ _ hc).trans ?_
      show Rep.abs ((FForm.shl _).val (env.get x)) ++ Rep.abs (fb env c s) = _
      rw [hv, ihb fb hb]; rfl
    · obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
      refine (WK.concat_abs _ _ _ _ _ (WK.of_fits _) _ _).trans ?_
      show Rep.abs (fa env c s) ++ Rep.abs (fb env c s) = _
      rw [iha fa ha, ihb fb hb]; rfl
  | ofBool b ihb =>
    intro f h; obtain ⟨fb, hb, rfl⟩ := map_some h
    refine (WK.ofBool_abs _ (WK.of_fits _) _).trans ?_
    show BitVec.ofBool (Rep.abs (fb env c s)) = _
    rw [ihb fb hb]; rfl
  | eq a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.cmp_abs u32_beq u64_beq _ _ _ _).trans ?_
    show (Rep.abs (fa env c s) == Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | ult a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.cmp_abs u32_ult u64_ult _ _ _ _).trans ?_
    show (Rep.abs (fa env c s)).ult (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | slt a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.cmp_abs slt32_eq W64.slt_eq _ _ _ _).trans ?_
    show (Rep.abs (fa env c s)).slt (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | bit i a iha =>
    intro f h; obtain ⟨fa, ha, rfl⟩ := map_some h
    refine (WK.bit_abs i _ _ (WK.of_fits _) _).trans ?_
    show (Rep.abs (fa env c s)).getLsbD i = _
    rw [iha fa ha]; rfl
  | band a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    show (Rep.abs (fa env c s) && Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | bor a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    show (Rep.abs (fa env c s) || Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | bnot a iha =>
    intro f h; obtain ⟨fa, ha, rfl⟩ := map_some h
    show (!Rep.abs (fa env c s)) = _
    rw [iha fa ha]; rfl
  | ite b x y ihb ihx ihy =>
    intro f h; obtain ⟨fb, fx, fy, hb, hx, hy, rfl⟩ := opt3_some h
    have e : fb env c s = b.eval I (env.absF fm) (V c s) := ihb fb hb
    show Rep.abs (if fb env c s then fx env c s else fy env c s) = _
    simp only [Expr.eval]
    rw [← e]
    split
    · exact ihx fx hx
    · exact ihy fy hy
  | priv => intro f h; simp [compileE] at h
  | csrOK _ _ => intro f h; simp [compileE] at h

/-- Every statement the compiler compiles: when its code returns an outcome and a state, the statement
run on the views gives the same outcome and the view of that state. -/
theorem compileS_sound (hF : F.Sound I V Ok) {c : χ} {s0 : τ} (h0 : Ok c s0) :
    ∀ {Γ : List Ty} (t : Stmt S C Γ) (fm : List FForm) (f : REnv Γ → χ → τ → τ → Option (Outcome C S.xlen × τ))
      (env : REnv Γ) (s : τ), compileS F fm t = some f → env.Holds fm → Ok c s →
      ∀ {o : Outcome C S.xlen} {s' : τ}, f env c s0 s = some (o, s') →
        Ok c s' ∧ t.exec I (V c s0) (env.absF fm) (V c s) = (o, V c s') := by
  intro Γ t
  induction t with
  | ret =>
    intro fm f env s h hfm hs o s' hr
    simp only [compileS, Option.some.injEq] at h; subst h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    exact ⟨hs, rfl⟩
  | trap e v =>
    intro fm f env s h hfm hs o s' hr
    obtain ⟨fv, hv, rfl⟩ := map_some h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    refine ⟨hs, ?_⟩
    have e := compileE_sound hF h0 env hfm v fv hv
    simp only [Stmt.exec]
    rw [← e]; rfl
  | wreg r v k ih =>
    intro fm f env s h hfm hs o s' hr
    obtain ⟨fr, fv, fk, hr', hv, hk, rfl⟩ := opt3_some h
    obtain ⟨hs1, hv1⟩ := hF.wrReg (fr env c s0) (fv env c s0) hs
    obtain ⟨hs', he⟩ := ih fm fk env _ hk hfm hs1 hr
    refine ⟨hs', ?_⟩
    simp only [Stmt.exec]
    rw [← compileE_sound hF h0 env hfm r fr hr', ← compileE_sound hF h0 env hfm v fv hv]
    show k.exec I (V c s0) (env.absF fm) (I.wrReg (V c s) (Word.abs (fr env c s0)) (Word.abs (fv env c s0))) = _
    rw [← hv1]; exact he
  | setpc v k ih =>
    intro fm f env s h hfm hs o s' hr
    obtain ⟨fv, fk, hv, hk, rfl⟩ := opt2_some h
    obtain ⟨hs1, hv1⟩ := hF.setPc (fv env c s0) hs
    obtain ⟨hs', he⟩ := ih fm fk env _ hk hfm hs1 hr
    refine ⟨hs', ?_⟩
    simp only [Stmt.exec]
    rw [← compileE_sound hF h0 env hfm v fv hv]
    show k.exec I (V c s0) (env.absF fm) (I.setPc (V c s) (Word.abs (fv env c s0))) = _
    rw [← hv1]; exact he
  | wcsr _ _ _ _ => intro fm f env s h; simp [compileS] at h
  | ite b x y ihx ihy =>
    intro fm f env s h hfm hs o s' hr
    obtain ⟨fb, fx, fy, hb, hx, hy, rfl⟩ := opt3_some h
    have e : fb env c s0 = b.eval I (env.absF fm) (V c s0) := compileE_sound hF h0 env hfm b fb hb
    simp only [Stmt.exec]
    rw [← e]
    simp only at hr
    split
    · rename_i hc; rw [ite_eq_left hc] at hr; exact ihx fm fx env s hx hfm hs hr
    · rename_i hc; rw [ite_eq_right hc] at hr; exact ihy fm fy env s hy hfm hs hr
  | load n a k ih =>
    intro fm f env s h hfm hs o s' hr
    obtain ⟨fa, fk, ha, hk, rfl⟩ := opt2_some h
    simp only at hr
    split at hr
    · rename_i v hm
      have hrd := hF.rdMem n (fa env c s0) v hs hm
      obtain ⟨hs', he⟩ := ih (.low :: fm) fk (.cons v env) s hk ⟨trivial, hfm⟩ hs hr
      refine ⟨hs', ?_⟩
      simp only [Stmt.exec]
      rw [← compileE_sound hF h0 env hfm a fa ha]
      show (match I.rdMem (V c s) n (Word.abs (fa env c s0)) with
        | .ok v => k.exec I (V c s0) (.cons v (env.absF fm)) (V c s)
        | .error e => (.trap e (Word.abs (fa env c s0)), V c s)) = _
      rw [hrd]; exact he
    · simp at hr
  | store n a v k ih =>
    intro fm f env s h hfm hs o s' hr
    obtain ⟨fa, fv, fk, ha, hv, hk, rfl⟩ := opt3_some h
    simp only at hr
    split at hr
    · rename_i s1 hm
      obtain ⟨hs1, hwr⟩ := hF.wrMem n (fa env c s0) (fv env c s0) s1 hs hm
      obtain ⟨hs', he⟩ := ih fm fk env s1 hk hfm hs1 hr
      refine ⟨hs', ?_⟩
      simp only [Stmt.exec]
      rw [← compileE_sound hF h0 env hfm a fa ha, ← compileE_sound hF h0 env hfm v fv hv]
      show (match I.wrMem (V c s) n (Word.abs (fa env c s0)) (Word.abs (fv env c s0)) with
        | (none, s') => k.exec I (V c s0) (env.absF fm) s'
        | (some e, s') => (.trap e (Word.abs (fa env c s0)), s')) = _
      rw [hwr]; exact he
    · simp at hr
  | rdcsr _ _ _ => intro fm f env s h; simp [compileS] at h
  | wrcsr n v k ih =>
    intro fm f env s h hfm hs o s' hr
    simp only [compileS] at h
    split at h
    · rename_i cn hn
      split at h
      · rename_i fw hw
        obtain ⟨fv, fk, hv, hk, rfl⟩ := opt2_some h
        simp only at hr
        split at hr
        · rename_i s1 hm
          obtain ⟨hs1, hv1⟩ := hF.wrCsr cn fw (fv env c s0) s1 hs hw hm
          obtain ⟨hs', he⟩ := ih fm fk env s1 hk hfm hs1 hr
          refine ⟨hs', ?_⟩
          simp only [Stmt.exec]
          rw [Expr.litBits?_eval _ _ n cn hn, ← compileE_sound hF h0 env hfm v fv hv]
          show k.exec I (V c s0) (env.absF fm) (I.wrCsr (V c s) cn (Word.abs (fv env c s0))) = _
          rw [← hv1]; exact he
        · simp at hr
      · simp at h
    · simp at h
  | xret _ _ => intro fm f env s h; simp [compileS] at h
  | illegal =>
    intro fm f env s h hfm hs o s' hr
    simp only [compileS, Option.some.injEq] at h; subst h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    exact ⟨hs, rfl⟩
  | wait =>
    intro fm f env s h hfm hs o s' hr
    simp only [compileS, Option.some.injEq] at h; subst h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    exact ⟨hs, rfl⟩
  | trapAt e a =>
    intro fm f env s h hfm hs o s' hr
    obtain ⟨fa, ha, rfl⟩ := map_some h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    refine ⟨hs, ?_⟩
    have e := compileE_sound hF h0 env hfm a fa ha
    simp only [Stmt.exec]
    rw [← e]; rfl

/-- **The compiler's theorem**, for every term: when the code of `t` returns an outcome and a state,
`t` run on the view gives the same outcome and the view of that state, which keeps `Ok`. -/
theorem compileRun_sound (hF : F.Sound I V Ok) {fm : List FForm} {Γ : List Ty} (t : Stmt S C Γ) (env : REnv Γ)
    (c : χ) (s : τ) (hs : Ok c s) (hfm : env.Holds fm) {o : Outcome C S.xlen} {s' : τ}
    (h : compileRun F fm t env c s = some (o, s')) :
    Ok c s' ∧ t.run I (env.absF fm) (V c s) = (o, V c s') := by
  unfold compileRun at h
  split at h
  · rename_i f hf
    exact compileS_sound hF hs t fm f env s hf hfm hs h
  · simp at h

end Sound

/-! ## Continuation style: the direct code with its continuations -/

section Cont

variable {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) (ρ : Type)

/-- **The code in continuation style is the direct code with its continuations**, for every term (by
induction on `Stmt`): the same constructors compile, and the code calls `k` with what the direct code
returns, or `kf ()` where it returns `none`. -/
theorem compileK_eq : ∀ (fm : List FForm) {Γ : List Ty} (t : Stmt S C Γ),
    compileK F ρ fm t = (compileS F fm t).map toK := by
  intro fm Γ t
  induction t generalizing fm with
  | ret => rfl
  | trap e v =>
    simp only [compileK, compileS]
    cases compileE F fm v <;> rfl
  | wreg r v t ih =>
    simp only [compileK, compileS, ih]
    cases compileE F fm r <;> cases compileE F fm v <;> cases compileS F fm t <;> rfl
  | setpc v t ih =>
    simp only [compileK, compileS, ih]
    cases compileE F fm v <;> cases compileS F fm t <;> rfl
  | wcsr _ _ _ _ => rfl
  | ite b x y ihx ihy =>
    simp only [compileK, compileS, ihx, ihy]
    cases compileE F fm b <;> cases compileS F fm x <;> cases compileS F fm y <;> try rfl
    simp only [opt3, Option.map_some, Option.some.injEq]
    funext env c s0 s k kf
    simp only [toK]
    split <;> rfl
  | load n a t ih =>
    simp only [compileK, compileS, ih]
    cases compileE F fm a <;> cases compileS F (.low :: fm) t <;> try rfl
    simp only [opt2, Option.map_some, Option.some.injEq]
    funext env c s0 s k kf
    simp only [toK]
    split <;> rfl
  | store n a v t ih =>
    simp only [compileK, compileS, ih]
    cases compileE F fm a <;> cases compileE F fm v <;> cases compileS F fm t <;> try rfl
    simp only [opt3, Option.map_some, Option.some.injEq]
    funext env c s0 s k kf
    simp only [toK]
    split <;> rfl
  | rdcsr _ _ _ => rfl
  | wrcsr n v t ih =>
    simp only [compileK, compileS, ih]
    cases n.litBits? with
    | none => rfl
    | some cn =>
      simp only
      cases F.wrCsr cn with
      | none => rfl
      | some fw =>
        simp only
        cases compileE F fm v <;> cases compileS F fm t <;> try rfl
        simp only [opt2, Option.map_some, Option.some.injEq]
        funext env c s0 s k kf
        simp only [toK]
        split <;> rfl
  | xret _ _ => rfl
  | illegal => rfl
  | wait => rfl
  | trapAt e a =>
    simp only [compileK, compileS]
    cases compileE F fm a <;> rfl

/-- **One instruction in continuation style**: `k` of the outcome and state the direct code returns,
or `kf ()` where it returns `none`. With `compileRun_sound`, the continuation is called only with the
outcome the term gives on the view and a state whose view is the term's. -/
theorem compileRunK_eq (fm : List FForm) {Γ : List Ty} (t : Stmt S C Γ) (env : REnv Γ) (c : χ) (s : τ)
    (k : Outcome C S.xlen → τ → ρ) (kf : Unit → ρ) :
    compileRunK F ρ fm t env c s k kf =
      match compileRun F fm t env c s with
      | some (o, s') => k o s'
      | none => kf () := by
  unfold compileRunK compileRun
  rw [compileK_eq]
  cases compileS F fm t <;> rfl

end Cont

end LIFT.ISem
