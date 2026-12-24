/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge through `ISem`: Sail's `execute` on the CSR and system instructions is each term run on
Sail's state (milestone M4: CSR and system instructions)

G1 reads `RV32_Arch_Model`'s CSR and system instructions into `ISem` terms too (`LIFTRV32Sail/ISemTerms.lean`: CSRRW, CSRRS,
CSRRC and their immediate forms, ECALL, EBREAK, MRET, SRET, WFI, FENCE.I, FENCE.TSO, the reserved fences and
ILLEGAL). This module proves G2's part 2 for them: under `Rel` alone (no side condition), Sail's own `execute` on
the instruction equals `sailRun` of the row's term, the term run on Sail's state through `sailIface`.

The proofs are the bridge tactic's (`isem_bridge`, `pass/ISA/Shared/LIFT/ISemBridge.lean`), with a configuration
that knows the privilege (`sailBridgeSys`: the tactic cases on it where a branch reads it, as G1's proof does) and
Sail's system instructions. For MRET and the CSR instructions the tactic is given the equations it rewrites with:
Sail's MRET handler on the state (`Rel.exception_handler_mret`, for every privilege and pc argument), and, where
`RV32_Arch_Model`'s access check passes, Sail's CSR read (`Rel.readCsr`), write (`Rel.writeCsr_eq`) and callbacks; where it
fails both models return `Illegal_Instruction` with the state unchanged.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ISemSailReify

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT.ISem
open LIFTRV32Sail.ISem (archIface toResult archRun)

variable {a : RV32_Arch_Model.Machine} {s : St}

/-! ## The configuration -/

theorem Rel.readReg_priv (h : Rel a s) :
    (PreSail.readReg Register.cur_privilege : SailM Privilege) s = .ok (privToSail a.priv) s :=
  h.readReg .cur_privilege _ rfl

theorem Rel.readReg_mstatus (h : Rel a s) :
    (PreSail.readReg Register.mstatus : SailM (BitVec 64)) s = .ok a.csr.mstatus s :=
  h.readReg .mstatus _ rfl

/-- `privToSail` on each privilege (rewrites that apply once the tactic has cased on it; unfolding `privToSail`
would turn every read of the privilege into a `match`). -/
theorem privToSail_user : privToSail .user = .User := rfl
theorem privToSail_supervisor : privToSail .supervisor = .Supervisor := rfl
theorem privToSail_machine : privToSail .machine = .Machine := rfl

/-- Sail's CSR instructions compare their operation with CSRRW. -/
theorem sail_csrop_CSRRW_beq : (csrop.CSRRW == csrop.CSRRW) = true := rfl
theorem sail_csrop_CSRRS_beq : (csrop.CSRRS == csrop.CSRRW) = false := rfl
theorem sail_csrop_CSRRC_beq : (csrop.CSRRC == csrop.CSRRW) = false := rfl

/-- Sail's zero (`zeros`) is the literal zero. -/
theorem bv_zero_eq (n : Nat) : BitVec.zero n = 0#n := rfl

/-- Sail's comparison of a register index with `zreg` (x0). -/
theorem sail_regidx_beq_zreg (r : BitVec 5) : (regidx.Regidx r == zreg) = (r == 0#5) := by
  simp only [zreg, beq_iff_eq, regidx.Regidx.injEq]
  rfl

/-- The bridge tactic's configuration for the system instructions: G2's (`sailBridge`) with Sail's system
instructions, the privilege (the tactic cases on it, `Config.privRead`), and the reads of the privilege and of
`mstatus` under `Rel` (`sailIface.priv`, WFI's TW bit). -/
def sailBridgeSys : LIFT.ISemReify.BridgeConfig :=
  { sailBridge with
    simp := sailBridge.simp ++ #[``execute_ECALL, ``execute_EBREAK, ``execute_WFI, ``execute_SRET, ``execute_MRET,
      ``execute_FENCEI, ``LeanRV32IMC.Functions.execute_FENCE_TSO, ``execute_FENCEI_RESERVED,
      ``LeanRV32IMC.Functions.execute_FENCE_RESERVED, ``execute_ILLEGAL, ``execute_CSRReg, ``execute_CSRImm,
      ``LeanRV32IMC.Functions.doCSR, ``csropToSail, ``ext_check_CSR, ``ext_check_xret_priv, ``sail_csrop_CSRRW_beq,
      ``sail_csrop_CSRRS_beq, ``sail_csrop_CSRRC_beq,
      ``sail_regidx_beq_zreg, ``zeros, ``Sail.ConcurrencyInterfaceV1.sail_barrier, ``privToSail_user, ``privToSail_supervisor,
      ``privToSail_machine, ``priv_beq,
      ``privNat, ``LeanRV32IMC.Functions.set_next_pc, ``sail_branch_announce,
      ``LeanRV32IMC.Functions._get_Mstatus_TW, ``LIFTRV32Sail.ISem.trapPriv, ``ctlToSail, ``excToSail,
      ``BitVec.getLsbD_extractLsb', ``Nat.zero_add, ``Nat.reduceLT, ``decide_true, ``decide_false, ``Bool.true_and,
      ``reduceCtorEq, ``beq_self_eq_true, ``bv_zero_eq]
    proofSimp := sailBridge.proofSimp ++ #[``RV32_Arch_Model.privLevel_to_bits, ``LIFTRV32Sail.ISem.archIface]
    privRead := ``LIFTRV.State.priv
    privCases := #[(``LIFTRV.Priv.user, 0), (``LIFTRV.Priv.supervisor, 1), (``LIFTRV.Priv.machine, 3)]
    -- `RV32_Arch_Model`'s check reads the privilege too; the tactic does not case on it there (as G1's proof)
    csrCheck := ``RV32_Arch_Model.check_CSR
    hypLemmas := sailBridge.hypLemmas ++ #[``Rel.readReg_priv, ``Rel.readReg_mstatus, ``Rel.sail_priv,
      ``Rel.sail_rdCsr_mstatus, ``Rel.cE_S, ``Rel.checkCsr, ``Rel.sail_csrOK] }

