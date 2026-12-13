/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# C_pico's access and retirement wires are the `pico` profile's (LIFT milestone M3c)

`wiresOK : ∀ s rv, WiresOK s rv`: C_pico's access wires (`mAddr`, `mRmask`, `mWmask`, `mWdata`) and
retirement wires (`rdR`, `valR`, `trap`, `pcN`) are `PicoCommit.sem`'s access and retirement of the
state's instruction word, on every state. The proof follows the profile's decoder (`decode`), a case
per `if` (`ite_cases`), as pico_proofs' `Pico.agreeI` does for SL; in each case the control nodes are
unfolded, the datapath wires rewritten by `Wires.lean`, `Imm.lean` and `Datapath.lean`, and the
remaining Boolean and bit-vector facts closed by `simp`; the decoder's funct3 cases that the case
split leaves open (a branch with funct3 2 or 3, which is illegal) by a split over the eight funct3
values (`bv3_cases`). Kernel-only (`bv_omega` is `omega` on bit vectors).
-/
import LIFTRVSail.Pico_Commit_Cert.Datapath
import LIFTRVSail.Pico_Commit_Cert.Out
import Mathlib.Tactic.IntervalCases
set_option maxRecDepth 100000
set_option maxHeartbeats 4000000
set_option linter.unusedSimpArgs false
namespace LIFTRVSail.PicoCP
open LIFT LIFT.Commit LIFT.CertBV OpSpec LIFTRVSail.Pico LIFTRVSail.PicoCommit

theorem one_and1 (x : BitVec 1) : 1#1 &&& x = x := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi; have : i = 0 := by omega
  subst this; simp
theorem and_one1 (x : BitVec 1) : x &&& 1#1 = x := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi; have : i = 0 := by omega
  subst this; simp
theorem ofBool_eq_zero (b : Bool) : (BitVec.ofBool b = 0#1) = (b = false) := by cases b <;> decide
theorem ofBool_eq_one (b : Bool) : (BitVec.ofBool b = 1#1) = (b = true) := by cases b <;> decide
theorem ofBool_inj (a b : Bool) : (BitVec.ofBool a = BitVec.ofBool b) = (a = b) := by cases a <;> cases b <;> decide

theorem bv3_cases (b : BitVec 3) : b = 0#3 ∨ b = 1#3 ∨ b = 2#3 ∨ b = 3#3 ∨ b = 4#3 ∨ b = 5#3 ∨ b = 6#3 ∨ b = 7#3 := by
  have h := b.isLt
  have : b.toNat = 0 ∨ b.toNat = 1 ∨ b.toNat = 2 ∨ b.toNat = 3 ∨ b.toNat = 4 ∨ b.toNat = 5 ∨ b.toNat = 6 ∨
    b.toNat = 7 := by simp at h; omega
  rcases this with h0 | h0 | h0 | h0 | h0 | h0 | h0 | h0
  · exact Or.inl (BitVec.eq_of_toNat_eq h0)
  · exact Or.inr (Or.inl (BitVec.eq_of_toNat_eq h0))
  · exact Or.inr (Or.inr (Or.inl (BitVec.eq_of_toNat_eq h0)))
  · exact Or.inr (Or.inr (Or.inr (Or.inl (BitVec.eq_of_toNat_eq h0))))
  · exact Or.inr (Or.inr (Or.inr (Or.inr (Or.inl (BitVec.eq_of_toNat_eq h0)))))
  · exact Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inl (BitVec.eq_of_toNat_eq h0))))))
  · exact Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inl (BitVec.eq_of_toNat_eq h0)))))))
  · exact Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (Or.inr (BitVec.eq_of_toNat_eq h0)))))))

/-- What C_pico's wires give for the word of `s` when `decode` gives `i`. -/
def AgreeW (s : St ArchSt 32 32) (rv : BitVec 32) (i : Instr) : Prop :=
  v487 s rv = (accOf (effect i s.a.pc s.a.x)).addr ∧ v488 s rv = (accOf (effect i s.a.pc s.a.x)).rmask
  ∧ v489 s rv = (accOf (effect i s.a.pc s.a.x)).wmask ∧ v490 s rv = (accOf (effect i s.a.pc s.a.x)).wdata
  ∧ v501 s rv = (retOf s.a.pc (effect i s.a.pc s.a.x) s.ld).rd
  ∧ v509 s rv = (retOf s.a.pc (effect i s.a.pc s.a.x) s.ld).value
  ∧ v497 s rv = BitVec.ofBool (retOf s.a.pc (effect i s.a.pc s.a.x) s.ld).trap
  ∧ v514 s rv = (retOf s.a.pc (effect i s.a.pc s.a.x) s.ld).pcNext

