/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: registers

`rget` reads `Arch_Model`'s register (`rX_bits_view`), and `rset` writes it (`wX_bits_view`), under the
invariant (entry 0 is zero; entry 32 keeps `Arch_Model`'s stored x0).
-/
import LIFTRVSail.Fast_Arch_Proof.Slow
import LIFTRVSail.Fast_Arch_Proof.Bits
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV

theorem rget_eq (x : Array UInt32) (hx : x.size = 33) (r : UInt32) (hr : r.toNat < 32) :
    rget x r = x[r.toNat]'(by omega) := by
  unfold rget
  have : r.toUSize < x.usize := by
    rw [lt_usize_iff _ _ (by rw [hx]; decide), UInt32.toNat_toUSize]; omega
  rw [dite_eq_left_of_eq_true (eq_true this)]
  simp only [Array.uget, UInt32.toNat_toUSize]

theorem regFin_toNat (r5 : BitVec 5) : (Arch_Model.regFin r5).val = r5.toNat := rfl

theorem setWidth5_toNat (r : UInt32) (hr : r.toNat < 32) : (r.toBitVec.setWidth 5).toNat = r.toNat := by
  rw [BitVec.toNat_setWidth, UInt32.toNat_toBitVec]; exact Nat.mod_eq_of_lt hr

/-- `Arch_Model`'s register read on the view is `rget`. -/
theorem rX_bits_view (a : Arch_Model.Machine) (x : Array UInt32) (hx1 : x.size = 33) (hx2 : x[0]? = some 0)
    (ha : a.x = viewX x) (r : UInt32) (hr : r.toNat < 32) :
    Arch_Model.rX_bits a (r.toBitVec.setWidth 5) = (rget x r).toBitVec := by
  unfold Arch_Model.rX_bits State.readX
  rw [rget_eq x hx1 r hr, ha]
  have hn := setWidth5_toNat r hr
  by_cases h0 : r.toNat = 0
  · have : Arch_Model.regFin (r.toBitVec.setWidth 5) = 0 := Fin.ext (by rw [regFin_toNat, hn, h0]; rfl)
    simp only [this, ↓reduceIte]
    have h00 : x[0] = 0 := by
      have := hx2; rw [Array.getElem?_eq_getElem (by omega)] at this; exact Option.some.inj this
    simp only [h0, h00]; rfl
  · have : Arch_Model.regFin (r.toBitVec.setWidth 5) ≠ 0 := fun e => h0 (by
      have := congrArg Fin.val e; rw [regFin_toNat, hn] at this; exact this)
    simp only [this, ↓reduceIte]
    unfold viewX
    have hv : (Arch_Model.regFin (r.toBitVec.setWidth 5)).val = r.toNat := by rw [regFin_toNat, hn]
    simp only [hv, h0, ↓reduceIte, Array.getElem?_eq_getElem (show r.toNat < x.size by omega), Option.getD_some]


theorem rset_eq (x : Array UInt32) (hx : x.size = 33) (r v : UInt32) (hr : r.toNat < 32) :
    rset x r v = if r = 0 then x else x.set r.toNat v (by omega) := by
  unfold rset
  by_cases h0 : r = 0
  · simp [h0]
  · have : r.toUSize < x.usize := by
      rw [lt_usize_iff _ _ (by rw [hx]; decide), UInt32.toNat_toUSize]; omega
    simp only [h0, beq_iff_eq, ↓reduceIte, this, ↓reduceDIte, Array.uset_eq_set, UInt32.toNat_toUSize]

theorem rset_size (x : Array UInt32) (hx : x.size = 33) (r v : UInt32) (hr : r.toNat < 32) :
    (rset x r v).size = 33 := by
  rw [rset_eq x hx r v hr]; split
  · exact hx
  · rw [Array.size_set]; exact hx

theorem rset_zero (x : Array UInt32) (hx1 : x.size = 33) (hx2 : x[0]? = some 0) (r v : UInt32) (hr : r.toNat < 32) :
    (rset x r v)[0]? = some 0 := by
  rw [rset_eq x hx1 r v hr]; split
  · exact hx2
  · rename_i h0
    have : r.toNat ≠ 0 := fun e => h0 (UInt32.toNat_inj.mp (by rw [e]; rfl))
    rw [Array.getElem?_set_ne _ this]; exact hx2

/-- `Arch_Model`'s register write on the view is `rset`. -/
theorem wX_bits_view (a : Arch_Model.Machine) (x : Array UInt32) (hx1 : x.size = 33)
    (ha : a.x = viewX x) (r : UInt32) (hr : r.toNat < 32) (v : UInt32) :
    Arch_Model.wX_bits a (r.toBitVec.setWidth 5) v.toBitVec = { a with x := viewX (rset x r v) } := by
  have hn := setWidth5_toNat r hr
  rw [rset_eq x hx1 r v hr]
  obtain ⟨⟨pc, xa, csr, priv⟩, nextPC, minc, htif, mem⟩ := a
  simp only at ha
  subst ha
  unfold Arch_Model.wX_bits State.writeX
  by_cases h0 : r = 0
  · subst h0
    have : Arch_Model.regFin ((0 : UInt32).toBitVec.setWidth 5) = 0 := rfl
    simp only [this, ↓reduceIte]
  · have hn0 : r.toNat ≠ 0 := fun e => h0 (UInt32.toNat_inj.mp (by rw [e]; rfl))
    have : Arch_Model.regFin (r.toBitVec.setWidth 5) ≠ 0 := fun e => hn0 (by
      have := congrArg Fin.val e; rw [regFin_toNat, hn] at this; exact this)
    simp only [this, ↓reduceIte, h0, Arch_Model.Machine.mk.injEq, State.mk.injEq, and_true, true_and]
    funext j
    unfold viewX
    by_cases hj0 : j.val = 0
    · have hjr : j ≠ Arch_Model.regFin (r.toBitVec.setWidth 5) := fun e => hn0 (by
        rw [← hn, ← regFin_toNat, ← e]; exact hj0)
      simp only [hjr, ↓reduceIte, hj0]
      rw [Array.getElem?_set_ne _ (by omega)]
    · by_cases hjr : j = Arch_Model.regFin (r.toBitVec.setWidth 5)
      · have hv : j.val = r.toNat := by rw [hjr, regFin_toNat, hn]
        simp only [hjr, ↓reduceIte]
        rw [← hjr, hv, Array.getElem?_set_self (by omega)]; simp [hn0]
      · have hv : j.val ≠ r.toNat := fun e => hjr (Fin.ext (by rw [regFin_toNat, hn]; exact e))
        simp only [hjr, ↓reduceIte, hj0]
        rw [Array.getElem?_set_ne _ (Ne.symm hv)]

end LIFTRVSail.Fast_Arch_Proof
