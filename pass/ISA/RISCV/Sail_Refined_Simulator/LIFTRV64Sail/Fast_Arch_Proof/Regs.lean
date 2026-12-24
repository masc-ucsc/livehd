/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: registers

RV64's register file keeps each register as two `UInt32` halves (`Fast_Engine/State.lean`: `Regs`, register `r` at
entries `2 r` and `2 r + 1`), so that a register write allocates nothing. This module proves what the rest of the
proofs need of it, so that no other proof sees the layout:
- `join_split`: a 64-bit value is its two halves joined;
- `rget_eq`, `rset_eq`: `rget` and `rset` as reads and writes of the vector (`rgetN`, `Vector.set`);
- `rget_rset`: a read after a write gives the written value at the written register (not x0), and the old value
  elsewhere;
- `viewX_rset`: `RV64_Arch_Model`'s registers after a write; `viewX_xOfArch`: `viewX` undoes `xOfArch`;
  `rget_xOfArch_zero`: x0 reads 0 after `xOfArch`;
- `rX_bits_view`, `wX_bits_view`: `RV64_Arch_Model`'s register read and write on the view are `rget` and `rset`, under
  the invariant that x0 reads 0 (`rget x 0 = 0`).
-/
import LIFTRV64Sail.Fast_Engine.State

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV

/-! ## Halves -/

/-- A 64-bit value is its low half joined with its high half shifted up. -/
theorem join_split (v : UInt64) : v.toUInt32.toUInt64 ||| ((v >>> 32).toUInt32.toUInt64 <<< 32) = v := by
  apply UInt64.toNat_inj.mp
  have hv := v.toNat_lt
  simp only [UInt64.toNat_or, UInt64.toNat_shiftLeft, UInt64.toNat_shiftRight, UInt32.toNat_toUInt64,
    UInt64.toNat_toUInt32]
  have h2 : (32 : UInt64).toNat % 64 = 32 := rfl
  have hq : v.toNat / 2 ^ 32 < 2 ^ 32 := by omega
  rw [h2, Nat.shiftRight_eq_div_pow, Nat.mod_eq_of_lt hq, Nat.shiftLeft_eq,
    Nat.mod_eq_of_lt (by omega : v.toNat / 2 ^ 32 * 2 ^ 32 < 2 ^ 64), Nat.or_comm, ← Nat.shiftLeft_eq,
    ← Nat.shiftLeft_add_eq_or_of_lt (Nat.mod_lt _ (by decide)), Nat.shiftLeft_eq]
  omega

/-- The halves of 0 joined are 0. -/
theorem join_zero : (0 : UInt32).toUInt64 ||| ((0 : UInt32).toUInt64 <<< 32) = 0 := by decide

/-! ## Register numbers -/

