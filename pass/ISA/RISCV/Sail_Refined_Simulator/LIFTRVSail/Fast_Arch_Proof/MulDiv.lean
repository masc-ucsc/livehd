/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: M and FENCE

The M extension: `execute_MUL`, `execute_DIV` and `execute_REM`, computed on `Int` as Sail does, equal
`Fast_Engine`'s word operations (`mulh32`, `div32`, ...), including division by zero and the signed overflow.
Also FENCE, whose decode facts come from its mask.
-/
import LIFTRVSail.Fast_Arch_Proof.Load
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV Arch_Model

/-- `execute_MUL`'s value. -/
def mulVal (op : mul_op) (a b : BitVec 32) : BitVec 32 :=
  let rs1_int : Int := if op.signed_rs1 then a.toInt else a.toNat
  let rs2_int : Int := if op.signed_rs2 then b.toInt else b.toNat
  let r := to_bits_truncate 64 (rs1_int * rs2_int)
  if op.high then r.extractLsb 63 32 else r.extractLsb 31 0

theorem execute_MUL_eq (m : Machine) (rs2 rs1 rd : regidx) (op : mul_op) :
    execute m (.MUL rs2 rs1 rd op) = (RETIRE_SUCCESS, wX_bits m rd (mulVal op (rX_bits m rs1) (rX_bits m rs2))) := by
  rw [execute_eq_hand]; rfl

theorem ofInt_toInt_sext (a : BitVec 32) : BitVec.ofInt 64 a.toInt = a.signExtend 64 := by
  apply BitVec.eq_of_toInt_eq
  rw [BitVec.toInt_ofInt, BitVec.toInt_signExtend_of_le (by decide)]
  have h1 := BitVec.le_toInt a
  have h2 := @BitVec.toInt_lt 32 a
  apply Int.bmod_eq_of_le <;> simp at * <;> omega

theorem ofInt_natCast_zext (a : BitVec 32) : BitVec.ofInt 64 (a.toNat : Int) = a.setWidth 64 := by
  rw [BitVec.ofInt_natCast]
  apply BitVec.eq_of_toNat_eq
  simp [BitVec.toNat_setWidth]

theorem extract_hi (x : BitVec 64) : x.extractLsb 63 32 = (x >>> 32).setWidth 32 := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.extractLsb_toNat, BitVec.toNat_setWidth, BitVec.toNat_ushiftRight]

theorem extract_lo (x : BitVec 64) : x.extractLsb 31 0 = x.setWidth 32 := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.extractLsb_toNat, BitVec.toNat_setWidth]; simp

theorem sext_mod32 (a : BitVec 32) : (a.signExtend 64).toNat % 2 ^ 32 = a.toNat := by
  rw [BitVec.toNat_signExtend, BitVec.toNat_setWidth]
  have := a.isLt
  rw [Nat.mod_eq_of_lt (show a.toNat < 2 ^ 64 by omega)]
  split <;> omega

theorem mul_lo (a b : UInt32) :
    (a.toBitVec.signExtend 64 * b.toBitVec.signExtend 64).setWidth 32 = (a * b).toBitVec := by
  apply BitVec.eq_of_toNat_eq
  rw [BitVec.toNat_setWidth, BitVec.toNat_mul, UInt32.toBitVec_mul, BitVec.toNat_mul]
  rw [Nat.mod_mod_of_dvd _ (by decide : 2 ^ 32 ∣ 2 ^ 64), Nat.mul_mod, sext_mod32, sext_mod32]

theorem mul_mul (a b : UInt32) : mulVal { high := false, signed_rs1 := true, signed_rs2 := true } a.toBitVec b.toBitVec =
    (a * b).toBitVec := by
  simp only [mulVal, to_bits_truncate, ↓reduceIte, Bool.false_eq_true]
  rw [BitVec.ofInt_mul, ofInt_toInt_sext, ofInt_toInt_sext, extract_lo, mul_lo]

theorem mul_mulh (a b : UInt32) : mulVal { high := true, signed_rs1 := true, signed_rs2 := true } a.toBitVec b.toBitVec =
    (mulh32 a b).toBitVec := by
  simp only [mulVal, to_bits_truncate, ↓reduceIte]
  rw [BitVec.ofInt_mul, ofInt_toInt_sext, ofInt_toInt_sext, extract_hi]
  unfold mulh32
  rw [UInt64.toBitVec_toUInt32, UInt64.toBitVec_shiftRight, Int64.toBitVec_toUInt64, Int64.toBitVec_mul,
    Int32.toBitVec_toInt64, Int32.toBitVec_toInt64, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32]
  rfl

