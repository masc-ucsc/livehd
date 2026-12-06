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
addition, division, `Int32` compare and division, the high products, the arithmetic shift, ...), at
every width of the kind where it is exact on the low bits (addition, product, the bitwise operators),
the natural mixed-width forms (sign extension by two shifts, zero extension by a mask, extraction by a
shift, concatenation, a bit test, a shift by a 5-bit amount); the `BitVec` operation otherwise
(`WK.ofBV` of the operation on `WK.abs`). One lemma per operator (`WK.*_abs`): the word's value is the
operation on the values. The widths in a closed term are literals, so the width tests fold away when
the compiler is specialized (`ISemGen.lean`).

**Target.** `FIface S C χ τ`: how compiled code reads a context `χ` (the state before the instruction)
and reads and changes a state `τ`, in machine words. A memory access may decline (`none`: not a plain
access), and `rdCsr` says which CSRs the target reads (`none`: not compiled). `FIface.Sound F I V Ok`
gives one lemma per operation: on states with `Ok`, the operation is `I`'s on the view `V`.

**The compiler.** `compileE`, `compileS`, `compileRun`. `compileS t` is `none` when `t` has a
constructor the compiler does not compile (the CSR reads and writes at computed numbers, the trap
return, the privilege, the CSR access check, a CSR the target does not read): the caller runs such a
term some other way. The code it gives returns `none` when a memory access declines.

