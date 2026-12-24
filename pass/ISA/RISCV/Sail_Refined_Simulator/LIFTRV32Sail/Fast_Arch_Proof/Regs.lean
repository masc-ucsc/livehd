/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: registers

`rget` reads `RV32_Arch_Model`'s register (`rX_bits_view`), and `rset` writes it (`wX_bits_view`), under the
invariant (entry 0 is zero; entry 32 keeps `RV32_Arch_Model`'s stored x0). The register file's size (33) is in
its type (`Regs`) and a register number's bound (32) in its (`Reg`), so neither is a hypothesis here.
-/
import LIFTRV32Sail.Fast_Arch_Proof.Slow
import LIFTRV32Sail.Fast_Arch_Proof.Bits
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine LIFTRV

theorem rget_eq (x : Regs) (r : Reg) :
    rget x r = x.toArray[r.val.toNat]'(by rw [x.size_toArray]; have := r.lt; omega) := by
  simp only [rget, Vector.uget, Array.uget, UInt32.toNat_toUSize]

theorem regFin_toNat (r5 : BitVec 5) : (RV32_Arch_Model.regFin r5).val = r5.toNat := rfl

theorem setWidth5_toNat (r : UInt32) (hr : r.toNat < 32) : (r.toBitVec.setWidth 5).toNat = r.toNat := by
  rw [BitVec.toNat_setWidth, UInt32.toNat_toBitVec]; exact Nat.mod_eq_of_lt hr

/-- `RV32_Arch_Model`'s register read on the view is `rget`. -/
theorem rX_bits_view (a : RV32_Arch_Model.Machine) (x : Regs) (hx2 : x.toArray[0]? = some 0)
    (ha : a.x = viewX x) (r : Reg) :
    RV32_Arch_Model.rX_bits a (r.val.toBitVec.setWidth 5) = (rget x r).toBitVec := by
  have hr := r.lt
  have hx1 := x.size_toArray
  unfold RV32_Arch_Model.rX_bits State.readX
  rw [rget_eq x r, ha]
  have hn := setWidth5_toNat r.val hr
  by_cases h0 : r.val.toNat = 0
  · have : RV32_Arch_Model.regFin (r.val.toBitVec.setWidth 5) = 0 := Fin.ext (by rw [regFin_toNat, hn, h0]; rfl)
    simp only [this, ↓reduceIte]
    have h00 : x.toArray[0] = 0 := by
      have := hx2; rw [Array.getElem?_eq_getElem (by omega)] at this; exact Option.some.inj this
    simp only [h0, h00]; rfl
  · have : RV32_Arch_Model.regFin (r.val.toBitVec.setWidth 5) ≠ 0 := fun e => h0 (by
      have := congrArg Fin.val e; rw [regFin_toNat, hn] at this; exact this)
    simp only [this, ↓reduceIte]
    unfold viewX
    have hv : (RV32_Arch_Model.regFin (r.val.toBitVec.setWidth 5)).val = r.val.toNat := by rw [regFin_toNat, hn]
    simp only [hv, h0, ↓reduceIte, Array.getElem?_eq_getElem (show r.val.toNat < x.toArray.size by omega),
      Option.getD_some]

/-- `rset` as an array write. -/
theorem rset_toArray (x : Regs) (r : Reg) (v : UInt32) :
    (rset x r v).toArray =
      if r.val = 0 then x.toArray else x.toArray.set r.val.toNat v (by rw [x.size_toArray]; have := r.lt; omega) := by
  unfold rset
  by_cases h0 : r.val = 0
  · simp [h0]
  · simp only [h0, beq_iff_eq, ↓reduceIte, Array.uset_eq_set, UInt32.toNat_toUSize]

/-- `rset` as a write of the register file (`Vector.set`). -/
theorem rset_eq (x : Regs) (r : Reg) (v : UInt32) :
    rset x r v = if r.val = 0 then x else x.set r.val.toNat v (by have := r.lt; omega) := by
  apply Vector.toArray_inj.mp
  by_cases h0 : r.val = 0 <;> simp [rset_toArray, h0]

theorem rset_size (x : Regs) (r : Reg) (v : UInt32) : (rset x r v).size = 33 := rfl

theorem rset_zero (x : Regs) (hx2 : x.toArray[0]? = some 0) (r : Reg) (v : UInt32) :
    (rset x r v).toArray[0]? = some 0 := by
  rw [rset_toArray x r v]; split
  · exact hx2
  · rename_i h0
    have : r.val.toNat ≠ 0 := fun e => h0 (UInt32.toNat_inj.mp (by rw [e]; rfl))
    rw [Array.getElem?_set_ne _ this]; exact hx2

/-- `RV32_Arch_Model`'s register write on the view is `rset`. -/
theorem wX_bits_view (a : RV32_Arch_Model.Machine) (x : Regs) (ha : a.x = viewX x) (r : Reg) (v : UInt32) :
    RV32_Arch_Model.wX_bits a (r.val.toBitVec.setWidth 5) v.toBitVec = { a with x := viewX (rset x r v) } := by
  have hr := r.lt
  have hx1 := x.size_toArray
  have hn := setWidth5_toNat r.val hr
  have hvx : viewX (rset x r v) = fun i => if i.val = 0 then ((rset x r v).toArray[32]?.getD 0).toBitVec
      else ((rset x r v).toArray[i.val]?.getD 0).toBitVec := rfl
  rw [hvx, rset_toArray x r v]
  obtain ⟨⟨pc, xa, csr, priv⟩, nextPC, minc, htif, mem⟩ := a
  simp only at ha
  subst ha
  unfold RV32_Arch_Model.wX_bits State.writeX
  by_cases h0 : r.val = 0
  · have : RV32_Arch_Model.regFin (r.val.toBitVec.setWidth 5) = 0 := by rw [h0]; rfl
    simp only [this, ↓reduceIte, h0]
    rfl
  · have hn0 : r.val.toNat ≠ 0 := fun e => h0 (UInt32.toNat_inj.mp (by rw [e]; rfl))
    have : RV32_Arch_Model.regFin (r.val.toBitVec.setWidth 5) ≠ 0 := fun e => hn0 (by
      have := congrArg Fin.val e; rw [regFin_toNat, hn] at this; exact this)
    simp only [this, ↓reduceIte, h0, RV32_Arch_Model.Machine.mk.injEq, State.mk.injEq, and_true, true_and]
    funext j
    unfold viewX
    by_cases hj0 : j.val = 0
    · have hjr : j ≠ RV32_Arch_Model.regFin (r.val.toBitVec.setWidth 5) := fun e => hn0 (by
        rw [← hn, ← regFin_toNat, ← e]; exact hj0)
      simp only [hjr, ↓reduceIte, hj0]
      rw [Array.getElem?_set_ne _ (by omega)]
    · by_cases hjr : j = RV32_Arch_Model.regFin (r.val.toBitVec.setWidth 5)
      · have hv : j.val = r.val.toNat := by rw [hjr, regFin_toNat, hn]
        simp only [hjr, ↓reduceIte]
        rw [← hjr, hv, Array.getElem?_set_self (by omega)]; simp [hn0]
      · have hv : j.val ≠ r.val.toNat := fun e => hjr (Fin.ext (by rw [regFin_toNat, hn]; exact e))
        simp only [hjr, ↓reduceIte, hj0]
        rw [Array.getElem?_set_ne _ (Ne.symm hv)]

end LIFTRV32Sail.Fast_Arch_Proof