/-! ## The system instructions with no field to the CSRs -/

theorem sail_sem_ECALL (h : Rel a s) :
    LeanRV32IMC.Functions.execute (Instr.toSail .ECALL) s = sailRun LIFTRV32Sail.ISem.sem_ECALL .nil s := by
  isem_bridge sailBridgeSys

theorem sail_sem_EBREAK (h : Rel a s) :
    LeanRV32IMC.Functions.execute (Instr.toSail .EBREAK) s = sailRun LIFTRV32Sail.ISem.sem_EBREAK .nil s := by
  isem_bridge sailBridgeSys

theorem sail_sem_SRET (h : Rel a s) :
    LeanRV32IMC.Functions.execute (Instr.toSail .SRET) s = sailRun LIFTRV32Sail.ISem.sem_SRET .nil s := by
  isem_bridge sailBridgeSys

theorem sail_sem_WFI (h : Rel a s) :
    LeanRV32IMC.Functions.execute (Instr.toSail .WFI) s = sailRun LIFTRV32Sail.ISem.sem_WFI .nil s := by
  isem_bridge sailBridgeSys

theorem sail_sem_FENCEI (h : Rel a s) :
    LeanRV32IMC.Functions.execute (Instr.toSail .FENCEI) s = sailRun LIFTRV32Sail.ISem.sem_FENCEI .nil s := by
  isem_bridge sailBridgeSys

theorem sail_sem_FENCE_TSO (h : Rel a s) :
    LeanRV32IMC.Functions.execute (Instr.toSail .FENCE_TSO) s = sailRun LIFTRV32Sail.ISem.sem_FENCE_TSO .nil s := by
  isem_bridge sailBridgeSys

theorem sail_sem_FENCEI_RESERVED (h : Rel a s) (imm : BitVec 12) (rs rd : BitVec 5) :
    LeanRV32IMC.Functions.execute (Instr.toSail (.FENCEI_RESERVED imm rs rd)) s =
      sailRun LIFTRV32Sail.ISem.sem_FENCEI_RESERVED (.cons imm (.cons rs (.cons rd .nil))) s := by
  isem_bridge sailBridgeSys

theorem sail_sem_FENCE_RESERVED (h : Rel a s) (fm pred succ : BitVec 4) (rs rd : BitVec 5) :
    LeanRV32IMC.Functions.execute (Instr.toSail (.FENCE_RESERVED fm pred succ rs rd)) s =
      sailRun LIFTRV32Sail.ISem.sem_FENCE_RESERVED (.cons fm (.cons pred (.cons succ (.cons rs (.cons rd .nil))))) s := by
  isem_bridge sailBridgeSys

