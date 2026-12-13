/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c stage 1), the bridge: Sail's primitive actions, as the reading steps through them

The reading of Sail's `execute_*` (`pass/ISA/Shared/LIFT/ISemRead.lean`) steps through Sail's monad with equations:
each primitive action Sail's instruction bodies call (a register read, `jump_to`, a data load, the CSR check, …)
as its value and its state, stated through `sailIface64` (`Iface.lean`). Route 1's RV32 bridge proves these
equations under `Rel`, its relation to `Arch_Model`'s machine (`LIFTRVSail/Sail_Bridge/ISemSailReadCfg.lean`). On RV64,
stage 1 reads Sail with Sail's own state as the reference (`sailIface64` for both the expressions and the effects),
so the equations are about Sail alone. They are:
- **proved for every state** (this module): Sail's register write (`wX_bits_i`), its `nextPC` write
  (`set_next_pc_i`), `writeReg` (`writeReg_apply_r`), the reservation's cancel (`cancel_reservation_i`);
- **the fields of `SailPrim s`**, about the state `s` an instruction starts from: the reads of registers, the pc,
  the privilege and `mstatus`; `jump_to` on an even target; the data loads (plain and LR's) on an access whose
  physical read does not fail in Sail's monad (`MemNT`) and the stores (plain and SC's) on one whose physical write
  does not (`WrNT`); the AMO's address, translation and physical accesses on RAM outside the MMIO windows (`RamOK`); the CSR access check; the CSR read and the legalized CSR write of a CSR the check
  accepts; MRET's handler. `SailPrim` is a hypothesis of each per-instruction theorem
  (`Read.lean`, `sail_read64.<NAME>`); it holds of the states the lockstep test visits (`tests/rv64_*`), and
  the fields proved from a well-formed state (`SailPrim.of_wf`, when present) are listed in `README_RV64.md`.

**The side condition** (`ReadSide`): a jump or branch target is even (Sail's `jump_to` asserts it), a load's or
store's physical access does not fail in Sail's monad and faults, if at all, with its access fault (`MemNT`, `WrNT`:
Sail's memory map fails on a byte never written, the ROM's bytes among them), an AMO's address is in RAM outside the
MMIO windows (`RamOK`). The reading does not drop a branch with it: the terms keep
the misaligned traps and the faults.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Iface

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem
open LIFTRV64Sail.ISem (isemSig64 resValidCsr resAddrCsr)

/-! ## The accesses -/

/-- An access width of RV64IMAC's loads and stores (Sail's `width ∈ {1, 2, 4, 8}` of `vmem_read`). -/
def MemW (w : Nat) : Prop := w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8

/-- The fault of a Sail access result, if it has one, is `e`. -/
def ErrIs {α : Type} (r : Sail.Result α ExceptionType) (e : ExceptionType) : Prop := ∀ x, r = .Err x → x = e

/-- Sail's physical data read of `w` bytes at `a` returns, without changing the state (Sail's memory map fails on a
byte never written: every RAM byte present, and no ROM byte, which the oracle's memory does not hold), and its only
fault is the load access fault. -/
def MemNT (s : St) (a : BitVec 64) (w : Nat) : Prop :=
  ∃ r, mem_read (AccessType.Read Data) (.Physaddr a) w false false false s = .ok r s ∧ ErrIs r (.E_Load_Access_Fault ())

/-- Sail's physical data write of `w` bytes at `a` does not fail in Sail's monad, and it succeeds (`Ok true`) or
faults with the store/AMO access fault. -/
def WrNT (s : St) (a : BitVec 64) (w : Nat) : Prop :=
  ∀ d : BitVec (8 * w), ∃ r s', mem_write_value (.Physaddr a) w d false false false s = .ok r s' ∧
    (r = .Ok true ∨ r = .Err (.E_SAMO_Access_Fault ()))

