/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# C_pico's outputs and next state are the commit spec's (LIFT milestone M3c)

`Agree.lean` proves that C_pico's access and retirement wires are the `pico` profile's (`WiresOK`,
from the decoder's cases). This module assembles, phase by phase, C_pico's outputs (`ok`, the tag,
the four words) and its next state from them: on every state that is not halted, they are what
`LIFT.Commit.spec PicoCommit.sem` presents and steps to. Kernel-only.
-/
import LIFTRVSail.Pico_Commit_Cert.Wires
import LIFTRVSail.Pico_Commit_Cert.Step

set_option maxRecDepth 100000
set_option maxHeartbeats 4000000

namespace LIFTRVSail.PicoCP

open LIFT LIFT.Commit LIFT.CertBV OpSpec LIFTRVSail.Pico LIFTRVSail.PicoCommit

/-- **C_pico's access and retirement wires are the profile's** (`sem.acc`, `sem.ret` of the state's
architectural state, word and load data). `Agree.lean` proves it for every state (`wiresOK`). -/
structure WiresOK (s : St ArchSt 32 32) (rv : BitVec 32) : Prop where
  addr   : v487 s rv = (sem.acc s.a s.insn).addr
  rmask  : v488 s rv = (sem.acc s.a s.insn).rmask
  wmask  : v489 s rv = (sem.acc s.a s.insn).wmask
  wdata  : v490 s rv = (sem.acc s.a s.insn).wdata
  rd     : v501 s rv = (sem.ret s.a s.insn s.ld).rd
  value  : v509 s rv = (sem.ret s.a s.insn s.ld).value
  trap   : v497 s rv = BitVec.ofBool (sem.ret s.a s.insn s.ld).trap
  pcNext : v514 s rv = (sem.ret s.a s.insn s.ld).pcNext

/-- A register write as C_pico's next flops see it: `x[k]` takes `v` exactly when `rd` is `k + 1`. -/
theorem setX_get (x : Regs) (rd : BitVec 5) (v : BitVec 32) (k : Nat) (hk : k < 31) :
    (setX x rd v)[k] = if rd = BitVec.ofNat 5 (k + 1) then v else x[k] := by
  unfold setX
  by_cases h0 : rd = 0
  · subst h0
    have : (0#5 : BitVec 5) ≠ BitVec.ofNat 5 (k + 1) := by
      intro h; have := congrArg BitVec.toNat h; simp at this; omega
    simp [this]
  · rw [dif_neg h0]
    by_cases hk' : rd = BitVec.ofNat 5 (k + 1)
    · subst hk'
      simp only [↓reduceIte, Vector.getElem_set]
      rw [if_pos (by simp; omega)]
    · rw [if_neg hk']
      have hne : rd.toNat - 1 ≠ k := by
        intro h; apply hk'; apply BitVec.eq_of_toNat_eq; simp
        have := rd.isLt
        have : rd.toNat ≠ 0 := by intro h'; apply h0; apply BitVec.eq_of_toNat_eq; simp [h']
        omega
      simp [Vector.getElem_set, hne]

theorem phCode_cases (p : Phase) : phCode p = 0#2 ∧ p = .fetch ∨ phCode p = 1#2 ∧ p = .mem ∨
    phCode p = 2#2 ∧ p = .wb ∨ phCode p = 3#2 ∧ p = .halt := by
  cases p <;> simp [phCode]

/-- `ok`: allowed exactly when the spec is not halted. -/
theorem out_ok (s : St ArchSt 32 32) (rv : BitVec 32) : v515 s rv = BitVec.ofBool (s.ph != .halt) := by
  simp only [v515, v143, BitVec.setWidth_eq, ofBool_setWidth1, BitVec.not_ofBool]
  cases s.ph <;> rfl

/-- The four words, on a state that is not halted: `Obs.ints`'s words of what the spec presents. -/
theorem out_words (s : St ArchSt 32 32) (rv : BitVec 32) (hw : WiresOK s rv) :
    (s.ph = .fetch → v518 s rv = s.a.pc ∧ v521 s rv = 0 ∧ v525 s rv = 0 ∧ v527 s rv = 0) ∧
    (s.ph = .mem → v518 s rv = (sem.acc s.a s.insn).addr ∧ v521 s rv = (sem.acc s.a s.insn).rmask.setWidth 32 ∧
      v525 s rv = (sem.acc s.a s.insn).wmask.setWidth 32 ∧ v527 s rv = (sem.acc s.a s.insn).wdata) ∧
    (s.ph = .wb → v518 s rv = (sem.ret s.a s.insn s.ld).rd.setWidth 32 ∧ v521 s rv = (sem.ret s.a s.insn s.ld).value ∧
      v525 s rv = (BitVec.ofBool (sem.ret s.a s.insn s.ld).trap).setWidth 32 ∧
      v527 s rv = (sem.ret s.a s.insn s.ld).pcNext) := by
  refine ⟨fun h => ?_, fun h => ?_, fun h => ?_⟩ <;>
  simp only [v518, v517, v516, v521, v520, v519, v525, v524, v523, v522, v527, v526, v140, v141, v142,
    h, phCode, BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero, decide_eq_true_eq, orAll_cons,
    resizeAll_nil, List.foldl_nil, ← hw.addr, ← hw.rmask, ← hw.wmask, ← hw.wdata, ← hw.rd, ← hw.value,
    ← hw.trap, ← hw.pcNext] <;> simp

theorem sem_next (a : ArchSt) (w d : BitVec 32) :
    sem.next a w d = ⟨(sem.ret a w d).pcNext, setX a.x (sem.ret a w d).rd (sem.ret a w d).value⟩ := rfl

/-- A trap retires nothing: no register, no value, the next pc 0. -/
theorem ret_trap (a : ArchSt) (w d : BitVec 32) (h : (sem.ret a w d).trap = true) :
    (sem.ret a w d).rd = 0 ∧ (sem.ret a w d).value = 0 ∧ (sem.ret a w d).pcNext = 0 := by
  simp only [sem] at h ⊢
  generalize effect (decode w) a.pc a.x = e at h ⊢
  cases e with
  | next rd v => simp [retOf] at h
  | jump rd v t => by_cases ht : misTarget t <;> simp_all [retOf, trapRet]
  | branch tk t => cases tk <;> by_cases ht : misTarget t <;> simp_all [retOf, trapRet]
  | load wd u rd a => by_cases ht : misaligned wd a <;> simp_all [retOf, trapRet]
  | store wd a v => by_cases ht : misaligned wd a <;> simp_all [retOf, trapRet]
  | illegal => simp [retOf, trapRet]

/-- **C_pico's next flops are the commit spec's next state**, on a state that is not halted. -/
theorem next_fields (s : St ArchSt 32 32) (rv : BitVec 32) (hw : WiresOK s rv) (h : s.ph ≠ .halt) :
    v531 s rv = phCode ((PicoCommit.spec).δ s () rv).ph ∧ v532 s rv = ((PicoCommit.spec).δ s () rv).a.pc ∧
    v534 s rv = ((PicoCommit.spec).δ s () rv).insn ∧ v536 s rv = ((PicoCommit.spec).δ s () rv).ld ∧
    v540 s rv = ((PicoCommit.spec).δ s () rv).a.x[0] ∧
    v544 s rv = ((PicoCommit.spec).δ s () rv).a.x[1] ∧
    v548 s rv = ((PicoCommit.spec).δ s () rv).a.x[2] ∧
    v552 s rv = ((PicoCommit.spec).δ s () rv).a.x[3] ∧
    v556 s rv = ((PicoCommit.spec).δ s () rv).a.x[4] ∧
    v560 s rv = ((PicoCommit.spec).δ s () rv).a.x[5] ∧
    v564 s rv = ((PicoCommit.spec).δ s () rv).a.x[6] ∧
    v568 s rv = ((PicoCommit.spec).δ s () rv).a.x[7] ∧
    v572 s rv = ((PicoCommit.spec).δ s () rv).a.x[8] ∧
    v576 s rv = ((PicoCommit.spec).δ s () rv).a.x[9] ∧
    v580 s rv = ((PicoCommit.spec).δ s () rv).a.x[10] ∧
    v584 s rv = ((PicoCommit.spec).δ s () rv).a.x[11] ∧
    v588 s rv = ((PicoCommit.spec).δ s () rv).a.x[12] ∧
    v592 s rv = ((PicoCommit.spec).δ s () rv).a.x[13] ∧
    v596 s rv = ((PicoCommit.spec).δ s () rv).a.x[14] ∧
    v600 s rv = ((PicoCommit.spec).δ s () rv).a.x[15] ∧
    v604 s rv = ((PicoCommit.spec).δ s () rv).a.x[16] ∧
    v608 s rv = ((PicoCommit.spec).δ s () rv).a.x[17] ∧
    v612 s rv = ((PicoCommit.spec).δ s () rv).a.x[18] ∧
    v616 s rv = ((PicoCommit.spec).δ s () rv).a.x[19] ∧
    v620 s rv = ((PicoCommit.spec).δ s () rv).a.x[20] ∧
    v624 s rv = ((PicoCommit.spec).δ s () rv).a.x[21] ∧
    v628 s rv = ((PicoCommit.spec).δ s () rv).a.x[22] ∧
    v632 s rv = ((PicoCommit.spec).δ s () rv).a.x[23] ∧
    v636 s rv = ((PicoCommit.spec).δ s () rv).a.x[24] ∧
    v640 s rv = ((PicoCommit.spec).δ s () rv).a.x[25] ∧
    v644 s rv = ((PicoCommit.spec).δ s () rv).a.x[26] ∧
    v648 s rv = ((PicoCommit.spec).δ s () rv).a.x[27] ∧
    v652 s rv = ((PicoCommit.spec).δ s () rv).a.x[28] ∧
    v656 s rv = ((PicoCommit.spec).δ s () rv).a.x[29] ∧
    v660 s rv = ((PicoCommit.spec).δ s () rv).a.x[30] := by
  have ht := ret_trap s.a s.insn s.ld
  cases hp : s.ph with
  | halt => exact absurd hp h
  | fetch =>
    simp only [v531, v530, v529, v528, v532, v534, v533, v536, v535, v537, v538, v539, v540, v541, v542, v543, v544, v545, v546, v547, v548, v549, v550, v551, v552, v553, v554, v555, v556, v557, v558, v559, v560, v561, v562, v563, v564, v565, v566, v567, v568, v569, v570, v571, v572, v573, v574, v575, v576, v577, v578, v579, v580, v581, v582, v583, v584, v585, v586, v587, v588, v589, v590, v591, v592, v593, v594, v595, v596, v597, v598, v599, v600, v601, v602, v603, v604, v605, v606, v607, v608, v609, v610, v611, v612, v613, v614, v615, v616, v617, v618, v619, v620, v621, v622, v623, v624, v625, v626, v627, v628, v629, v630, v631, v632, v633, v634, v635, v636, v637, v638, v639, v640, v641, v642, v643, v644, v645, v646, v647, v648, v649, v650, v651, v652, v653, v654, v655, v656, v657, v658, v659, v660, v140, v141, v142, hp, phCode,
      PicoCommit.spec, LIFT.Commit.spec, BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero, decide_eq_true_eq]
    simp
  | mem =>
    simp only [v531, v530, v529, v528, v532, v534, v533, v536, v535, v537, v538, v539, v540, v541, v542, v543, v544, v545, v546, v547, v548, v549, v550, v551, v552, v553, v554, v555, v556, v557, v558, v559, v560, v561, v562, v563, v564, v565, v566, v567, v568, v569, v570, v571, v572, v573, v574, v575, v576, v577, v578, v579, v580, v581, v582, v583, v584, v585, v586, v587, v588, v589, v590, v591, v592, v593, v594, v595, v596, v597, v598, v599, v600, v601, v602, v603, v604, v605, v606, v607, v608, v609, v610, v611, v612, v613, v614, v615, v616, v617, v618, v619, v620, v621, v622, v623, v624, v625, v626, v627, v628, v629, v630, v631, v632, v633, v634, v635, v636, v637, v638, v639, v640, v641, v642, v643, v644, v645, v646, v647, v648, v649, v650, v651, v652, v653, v654, v655, v656, v657, v658, v659, v660, v140, v141, v142, hp, phCode,
      PicoCommit.spec, LIFT.Commit.spec, BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero, decide_eq_true_eq]
    simp
  | wb =>
    simp only [v531, v530, v529, v528, v532, v534, v533, v536, v535, v537, v538, v539, v540, v541, v542, v543, v544, v545, v546, v547, v548, v549, v550, v551, v552, v553, v554, v555, v556, v557, v558, v559, v560, v561, v562, v563, v564, v565, v566, v567, v568, v569, v570, v571, v572, v573, v574, v575, v576, v577, v578, v579, v580, v581, v582, v583, v584, v585, v586, v587, v588, v589, v590, v591, v592, v593, v594, v595, v596, v597, v598, v599, v600, v601, v602, v603, v604, v605, v606, v607, v608, v609, v610, v611, v612, v613, v614, v615, v616, v617, v618, v619, v620, v621, v622, v623, v624, v625, v626, v627, v628, v629, v630, v631, v632, v633, v634, v635, v636, v637, v638, v639, v640, v641, v642, v643, v644, v645, v646, v647, v648, v649, v650, v651, v652, v653, v654, v655, v656, v657, v658, v659, v660, v140, v141, v142, hp, phCode,
      PicoCommit.spec, LIFT.Commit.spec, Sem.after, sem_next, BitVec.setWidth_eq, ofBool_setWidth1, ofBool_ne_zero,
      decide_eq_true_eq, hw.trap, hw.pcNext, hw.rd, hw.value]
    by_cases htr : (sem.ret s.a s.insn s.ld).trap = true
    · obtain ⟨h1, h2, h3⟩ := ht htr
      simp only [htr, h3, ↓reduceIte]
      simp [Sem.halted, sem]
    · simp only [htr, Bool.false_eq_true, ↓reduceIte]
      simp [setX_get]

end LIFTRVSail.PicoCP
