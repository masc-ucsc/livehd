/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# C_pico's immediates (LIFT milestone M3c)

C_pico builds each immediate from fields of the instruction word, shifted, or-ed and sign-extended
(`pico_cp.py`). Each is the `pico` profile's immediate (`Pico_Profile.lean`: `immI`, `immS`, `immB`,
`immU`, `immJ`), bit by bit. Kernel-only.
-/
import LIFTRVSail.Pico_Commit_Cert.Wires
import Mathlib.Tactic.IntervalCases

set_option maxRecDepth 100000

namespace LIFTRVSail.PicoCP

open LIFT LIFT.Commit LIFT.CertBV OpSpec LIFTRVSail.Pico LIFTRVSail.PicoCommit

variable (s : St ArchSt 32 32) (rv : BitVec 32)

/-- Bit `i` of an n-ary OR is the OR of its operands' bits. -/
theorem orAll_getLsbD {w : Nat} (l : List (Σ k, BitVec k)) (i : Nat) :
    (orAll w l).getLsbD i = l.any (fun p => (p.2.setWidth w).getLsbD i) := by
  unfold orAll resizeAll
  suffices h : ∀ (acc : BitVec w), (List.foldl (· ||| ·) acc (l.map fun p => p.2.setWidth w)).getLsbD i
      = (acc.getLsbD i || l.any (fun p => (p.2.setWidth w).getLsbD i)) by
    rw [h]; simp
  induction l with
  | nil => intro acc; simp
  | cons p l ih => intro acc; simp [ih, Bool.or_assoc]

/-- Evaluates an immediate built by C_pico bit by bit. -/
macro "imm_bits" : tactic => `(tactic| (
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [BitVec.getLsbD_append, BitVec.getLsbD_signExtend, BitVec.getLsbD_setWidth, orAll_getLsbD,
    List.any_cons, List.any_nil, Bool.or_false, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_extractLsb',
    BitVec.getLsbD_extractLsb, BitVec.msb_eq_getLsbD_last]
  interval_cases i <;> simp))

theorem immI_eq : PicoCP.immI s rv = Pico.immI s.insn := by
  simp only [PicoCP.immI, v193, v192, Pico.immI]
  imm_bits

theorem immS_eq : PicoCP.immS s rv = Pico.immS s.insn := by
  simp only [PicoCP.immS, v200, v199, v198, v197, v196, v195, v194, Pico.immS]
  imm_bits

theorem immB_eq : PicoCP.immB s rv = Pico.immB s.insn := by
  simp only [PicoCP.immB, v214, v213, v212, v211, v210, v209, v208, v207, v206, v205, v204, v203, v202,
    v201, v191, Pico.immB]
  imm_bits

theorem immU_eq : PicoCP.immU s rv = Pico.immU s.insn := by
  simp only [PicoCP.immU, v219, v218, v217, v216, v215, Pico.immU]
  imm_bits

theorem immJ_eq : PicoCP.immJ s rv = Pico.immJ s.insn := by
  simp only [PicoCP.immJ, v233, v232, v231, v230, v229, v228, v227, v226, v225, v224, v223, v222, v221,
    v220, v191, Pico.immJ]
  imm_bits

end LIFTRVSail.PicoCP
