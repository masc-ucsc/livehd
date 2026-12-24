/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, milestone G5a: what the reading of Sail's own `execute` needs

G1 read `RV32_Arch_Model`'s hand-written instruction bodies into `ISem` terms; G2 proved Sail's `execute` equal to those
terms. G5a reads Sail's own `execute_*` instead, with the reading of a monadic second model
(`pass/ISA/Shared/LIFT/ISemRead.lean`): each kind's term is what Sail's code computes, and `RV32_Arch_Model.execute`
runs it (`RV32_Arch_Model/Exec.lean`). This module is the reading's configuration (`sailRead`) and the lemmas it
steps through Sail with; the tables are `ISemSailRead.lean` (they check the generated module
`LIFTRV32Sail/ISemTerms.lean` against the reading), and `pass/ISA/Generator/gen_isem_terms.py` writes that module
from the same tables.

**What the reading reads.** Sail's instruction bodies as Sail's Lean backend wrote them (`InstsEnd.lean`,
`ZicsrInsts.lean`): the operands, the operators (Sail's spellings, turned into `ISem`'s by the lemmas of
`LIFT/ISemOps.lean`, `ISemIface.lean`, `ISemSailReify.lean` and below), the branches, the results. Sail's actions
on its state are stepped through by equations proved once under `Rel` (the control layer): a register read is
`RV32_Arch_Model`'s register (`Rel.rX_bits`), the pc reads, the privilege and `mstatus` reads, a register write is
`sailIface`'s (`wX_bits_i`), `jump_to` on an even target (`Rel.jump_to`: Sail asserts it), `is_fiom_active`,
`update_elp_state`, `currentlyEnabled Ext_S`, the CSR access check (`Rel.checkCsr`), and a data load or store
(`Rel.vmem_read_acc`, `Rel.vmem_write_acc`: Sail's `vmem_read` and `vmem_write` loop over the bytes of a
misaligned access with early exits, which the reading does not read; their equation, for an access the bridge
covers, is the alignment check, then one access through `sailIface`, `vreadS` and `vwriteS`). The CSR read
and write (`read_CSR`, `write_CSR`: Sail's CSR file), MRET's trap return (`exception_handler`) and the CSR
callbacks are read as `ISem`'s CSR read, CSR write, trap return and nothing (`ISemRead.lean`); the bridge's
proof checks them.

**The side condition** (`ReadSide`): a jump or branch target is even (Sail's `jump_to` asserts it), and a load or
store is one the bridge covers (`AccOK`: in RAM, at a device register, misaligned, or faulting; not the ROM,
whose bytes Sail's memory does not hold); a compressed instruction's is its base instruction's (`expandC`). It is
weaker than each earlier side condition (`ExecSide`, `DevSide`, `MisSide`, `FaultSide`). The reading does not use
it to drop a branch: the terms keep the misaligned trap and the faults, so the same terms define
`RV32_Arch_Model.execute` on every machine.

Built by lake only: it imports the Sail model.
-/
import LIFT.ISemRead
import LIFTRV32Sail.Sail_Bridge.Fault
import LIFTRV32Sail.Sail_Bridge.ISemSailSys

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT.ISem
open LIFTRV32Sail.ISem (archIface toResult archRun)

variable {a : RV32_Arch_Model.Machine} {s : St}

/-! ## The accesses the bridge covers -/

/-- **A load or store the bridge covers**: in RAM (`MemOK`), at a device register (`DevOK`), misaligned
(`MisOK`), or faulting (`FaultOK`). Not covered: the ROM (Sail's memory holds no ROM byte). -/
def AccOK (a : RV32_Arch_Model.Machine) (v : BitVec 32) (w : Nat) : Prop :=
  MemOK a v w ∨ DevOK a v w ∨ MisOK v w ∨ FaultOK a v w

/-- **The reading's side condition**: an even jump or branch target (Sail's `jump_to` asserts bit 0 is 0),
a load or store `AccOK` accepts; nothing for the other instructions. -/
def ReadSideB (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Instr → Prop
  | .JAL imm _ => (a.pc + imm.signExtend 32)[0] = false
  | .BTYPE imm _ _ _ => (a.pc + imm.signExtend 32)[0] = false
  | .LOAD imm rs1 _ _ w => AccOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | .STORE imm _ rs1 w => AccOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | _ => True

/-- The side condition of an instruction is its base instruction's (`expandC`; the identity on a base one). -/
def ReadSide (a : RV32_Arch_Model.Machine) (i : RV32_Arch_Model.Instr) : Prop := ReadSideB a (RV32_Arch_Model.expandC i)

/-- G2's side condition is the reading's. -/
theorem ExecSide.read {i : RV32_Arch_Model.Instr} (hs : ExecSide a i) (hc : RV32_Arch_Model.isC i = false) : ReadSide a i := by
  cases i <;> first | (cases hc; done) | exact trivial | exact hs | exact Or.inl hs

/-! ## Sail's actions, as the reading steps through them -/

/-- Sail's `wX_bits` writes through `sailIface` (the reading's form of `wX_bits_eq`). -/
theorem wX_bits_i (s : St) (b : BitVec 5) (v : BitVec 32) :
    wX_bits (regidx.Regidx b) v s = EStateM.Result.ok () (sailIface.wrReg s b v) := wX_bits_eq s b v

/-- Sail's write of `nextPC` is `sailIface`'s pc update (the reading's form; the proofs use the converse,
`sailIface_setPc`). -/
theorem setReg_nextPC_i (s : St) (v : BitVec 32) : s.setReg .nextPC v = sailIface.setPc s v := rfl

/-- `sailIface`'s memory read on the accesses `AccOK` accepts that reach the memory (the misaligned ones never
do), from the four cases. -/
theorem Rel.sail_rdMem_dev (h : Rel a s) {n : Nat} {x : BitVec 32} (hm : DevOK a x n) :
    sailIface.rdMem s n x = .ok (devRead a x n) := by
  obtain rfl := hm.width
  have hv : RV32_Arch_Model.mmio_read a .Read (x.setWidth 34) 4 = .Ok (devRead a x 4) := hm.read_ok
  have hr := h.mem_read_mmio (x.setWidth 34) hm.mmio
  rw [hv] at hr
  simp only [sailIface, hr, resultToSail]

theorem Rel.sail_wrMem_dev (h : Rel a s) {n : Nat} {x : BitVec 32} (hm : DevOK a x n) (v : BitVec (8 * n)) :
    sailIface.wrMem s n x v = (none, devWrite s x n v) := by
  have hw : LeanRV32IMC.Functions.mem_write_value (.Physaddr (x.setWidth 34)) n v false false false s =
      .ok (Sail.Result.Ok true) (devWrite s x n v) := (h.mem_write_value_dev hm v).1
  simp only [sailIface, hw]

theorem Rel.sail_rdMem_fault (h : Rel a s) {n : Nat} {x : BitVec 32} (hm : FaultOK a x n) :
    sailIface.rdMem s n x = .error .E_Load_Access_Fault := by
  have hr : LeanRV32IMC.Functions.mem_read (AccessType.Read Data) (.Physaddr (x.setWidth 34)) n false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_Load_Access_Fault ())) s := h.mem_read_fault hm
  simp only [sailIface, hr, excOfSail]