/-- Two register numbers are equal when their values are. -/
theorem Reg.eq_iff (r r' : Reg) : r = r' ↔ r.val = r'.val := by
  constructor
  · intro h; rw [h]
  · intro h; cases r; cases r'; simp only at h; subst h; rfl

theorem Reg.ne_zero_iff (r : Reg) : r ≠ 0 ↔ r.val ≠ 0 := by
  rw [Ne, Reg.eq_iff]; rfl

theorem Reg.val_ne_zero (r : Reg) (h : r.val ≠ 0) : r.val.toNat ≠ 0 := fun e =>
  h (UInt32.toNat_inj.mp (by rw [e]; rfl))

/-! ## `rget` and `rset` as vector operations -/

/-- `rget` is `rgetN` at the register's number. -/
theorem rget_eq (x : Regs) (r : Reg) : rget x r = rgetN x r.val.toNat (by have := r.lt; omega) := by
  simp only [rget, rgetN, Vector.uget, Array.uget, Reg.lo_toNat, Reg.hi_toNat, Vector.getElem_toArray]

/-- `rset` as two writes of the vector (none for x0). -/
theorem rset_eq (x : Regs) (r : Reg) (v : UInt64) :
    rset x r v = if r.val = 0 then x else
      (x.set (2 * r.val.toNat) v.toUInt32 (by have := r.lt; omega)).set (2 * r.val.toNat + 1) (v >>> 32).toUInt32
        (by have := r.lt; omega) := by
  unfold rset
  by_cases h0 : r.val = 0
  · simp [h0]
  · simp only [h0, beq_iff_eq, ↓reduceIte]
    apply Vector.toArray_inj.mp
    simp only [Array.uset_eq_set, Reg.lo_toNat, Reg.hi_toNat, Vector.toArray_set]

/-- A register of the file after writing both halves of register `k`. -/
theorem rgetN_set2 (x : Regs) (k : Nat) (hk : k < 33) (a b : UInt32) (n : Nat) (hn : n < 33) :
    rgetN ((x.set (2 * k) a (by omega)).set (2 * k + 1) b (by omega)) n hn =
      if n = k then a.toUInt64 ||| (b.toUInt64 <<< 32) else rgetN x n hn := by
  unfold rgetN
  by_cases h : n = k
  · subst h
    simp only [↓reduceIte, Vector.getElem_set_self]
    rw [Vector.getElem_set_ne _ _ (by omega), Vector.getElem_set_self]
  · simp only [h, ↓reduceIte]
    rw [Vector.getElem_set_ne _ _ (by omega), Vector.getElem_set_ne _ _ (by omega),
      Vector.getElem_set_ne _ _ (by omega), Vector.getElem_set_ne _ _ (by omega)]

/-- `rgetN` at register `n` after `rset`. -/
theorem rgetN_rset (x : Regs) (r : Reg) (v : UInt64) (n : Nat) (hn : n < 33) :
    rgetN (rset x r v) n hn = if n = r.val.toNat ∧ r.val ≠ 0 then v else rgetN x n hn := by
  rw [rset_eq]
  by_cases h0 : r.val = 0
  · simp [h0]
  · simp only [h0, ↓reduceIte, ne_eq, not_false_eq_true, and_true]
    rw [rgetN_set2 x r.val.toNat (by have := r.lt; omega), join_split]

/-- **A read after a write**: the written value at the written register, unless it is x0; the old value elsewhere. -/
theorem rget_rset (x : Regs) (r r' : Reg) (v : UInt64) :
    rget (rset x r v) r' = if r' = r ∧ r ≠ 0 then v else rget x r' := by
  rw [rget_eq, rget_eq, rgetN_rset]
  by_cases h : r' = r ∧ r ≠ 0
  · have h' : r'.val.toNat = r.val.toNat ∧ r.val ≠ 0 := ⟨by rw [h.1], (Reg.ne_zero_iff r).mp h.2⟩
    rw [ite_eq_left h', ite_eq_left h]
  · have h' : ¬ (r'.val.toNat = r.val.toNat ∧ r.val ≠ 0) := fun ⟨e1, e2⟩ =>
      h ⟨(Reg.eq_iff _ _).mpr (UInt32.toNat_inj.mp e1), (Reg.ne_zero_iff r).mpr e2⟩
    rw [ite_eq_right h', ite_eq_right h]

/-- x0 still reads its old value after any write. -/
theorem rget_rset_zero (x : Regs) (r : Reg) (v : UInt64) : rget (rset x r v) 0 = rget x 0 := by
  rw [rget_rset, ite_eq_right]
  rintro ⟨h1, h2⟩; exact h2 h1.symm

/-! ## The view -/

/-- **`RV64_Arch_Model`'s registers after a write**: the written value at the written register (not x0); the stored
`x 0` (register 32) is never written. -/
theorem viewX_rset (x : Regs) (r : Reg) (v : UInt64) :
    viewX (rset x r v) = fun i => if i.val = r.val.toNat ∧ r.val ≠ 0 then v.toBitVec else viewX x i := by
  funext i
  have hr := r.lt
  unfold viewX
  by_cases hi : i.val = 0
  · have h1 : ¬ (i.val = r.val.toNat ∧ r.val ≠ 0) := fun ⟨e, h2⟩ => Reg.val_ne_zero r h2 (by omega)
    have h2 : ¬ (32 = r.val.toNat ∧ r.val ≠ 0) := fun ⟨e, _⟩ => by omega
    rw [ite_eq_left hi, ite_eq_right h1, ite_eq_left hi, rgetN_rset, ite_eq_right h2]
  · rw [ite_eq_right hi, ite_eq_right hi, rgetN_rset]
    by_cases h : i.val = r.val.toNat ∧ r.val ≠ 0
    · rw [ite_eq_left h, ite_eq_left h]
    · rw [ite_eq_right h, ite_eq_right h]

/-- The halves `xOfArch` stores join to the register. -/
theorem rgetN_xOfArch (f : Fin 32 → BitVec 64) (n : Nat) (hn : n < 33) :
    rgetN (xOfArch f) n hn =
      if h : n = 32 then ⟨f 0⟩ else if n = 0 then 0 else ⟨f ⟨n, by omega⟩⟩ := by
  unfold rgetN xOfArch
  simp only [Vector.getElem_ofFn]
  have e1 : 2 * n / 2 = n := by omega
  have e2 : (2 * n + 1) / 2 = n := by omega
  have m1 : 2 * n % 2 = 0 := by omega
  have m2 : (2 * n + 1) % 2 = 1 := by omega
  simp only [e1, e2, m1, m2, ↓reduceIte, Nat.one_ne_zero]
  split
  · exact join_split _
  · split
    · exact join_zero
    · exact join_split _

/-- **`viewX` undoes `xOfArch`.** -/
theorem viewX_xOfArch (f : Fin 32 → BitVec 64) : viewX (xOfArch f) = f := by
  funext i
  unfold viewX
  by_cases hi : i.val = 0
  · simp only [hi, ↓reduceIte, rgetN_xOfArch, ↓reduceDIte]
    have : i = 0 := Fin.ext hi
    subst this; rfl
  · have h32 : i.val ≠ 32 := by omega
    simp only [hi, ↓reduceIte, rgetN_xOfArch, h32, ↓reduceDIte]

/-- x0 reads 0 after `xOfArch`. -/
theorem rget_xOfArch_zero (f : Fin 32 → BitVec 64) : rget (xOfArch f) 0 = 0 := by
  rw [rget_eq, rgetN_xOfArch]; rfl

/-! ## `RV64_Arch_Model`'s register read and write on the view -/

theorem regFin_toNat (r5 : BitVec 5) : (RV64_Arch_Model.regFin r5).val = r5.toNat := rfl

theorem setWidth5_toNat (r : UInt32) (hr : r.toNat < 32) : (r.toBitVec.setWidth 5).toNat = r.toNat := by
  rw [BitVec.toNat_setWidth, UInt32.toNat_toBitVec]; exact Nat.mod_eq_of_lt hr

/-- **`RV64_Arch_Model`'s register read on the view is `rget`**, when x0 reads 0. -/
theorem rX_bits_view (a : RV64_Arch_Model.Machine) (x : Regs) (hx0 : rget x 0 = 0) (ha : a.x = viewX x) (r : Reg) :
    RV64_Arch_Model.rX_bits a (r.val.toBitVec.setWidth 5) = (rget x r).toBitVec := by
  have hr := r.lt
  have hn := setWidth5_toNat r.val hr
  unfold RV64_Arch_Model.rX_bits
  by_cases h0 : r.val = 0
  · have hz : r.val.toBitVec.setWidth 5 = 0 := by rw [h0]; rfl
    have hr0 : r = 0 := (Reg.eq_iff r 0).mpr h0
    rw [hz, hr0, hx0]; rfl
  · have hn0 := Reg.val_ne_zero r h0
    have hz : r.val.toBitVec.setWidth 5 ≠ 0 := fun e => hn0 (by rw [← hn, e]; rfl)
    simp only [hz, ↓reduceIte, ha, viewX, regFin_toNat, hn, hn0, rget_eq]

/-- **`RV64_Arch_Model`'s register write on the view is `rset`.** -/
theorem wX_bits_view (a : RV64_Arch_Model.Machine) (x : Regs) (ha : a.x = viewX x) (r : Reg) (v : UInt64) :
    RV64_Arch_Model.wX_bits a (r.val.toBitVec.setWidth 5) v.toBitVec = { a with x := viewX (rset x r v) } := by
  have hr := r.lt
  have hn := setWidth5_toNat r.val hr
  unfold RV64_Arch_Model.wX_bits
  rw [viewX_rset]
  by_cases h0 : r.val = 0
  · have hz : r.val.toBitVec.setWidth 5 = 0 := by rw [h0]; rfl
    rw [ite_eq_left hz]
    have e : (fun i : Fin 32 => if i.val = r.val.toNat ∧ r.val ≠ 0 then v.toBitVec else viewX x i) = a.x := by
      funext i; rw [ite_eq_right (fun h => h.2 h0), ha]
    rw [e]
  · have hn0 := Reg.val_ne_zero r h0
    have hz : r.val.toBitVec.setWidth 5 ≠ 0 := fun e => hn0 (by rw [← hn, e]; rfl)
    rw [ite_eq_right hz]
    have e : (fun j : Fin 32 => if j = RV64_Arch_Model.regFin (r.val.toBitVec.setWidth 5) then v.toBitVec else a.x j) =
        (fun i : Fin 32 => if i.val = r.val.toNat ∧ r.val ≠ 0 then v.toBitVec else viewX x i) := by
      funext j
      by_cases hj : j.val = r.val.toNat
      · have hj' : j = RV64_Arch_Model.regFin (r.val.toBitVec.setWidth 5) := Fin.ext (by rw [regFin_toNat, hn]; exact hj)
        rw [ite_eq_left hj', ite_eq_left ⟨hj, h0⟩]
      · have hj' : j ≠ RV64_Arch_Model.regFin (r.val.toBitVec.setWidth 5) := fun e => hj (by rw [e, regFin_toNat, hn])
        rw [ite_eq_right hj', ite_eq_right (fun h => hj h.1), ha]
    rw [e]

end LIFTRV64Sail.Fast_Arch_Proof