theorem sail_sem_ILLEGAL (h : Rel a s) (w : BitVec 32) :
    LeanRV32IMC.Functions.execute (Instr.toSail (.ILLEGAL w)) s = sailRun LIFTRV32Sail.ISem.sem_ILLEGAL (.cons w .nil) s := by
  isem_bridge sailBridgeSys

/-- MRET: Sail's handler on the state (`Rel.exception_handler_mret`) and `sailIface`'s trap return
(`Rel.sail_xret_of`) are the equations the tactic rewrites with. -/
theorem sail_sem_MRET (h : Rel a s) :
    LeanRV32IMC.Functions.execute (Instr.toSail .MRET) s = sailRun LIFTRV32Sail.ISem.sem_MRET .nil s := by
  obtain ⟨s', e, -, -⟩ := h.exception_handler_mret
  have hx := h.sail_xret_of e
  isem_bridge sailBridgeSys

/-! ## The CSR instructions

Where `RV32_Arch_Model`'s access check passes, the tactic gets Sail's read (`Rel.readCsr`), its write (`Rel.writeCsr_eq`:
the state after it is `sailIface`'s) and its callbacks (which change nothing); where the check fails, both models
return `Illegal_Instruction`. The CSRRS and CSRRC forms write only when their source is not x0 (or their immediate
not 0): the proofs case on it first, as Sail's `doCSR` decides the access check's write flag by it. -/

/-- The value Sail's `write_CSR` returns (the CSR instructions ignore it). -/
def csrWriteVal (s : St) (c : BitVec 12) (v : BitVec 32) : BitVec 32 :=
  match LeanRV32IMC.Functions.write_CSR c v s with
  | .ok (.Ok fv) _ => fv
  | _ => 0#32

/-- Sail's `write_CSR` on a writable CSR, under `Rel`: `Ok`, in `sailIface`'s state after the write. -/
theorem Rel.writeCsr_eq (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrWritable) (v : BitVec 32) :
    LeanRV32IMC.Functions.write_CSR c v s = .ok (.Ok (csrWriteVal s c v)) (sailIface.wrCsr s c v) := by
  obtain ⟨fv, s', e, -, -⟩ := h.writeCsr hc v
  simp only [csrWriteVal, sailIface, e]

theorem sail_sem_CSRRW (h : Rel a s) (csr : BitVec 12) (rs1 rd : BitVec 5) :
    LeanRV32IMC.Functions.execute (Instr.toSail (.CSRReg csr rs1 rd .CSRRW)) s =
      sailRun LIFTRV32Sail.ISem.sem_CSRRW (.cons csr (.cons rs1 (.cons rd .nil))) s := by
  by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv true = true
  · have hm := check_CSR_mem hck
    have er := h.readCsr hm
    have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := true) hck
    have ecr := fun v s => csr_id_read_callback_ok hm v s
    have ecw := fun v s => csr_id_write_callback_ok hm v s
    have ew := fun v => h.writeCsr_eq (check_CSR_write_mem hck) v
    isem_bridge sailBridgeSys
  · isem_bridge sailBridgeSys

theorem sail_sem_CSRRS (h : Rel a s) (csr : BitVec 12) (rs1 rd : BitVec 5) :
    LeanRV32IMC.Functions.execute (Instr.toSail (.CSRReg csr rs1 rd .CSRRS)) s =
      sailRun LIFTRV32Sail.ISem.sem_CSRRS (.cons csr (.cons rs1 (.cons rd .nil))) s := by
  by_cases hz : rs1 = 0#5
  · subst hz
    by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv false = true
    · have hm := check_CSR_mem hck
      have er := h.readCsr hm
      have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := false) hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      isem_bridge sailBridgeSys
    · isem_bridge sailBridgeSys
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv true = true
    · have hm := check_CSR_mem hck
      have er := h.readCsr hm
      have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := true) hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      have ew := fun v => h.writeCsr_eq (check_CSR_write_mem hck) v
      isem_bridge sailBridgeSys
    · isem_bridge sailBridgeSys