theorem Rel.sail_wrMem_fault (h : Rel a s) {n : Nat} {x : BitVec 32} (hm : FaultOK a x n) (v : BitVec (8 * n)) :
    sailIface.wrMem s n x v = (some .E_SAMO_Access_Fault, devWrite s x n v) := by
  have hw : LeanRV32IMC.Functions.mem_write_value (.Physaddr (x.setWidth 34)) n v false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_SAMO_Access_Fault ())) (devWrite s x n v) :=
    (h.mem_write_value_fault hm v).1
  simp only [sailIface, hw, excOfSail]

/-- **Sail's data load, for the reading**: `RV32_Arch_Model`'s misalignment check, then one read through `sailIface`
(a fault becomes Sail's `Memory_Exception` at the address). -/
def vreadS (s : St) (vaddr : BitVec 32) (width : Nat) : Sail.Result (BitVec (8 * width)) ExecutionResult :=
  if RV32_Arch_Model.check_misaligned vaddr width then .Err (.Memory_Exception (.Virtaddr vaddr, .E_Load_Addr_Align ()))
  else match sailIface.rdMem s width vaddr with
    | .error e => .Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))
    | .ok v => .Ok v

/-- **Sail's data store, for the reading**: `RV32_Arch_Model`'s misalignment check, then one write through `sailIface`. -/
def vwriteS (s : St) (vaddr : BitVec 32) (width : Nat) (data : BitVec (8 * width)) :
    EStateM.Result (Sail.Error exception) St (Sail.Result Bool ExecutionResult) :=
  if RV32_Arch_Model.check_misaligned vaddr width then
    .ok (.Err (.Memory_Exception (.Virtaddr vaddr, .E_SAMO_Addr_Align ()))) s
  else match sailIface.wrMem s width vaddr data with
    | (some e, s') => .ok (.Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))) s'
    | (none, s') => .ok (.Ok true) s'

theorem check_misaligned_of_aligned {v : BitVec 32} {w : Nat} (h : v.toNat % w = 0) :
    RV32_Arch_Model.check_misaligned v w = false := by
  simp [RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access, RV32_Arch_Model.is_aligned_vaddr, h]

theorem check_misaligned_of_mis {v : BitVec 32} {w : Nat} (h : MisOK v w) :
    RV32_Arch_Model.check_misaligned v w = true := by
  simp [RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access, RV32_Arch_Model.is_aligned_vaddr,
    h.misaligned]

/-- **Sail's `vmem_read` on an access the bridge covers** (`AccOK`), under `Rel`: `vreadS`, state unchanged. -/
theorem Rel.vmem_read_acc {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hm : AccOK a (RV32_Arch_Model.rX_bits a rs + off) w) :
    LeanRV32IMC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      .ok (vreadS s (RV32_Arch_Model.rX_bits a rs + off) w) s := by
  rcases hm with hm | hm | hm | hm
  · rw [h.vmem_read_ok hm]
    simp only [vreadS, check_misaligned_of_aligned hm.aligned, h.sail_rdMem hm, Bool.false_eq_true, ite_false]
  · obtain rfl := hm.width
    rw [h.vmem_read_dev hm]
    simp only [vreadS, check_misaligned_of_aligned hm.aligned, h.sail_rdMem_dev hm, Bool.false_eq_true, ite_false]
  · rw [h.vmem_read_mis hm]
    simp only [vreadS, check_misaligned_of_mis hm, ite_true]
  · rw [h.vmem_read_fault hm]
    simp only [vreadS, check_misaligned_of_aligned hm.aligned, h.sail_rdMem_fault hm, Bool.false_eq_true, ite_false,
      excToSail]

/-- **Sail's `vmem_write` on an access the bridge covers** (`AccOK`), under `Rel`: `vwriteS`. -/
theorem Rel.vmem_write_acc {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hm : AccOK a (RV32_Arch_Model.rX_bits a rs + off) w) (data : BitVec (8 * w)) :
    LeanRV32IMC.Functions.vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      vwriteS s (RV32_Arch_Model.rX_bits a rs + off) w data := by
  rcases hm with hm | hm | hm | hm
  · rw [h.vmem_write_ok hm]
    simp only [vwriteS, check_misaligned_of_aligned hm.aligned, h.sail_wrMem hm, Bool.false_eq_true, ite_false]
  · obtain rfl := hm.width
    rw [h.vmem_write_dev hm]
    simp only [vwriteS, check_misaligned_of_aligned hm.aligned, h.sail_wrMem_dev hm, Bool.false_eq_true, ite_false]
  · rw [h.vmem_write_mis hm]
    simp only [vwriteS, check_misaligned_of_mis hm, ite_true]
  · rw [h.vmem_write_fault hm]
    simp only [vwriteS, check_misaligned_of_aligned hm.aligned, h.sail_wrMem_fault hm, Bool.false_eq_true, ite_false,
      excToSail]


/-! ## Sail's spellings, for the reading -/

/-- WFI's `mstatus.TW`, in Sail's spelling, is a bit of the CSR read `read_CSR a 0x300` (the low word). -/
theorem sail_get_Mstatus_TW_eq (m : RV32_Arch_Model.Machine) :
    LeanRV32IMC.Functions._get_Mstatus_TW m.csr.mstatus = (RV32_Arch_Model.read_CSR m 0x300#12).extractLsb' 21 1 := by
  rw [← LIFTRV32Sail.ISem.get_Mstatus_TW_eq]
  rfl

/-- Sail's `writeReg` on a state (the reading's form of `Reset.writeReg_apply`). -/
theorem writeReg_apply_r (r : Register) (v : RegisterType r) (s : St) :
    (Sail.writeReg r v : SailM PUnit) s = .ok () (s.setReg r v) := by
  simp only [Sail.writeReg, writeReg_eq]

/-- MRET compares Sail's privilege with Machine: `RV32_Arch_Model`'s privilege compared with machine. -/
theorem privToSail_beq_machine (p : LIFTRV.Priv) : (privToSail p == Privilege.Machine) = (p == .machine) := by
  cases p <;> rfl

/-- Sail's comparison of two register indices is the comparison of their numbers. -/
theorem regidx_beq_regidx (r q : BitVec 5) : (regidx.Regidx r == regidx.Regidx q) = (r == q) := rfl

/-! ## The reading's configuration -/

/-- An `ISem` outcome as Sail's result (what `sailRun` returns). -/
def sailRes (o : Outcome RV32_Arch_Model.ExceptionType 32) : ExecutionResult := resToSail (toResult o)

/-- **What the reading needs to know about Sail** (`isem_read_table`, `LIFT/ISemRead.lean`): G2's bridge
configuration for the system instructions (`sailBridgeSys`: Sail's instructions, its spellings, the monad by
rewriting, the privilege) with
- the term's expressions read on `RV32_Arch_Model`'s machine (`archIface`, `RV32_Arch_Model.rX_bits`, `misa` and `mstatus`):
  under `Rel`, a read of Sail's state is `RV32_Arch_Model`'s value; the writes are `sailIface`'s, the run `sailRun`;
- Sail's results through `sailRes`;
- the side condition `ReadSide` (with the compressed instructions' `expandC`) and the equations of Sail's actions
  under `Rel` (`hypLemmas`);
- Sail's compressed instructions and register helpers, and the lemmas above (`readSimp`);
- Sail's CSR read and write, MRET's trap return and the CSR callbacks (`actCsrRead`, `actCsrWrite`, `actXret`,
  `noops`). -/
def sailRead : LIFT.ISemReify.ReadConfig :=
  { sailBridgeSys with
    iface := ``archIface
    run := ``sailRun
    regRead := ``RV32_Arch_Model.rX_bits
    csrs := #[0x301, 0x300]
    toResult := ``sailRes
    hypUnfold := #[``ReadSide, ``ReadSideB, ``RV32_Arch_Model.expandC]
    hypLemmas := #[``Rel.rX_bits, ``Rel.readReg_PC, ``Rel.get_arch_pc, ``Rel.get_next_pc, ``Rel.update_elp_state,
      ``Rel.jump_to, ``Rel.is_fiom_active, ``Rel.vmem_read_acc, ``Rel.vmem_write_acc, ``Rel.readReg_priv,
      ``Rel.readReg_mstatus, ``Rel.cE_S, ``Rel.checkCsr]
    readSimp := #[``vreadS, ``vwriteS, ``wX_bits_i, ``setReg_nextPC_i, ``writeReg_apply_r, ``sail_get_Mstatus_TW_eq,
      ``privToSail_beq_machine, ``regidx_beq_regidx,
      ``execute_C_ADDI4SPN, ``execute_C_LW, ``execute_C_SW, ``execute_C_ADDI, ``execute_C_JAL, ``execute_C_LI,
      ``execute_C_ADDI16SP, ``execute_C_LUI, ``execute_C_SRLI, ``execute_C_SRAI, ``execute_C_ANDI, ``execute_C_SUB,
      ``execute_C_XOR, ``execute_C_OR, ``execute_C_AND, ``execute_C_J, ``execute_C_BEQZ, ``execute_C_BNEZ,
      ``execute_C_SLLI, ``execute_C_LWSP, ``execute_C_SWSP, ``execute_C_JR, ``execute_C_JALR, ``execute_C_MV,
      ``execute_C_EBREAK, ``execute_C_ADD, ``execute_C_NOP, ``execute_C_ILLEGAL,
      ``LeanRV32IMC.Functions.creg2reg_idx, ``LeanRV32IMC.Functions.zreg, ``LeanRV32IMC.Functions.ra,
      ``LeanRV32IMC.Functions.sp, ``RV32_Arch_Model.creg2reg_idx, ``RV32_Arch_Model.zreg, ``RV32_Arch_Model.ra, ``RV32_Arch_Model.sp]
    readExclude := #[``wX_bits_eq, ``priv_beq, ``LeanRV32IMC.Functions._get_Mstatus_TW]
    iface2 := ``sailIface
    actCsrRead := ``LeanRV32IMC.Functions.read_CSR
    actCsrWrite := ``LeanRV32IMC.Functions.write_CSR
    csrWriteOk := ``Sail.Result.Ok
    actXret := ``LeanRV32IMC.Functions.exception_handler
    noops := #[``LeanRV32IMC.Functions.csr_id_read_callback, ``LeanRV32IMC.Functions.csr_id_write_callback] }

end LIFTRV32Sail.Sail_Bridge
