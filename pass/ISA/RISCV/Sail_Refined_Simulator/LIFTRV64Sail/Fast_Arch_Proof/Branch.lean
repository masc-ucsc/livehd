/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: branches and jumps

The arms of the fast path that move the pc elsewhere than pc + 4. The instruction's term tests bit 1 of the target
and misa.C (`archRdCsr` at 0x301: Sail's misaligned-target check) and traps when the target is 2-aligned with C off;
the fast path's `jumpOK` is the same test (`jumpOK_eq`), and when it fails the step takes the slow path
(`slowF_spec`).
- the branches: `run_BEQ` … `run_BGEU` (each term's run, `brRes`), `br_taken` (the branch is taken: `jumpOK` holds,
  the pc goes to the target; else the slow path), `br_not` (not taken: pc + 4);
- JAL and JALR: `jal_arm`, `jalr_arm` (the link register gets pc + 4, the pc the target; JALR clears bit 0).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Rtype

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFT.ISem LIFTRV64Sail.ISem LIFTRV LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

/-- misa.C as the terms read it (`archRdCsr` at 0x301 is misa). -/
abbrev misaC (s : RV64_Arch_Model.Machine) : Bool := (archRdCsr s (BitVec.ofNat 12 769)).getLsbD 2

theorem misaC_pre (m : M) : misaC (preExec m) = m.k.a.csr.misa.getLsbD 2 := rfl

theorem and2_eq (t : UInt64) : (t &&& 2 == 0) = !t.toBitVec.getLsbD 1 := by
  rw [Bool.eq_iff_iff]
  simp only [beq_iff_eq, Bool.not_eq_true']
  rw [← UInt64.toBitVec_inj, UInt64.toBitVec_and]
  have e : (2 : UInt64).toBitVec = BitVec.twoPow 64 1 := by decide
  rw [e, BitVec.and_twoPow]
  cases hc : t.toBitVec.getLsbD 1
  · simp
  · simp only [↓reduceIte, Bool.true_eq_false, iff_false]
    intro h'; have := congrArg (·.getLsbD 1) h'; simp at this

/-- **The fast path's jump test is the terms' misaligned-target test**, negated. -/
theorem jumpOK_eq (m : M) (h : Inv m) (t : UInt64) :
    jumpOK m.k.hot t = !(t.toBitVec.getLsbD 1 && !misaC (preExec m)) := by
  unfold jumpOK
  rw [h.hot, and2_eq, misaC_pre]
  simp only [hotOf]
  cases t.toBitVec.getLsbD 1 <;> cases m.k.a.csr.misa.getLsbD 2 <;> rfl

theorem not_true_eq {b : Bool} (h : (!b) = true) : b = false := by cases b <;> simp_all

theorem wX_npc_comm (s : RV64_Arch_Model.Machine) (r : BitVec 5) (v t : BitVec 64) :
    RV64_Arch_Model.wX_bits (RV64_Arch_Model.set_next_pc s t) r v = RV64_Arch_Model.set_next_pc (RV64_Arch_Model.wX_bits s r v) t := by
  unfold RV64_Arch_Model.wX_bits RV64_Arch_Model.set_next_pc
  by_cases h : r = 0#5 <;> simp [h]

/-! ## Branches -/

/-- A branch's run: when its condition `c` holds, the target's test, then the pc to the target; else nothing. -/
def brRes (s : RV64_Arch_Model.Machine) (imm : BitVec 13) (c : Bool) : RV64_Arch_Model.ExecutionResult × RV64_Arch_Model.Machine :=
  if c then
    if ((s.pc + imm.signExtend 64).getLsbD 1 && !misaC s) then
      (.Memory_Exception (s.pc + imm.signExtend 64) .E_Fetch_Addr_Align, s)
    else (.Retire_Success, RV64_Arch_Model.set_next_pc s (s.pc + imm.signExtend 64))
  else (.Retire_Success, s)

macro "br_run_tac" t:ident : tactic => `(tactic| (
  unfold archRun brRes $t:ident
  simp only [Stmt.run, Stmt.exec, Expr.eval, Env.get, archIface]
  repeat' split
  all_goals first | rfl | (simp_all only [Bool.not_true, Bool.not_false]; done)))

theorem run_BEQ (s : RV64_Arch_Model.Machine) (imm : BitVec 13) (r2 r1 : BitVec 5) :
    archRun sem_BEQ (.cons imm (.cons r2 (.cons r1 .nil))) s =
      brRes s imm (RV64_Arch_Model.rX_bits s r1 == RV64_Arch_Model.rX_bits s r2) := by br_run_tac sem_BEQ
theorem run_BNE (s : RV64_Arch_Model.Machine) (imm : BitVec 13) (r2 r1 : BitVec 5) :
    archRun sem_BNE (.cons imm (.cons r2 (.cons r1 .nil))) s =
      brRes s imm (!(RV64_Arch_Model.rX_bits s r1 == RV64_Arch_Model.rX_bits s r2)) := by br_run_tac sem_BNE
theorem run_BLT (s : RV64_Arch_Model.Machine) (imm : BitVec 13) (r2 r1 : BitVec 5) :
    archRun sem_BLT (.cons imm (.cons r2 (.cons r1 .nil))) s =
      brRes s imm ((RV64_Arch_Model.rX_bits s r1).slt (RV64_Arch_Model.rX_bits s r2)) := by br_run_tac sem_BLT
theorem run_BGE (s : RV64_Arch_Model.Machine) (imm : BitVec 13) (r2 r1 : BitVec 5) :
    archRun sem_BGE (.cons imm (.cons r2 (.cons r1 .nil))) s =
      brRes s imm (!(RV64_Arch_Model.rX_bits s r1).slt (RV64_Arch_Model.rX_bits s r2)) := by br_run_tac sem_BGE
theorem run_BLTU (s : RV64_Arch_Model.Machine) (imm : BitVec 13) (r2 r1 : BitVec 5) :
    archRun sem_BLTU (.cons imm (.cons r2 (.cons r1 .nil))) s =
      brRes s imm ((RV64_Arch_Model.rX_bits s r1).ult (RV64_Arch_Model.rX_bits s r2)) := by br_run_tac sem_BLTU
theorem run_BGEU (s : RV64_Arch_Model.Machine) (imm : BitVec 13) (r2 r1 : BitVec 5) :
    archRun sem_BGEU (.cons imm (.cons r2 (.cons r1 .nil))) s =
      brRes s imm (!(RV64_Arch_Model.rX_bits s r1).ult (RV64_Arch_Model.rX_bits s r2)) := by br_run_tac sem_BGEU

/-- **A branch that is taken**: when `jumpOK` holds, the pc goes to the target; else the slow path. -/
theorem br_taken (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 13, .bv 5, .bv 5]) (hdec : RV64_Arch_Model.ext_decode (view m).1 (wordAt m).toBitVec = i)
    (hsem : semOf i = some ⟨_, t, .cons (bF (wordAt m)) (.cons (rs2F (wordAt m)) (.cons (rs1F (wordAt m)) .nil))⟩)
    (hA : i.isAMO = false) (cB : BitVec 64 → BitVec 64 → Bool)
    (hrun : ∀ (s : RV64_Arch_Model.Machine) (imm : BitVec 13) (r2 r1 : BitVec 5),
      archRun t (.cons imm (.cons r2 (.cons r1 .nil))) s = brRes s imm (cB (RV64_Arch_Model.rX_bits s r1) (RV64_Arch_Model.rX_bits s r2)))
    (hc : cB (rget m.x (rs1R (wordAt m))).toBitVec (rget m.x (rs2R (wordAt m))).toBitVec = true) :
    RSpec m (if jumpOK m.k.hot (m.pc + sx (immB (wordAt m))) then
        fin (m.pc + sx (immB (wordAt m))) m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k
      else slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  split
  · rename_i hj
    have hj' : (((preExec m).pc + (bF (wordAt m)).signExtend 64).getLsbD 1 && !misaC (preExec m)) = false := by
      have := not_true_eq (by rw [← jumpOK_eq m h]; exact hj)
      rw [UInt64.toBitVec_add, sx_immB] at this
      exact this
    have ht : (m.pc + sx (immB (wordAt m))).toBitVec = (preExec m).pc + (bF (wordAt m)).signExtend 64 := by
      rw [UInt64.toBitVec_add, sx_immB]; rfl
    apply branch_result m h hirq hal hpc hlow i hdec
    rw [semOf.sound hsem hA, hrun, rX_rs1 m h, rX_rs2 m h, hc, ht]
    simp only [brRes, ite_true, hj', Bool.false_eq_true, ite_false]
  · exact slowF_spec m h

/-- **A branch that is not taken**: the pc goes on to pc + 4. -/
theorem br_not (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hlow : wordAt m &&& 3 = 3) (i : RV64_Arch_Model.Instr)
    (t : T64 [.bv 13, .bv 5, .bv 5]) (hdec : RV64_Arch_Model.ext_decode (view m).1 (wordAt m).toBitVec = i)
    (hsem : semOf i = some ⟨_, t, .cons (bF (wordAt m)) (.cons (rs2F (wordAt m)) (.cons (rs1F (wordAt m)) .nil))⟩)
    (hA : i.isAMO = false) (cB : BitVec 64 → BitVec 64 → Bool)
    (hrun : ∀ (s : RV64_Arch_Model.Machine) (imm : BitVec 13) (r2 r1 : BitVec 5),
      archRun t (.cons imm (.cons r2 (.cons r1 .nil))) s = brRes s imm (cB (RV64_Arch_Model.rX_bits s r1) (RV64_Arch_Model.rX_bits s r2)))
    (hc : cB (rget m.x (rs1R (wordAt m))).toBitVec (rget m.x (rs2R (wordAt m))).toBitVec = false) :
    RSpec m (fin (m.pc + 4) m.x m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  apply next_result m h hirq hal hpc hlow i hdec
  rw [semOf.sound hsem hA, hrun, rX_rs1 m h, rX_rs2 m h, hc]
  rfl

/-! ## Jumps -/

theorem run_JAL (s : RV64_Arch_Model.Machine) (imm : BitVec 21) (rd : BitVec 5) :
    archRun sem_JAL (.cons imm (.cons rd .nil)) s =
      if ((s.pc + imm.signExtend 64).getLsbD 1 && !misaC s) then
        (.Memory_Exception (s.pc + imm.signExtend 64) .E_Fetch_Addr_Align, s)
      else (.Retire_Success, RV64_Arch_Model.set_next_pc (RV64_Arch_Model.wX_bits s rd s.nextPC) (s.pc + imm.signExtend 64)) := by
  unfold archRun sem_JAL
  simp only [Stmt.run, Stmt.exec, Expr.eval, Env.get, archIface]
  split <;> simp only [toResult, wX_npc_comm] <;> rfl

theorem run_JALR (s : RV64_Arch_Model.Machine) (imm : BitVec 12) (r1 rd : BitVec 5) :
    archRun sem_JALR (.cons imm (.cons r1 (.cons rd .nil))) s =
      if (((RV64_Arch_Model.rX_bits s r1 + imm.signExtend 64) &&& 18446744073709551614#64).getLsbD 1 && !misaC s) then
        (.Memory_Exception ((RV64_Arch_Model.rX_bits s r1 + imm.signExtend 64) &&& 18446744073709551614#64)
          .E_Fetch_Addr_Align, s)
      else (.Retire_Success, RV64_Arch_Model.set_next_pc (RV64_Arch_Model.wX_bits s rd s.nextPC)
        ((RV64_Arch_Model.rX_bits s r1 + imm.signExtend 64) &&& 18446744073709551614#64)) := by
  unfold archRun sem_JALR
  simp only [Stmt.run, Stmt.exec, Expr.eval, Env.get, archIface]
  split <;> simp only [toResult, wX_npc_comm] <;> rfl

theorem npc_pre (m : M) : (preExec m).nextPC = (m.pc + 4).toBitVec := by
  rw [pc4_toBitVec]; rfl

/-- **JAL**: the link register gets pc + 4, the pc the target; else (`jumpOK` fails) the slow path. -/
theorem jal_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hop : opOf (wordAt m) = 0x6f) :
    RSpec m (if jumpOK m.k.hot (m.pc + sx (immJ (wordAt m))) then
        fin (m.pc + sx (immJ (wordAt m))) (rset m.x (rdR (wordAt m)) (m.pc + 4)) m.pages m.minstret m.mcycle m.mtime
          m.mip m.cnt m.k
      else slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  obtain ⟨hdec, hsem⟩ := dec_jal (view m).1 _ hop
  split
  · rename_i hj
    have hj' : (((preExec m).pc + (jF (wordAt m)).signExtend 64).getLsbD 1 && !misaC (preExec m)) = false := by
      have := not_true_eq (by rw [← jumpOK_eq m h]; exact hj)
      rw [UInt64.toBitVec_add, sx_immJ] at this
      exact this
    have ht : (m.pc + sx (immJ (wordAt m))).toBitVec = (preExec m).pc + (jF (wordAt m)).signExtend 64 := by
      rw [UInt64.toBitVec_add, sx_immJ]; rfl
    apply jump_result m h hirq hal hpc (low_of_op _ _ hop (by decide)) _ hdec
    rw [semOf.sound hsem rfl, run_JAL, ht, npc_pre, ← rdR_f]
    simp only [hj', Bool.false_eq_true, ite_false]
  · exact slowF_spec m h

/-- **JALR**: the link register gets pc + 4, the pc the target with bit 0 cleared; else the slow path. -/
theorem jalr_arm (m : M) (h : Inv m) (hirq : noIrq m.mip m.k.hot = true) (hal : m.pc &&& 3 = 0)
    (hpc : ramOK m.k.hot (xlF m.k.hot m.pages m.pc) 3 = true) (hop : opOf (wordAt m) = 0x67) (h3 : f3Of (wordAt m) = 0) :
    RSpec m (if jumpOK m.k.hot ((rget m.x (rs1R (wordAt m)) + sx (immI (wordAt m))) &&& 0xFFFFFFFFFFFFFFFE) then
        fin ((rget m.x (rs1R (wordAt m)) + sx (immI (wordAt m))) &&& 0xFFFFFFFFFFFFFFFE)
          (rset m.x (rdR (wordAt m)) (m.pc + 4)) m.pages m.minstret m.mcycle m.mtime m.mip m.cnt m.k
      else slowF m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k) := by
  obtain ⟨hdec, hsem⟩ := dec_jalr (view m).1 _ hop h3
  have ht : ((rget m.x (rs1R (wordAt m)) + sx (immI (wordAt m))) &&& 0xFFFFFFFFFFFFFFFE).toBitVec =
      (RV64_Arch_Model.rX_bits (preExec m) (rs1F (wordAt m)) + (iF (wordAt m)).signExtend 64) &&& 18446744073709551614#64 := by
    rw [UInt64.toBitVec_and, UInt64.toBitVec_add, sx_immI, rX_rs1 m h]; rfl
  split
  · rename_i hj
    have hj' : (((RV64_Arch_Model.rX_bits (preExec m) (rs1F (wordAt m)) + (iF (wordAt m)).signExtend 64) &&&
        18446744073709551614#64).getLsbD 1 && !misaC (preExec m)) = false := by
      have := not_true_eq (by rw [← jumpOK_eq m h]; exact hj)
      rw [ht] at this
      exact this
    apply jump_result m h hirq hal hpc (low_of_op _ _ hop (by decide)) _ hdec
    rw [semOf.sound hsem rfl, run_JALR, ← ht, npc_pre, ← rdR_f, ht]
    simp only [hj', Bool.false_eq_true, ite_false]
  · exact slowF_spec m h

end LIFTRV64Sail.Fast_Arch_Proof