theorem sail_sem_CSRRC (h : Rel a s) (csr : BitVec 12) (rs1 rd : BitVec 5) :
    LeanRV32IMC.Functions.execute (Instr.toSail (.CSRReg csr rs1 rd .CSRRC)) s =
      sailRun LIFTRV32Sail.ISem.sem_CSRRC (.cons csr (.cons rs1 (.cons rd .nil))) s := by
  by_cases hz : rs1 = 0#5
  · subst hz
    by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv false = true
    · have hm := check_CSR_mem hck
      have er := h.readCsr hm
      have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := false) hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      isem_bridge sailBridgeSys
    · isem_bridge sailBridgeSys
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv true = true
    · have hm := check_CSR_mem hck
      have er := h.readCsr hm
      have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := true) hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      have ew := fun v => h.writeCsr_eq (check_CSR_write_mem hck) v
      isem_bridge sailBridgeSys
    · isem_bridge sailBridgeSys

theorem sail_sem_CSRRWI (h : Rel a s) (csr : BitVec 12) (imm rd : BitVec 5) :
    LeanRV32IMC.Functions.execute (Instr.toSail (.CSRImm csr imm rd .CSRRW)) s =
      sailRun LIFTRV32Sail.ISem.sem_CSRRWI (.cons csr (.cons imm (.cons rd .nil))) s := by
  by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv true = true
  · have hm := check_CSR_mem hck
    have er := h.readCsr hm
    have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := true) hck
    have ecr := fun v s => csr_id_read_callback_ok hm v s
    have ecw := fun v s => csr_id_write_callback_ok hm v s
    have ew := fun v => h.writeCsr_eq (check_CSR_write_mem hck) v
    isem_bridge sailBridgeSys
  · isem_bridge sailBridgeSys

theorem sail_sem_CSRRSI (h : Rel a s) (csr : BitVec 12) (imm rd : BitVec 5) :
    LeanRV32IMC.Functions.execute (Instr.toSail (.CSRImm csr imm rd .CSRRS)) s =
      sailRun LIFTRV32Sail.ISem.sem_CSRRSI (.cons csr (.cons imm (.cons rd .nil))) s := by
  by_cases hz : imm = 0#5
  · subst hz
    by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv false = true
    · have hm := check_CSR_mem hck
      have er := h.readCsr hm
      have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := false) hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      isem_bridge sailBridgeSys
    · isem_bridge sailBridgeSys
  · have hz' : (imm == 0#5) = false := by simpa using hz
    by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv true = true
    · have hm := check_CSR_mem hck
      have er := h.readCsr hm
      have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := true) hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      have ew := fun v => h.writeCsr_eq (check_CSR_write_mem hck) v
      isem_bridge sailBridgeSys
    · isem_bridge sailBridgeSys

theorem sail_sem_CSRRCI (h : Rel a s) (csr : BitVec 12) (imm rd : BitVec 5) :
    LeanRV32IMC.Functions.execute (Instr.toSail (.CSRImm csr imm rd .CSRRC)) s =
      sailRun LIFTRV32Sail.ISem.sem_CSRRCI (.cons csr (.cons imm (.cons rd .nil))) s := by
  by_cases hz : imm = 0#5
  · subst hz
    by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv false = true
    · have hm := check_CSR_mem hck
      have er := h.readCsr hm
      have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := false) hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      isem_bridge sailBridgeSys
    · isem_bridge sailBridgeSys
  · have hz' : (imm == 0#5) = false := by simpa using hz
    by_cases hck : RV32_Arch_Model.check_CSR a csr a.priv true = true
    · have hm := check_CSR_mem hck
      have er := h.readCsr hm
      have erd : sailIface.rdCsr s csr = RV32_Arch_Model.read_CSR a csr := h.sail_rdCsr_chk (w := true) hck
      have ecr := fun v s => csr_id_read_callback_ok hm v s
      have ecw := fun v s => csr_id_write_callback_ok hm v s
      have ew := fun v => h.writeCsr_eq (check_CSR_write_mem hck) v
      isem_bridge sailBridgeSys
    · isem_bridge sailBridgeSys

/-! ## Every access the new rows reach

No new row loads or stores. A CSR row reads and writes its CSR only after `RV32_Arch_Model`'s check passes (its term tests the
check first), for the write flag the read needs, and as a write where it writes; so `AccessOK` holds for every
memory predicate. One lemma per row; `sys_accessOK` tries them (for the proofs over `semOf`). -/