open Lean Elab Tactic Meta in
elab "ite_cases" : tactic => do
  let tgt ← instantiateMVars (← getMainTarget)
  if tgt.isAppOfArity ``ite 5 then
    let cs ← Term.exprToSyntax (tgt.getArg! 1)
    evalTactic (← `(tactic| by_cases hc : $cs <;> first | rw [if_pos hc] | rw [if_neg hc]))
  else throwError "ite_cases: the goal is not an if"

theorem agreeW (s : St ArchSt 32 32) (rv : BitVec 32) : AgreeW s rv (decode s.insn) := by
  simp only [decode, apply_ite (AgreeW s rv)]
  repeat' ite_cases
  all_goals (
    have h1 := rs1v_eq s rv; have h2 := rs2v_eq s rv
    have h3 := immI_eq s rv; have h4 := immS_eq s rv; have h5 := immB_eq s rv; have h6 := immU_eq s rv
    have h7 := immJ_eq s rv
    have f0 := opc_eq s rv; have f1 := rd_eq s rv; have f2 := f3_eq s rv; have f3 := rs1_eq s rv
    have f4 := rs2_eq s rv; have f5 := f7_eq s rv
    simp only [rs1v, rs2v, PicoCP.immI, PicoCP.immS, PicoCP.immB, PicoCP.immU, PicoCP.immJ, opc, PicoCP.rd, PicoCP.f3,
      PicoCP.rs1, PicoCP.rs2, PicoCP.f7] at h1 h2 h3 h4 h5 h6 h7 f0 f1 f2 f3 f4 f5
    simp only [AgreeW, effect, accOf, retOf, Acc.none]
    simp (config := { maxSteps := 2000000, decide := true }) only [v140, v141, v142, v143, v150, v151, v152, v153, v154, v155, v156, v157, v158, v159, v160, v161, v162, v163, v164, v165, v166, v167, v168, v169, v170, v171, v172, v173, v174, v175, v176, v177, v178, v179, v180, v181, v182, v183, v184, v185, v186, v187, v188, v189, v190, v358, v373, v374, v375, v376, v377, v378, v379, v380, v381, v382, v383, v384, v385, v386, v387, v388, v389, v406, v407, v408, v410, v417, v418, v482, v483, v484, v485, v486, v487, v488, v489, v490, v491, v492, v493, v494, v495, v496, v497, v498, v499, v500, v501, v502, v503, v504, v505, v506, v507, v508, v509, v510, v511, v512, v513, v514, v515, v516, v517, v518, v519, v520, v521, v522, v523, v524, v525, v526, v527, v528, v529, v530, v531, v532, v533, v534, v535, v536, v537, v538, v539, v540, v541, v542, v543, v544, v545, v546, v547, v548, v549, v550, v551, v552, v553, v554, v555, v556, v557, v558, v559, v560, v561, v562, v563, v564, v565, v566, v567, v568, v569, v570, v571, v572, v573, v574, v575, v576, v577, v578, v579, v580, v581, v582, v583, v584, v585, v586, v587, v588, v589, v590, v591, v592, v593, v594, v595, v596, v597, v598, v599, v600, v601, v602, v603, v604, v605, v606, v607, v608, v609, v610, v611, v612, v613, v614, v615, v616, v617, v618, v619, v620, v621, v622, v623, v624, v625, v626, v627, v628, v629, v630, v631, v632, v633, v634, v635, v636, v637, v638, v639, v640, v641, v642, v643, v644, v645, v646, v647, v648, v649, v650, v651, v652, v653, v654, v655, v656, v657, v658, v659, v660,
      h1, h2, h3, h4, h5, h6, h7, f0, f1, f2, f3, f4, f5, aADD_eq, aSUB_eq, aSLL_eq, aSLT_eq, aSLTU_eq, aXOR_eq, aSRL_eq, aSRA_eq, aOR_eq, aAND_eq, taken_eq, tJALR_eq, misJAL_eq, misJALR_eq, misBR_eq, wsz_eq, mis_eq, waddr_eq, ldv_eq, strb_eq, lanes_eq,
      BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero, decide_eq_true_eq, orAll_cons, andAll_def, resizeAll_cons,
      resizeAll_nil, List.foldl_cons, List.foldl_nil, BitVec.ofBool_and_ofBool, BitVec.ofBool_or_ofBool,
      BitVec.not_ofBool, wv]
    clear h1 h2 h3 h4 h5 h6 h7 f0 f1 f2 f3 f4 f5)
  all_goals (try (simp_all (config := { maxSteps := 2000000 }) [wv, misTarget, BitVec.extractLsb, one_and1, and_one1,
    ofBool_eq_zero, ofBool_eq_one, ofBool_inj, trapRet, brT, brTaken, wdOf, bne]))
  all_goals (try (split_ifs <;> simp_all [trapRet]))
  all_goals (first
    | rfl
    | (generalize BitVec.extractLsb' 12 3 s.insn = f at *; bv_omega)
    | (rcases bv3_cases (BitVec.extractLsb' 12 3 s.insn) with hf | hf | hf | hf | hf | hf | hf | hf <;>
       simp_all))
/-- **C_pico's access and retirement wires are the profile's, on every state.** -/
theorem wiresOK (s : St ArchSt 32 32) (rv : BitVec 32) : WiresOK s rv := by
  obtain ⟨h1, h2, h3, h4, h5, h6, h7, h8⟩ := agreeW s rv
  exact ⟨h1, h2, h3, h4, h5, h6, h7, h8⟩

end LIFTRVSail.PicoCP