theorem mul_mulhsu (a b : UInt32) : mulVal { high := true, signed_rs1 := true, signed_rs2 := false } a.toBitVec b.toBitVec =
    (mulhsu32 a b).toBitVec := by
  simp only [mulVal, to_bits_truncate, ↓reduceIte, Bool.false_eq_true]
  rw [BitVec.ofInt_mul, ofInt_toInt_sext, ofInt_natCast_zext, extract_hi]
  unfold mulhsu32
  rw [UInt64.toBitVec_toUInt32, UInt64.toBitVec_shiftRight, Int64.toBitVec_toUInt64, Int64.toBitVec_mul,
    Int32.toBitVec_toInt64, UInt64.toBitVec_toInt64, UInt32.toBitVec_toInt32, UInt32.toBitVec_toUInt64]
  rfl

theorem mul_mulhu (a b : UInt32) : mulVal { high := true, signed_rs1 := false, signed_rs2 := false } a.toBitVec b.toBitVec =
    (mulhu32 a b).toBitVec := by
  simp only [mulVal, to_bits_truncate, ↓reduceIte, Bool.false_eq_true]
  rw [BitVec.ofInt_mul, ofInt_natCast_zext, ofInt_natCast_zext, extract_hi]
  unfold mulhu32
  rw [UInt64.toBitVec_toUInt32, UInt64.toBitVec_shiftRight, UInt64.toBitVec_mul, UInt32.toBitVec_toUInt64,
    UInt32.toBitVec_toUInt64]
  rfl

/-- `execute_DIV`'s value. -/
def divVal (u : Bool) (a b : BitVec 32) : BitVec 32 :=
  let rs1_int : Int := if u then a.toNat else a.toInt
  let rs2_int : Int := if u then b.toNat else b.toInt
  let quotient : Int := if rs2_int == 0 then -1 else Int.tdiv rs1_int rs2_int
  let quotient : Int := if !u && quotient ≥ 2 ^ 31 then -(2 ^ 31) else quotient
  to_bits_truncate 32 quotient

/-- `execute_REM`'s value. -/
def remVal (u : Bool) (a b : BitVec 32) : BitVec 32 :=
  let rs1_int : Int := if u then a.toNat else a.toInt
  let rs2_int : Int := if u then b.toNat else b.toInt
  let remainder : Int := if rs2_int == 0 then rs1_int else Int.tmod rs1_int rs2_int
  to_bits_truncate 32 remainder

theorem execute_DIV_eq (m : Machine) (rs2 rs1 rd : regidx) (u : Bool) :
    execute m (.DIV rs2 rs1 rd u) = (RETIRE_SUCCESS, wX_bits m rd (divVal u (rX_bits m rs1) (rX_bits m rs2))) := by
  rw [execute_eq_hand]; rfl
theorem execute_REM_eq (m : Machine) (rs2 rs1 rd : regidx) (u : Bool) :
    execute m (.REM rs2 rs1 rd u) = (RETIRE_SUCCESS, wX_bits m rd (remVal u (rX_bits m rs1) (rX_bits m rs2))) := by
  rw [execute_eq_hand]; rfl

theorem toInt_zero_iff (b : UInt32) : (b.toBitVec.toInt == 0) = (b == 0) := by
  rw [Bool.eq_iff_iff]; simp only [beq_iff_eq]
  constructor
  · intro h; apply UInt32.toBitVec_inj.mp; apply BitVec.eq_of_toInt_eq; rw [h]; rfl
  · intro h; subst h; rfl

theorem toNat_zero_iff (b : UInt32) : ((b.toBitVec.toNat : Int) == 0) = (b == 0) := by
  rw [Bool.eq_iff_iff]; simp only [beq_iff_eq]
  constructor
  · intro h; apply UInt32.toNat_inj.mp; simp at h; simp [h]
  · intro h; subst h; rfl

theorem sdiv_eq (a b : UInt32) : (a.toInt32 / b.toInt32).toUInt32.toBitVec = a.toBitVec.sdiv b.toBitVec := by
  rw [Int32.toBitVec_toUInt32, Int32.toBitVec_div, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32]
theorem srem_eq (a b : UInt32) : (a.toInt32 % b.toInt32).toUInt32.toBitVec = a.toBitVec.srem b.toBitVec := by
  rw [Int32.toBitVec_toUInt32, Int32.toBitVec_mod, UInt32.toBitVec_toInt32, UInt32.toBitVec_toInt32]

