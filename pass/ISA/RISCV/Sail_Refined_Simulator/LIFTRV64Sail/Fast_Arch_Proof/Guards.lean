/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: interrupts

`noIrq_dispatch`: when the fast path's guard `noIrq` holds (no pending enabled interrupt, or Machine mode with
`mstatus.MIE` off), `RV64_Arch_Model` takes no interrupt: Sail's `getPendingSet` finds neither a Machine nor a Supervisor
interrupt, so `dispatchInterrupt` gives none.
-/
import LIFTRV64Sail.Fast_Arch_Proof.Fin

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV RV64_Arch_Model

theorem mie_off (v : BitVec 64) (h : (_get_Mstatus_MIE v == 0#1) = true) : (_get_Mstatus_MIE v == 1#1) = false := by
  have h0 : _get_Mstatus_MIE v = 0#1 := beq_iff_eq.mp h
  rw [h0]; decide

theorem irqOff_spec (p : Priv) (c : Bool) (h : (match p with | .machine => c | _ => false) = true) :
    p = .machine ∧ c = true := by
  cases p <;> simp_all

/-- **No interrupt is taken when `noIrq` holds.** -/
theorem noIrq_dispatch (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) :
    dispatchInterrupt (view m).1 (view m).1.priv = none := by
  rw [h.hot] at hirq
  unfold noIrq hotOf at hirq
  unfold dispatchInterrupt getPendingSet
  simp only [view]
  rcases Bool.or_eq_true_iff.mp hirq with h1 | h1
  · have e1 : m.mip.toBitVec &&& m.k.a.csr.mie = 0#64 := by
      have := congrArg UInt64.toBitVec (beq_iff_eq.mp h1)
      simpa [UInt64.toBitVec_and] using this
    have e2 : m.mip.toBitVec &&& (m.k.a.csr.mie &&& ~~~m.k.a.csr.mideleg) = 0#64 := by
      rw [← BitVec.and_assoc, e1, BitVec.zero_and]
    have e3 : m.mip.toBitVec &&& (m.k.a.csr.mie &&& m.k.a.csr.mideleg) = 0#64 := by
      rw [← BitVec.and_assoc, e1, BitVec.zero_and]
    simp [e2, e3]
  · obtain ⟨hpm, hc⟩ := irqOff_spec _ _ h1
    simp [view, hpm, mie_off _ hc]

end LIFTRV64Sail.Fast_Arch_Proof