theorem accessOK_ECALL (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine)  :
    LIFTRV32Sail.ISem.sem_ECALL.AccessOK archIface ok a .nil a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_EBREAK (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine)  :
    LIFTRV32Sail.ISem.sem_EBREAK.AccessOK archIface ok a .nil a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_SRET (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine)  :
    LIFTRV32Sail.ISem.sem_SRET.AccessOK archIface ok a .nil a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_WFI (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine)  :
    LIFTRV32Sail.ISem.sem_WFI.AccessOK archIface ok a .nil a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_FENCEI (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine)  :
    LIFTRV32Sail.ISem.sem_FENCEI.AccessOK archIface ok a .nil a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_FENCE_TSO (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine)  :
    LIFTRV32Sail.ISem.sem_FENCE_TSO.AccessOK archIface ok a .nil a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_MRET (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine)  :
    LIFTRV32Sail.ISem.sem_MRET.AccessOK archIface ok a .nil a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_FENCEI_RESERVED (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine) (imm : BitVec 12) (rs rd : BitVec 5) :
    LIFTRV32Sail.ISem.sem_FENCEI_RESERVED.AccessOK archIface ok a (.cons imm (.cons rs (.cons rd .nil))) a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_FENCE_RESERVED (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine) (fm pred succ : BitVec 4) (rs rd : BitVec 5) :
    LIFTRV32Sail.ISem.sem_FENCE_RESERVED.AccessOK archIface ok a (.cons fm (.cons pred (.cons succ (.cons rs (.cons rd .nil))))) a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_ILLEGAL (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine) (w : BitVec 32) :
    LIFTRV32Sail.ISem.sem_ILLEGAL.AccessOK archIface ok a (.cons w .nil) a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_CSRRW (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine) (csr : BitVec 12) (rs1 rd : BitVec 5) :
    LIFTRV32Sail.ISem.sem_CSRRW.AccessOK archIface ok a (.cons csr (.cons rs1 (.cons rd .nil))) a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_CSRRS (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine) (csr : BitVec 12) (rs1 rd : BitVec 5) :
    LIFTRV32Sail.ISem.sem_CSRRS.AccessOK archIface ok a (.cons csr (.cons rs1 (.cons rd .nil))) a := by
  isem_unfold
  by_cases hz : rs1 = 0#5
  · subst hz; simp_all [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface]
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, hz', Bool.not_false,
      ite_true, and_true]
    by_cases hc : RV32_Arch_Model.check_CSR a csr a.priv true = true
    · simp only [hc, Bool.not_true, Bool.false_eq_true, ite_false]
      exact ⟨⟨true, hc⟩, trivial⟩
    · simp [hc]

theorem accessOK_CSRRC (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine) (csr : BitVec 12) (rs1 rd : BitVec 5) :
    LIFTRV32Sail.ISem.sem_CSRRC.AccessOK archIface ok a (.cons csr (.cons rs1 (.cons rd .nil))) a := by
  isem_unfold
  by_cases hz : rs1 = 0#5
  · subst hz; simp_all [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface]
  · have hz' : (rs1 == 0#5) = false := by simpa using hz
    simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, hz', Bool.not_false,
      ite_true, and_true]
    by_cases hc : RV32_Arch_Model.check_CSR a csr a.priv true = true
    · simp only [hc, Bool.not_true, Bool.false_eq_true, ite_false]
      exact ⟨⟨true, hc⟩, trivial⟩
    · simp [hc]

theorem accessOK_CSRRWI (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine) (csr : BitVec 12) (imm rd : BitVec 5) :
    LIFTRV32Sail.ISem.sem_CSRRWI.AccessOK archIface ok a (.cons csr (.cons imm (.cons rd .nil))) a := by
  isem_unfold
  simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, ite_self]
  try simp_all

theorem accessOK_CSRRSI (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine) (csr : BitVec 12) (imm rd : BitVec 5) :
    LIFTRV32Sail.ISem.sem_CSRRSI.AccessOK archIface ok a (.cons csr (.cons imm (.cons rd .nil))) a := by
  isem_unfold
  by_cases hz : imm = 0#5
  · subst hz; simp_all [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface]
  · have hz' : (imm == 0#5) = false := by simpa using hz
    simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, hz', Bool.not_false,
      ite_true, and_true]
    by_cases hc : RV32_Arch_Model.check_CSR a csr a.priv true = true
    · simp only [hc, Bool.not_true, Bool.false_eq_true, ite_false]
      exact ⟨⟨true, hc⟩, trivial⟩
    · simp [hc]