/-- The address `a` is in RAM, aligned to `w` bytes, outside the CLINT and the HTIF window (an AMO's access: in an
MMIO window Sail's read-write access faults with another cause than a plain read). -/
def RamOK (s : St) (a : BitVec 64) (w : Nat) : Prop :=
  0x80000000 ≤ a.toNat ∧ a.toNat + w ≤ 0x100000000 ∧ a.toNat % w = 0 ∧
    within_mmio_readable (.Physaddr a) w s = .ok false s ∧ within_mmio_writable (.Physaddr a) w s = .ok false s

/-! ## Sail's loads and stores, as the reading steps through them -/

/-- **Sail's plain data load** (`vmem_read`, `res` false): the misalignment check, then one read through
`sailIface64` (a fault becomes Sail's `Memory_Exception` at the address). -/
def vreadS (s : St) (vaddr : BitVec 64) (width : Nat) : Sail.Result (BitVec (8 * width)) ExecutionResult :=
  if !(vaddr % BitVec.ofNat 64 width == 0#64) then .Err (.Memory_Exception (.Virtaddr vaddr, .E_Load_Addr_Align ()))
  else match sailIface64.rdMem s width vaddr with
    | .error e => .Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))
    | .ok v => .Ok v

/-- **Sail's plain data store** (`vmem_write`, `res` false): the misalignment check, then one write. -/
def vwriteS (s : St) (vaddr : BitVec 64) (width : Nat) (data : BitVec (8 * width)) :
    EStateM.Result (Sail.Error exception) St (Sail.Result Bool ExecutionResult) :=
  if !(vaddr % BitVec.ofNat 64 width == 0#64) then .ok (.Err (.Memory_Exception (.Virtaddr vaddr, .E_SAMO_Addr_Align ()))) s
  else match sailIface64.wrMem s width vaddr data with
    | (some e, s') => .ok (.Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))) s'
    | (none, s') => .ok (.Ok true) s'

/-- **LR's load** (`vmem_read`, `res` true): the alignment check, one read, then the reservation set at the
address (Sail's `load_reservation`: the address, then the valid bit). -/
def vreadResS (s : St) (vaddr : BitVec 64) (width : Nat) :
    EStateM.Result (Sail.Error exception) St (Sail.Result (BitVec (8 * width)) ExecutionResult) :=
  if !(vaddr % BitVec.ofNat 64 width == 0#64) then .ok (.Err (.Memory_Exception (.Virtaddr vaddr, .E_Load_Addr_Align ()))) s
  else match sailIface64.rdMem s width vaddr with
    | .error e => .ok (.Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))) s
    | .ok v => .ok (.Ok v) (sailIface64.wrCsr (sailIface64.wrCsr s resAddrCsr vaddr) resValidCsr 1#64)

/-- **SC's store** (`vmem_write`, `res` true): the alignment check; without a reservation at the address, no write
and `false`; else one write. -/
def vwriteResS (s : St) (vaddr : BitVec 64) (width : Nat) (data : BitVec (8 * width)) :
    EStateM.Result (Sail.Error exception) St (Sail.Result Bool ExecutionResult) :=
  if !(vaddr % BitVec.ofNat 64 width == 0#64) then .ok (.Err (.Memory_Exception (.Virtaddr vaddr, .E_SAMO_Addr_Align ()))) s
  else if sailIface64.rdCsr s resValidCsr == 1#64 && sailIface64.rdCsr s resAddrCsr == vaddr then
    match sailIface64.wrMem s width vaddr data with
    | (some e, s') => .ok (.Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))) s'
    | (none, s') => .ok (.Ok true) s'
  else .ok (.Ok false) s

/-- An AMO's physical read (`ReadWrite`): one read through `sailIface64`. -/
def amoReadS (s : St) (a : BitVec 64) (width : Nat) :
    EStateM.Result (Sail.Error exception) St (Sail.Result (BitVec (8 * width)) ExceptionType) :=
  match sailIface64.rdMem s width a with
  | .error e => .ok (.Err (excToSail e)) s
  | .ok v => .ok (.Ok v) s

/-- An AMO's physical write: one write through `sailIface64`. -/
def amoWriteS (s : St) (a : BitVec 64) (width : Nat) (data : BitVec (8 * width)) :
    EStateM.Result (Sail.Error exception) St (Sail.Result Bool ExceptionType) :=
  match sailIface64.wrMem s width a data with
  | (some e, s') => .ok (.Err (excToSail e)) s'
  | (none, s') => .ok (.Ok true) s'

/-! ## The equations about the state an instruction starts from -/

/-- **What the reading assumes of Sail's state `s`**: each primitive action of Sail's instruction bodies, as its
value and its state through `sailIface64`. -/
structure SailPrim (s : St) : Prop where
  rX : ∀ r : BitVec 5, rX_bits (regidx.Regidx r) s = .ok (sailRdReg s r) s
  readPC : (PreSail.readReg Register.PC : SailM (BitVec 64)) s = .ok (sailPc s) s
  archPc : get_arch_pc () s = .ok (sailPc s) s
  nextPc : get_next_pc () s = .ok (sailNpc s) s
  priv : (PreSail.readReg Register.cur_privilege : SailM Privilege) s = .ok (privToSail (sailPriv s)) s
  mstatus : (PreSail.readReg Register.mstatus : SailM (BitVec 64)) s = .ok (sailRdCsr s 0x300#12) s
  cES : currentlyEnabled .Ext_S s = .ok false s
  cEU : currentlyEnabled .Ext_U s = .ok false s
  elp : ∀ r, update_elp_state r s = .ok () s
  fiom : is_fiom_active () s = .ok false s
  jump : ∀ t : BitVec 64, t.getLsbD 0 = false →
    jump_to t s = if (t.getLsbD 1 && !(sailRdCsr s 0x301#12).getLsbD 2) = true then
        .ok (ExecutionResult.Memory_Exception (.Virtaddr t, .E_Fetch_Addr_Align ())) s
      else .ok (ExecutionResult.Retire_Success ()) (sailIface64.setPc s t)
  vread : ∀ (rs : BitVec 5) (off : BitVec 64) (w : Nat), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) → MemNT s (sailRdReg s rs + off) w →
    vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      .ok (vreadS s (sailRdReg s rs + off) w) s
  vwrite : ∀ (rs : BitVec 5) (off : BitVec 64) (w : Nat) (data : BitVec (8 * w)), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) →
    WrNT s (sailRdReg s rs + off) w →
    vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      vwriteS s (sailRdReg s rs + off) w data
  vreadRes : ∀ (rs : BitVec 5) (w : Nat) (aq rl : Bool), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) → MemNT s (sailRdReg s rs) w →
    vmem_read (regidx.Regidx rs) 0#64 w (AccessType.Read Data) aq (aq && rl) true s = vreadResS s (sailRdReg s rs) w
  vwriteRes : ∀ (rs : BitVec 5) (w : Nat) (data : BitVec (8 * w)) (aq rl : Bool), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) → WrNT s (sailRdReg s rs) w →
    vmem_write (regidx.Regidx rs) 0#64 w data (AccessType.Write Data) (aq && rl) rl true s =
      vwriteResS s (sailRdReg s rs) w data
  amoAddr : ∀ (rs : BitVec 5) (w : Nat),
    ext_data_get_addr (regidx.Regidx rs) 0#64 (AccessType.ReadWrite (Data, Data)) w s =
      .ok (Ext_DataAddr_Check.Ext_DataAddr_OK (.Virtaddr (sailRdReg s rs))) s
  amoTrans : ∀ a : BitVec 64, translateAddr (.Virtaddr a) (AccessType.ReadWrite (Data, Data)) s =
      .ok (Sail.Result.Ok (.Physaddr a, ())) s
  amoEa : ∀ (a : BitVec 64) (w : Nat) (aq rl : Bool), RamOK s a w →
    mem_write_ea (.Physaddr a) w (aq && rl) rl true s = .ok (Sail.Result.Ok ()) s
  amoRead : ∀ (a : BitVec 64) (w : Nat) (aq rl : Bool), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) → RamOK s a w →
    mem_read (AccessType.ReadWrite (Data, Data)) (.Physaddr a) w aq (aq && rl) true s = amoReadS s a w
  amoWrite : ∀ (a : BitVec 64) (w : Nat) (data : BitVec (8 * w)) (aq rl : Bool), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) → RamOK s a w →
    mem_write_value (.Physaddr a) w data (aq && rl) rl true s = amoWriteS s a w data
  check : ∀ (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool),
    LeanRV64IMAC.Functions.check_CSR c (privToSail p) w s = .ok (sailCheck s c p w) s
  /-- Sail's CSR read of a CSR its check accepts: no failure, the state unchanged. -/
  rdCsr : ∀ (c : BitVec 12) (w : Bool), sailCheck s c (sailPriv s) w = true →
    LeanRV64IMAC.Functions.read_CSR c s = .ok (sailRdCsr s c) s
  /-- Sail's legalized CSR write of a CSR its check accepts for a write: `Ok`, in the state `sailIface64` gives. -/
  wrCsr : ∀ (c : BitVec 12) (v : BitVec 64), sailCheck s c (sailPriv s) true = true →
    ∃ fv, LeanRV64IMAC.Functions.write_CSR c v s = .ok (.Ok fv) (sailWrCsr s c v)
  /-- Sail's MRET handler (`exception_handler … CTL_MRET`) does not fail. -/
  mret : ∃ v s', LeanRV64IMAC.Functions.exception_handler .Machine (ctl_result.CTL_MRET ()) (sailPc s) s = .ok v s'

/-! ## The equations for every state -/

/-- Sail's register-write callback (it computes the register's name for a trace) has no effect. -/
theorem xreg_write_callback_eq (r : regidx) (v : BitVec 64) (s : St) :
    xreg_write_callback r v s = EStateM.Result.ok () s := by
  cases r with
  | Regidx b =>
    simp [xreg_write_callback, reg_name_forwards, encdec_reg_forwards_matches, get_config_use_abi_names,
      xreg_full_write_callback, LeanRV64IMAC.Functions.not, bind, EStateM.bind, pure, EStateM.pure]

/-- `wX` on index `n` (n < 32) always succeeds. -/
theorem wX_ok (s : St) (n : Nat) (hn : n < 32) (v : BitVec 64) : ∃ s', wX (regno.Regno n) v s = .ok () s' := by
  match n, hn with
  | 0, _ => exact ⟨s, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure]⟩
  | 1, _ => exact ⟨s.setReg Register.x1 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 2, _ => exact ⟨s.setReg Register.x2 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 3, _ => exact ⟨s.setReg Register.x3 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 4, _ => exact ⟨s.setReg Register.x4 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 5, _ => exact ⟨s.setReg Register.x5 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 6, _ => exact ⟨s.setReg Register.x6 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 7, _ => exact ⟨s.setReg Register.x7 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 8, _ => exact ⟨s.setReg Register.x8 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 9, _ => exact ⟨s.setReg Register.x9 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 10, _ => exact ⟨s.setReg Register.x10 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 11, _ => exact ⟨s.setReg Register.x11 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 12, _ => exact ⟨s.setReg Register.x12 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 13, _ => exact ⟨s.setReg Register.x13 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 14, _ => exact ⟨s.setReg Register.x14 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 15, _ => exact ⟨s.setReg Register.x15 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 16, _ => exact ⟨s.setReg Register.x16 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 17, _ => exact ⟨s.setReg Register.x17 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 18, _ => exact ⟨s.setReg Register.x18 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 19, _ => exact ⟨s.setReg Register.x19 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 20, _ => exact ⟨s.setReg Register.x20 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 21, _ => exact ⟨s.setReg Register.x21 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 22, _ => exact ⟨s.setReg Register.x22 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 23, _ => exact ⟨s.setReg Register.x23 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 24, _ => exact ⟨s.setReg Register.x24 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 25, _ => exact ⟨s.setReg Register.x25 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 26, _ => exact ⟨s.setReg Register.x26 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 27, _ => exact ⟨s.setReg Register.x27 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 28, _ => exact ⟨s.setReg Register.x28 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 29, _ => exact ⟨s.setReg Register.x29 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 30, _ => exact ⟨s.setReg Register.x30 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | 31, _ => exact ⟨s.setReg Register.x31 v, by simp [wX, regval_into_reg, bind, EStateM.bind, pure, EStateM.pure, writeReg_eq,
      xreg_write_callback_eq]⟩
  | _ + 32, hn => omega

theorem wX_bits_i (s : St) (b : BitVec 5) (v : BitVec 64) :
    wX_bits (regidx.Regidx b) v s = EStateM.Result.ok () (sailIface64.wrReg s b v) := by
  show _ = EStateM.Result.ok () (stateOf (wX_bits (regidx.Regidx b) v) s)
  have hw : ∃ s', wX_bits (regidx.Regidx b) v s = .ok () s' := by
    simpa [wX_bits, Sail.BitVec.toNatInt] using wX_ok s b.toNat b.isLt v
  obtain ⟨s', h⟩ := hw
  simp only [stateOf, h]

theorem set_next_pc_i (s : St) (v : BitVec 64) :
    LeanRV64IMAC.Functions.set_next_pc v s = EStateM.Result.ok () (sailIface64.setPc s v) := by
  simp [LeanRV64IMAC.Functions.set_next_pc, writeReg_eq, sailIface64, Sail.writeReg]

theorem writeReg_apply_r (r : Register) (v : RegisterType r) (s : St) :
    (Sail.writeReg r v : SailM PUnit) s = .ok () (s.setReg r v) := by
  simp only [Sail.writeReg, writeReg_eq]

theorem cancel_reservation_i (s : St) :
    cancel_reservation () s = .ok () (sailIface64.wrCsr s resValidCsr 0#64) := by
  simp [cancel_reservation, writeReg_eq, sailIface64, sailWrCsr, Sail.writeReg]

end LIFTRV64Sail.Sail_Bridge