theorem div_div (a b : UInt32) : divVal false a.toBitVec b.toBitVec = (div32 a b).toBitVec := by
  unfold divVal to_bits_truncate
  simp only [Bool.false_eq_true, ↓reduceIte, Bool.not_false, Bool.true_and]
  rw [toInt_zero_iff]
  unfold div32
  by_cases hb : b = 0
  · subst hb; simp only [beq_self_eq_true, ↓reduceIte]; decide
  · have : (b == 0) = false := by simp [hb]
    simp only [this, Bool.false_eq_true, ↓reduceIte]
    rw [sdiv_eq]
    apply BitVec.eq_of_toInt_eq
    rw [BitVec.toInt_ofInt, BitVec.toInt_sdiv]
    have hab := Int.natAbs_tdiv_le_natAbs a.toBitVec.toInt b.toBitVec.toInt
    have h1 := BitVec.le_toInt a.toBitVec
    have h2 := @BitVec.toInt_lt 32 a.toBitVec
    split
    · rename_i hge
      have hge' : a.toBitVec.toInt.tdiv b.toBitVec.toInt ≥ 2 ^ 31 := of_decide_eq_true hge
      have : a.toBitVec.toInt.tdiv b.toBitVec.toInt = 2 ^ 31 := by omega
      rw [this]; decide
    · rfl

theorem div_divu (a b : UInt32) : divVal true a.toBitVec b.toBitVec = (divu32 a b).toBitVec := by
  unfold divVal to_bits_truncate
  simp only [↓reduceIte, Bool.not_true, Bool.false_and, Bool.false_eq_true]
  rw [toNat_zero_iff]
  unfold divu32
  by_cases hb : b = 0
  · subst hb; simp only [beq_self_eq_true, ↓reduceIte]; decide
  · have : (b == 0) = false := by simp [hb]
    simp only [this, Bool.false_eq_true, ↓reduceIte]
    rw [← Int.ofNat_tdiv, BitVec.ofInt_natCast, UInt32.toBitVec_div]
    apply BitVec.eq_of_toNat_eq; simp [BitVec.toNat_udiv]
    exact Nat.lt_of_le_of_lt (Nat.div_le_self _ _) a.toNat_lt

theorem rem_rem (a b : UInt32) : remVal false a.toBitVec b.toBitVec = (rem32 a b).toBitVec := by
  unfold remVal to_bits_truncate
  simp only [Bool.false_eq_true, ↓reduceIte]
  rw [toInt_zero_iff]
  unfold rem32
  by_cases hb : b = 0
  · subst hb; simp only [beq_self_eq_true, ↓reduceIte]; exact BitVec.ofInt_toInt
  · have : (b == 0) = false := by simp [hb]
    simp only [this, Bool.false_eq_true, ↓reduceIte]
    rw [srem_eq, ← BitVec.toInt_srem, BitVec.ofInt_toInt]

theorem rem_remu (a b : UInt32) : remVal true a.toBitVec b.toBitVec = (remu32 a b).toBitVec := by
  unfold remVal to_bits_truncate
  simp only [↓reduceIte]
  rw [toNat_zero_iff]
  unfold remu32
  by_cases hb : b = 0
  · subst hb; simp only [beq_self_eq_true, ↓reduceIte, BitVec.ofInt_natCast]
    apply BitVec.eq_of_toNat_eq; simp
  · have : (b == 0) = false := by simp [hb]
    simp only [this, Bool.false_eq_true, ↓reduceIte]
    rw [← Int.ofNat_tmod, BitVec.ofInt_natCast, UInt32.toBitVec_mod]
    apply BitVec.eq_of_toNat_eq; simp [BitVec.toNat_umod]
    exact Nat.lt_of_le_of_lt (Nat.mod_le _ _) a.toNat_lt

theorem m_enabled (m : M) (h : (m.k.misa &&& 0x1000 != 0) = true) : currentlyEnabled (view m).1 .Ext_M = true := by
  unfold currentlyEnabled hartSupports _get_Misa_M
  simp only [Bool.true_and]
  erw [extract1_eq_one]
  have e := bit_test m.k.misa 12 (by decide)
  rw [show UInt32.ofNat (2 ^ 12) = 0x1000 from rfl] at e
  simp only [bne_iff_ne, ne_eq] at h
  show m.k.misa.toBitVec.getLsbD 12 = true
  cases hb : m.k.misa.toBitVec.getLsbD 12
  · rw [hb] at e; simp at e; exact absurd e h
  · rfl

theorem zmmul_enabled (m : M) (h : (m.k.misa &&& 0x1000 != 0) = true) :
    currentlyEnabled (view m).1 .Ext_Zmmul = true := by
  have := m_enabled m h
  unfold currentlyEnabled at this ⊢
  simp only [hartSupports, Bool.false_or] at this ⊢
  exact this