theorem accessOK_CSRRCI (ok : RV32_Arch_Model.Machine → Nat → BitVec 32 → Prop) (a : RV32_Arch_Model.Machine) (csr : BitVec 12) (imm rd : BitVec 5) :
    LIFTRV32Sail.ISem.sem_CSRRCI.AccessOK archIface ok a (.cons csr (.cons imm (.cons rd .nil))) a := by
  isem_unfold
  by_cases hz : imm = 0#5
  · subst hz; simp_all [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface]
  · have hz' : (imm == 0#5) = false := by simpa using hz
    simp only [Stmt.AccessOK, Expr.eval, Env.get_cons_here, Env.get_cons_there, archIface, hz', Bool.not_false,
      ite_true, and_true]
    by_cases hc : RV32_Arch_Model.check_CSR a csr a.priv true = true
    · simp only [hc, Bool.not_true, Bool.false_eq_true, ite_false]
      exact ⟨⟨true, hc⟩, trivial⟩
    · simp [hc]

/-- `AccessOK` of a new row's term (the lemmas above), for the proofs over `semOf`. -/
macro "sys_accessOK" : tactic => `(tactic| first
  | with_reducible apply accessOK_ECALL
  | with_reducible apply accessOK_EBREAK
  | with_reducible apply accessOK_SRET
  | with_reducible apply accessOK_WFI
  | with_reducible apply accessOK_FENCEI
  | with_reducible apply accessOK_FENCE_TSO
  | with_reducible apply accessOK_MRET
  | with_reducible apply accessOK_FENCEI_RESERVED
  | with_reducible apply accessOK_FENCE_RESERVED
  | with_reducible apply accessOK_ILLEGAL
  | with_reducible apply accessOK_CSRRW
  | with_reducible apply accessOK_CSRRS
  | with_reducible apply accessOK_CSRRC
  | with_reducible apply accessOK_CSRRWI
  | with_reducible apply accessOK_CSRRSI
  | with_reducible apply accessOK_CSRRCI)

/-- Sail's `execute` on a new row is its term run on Sail's state (the theorems above, with `Rel` from the
context), for the proofs over `semOf`. -/
macro "sys_sound" : tactic => `(tactic| first
  | (with_reducible apply sail_sem_ECALL; assumption)
  | (with_reducible apply sail_sem_EBREAK; assumption)
  | (with_reducible apply sail_sem_SRET; assumption)
  | (with_reducible apply sail_sem_WFI; assumption)
  | (with_reducible apply sail_sem_FENCEI; assumption)
  | (with_reducible apply sail_sem_FENCE_TSO; assumption)
  | (with_reducible apply sail_sem_MRET; assumption)
  | (with_reducible apply sail_sem_FENCEI_RESERVED; assumption)
  | (with_reducible apply sail_sem_FENCE_RESERVED; assumption)
  | (with_reducible apply sail_sem_ILLEGAL; assumption)
  | (with_reducible apply sail_sem_CSRRW; assumption)
  | (with_reducible apply sail_sem_CSRRS; assumption)
  | (with_reducible apply sail_sem_CSRRC; assumption)
  | (with_reducible apply sail_sem_CSRRWI; assumption)
  | (with_reducible apply sail_sem_CSRRSI; assumption)
  | (with_reducible apply sail_sem_CSRRCI; assumption))

/-! ## The control: the bridge refuses a wrong term

As for G2's theorems, the proofs above are made by a program the kernel checks. With the system configuration
it does not prove everything: Sail's WFI against SRET's term (from Machine WFI waits, SRET is illegal), and
Sail's ECALL against EBREAK's term (a `Trap` against a `Memory_Exception`), leave a case open. -/

#isem_bridge_refuses sailBridgeSys ∀ (a : RV32_Arch_Model.Machine) (s : St), Rel a s →
  LeanRV32IMC.Functions.execute (Instr.toSail .WFI) s = sailRun LIFTRV32Sail.ISem.sem_SRET .nil s

#isem_bridge_refuses sailBridgeSys ∀ (a : RV32_Arch_Model.Machine) (s : St), Rel a s →
  LeanRV32IMC.Functions.execute (Instr.toSail .ECALL) s = sailRun LIFTRV32Sail.ISem.sem_EBREAK .nil s

end LIFTRV32Sail.Sail_Bridge
