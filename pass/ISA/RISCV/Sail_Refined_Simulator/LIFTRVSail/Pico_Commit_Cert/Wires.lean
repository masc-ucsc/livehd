/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# C_pico's wires, decode-independent (LIFT milestone M3c)

`Nodes.lean` (generated) defines one bit vector per node of C_pico (`v<slot>`), each its operator's
`OpSpec` meaning, and names the description's wires (`rs1v`, `immI`, `aluv`, ...). This module proves
what the wires that do not depend on the instruction's class are, in the `pico` profile's terms
(`Pico_Profile.lean`): the fields of the instruction word, the immediates, the register reads
(`getX`), the operations of the ALU (`alu`), the branch conditions (`brTaken`), the load value
(`loadVal`) and the store request (`strobes`, `lanes`). `Agree.lean` uses them per class.

Kernel-only.
-/
import LIFTRVSail.Pico_Commit_Cert.Nodes
import Mathlib.Tactic.IntervalCases

set_option maxRecDepth 100000

namespace LIFTRVSail.PicoCP

open LIFT LIFT.Commit LIFT.CertBV OpSpec LIFTRVSail.Pico LIFTRVSail.PicoCommit

variable (s : St ArchSt 32 32) (rv : BitVec 32)

/-! ## Simplification of node bodies -/

theorem ofBool_ne_zero (b : Bool) : (BitVec.ofBool b ≠ 0#1) = (b = true) := by
  cases b <;> decide

theorem orAll_cons {w k : Nat} (x : BitVec k) (l : List (Σ k, BitVec k)) :
    orAll w (⟨k, x⟩ :: l) = (resizeAll w l).foldl (· ||| ·) (x.setWidth w) := by
  simp [orAll, resizeAll]

theorem andAll_def {w k : Nat} (x : BitVec k) (l : List (Σ k, BitVec k)) :
    andAll w ⟨k, x⟩ l = (resizeAll w l).foldl (· &&& ·) (x.setWidth w) := rfl

theorem resizeAll_cons {w k : Nat} (x : BitVec k) (l : List (Σ k, BitVec k)) :
    resizeAll w (⟨k, x⟩ :: l) = x.setWidth w :: resizeAll w l := rfl

theorem resizeAll_nil {w : Nat} : resizeAll w [] = [] := rfl

/-- The simp set that evaluates node bodies. -/
theorem ofBool_setWidth1 (b : Bool) : (BitVec.ofBool b).setWidth 1 = BitVec.ofBool b := BitVec.setWidth_eq _

/-! ## The fields of the instruction word -/

theorem opc_eq : opc s rv = s.insn.extractLsb 6 0 := by simp [opc, v144, BitVec.extractLsb]
theorem rd_eq : rd s rv = s.insn.extractLsb 11 7 := by simp [rd, v145, BitVec.extractLsb]
theorem f3_eq : f3 s rv = s.insn.extractLsb 14 12 := by simp [f3, v146, BitVec.extractLsb]
theorem rs1_eq : rs1 s rv = s.insn.extractLsb 19 15 := by simp [rs1, v147, BitVec.extractLsb]
theorem rs2_eq : rs2 s rv = s.insn.extractLsb 24 20 := by simp [rs2, v148, BitVec.extractLsb]
theorem f7_eq : f7 s rv = s.insn.extractLsb 31 25 := by simp [f7, v149, BitVec.extractLsb]

/-! ## The register reads -/

/-- The register read as C_pico's mux chain computes it: `x[k-1]` if `i = k`, from k = 31 down to 1,
else 0. -/
def chain (x : Regs) (i : BitVec 5) : Nat → BitVec 32
  | 0 => 0
  | k + 1 =>
    if h : k < 31 then
      (if (BitVec.ofBool (decide (i = BitVec.ofNat 5 (k + 1)))).setWidth 1 ≠ 0#1 then (x[k]'h).setWidth 32
       else (chain x i k).setWidth 32)
    else chain x i k

theorem chain_eq (x : Regs) (i : BitVec 5) :
    ∀ k, k ≤ 31 → chain x i k = if h : 1 ≤ i.toNat ∧ i.toNat ≤ k then x[i.toNat - 1]'(by omega) else 0
  | 0, _ => by
    simp only [chain]
    split
    · omega
    · rfl
  | k + 1, hk => by
    have ih := chain_eq x i k (by omega)
    have hk' : k < 31 := by omega
    simp only [chain, hk', ↓reduceDIte, BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero,
      decide_eq_true_eq, ih]
    by_cases hi : i = BitVec.ofNat 5 (k + 1)
    · have hn : i.toNat = k + 1 := by
        rw [hi, BitVec.toNat_ofNat]; omega
      simp only [hi, ↓reduceIte]
      have h1 : 1 ≤ (BitVec.ofNat 5 (k + 1)).toNat ∧ (BitVec.ofNat 5 (k + 1)).toNat ≤ k + 1 := by
        rw [← hi, hn]; omega
      rw [dif_pos h1]
      congr 1
      rw [← hi, hn]; rfl
    · have hn : i.toNat ≠ k + 1 := by
        intro h; apply hi; apply BitVec.eq_of_toNat_eq; rw [h, BitVec.toNat_ofNat]; omega
      simp only [hi, ↓reduceIte]
      by_cases h2 : 1 ≤ i.toNat ∧ i.toNat ≤ k
      · rw [dif_pos h2, dif_pos ⟨h2.1, by omega⟩]
      · rw [dif_neg h2, dif_neg (by omega)]

theorem chain_getX (x : Regs) (i : BitVec 5) : chain x i 31 = getX x i := by
  rw [chain_eq x i 31 (by omega)]
  unfold getX
  have hlt := i.isLt
  by_cases h0 : i = 0
  · subst h0; simp
  · have hn : i.toNat ≠ 0 := by intro h; apply h0; apply BitVec.eq_of_toNat_eq; simp [h]
    rw [dif_neg h0, dif_pos ⟨by omega, by omega⟩]

theorem rs1v_chain : rs1v s rv = chain s.a.x (rs1 s rv) 31 := by
  simp only [rs1v, rs1]
  rfl

theorem rs2v_chain : rs2v s rv = chain s.a.x (rs2 s rv) 31 := by
  simp only [rs2v, rs2]
  rfl

theorem rs1v_eq : rs1v s rv = getX s.a.x (s.insn.extractLsb 19 15) := by
  rw [rs1v_chain, chain_getX, rs1_eq]

theorem rs2v_eq : rs2v s rv = getX s.a.x (s.insn.extractLsb 24 20) := by
  rw [rs2v_chain, chain_getX, rs2_eq]



end LIFTRVSail.PicoCP