/-- A register-register instruction on the fast path, from its `execute` and its value. -/
theorem rr_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (i : Instr) (g : BitVec 32 → BitVec 32 → BitVec 32) (f : UInt32 → UInt32 → UInt32)
    (hf : ∀ a b, g a.toBitVec b.toBitVec = (f a b).toBitVec)
    (hop : opOf (rd32 m.pages m.pc) = 0x33) (hdec : ext_decode (view m).1 (rd32 m.pages m.pc).toBitVec = i)
    (hx : execute (preExec m) i = (RETIRE_SUCCESS, wX_bits (preExec m) ((rdOf (rd32 m.pages m.pc)).toBitVec.setWidth 5)
      (g (rX_bits (preExec m) ((rs1Of (rd32 m.pages m.pc)).toBitVec.setWidth 5))
        (rX_bits (preExec m) ((rs2Of (rd32 m.pages m.pc)).toBitVec.setWidth 5))))) :
    RSpec m (fin (m.pc + 4) (rset m.x (rdOf (rd32 m.pages m.pc))
      (f (rget m.x (rs1Of (rd32 m.pages m.pc))) (rget m.x (rs2Of (rd32 m.pages m.pc)))))
      m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply reg_result m h hirq hpc (low_of_op _ _ hop (by decide)) _ hdec _ _ (rdOf_lt _)
  rw [hx, rX_bits_view _ m.x h.xsize h.x0 rfl _ (rs1Of_lt _), rX_bits_view _ m.x h.xsize h.x0 rfl _ (rs2Of_lt _), hf]

/-! ## FENCE -/

theorem fence_bit (w : UInt32) (h : w &&& 0xF00FFFFF = 0x0000000F) (i : Nat) (_hi : i < 32)
    (hm : (0xF00FFFFF#32 : BitVec 32).getLsbD i = true) : w.toBitVec.getLsbD i = (15#32 : BitVec 32).getLsbD i := by
  have := congrArg (fun y : UInt32 => y.toBitVec.getLsbD i) h
  simp only [UInt32.toBitVec_and, BitVec.getLsbD_and] at this
  rw [show (0xF00FFFFF : UInt32).toBitVec = 0xF00FFFFF#32 from rfl, hm, Bool.and_true] at this
  rw [this]; rfl

theorem fence_dec (a : Machine) (w : UInt32) (h : w &&& 0xF00FFFFF = 0x0000000F) :
    ext_decode a w.toBitVec = .FENCE (w.toBitVec.extractLsb 27 24) (w.toBitVec.extractLsb 23 20) := by
  have hb := fence_bit w h
  have e1 : w.toBitVec.extractLsb 6 0 = 0b0001111#7 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_extractLsb, hb (0 + i) (by omega) (by revert i; decide)]
    revert i; decide
  have e2 : w.toBitVec.extractLsb 14 12 = 0#3 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_extractLsb, hb (12 + i) (by omega) (by revert i; decide)]
    revert i; decide
  have e3 : w.toBitVec.extractLsb 31 28 = 0#4 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_extractLsb, hb (28 + i) (by omega) (by revert i; decide)]
    revert i; decide
  have e4 : w.toBitVec.extractLsb 19 0 = 0x0000F#20 := by
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    rw [BitVec.getLsbD_extractLsb, hb (0 + i) (by omega) (by revert i; decide)]
    revert i; decide
  unfold ext_decode
  simp only [e1, e2, e3, e4]
  rfl

theorem fence_spec (m : M) (h : Inv m) (hirq : noIrq m.mip m.k = true) (hpc : ramOK m.k m.pc 3 = true)
    (hw : rd32 m.pages m.pc &&& 0xF00FFFFF = 0x0000000F) :
    RSpec m (fin (m.pc + 4) m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  have hlow : rd32 m.pages m.pc &&& 3 = 3 := by
    have e : (rd32 m.pages m.pc &&& 0xF00FFFFF) &&& 3 = 0x0000000F &&& 3 := by rw [hw]
    refine Eq.trans ?_ e
    apply UInt32.toBitVec_inj.mp
    simp only [UInt32.toBitVec_and, BitVec.and_assoc]
    congr 1
  apply fast_retire m h hirq hpc hlow _ (fence_dec _ _ hw) (m.pc + 4) m.x m.pages h.xsize h.x0 h.pages
  rw [preExec_after]; rfl

end LIFTRVSail.Fast_Arch_Proof