**The theorem** (`compileRun_sound`), by induction on `Expr` and `Stmt`: when the code returns an
outcome and a state, the term run on the view gives the same outcome and the view of that state.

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
`v = 5` (the machine shift takes the amount's low 5 bits, which here are all of it), else the
`BitVec` shift. -/
@[inline] def WK.shift (g : (w : Nat) → BitVec w → Nat → BitVec w) (f32 : UInt32 → UInt32 → UInt32) :
    (k : WK) → (w : Nat) → (kb : WK) → (v : Nat) → k.T w → kb.T v → k.T w
  | .u32, w, .u32, v, a, b =>
    if w = 32 ∧ v = 5 then f32 a b else WK.ofBV .u32 w (g w (WK.abs .u32 w a) (WK.abs .u32 v b).toNat)
  | k, w, kb, v, a, b => k.ofBV w (g w (k.abs w a) (kb.abs v b).toNat)

theorem WK.shift_abs {g : (w : Nat) → BitVec w → Nat → BitVec w} {f32 : UInt32 → UInt32 → UInt32}
    (h32 : ∀ a b : UInt32, (f32 a b).toBitVec = g 32 a.toBitVec (b.toNat % 32)) :
    ∀ (k : WK) (w : Nat) (kb : WK) (v : Nat), k.Fits w → ∀ a b,
      k.abs w (WK.shift g f32 k w kb v a b) = g w (k.abs w a) (kb.abs v b).toNat := by
  intro k w kb v hw a b
  cases k <;> cases kb <;> simp only [WK.shift] <;> try exact WK.abs_ofBV _ w hw _
  split
  · rename_i h; obtain ⟨rfl, rfl⟩ := h
    rw [abs_u32, abs_u32, h32]; congr 1
  · exact WK.abs_ofBV _ w hw _

/-- Zero extension (or truncation) from width `w` to `v`: within `u32`, the word itself when `v ≤ w`,
else the word masked to `w` bits. -/
@[inline] def WK.zext : (k : WK) → (w : Nat) → (kv : WK) → (v : Nat) → k.T w → kv.T v
  | .u32, w, .u32, v, a => if v ≤ w then a else (a : UInt32) &&& UInt32.ofNat (2 ^ w - 1)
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
  simp only [WK.Fits] at hw hv
  split
  · rename_i h; simp only [WK.abs]; rw [BitVec.setWidth_setWidth_of_le _ h]
  · rename_i h
    apply BitVec.eq_of_toNat_eq
    simp only [WK.abs, BitVec.toNat_setWidth, UInt32.toNat_toBitVec]
    rw [mask_toNat a w (by omega)]

/-- Sign extension (or truncation) from width `w` to `v`: within `u32`, the word itself when `v ≤ w`,
else two shifts (`sext32`). -/
@[inline] def WK.sext : (k : WK) → (w : Nat) → (kv : WK) → (v : Nat) → k.T w → kv.T v
  | .u32, w, .u32, v, a =>
    if v ≤ w then a else if 0 < w then sext32 w a else WK.ofBV .u32 v ((WK.abs .u32 w a).signExtend v)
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
  simp only [WK.Fits] at hw hv
  split
  · rename_i h; simp only [WK.abs]
    rw [BitVec.signExtend_eq_setWidth_of_le _ h, BitVec.setWidth_setWidth_of_le _ h]
  · split
    · rename_i _ h0
      simp only [WK.abs]; rw [sext32_eq w h0 hw, setWidth_signExtend32 _ v hv]
    · exact WK.abs_ofBV .u32 v hv _

/-- `len` bits from bit `start`: within `u32` and inside the value, a shift (none from bit 0). -/
@[inline] def WK.extract : (k : WK) → (w : Nat) → (start len : Nat) → (kl : WK) → k.T w → kl.T len
  | .u32, w, start, len, .u32, a =>
    if start + len ≤ w then (if start = 0 then a else (a : UInt32) >>> UInt32.ofNat start)
    else WK.ofBV .u32 len ((WK.abs .u32 w a).extractLsb' start len)
  | k, w, start, len, kl, a => kl.ofBV len ((k.abs w a).extractLsb' start len)

theorem WK.extract_abs : ∀ (k : WK) (w start len : Nat) (kl : WK), k.Fits w → kl.Fits len → ∀ a,
    kl.abs len (WK.extract k w start len kl a) = (k.abs w a).extractLsb' start len := by
  intro k w start len kl hw hl a
  cases k <;> cases kl <;> simp only [WK.extract] <;> try exact WK.abs_ofBV _ len hl _
  simp only [WK.Fits] at hw hl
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

/-- Bit `i`: within `u32`, a shift and a test of the low bit. -/
@[inline] def WK.bit (i : Nat) : (k : WK) → (w : Nat) → k.T w → Bool
  | .u32, w, a => if i < w then ((a : UInt32) >>> UInt32.ofNat i) &&& 1 != 0 else false
  | k, w, a => (k.abs w a).getLsbD i

theorem and1_ne0 (x : UInt32) : (x &&& 1 != 0) = decide (x.toNat % 2 = 1) := by
  have h1 : (x &&& 1).toNat = x.toNat % 2 := by
    rw [UInt32.toNat_and, show (1 : UInt32).toNat = 1 from rfl, Nat.and_one_is_mod]
  rcases Nat.mod_two_eq_zero_or_one x.toNat with h | h
  · have : x &&& 1 = 0 := UInt32.toNat_inj.mp (by rw [h1, h]; rfl)
    rw [this, h]; rfl
  · have : x &&& 1 = 1 := UInt32.toNat_inj.mp (by rw [h1, h]; rfl)
    rw [this, h]; rfl

theorem WK.bit_abs (i : Nat) : ∀ (k : WK) (w : Nat), k.Fits w → ∀ a, WK.bit i k w a = (k.abs w a).getLsbD i := by
  intro k w hw a
  cases k <;> simp only [WK.bit]
  simp only [WK.Fits] at hw
  simp only [WK.abs, BitVec.getLsbD_setWidth]
  split
  · rename_i h
    have hi : i < 32 := by omega
    rw [and1_ne0, UInt32.toNat_shiftRight, UInt32.toNat_ofNat', Nat.mod_eq_of_lt (by omega : i < 2 ^ 32),
      Nat.mod_eq_of_lt hi, BitVec.getLsbD, UInt32.toNat_toBitVec, Nat.testBit_eq_decide_div_mod_eq,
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

/-! ## The compiler -/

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

/-- An expression as code: given the fields, the context and the state before the instruction, its
value in machine form. `none` for a constructor it does not compile. -/
def compileE {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) {Γ : List Ty} :
    {t : Ty} → Expr S Γ t → Option (REnv Γ → χ → τ → Rep t)
  | _, .var x => some fun env _ _ => env.get x
  | _, @Expr.const _ _ w k => some fun _ _ _ => (WK.of w).ofBV w k
  | _, .bconst b => some fun _ _ _ => b
  | _, .pc => some fun _ c s => F.pc c s
  | _, .npc => some fun _ c s => F.npc c s
  | _, .reg r => (compileE F r).map fun fr env c s => F.rdReg c s (fr env c s)
  | _, .csr n => (F.rdCsr n).map fun f _ c s => f c s
  | _, @Expr.add _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x + y) (· + ·) (· + ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.sub _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x - y) (· - ·) (· - ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.mul _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x * y) (· * ·) (· * ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.and _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x &&& y) (· &&& ·) (· &&& ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.or _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x ||| y) (· ||| ·) (· ||| ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.xor _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.low2 (fun _ x y => x ^^^ y) (· ^^^ ·) (· ^^^ ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.not _ _ w a => (compileE F a).map fun fa env c s =>
    WK.low1 (fun _ x => ~~~x) (~~~·) (~~~·) (WK.of w) w (fa env c s)
  | _, @Expr.udiv _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x / y) (· / ·) (· / ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.urem _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x % y) (· % ·) (· % ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.sdiv _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x.sdiv y) (fun p q => (p.toInt32 / q.toInt32).toUInt32)
      (fun p q => (p.toInt64 / q.toInt64).toUInt64) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.srem _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.full2 (fun _ x y => x.srem y) (fun p q => (p.toInt32 % q.toInt32).toUInt32)
      (fun p q => (p.toInt64 % q.toInt64).toUInt64) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.mulhss _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.full2 (fun _ x y => mulhss x y) mulhss32 (fun p q => UInt64.ofBitVec (mulhss p.toBitVec q.toBitVec))
      (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.mulhsu _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.full2 (fun _ x y => mulhsu x y) mulhsu32 (fun p q => UInt64.ofBitVec (mulhsu p.toBitVec q.toBitVec))
      (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.mulhuu _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.full2 (fun _ x y => mulhuu x y) mulhuu32 (fun p q => UInt64.ofBitVec (mulhuu p.toBitVec q.toBitVec))
      (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.shl _ _ w v a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.shift (fun _ x n => x <<< n) (· <<< ·) (WK.of w) w (WK.of v) v (fa env c s) (fb env c s)
  | _, @Expr.lshr _ _ w v a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.shift (fun _ x n => x >>> n) (· >>> ·) (WK.of w) w (WK.of v) v (fa env c s) (fb env c s)
  | _, @Expr.ashr _ _ w v a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.shift (fun _ x n => x.sshiftRight n) ashr32 (WK.of w) w (WK.of v) v (fa env c s) (fb env c s)
  | _, @Expr.zext _ _ w v a => (compileE F a).map fun fa env c s =>
    WK.zext (WK.of w) w (WK.of v) v (fa env c s)
  | _, @Expr.sext _ _ w v a => (compileE F a).map fun fa env c s =>
    WK.sext (WK.of w) w (WK.of v) v (fa env c s)
  | _, @Expr.extract _ _ w start len a => (compileE F a).map fun fa env c s =>
    WK.extract (WK.of w) w start len (WK.of len) (fa env c s)
  | _, @Expr.concat _ _ w v a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.concat (WK.of w) w (WK.of v) v (WK.of (w + v)) (fa env c s) (fb env c s)
  | _, .ofBool b => (compileE F b).map fun fb env c s => WK.ofBool (WK.of 1) (fb env c s)
  | _, @Expr.eq _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.cmp (fun _ x y => x == y) (· == ·) (· == ·) (WK.of w) w (fa env c s) (fb env c s)
  | _, @Expr.ult _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.cmp (fun _ x y => x.ult y) (fun p q => decide (p < q)) (fun p q => decide (p < q)) (WK.of w) w
      (fa env c s) (fb env c s)
  | _, @Expr.slt _ _ w a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s =>
    WK.cmp (fun _ x y => x.slt y) slt32 (fun p q => p.toBitVec.slt q.toBitVec) (WK.of w) w
      (fa env c s) (fb env c s)
  | _, @Expr.bit _ _ w i a => (compileE F a).map fun fa env c s => WK.bit i (WK.of w) w (fa env c s)
  | _, .band a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s => fa env c s && fb env c s
  | _, .bor a b => opt2 (compileE F a) (compileE F b) fun fa fb env c s => fa env c s || fb env c s
  | _, .bnot a => (compileE F a).map fun fa env c s => !fa env c s
  | _, .ite b x y => opt3 (compileE F b) (compileE F x) (compileE F y) fun fb fx fy env c s =>
    if fb env c s then fx env c s else fy env c s
  | _, .priv => none
  | _, .csrOK _ _ => none

/-- A statement as code: given the fields, the context, the state before the instruction and the
current state, the outcome and the state after, or `none` when a memory access declines. The outer
`none`: a constructor it does not compile. -/
def compileS {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) :
    {Γ : List Ty} → Stmt S C Γ → Option (REnv Γ → χ → τ → τ → Option (Outcome C S.xlen × τ))
  | _, .ret => some fun _ _ _ s => some (.retire, s)
  | _, .trap e v => (compileE F v).map fun fv env c s0 s => some (.trap e (Word.abs (fv env c s0)), s)
  | _, .wreg r v k => opt3 (compileE F r) (compileE F v) (compileS F k) fun fr fv fk env c s0 s =>
    fk env c s0 (F.wrReg c s (fr env c s0) (fv env c s0))
  | _, .setpc v k => opt2 (compileE F v) (compileS F k) fun fv fk env c s0 s =>
    fk env c s0 (F.setPc c s (fv env c s0))
  | _, .wcsr _ _ _ => none
  | _, .ite b x y => opt3 (compileE F b) (compileS F x) (compileS F y) fun fb fx fy env c s0 s =>
    if fb env c s0 then fx env c s0 s else fy env c s0 s
  | _, .load n a k => opt2 (compileE F a) (compileS F k) fun fa fk env c s0 s =>
    match F.rdMem c s n (fa env c s0) with
    | some v => fk (.cons v env) c s0 s
    | none => none
  | _, .store n a v k => opt3 (compileE F a) (compileE F v) (compileS F k) fun fa fv fk env c s0 s =>
    match F.wrMem c s n (fa env c s0) (fv env c s0) with
    | some s' => fk env c s0 s'
    | none => none
  | _, .rdcsr _ _ => none
  | _, .wrcsr _ _ _ => none
  | _, .xret _ => none
  | _, .illegal => some fun _ _ _ s => some (.illegal, s)
  | _, .wait => some fun _ _ _ s => some (.wait, s)
  | _, .trapAt e a => (compileE F a).map fun fa env c s0 s => some (.trapAt e (Word.abs (fa env c s0)), s)

/-- One instruction as code, from the state `s` with the fields `env` and the context `c`: the
outcome and the state after, or `none` (not compiled, or an access the target declines). -/
@[inline] def compileRun {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) {Γ : List Ty} (t : Stmt S C Γ)
    (env : REnv Γ) (c : χ) (s : τ) : Option (Outcome C S.xlen × τ) :=
  match compileS F t with
  | some f => f env c s s
  | none => none

/-- A statement as code in continuation style: given the fields, the context, the state before the
instruction, the current state, a continuation `k` for the outcome and the state after, and `kf` for an
access the target declines, the code ends in a call of `k` or `kf`. The outer `none`: as `compileS`. -/
def compileK {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) (ρ : Type) :
    {Γ : List Ty} → Stmt S C Γ →
      Option (REnv Γ → χ → τ → τ → (Outcome C S.xlen → τ → ρ) → (Unit → ρ) → ρ)
  | _, .ret => some fun _ _ _ s k _ => k .retire s
  | _, .trap e v => (compileE F v).map fun fv env c s0 s k _ => k (.trap e (Word.abs (fv env c s0))) s
  | _, .wreg r v t => opt3 (compileE F r) (compileE F v) (compileK F ρ t) fun fr fv ft env c s0 s k kf =>
    ft env c s0 (F.wrReg c s (fr env c s0) (fv env c s0)) k kf
  | _, .setpc v t => opt2 (compileE F v) (compileK F ρ t) fun fv ft env c s0 s k kf =>
    ft env c s0 (F.setPc c s (fv env c s0)) k kf
  | _, .wcsr _ _ _ => none
  | _, .ite b x y => opt3 (compileE F b) (compileK F ρ x) (compileK F ρ y) fun fb fx fy env c s0 s k kf =>
    if fb env c s0 then fx env c s0 s k kf else fy env c s0 s k kf
  | _, .load n a t => opt2 (compileE F a) (compileK F ρ t) fun fa ft env c s0 s k kf =>
    match F.rdMem c s n (fa env c s0) with
    | some v => ft (.cons v env) c s0 s k kf
    | none => kf ()
  | _, .store n a v t => opt3 (compileE F a) (compileE F v) (compileK F ρ t) fun fa fv ft env c s0 s k kf =>
    match F.wrMem c s n (fa env c s0) (fv env c s0) with
    | some s' => ft env c s0 s' k kf
    | none => kf ()
  | _, .rdcsr _ _ => none
  | _, .wrcsr _ _ _ => none
  | _, .xret _ => none
  | _, .illegal => some fun _ _ _ s k _ => k .illegal s
  | _, .wait => some fun _ _ _ s k _ => k .wait s
  | _, .trapAt e a => (compileE F a).map fun fa env c s0 s k _ => k (.trapAt e (Word.abs (fa env c s0))) s

/-- One instruction as code in continuation style, from the state `s`: `k` of the outcome and the
state after, or `kf ()` (not compiled, or an access the target declines). -/
@[inline] def compileRunK {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) (ρ : Type) {Γ : List Ty}
    (t : Stmt S C Γ) (env : REnv Γ) (c : χ) (s : τ) (k : Outcome C S.xlen → τ → ρ) (kf : Unit → ρ) : ρ :=
  match compileK F ρ t with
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
theorem compileE_sound (hF : F.Sound I V Ok) {c : χ} {s : τ} (hs : Ok c s) {Γ : List Ty} (env : REnv Γ) :
    ∀ {t : Ty} (e : Expr S Γ t) (f : REnv Γ → χ → τ → Rep t), compileE F e = some f →
      Rep.abs (f env c s) = e.eval I env.abs (V c s) := by
  intro t e
  induction e with
  | var x => intro f h; simp only [compileE, Option.some.injEq] at h; subst h; exact REnv.abs_get env x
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
    refine (WK.full2_abs mulhss32_eq (fun a b => UInt64.toBitVec_ofBitVec _) _ _ (WK.of_fits _) _ _).trans ?_
    show mulhss (Rep.abs (fa env c s)) (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | mulhsu a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs mulhsu32_eq (fun a b => UInt64.toBitVec_ofBitVec _) _ _ (WK.of_fits _) _ _).trans ?_
    show mulhsu (Rep.abs (fa env c s)) (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | mulhuu a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.full2_abs mulhuu32_eq (fun a b => UInt64.toBitVec_ofBitVec _) _ _ (WK.of_fits _) _ _).trans ?_
    show mulhuu (Rep.abs (fa env c s)) (Rep.abs (fb env c s)) = _
    rw [iha fa ha, ihb fb hb]; rfl
  | shl a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.shift_abs u32_shl _ _ _ _ (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) <<< (Rep.abs (fb env c s)).toNat = _
    rw [iha fa ha, ihb fb hb]; exact BitVec.shiftLeft_eq'.symm
  | lshr a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.shift_abs u32_shr _ _ _ _ (WK.of_fits _) _ _).trans ?_
    show Rep.abs (fa env c s) >>> (Rep.abs (fb env c s)).toNat = _
    rw [iha fa ha, ihb fb hb]; exact (BitVec.ushiftRight_eq' _ _).symm
  | ashr a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
    refine (WK.shift_abs ashr32_eq _ _ _ _ (WK.of_fits _) _ _).trans ?_
    show (Rep.abs (fa env c s)).sshiftRight (Rep.abs (fb env c s)).toNat = _
    rw [iha fa ha, ihb fb hb]; rfl
  | zext v a iha =>
    intro f h; obtain ⟨fa, ha, rfl⟩ := map_some h
    refine (WK.zext_abs _ _ _ _ (WK.of_fits _) (WK.of_fits _) _).trans ?_
    show (Rep.abs (fa env c s)).setWidth v = _
    rw [iha fa ha]; rfl
  | sext v a iha =>
    intro f h; obtain ⟨fa, ha, rfl⟩ := map_some h
    refine (WK.sext_abs _ _ _ _ (WK.of_fits _) (WK.of_fits _) _).trans ?_
    show (Rep.abs (fa env c s)).signExtend v = _
    rw [iha fa ha]; rfl
  | extract start len a iha =>
    intro f h; obtain ⟨fa, ha, rfl⟩ := map_some h
    refine (WK.extract_abs _ _ _ _ _ (WK.of_fits _) (WK.of_fits _) _).trans ?_
    show (Rep.abs (fa env c s)).extractLsb' start len = _
    rw [iha fa ha]; rfl
  | concat a b iha ihb =>
    intro f h; obtain ⟨fa, fb, ha, hb, rfl⟩ := opt2_some h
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
    refine (WK.cmp_abs slt32_eq (fun _ _ => rfl) _ _ _ _).trans ?_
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
    have e : fb env c s = b.eval I env.abs (V c s) := ihb fb hb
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
    ∀ {Γ : List Ty} (t : Stmt S C Γ) (f : REnv Γ → χ → τ → τ → Option (Outcome C S.xlen × τ))
      (env : REnv Γ) (s : τ), compileS F t = some f → Ok c s →
      ∀ {o : Outcome C S.xlen} {s' : τ}, f env c s0 s = some (o, s') →
        Ok c s' ∧ t.exec I (V c s0) env.abs (V c s) = (o, V c s') := by
  intro Γ t
  induction t with
  | ret =>
    intro f env s h hs o s' hr
    simp only [compileS, Option.some.injEq] at h; subst h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    exact ⟨hs, rfl⟩
  | trap e v =>
    intro f env s h hs o s' hr
    obtain ⟨fv, hv, rfl⟩ := map_some h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    refine ⟨hs, ?_⟩
    have e := compileE_sound hF h0 env v fv hv
    simp only [Stmt.exec]
    rw [← e]; rfl
  | wreg r v k ih =>
    intro f env s h hs o s' hr
    obtain ⟨fr, fv, fk, hr', hv, hk, rfl⟩ := opt3_some h
    obtain ⟨hs1, hv1⟩ := hF.wrReg (fr env c s0) (fv env c s0) hs
    obtain ⟨hs', he⟩ := ih fk env _ hk hs1 hr
    refine ⟨hs', ?_⟩
    simp only [Stmt.exec]
    rw [← compileE_sound hF h0 env r fr hr', ← compileE_sound hF h0 env v fv hv]
    show k.exec I (V c s0) env.abs (I.wrReg (V c s) (Word.abs (fr env c s0)) (Word.abs (fv env c s0))) = _
    rw [← hv1]; exact he
  | setpc v k ih =>
    intro f env s h hs o s' hr
    obtain ⟨fv, fk, hv, hk, rfl⟩ := opt2_some h
    obtain ⟨hs1, hv1⟩ := hF.setPc (fv env c s0) hs
    obtain ⟨hs', he⟩ := ih fk env _ hk hs1 hr
    refine ⟨hs', ?_⟩
    simp only [Stmt.exec]
    rw [← compileE_sound hF h0 env v fv hv]
    show k.exec I (V c s0) env.abs (I.setPc (V c s) (Word.abs (fv env c s0))) = _
    rw [← hv1]; exact he
  | wcsr _ _ _ _ => intro f env s h; simp [compileS] at h
  | ite b x y ihx ihy =>
    intro f env s h hs o s' hr
    obtain ⟨fb, fx, fy, hb, hx, hy, rfl⟩ := opt3_some h
    have e : fb env c s0 = b.eval I env.abs (V c s0) := compileE_sound hF h0 env b fb hb
    simp only [Stmt.exec]
    rw [← e]
    simp only at hr
    split
    · rename_i hc; rw [ite_eq_left hc] at hr; exact ihx fx env s hx hs hr
    · rename_i hc; rw [ite_eq_right hc] at hr; exact ihy fy env s hy hs hr
  | load n a k ih =>
    intro f env s h hs o s' hr
    obtain ⟨fa, fk, ha, hk, rfl⟩ := opt2_some h
    simp only at hr
    split at hr
    · rename_i v hm
      have hrd := hF.rdMem n (fa env c s0) v hs hm
      obtain ⟨hs', he⟩ := ih fk (.cons v env) s hk hs hr
      refine ⟨hs', ?_⟩
      simp only [Stmt.exec]
      rw [← compileE_sound hF h0 env a fa ha]
      show (match I.rdMem (V c s) n (Word.abs (fa env c s0)) with
        | .ok v => k.exec I (V c s0) (.cons v env.abs) (V c s)
        | .error e => (.trap e (Word.abs (fa env c s0)), V c s)) = _
      rw [hrd]; exact he
    · simp at hr
  | store n a v k ih =>
    intro f env s h hs o s' hr
    obtain ⟨fa, fv, fk, ha, hv, hk, rfl⟩ := opt3_some h
    simp only at hr
    split at hr
    · rename_i s1 hm
      obtain ⟨hs1, hwr⟩ := hF.wrMem n (fa env c s0) (fv env c s0) s1 hs hm
      obtain ⟨hs', he⟩ := ih fk env s1 hk hs1 hr
      refine ⟨hs', ?_⟩
      simp only [Stmt.exec]
      rw [← compileE_sound hF h0 env a fa ha, ← compileE_sound hF h0 env v fv hv]
      show (match I.wrMem (V c s) n (Word.abs (fa env c s0)) (Word.abs (fv env c s0)) with
        | (none, s') => k.exec I (V c s0) env.abs s'
        | (some e, s') => (.trap e (Word.abs (fa env c s0)), s')) = _
      rw [hwr]; exact he
    · simp at hr
  | rdcsr _ _ _ => intro f env s h; simp [compileS] at h
  | wrcsr _ _ _ _ => intro f env s h; simp [compileS] at h
  | xret _ _ => intro f env s h; simp [compileS] at h
  | illegal =>
    intro f env s h hs o s' hr
    simp only [compileS, Option.some.injEq] at h; subst h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    exact ⟨hs, rfl⟩
  | wait =>
    intro f env s h hs o s' hr
    simp only [compileS, Option.some.injEq] at h; subst h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    exact ⟨hs, rfl⟩
  | trapAt e a =>
    intro f env s h hs o s' hr
    obtain ⟨fa, ha, rfl⟩ := map_some h
    simp only [Option.some.injEq, Prod.mk.injEq] at hr; obtain ⟨rfl, rfl⟩ := hr
    refine ⟨hs, ?_⟩
    have e := compileE_sound hF h0 env a fa ha
    simp only [Stmt.exec]
    rw [← e]; rfl

/-- **The compiler's theorem**, for every term: when the code of `t` returns an outcome and a state,
`t` run on the view gives the same outcome and the view of that state, which keeps `Ok`. -/
theorem compileRun_sound (hF : F.Sound I V Ok) {Γ : List Ty} (t : Stmt S C Γ) (env : REnv Γ) (c : χ) (s : τ)
    (hs : Ok c s) {o : Outcome C S.xlen} {s' : τ} (h : compileRun F t env c s = some (o, s')) :
    Ok c s' ∧ t.run I env.abs (V c s) = (o, V c s') := by
  unfold compileRun at h
  split at h
  · rename_i f hf
    exact compileS_sound hF hs t f env s hf hs h
  · simp at h

end Sound

/-! ## Continuation style: the direct code with its continuations -/

section Cont

variable {S : Sig} {C χ τ : Type} (F : FIface S C χ τ) (ρ : Type)

/-- **The code in continuation style is the direct code with its continuations**, for every term (by
induction on `Stmt`): the same constructors compile, and the code calls `k` with what the direct code
returns, or `kf ()` where it returns `none`. -/
theorem compileK_eq : ∀ {Γ : List Ty} (t : Stmt S C Γ), compileK F ρ t = (compileS F t).map toK := by
  intro Γ t
  induction t with
  | ret => rfl
  | trap e v =>
    simp only [compileK, compileS]
    cases compileE F v <;> rfl
  | wreg r v t ih =>
    simp only [compileK, compileS, ih]
    cases compileE F r <;> cases compileE F v <;> cases compileS F t <;> rfl
  | setpc v t ih =>
    simp only [compileK, compileS, ih]
    cases compileE F v <;> cases compileS F t <;> rfl
  | wcsr _ _ _ _ => rfl
  | ite b x y ihx ihy =>
    simp only [compileK, compileS, ihx, ihy]
    cases compileE F b <;> cases compileS F x <;> cases compileS F y <;> try rfl
    simp only [opt3, Option.map_some, Option.some.injEq]
    funext env c s0 s k kf
    simp only [toK]
    split <;> rfl
  | load n a t ih =>
    simp only [compileK, compileS, ih]
    cases compileE F a <;> cases compileS F t <;> try rfl
    simp only [opt2, Option.map_some, Option.some.injEq]
    funext env c s0 s k kf
    simp only [toK]
    split <;> rfl
  | store n a v t ih =>
    simp only [compileK, compileS, ih]
    cases compileE F a <;> cases compileE F v <;> cases compileS F t <;> try rfl
    simp only [opt3, Option.map_some, Option.some.injEq]
    funext env c s0 s k kf
    simp only [toK]
    split <;> rfl
  | rdcsr _ _ _ => rfl
  | wrcsr _ _ _ _ => rfl
  | xret _ _ => rfl
  | illegal => rfl
  | wait => rfl
  | trapAt e a =>
    simp only [compileK, compileS]
    cases compileE F a <;> rfl

/-- **One instruction in continuation style**: `k` of the outcome and state the direct code returns,
or `kf ()` where it returns `none`. With `compileRun_sound`, the continuation is called only with the
outcome the term gives on the view and a state whose view is the term's. -/
theorem compileRunK_eq {Γ : List Ty} (t : Stmt S C Γ) (env : REnv Γ) (c : χ) (s : τ)
    (k : Outcome C S.xlen → τ → ρ) (kf : Unit → ρ) :
    compileRunK F ρ t env c s k kf =
      match compileRun F t env c s with
      | some (o, s') => k o s'
      | none => kf () := by
  unfold compileRunK compileRun
  rw [compileK_eq]
  cases compileS F t <;> rfl

end Cont

end LIFT.ISem
