/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: interrupts

`noIrq_dispatch`: when `noIrq` holds, `RV32_Arch_Model` takes no interrupt (`dispatchInterrupt` gives none).
-/
import LIFTRV32Sail.Fast_Arch_Proof.Fin
import LIFTRV32Sail.Fast_Arch_Proof.Regs
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine LIFTRV RV32_Arch_Model

theorem bit3_test (c : UInt64) : (c &&& 8 == 0) = !c.toBitVec.getLsbD 3 := by
  rw [Bool.eq_iff_iff]
  simp only [beq_iff_eq, Bool.not_eq_true']
  rw [← UInt64.toBitVec_inj, UInt64.toBitVec_and]
  have e : (8 : UInt64).toBitVec = BitVec.twoPow 64 3 := by decide
  rw [e, BitVec.and_twoPow]
  cases hc : c.toBitVec.getLsbD 3
  · simp
  · simp only [↓reduceIte, Bool.true_eq_false, iff_false]
    intro h'; have := congrArg (·.getLsbD 3) h'; simp at this

theorem extract1_eq_one {w : Nat} (v : BitVec w) (b : Nat) : (v.extractLsb' b 1 == 1#1) = v.getLsbD b := by
  cases hb : v.getLsbD b
  · have := extract1_eq_zero v b
    rw [hb] at this
    have h0 : v.extractLsb' b 1 = 0#1 := by simpa using this
    rw [h0]; decide
  · have := extract1_eq_zero v b
    rw [hb] at this
    have h1 : v.extractLsb' b 1 = 1#1 := by
      have : v.extractLsb' b 1 ≠ 0#1 := by simpa using this
      revert this; generalize v.extractLsb' b 1 = y; revert y; decide
    rw [h1]; decide

/-- No interrupt is taken when `noIrq` holds. -/
theorem noIrq_dispatch (m : M) (h : noIrq m.mip m.k = true) (p : Priv) (hp : p = m.k.priv) :
    dispatchInterrupt (view m).1 p = none := by
  subst hp
  unfold dispatchInterrupt getPendingSet
  unfold noIrq at h
  have hs : ∀ x : BitVec 32, x &&& ((view m).1.csr.mie &&& 0#32) = 0#32 := by intro x; simp
  simp only [hs, bne_self_eq_false, Bool.and_false, Bool.false_eq_true, ↓reduceIte]
  simp only [view, viewCsr]
  rcases Bool.or_eq_true_iff.mp h with h1 | h1
  · have e1 : m.mip.toBitVec &&& m.k.mie.toBitVec = 0#32 := by
      have := congrArg UInt32.toBitVec (beq_iff_eq.mp h1)
      simpa [UInt32.toBitVec_and] using this
    have e2 : m.k.mie.toBitVec &&& 4294967295#32 = m.k.mie.toBitVec := by
      have : (4294967295#32 : BitVec 32) = BitVec.allOnes 32 := by decide
      rw [this, BitVec.and_allOnes]
    simp [e2, e1]
  · revert h1
    cases hk : m.k.priv
    · simp
    · simp
    · intro h1
      simp only at h1
      have : (_get_Mstatus_MIE m.k.mstatus.toBitVec == 1#1) = false := by
        unfold _get_Mstatus_MIE
        rw [bit3_test] at h1
        erw [extract1_eq_one]
        simpa using h1
      simp [this]

end LIFTRV32Sail.Fast_Arch_Proof
