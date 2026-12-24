/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), the bridge: Sail's primitive actions, as the reading steps through them

The reading of Sail's `execute_*` (`pass/ISA/Shared/LIFT/ISemRead.lean`) steps through Sail's monad with equations:
each primitive action Sail's instruction bodies call (a register read, `jump_to`, a data load, the CSR check, …)
as its value and its state, stated through `sailIface64` (`Iface.lean`). Route 1's RV32 bridge proves these
equations under `Rel`, its relation to `RV32_Arch_Model`'s machine (`LIFTRV32Sail/Sail_Bridge/ISemSailReadCfg.lean`). On RV64,
the reading takes Sail's own state as the reference (`sailIface64` for both the expressions and the effects),
so the equations are about Sail alone. They are:
- **proved for every state** (this module): Sail's register write (`wX_bits_i`), its `nextPC` write
  (`set_next_pc_i`), `writeReg` (`writeReg_apply_r`), the reservation's cancel (`cancel_reservation_i`);
- **the fields of `SailPrim s`**, about the state `s` an instruction starts from: the reads of registers, the pc,
  the privilege and `mstatus`; whether S and U are enabled (misa's S and U bits) and FIOM is active (the privilege,
  `menvcfg`, `senvcfg`); `jump_to` on an even target; the data loads and stores (plain, LR's and SC's): the
  misalignment check, the translation (a load: the TLB fill of `translateAddr`, then the read at the translated
  address; a store: the translating write; LR: the reservation at the translated address; SC: the translation
  alone, the reservation checked against it, then the write), on an access whose translation is `XlatOK` and whose
  physical read does not fail in Sail's monad and faults only with the load access fault (`XlatNT`, `MemNT`) or whose
  physical write does not fail and succeeds or faults with the store access fault (`XlatWNT`, `WrNT`); the AMO's
  address, its `ReadWrite` translation (the TLB fill) and its physical accesses, when the translation succeeds into
  RAM outside the MMIO windows (`AmoOK`, `RamOK`); the CSR access check; the CSR read and the legalized CSR write of
  a CSR the check accepts; MRET's handler; SRET's handler (the state of `sretCsr`'s write, the pc `sepc`'s read);
  SFENCE.VMA's `flush_TLB` (the state of `sfenceCsr`'s write). `SailPrim` is a hypothesis of each per-instruction
  theorem (`Read.lean`, `sail_read64.<NAME>`); `SailPrim.of_rel` (`PrimRel.lean`) proves it of every Sail state
  related to an `RV64_Arch_Model` machine.

**The side condition** (`ReadSide`): a jump or branch target is even (Sail's `jump_to` asserts it); a load's or
store's translation is `XlatOK` and its physical access does not fail in Sail's monad and faults, if at all, with its
access fault (`XlatNT`, `XlatWNT`: Sail's memory map fails on a byte never written, the ROM's bytes among them); an
AMO's translation succeeds into RAM outside the MMIO windows (`AmoOK`). The memory fields take the access width
first (`w ∈ {1, 2, 4, 8}`). The reading does not drop a branch with it: the terms keep the misaligned traps, the page
faults and the access faults.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Iface

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFT.ISem
open LIFTRV64Sail.ISem (isemSig64 resValidCsr resAddrCsr xlatRCsr xlatRWCsr resChkCsr sretCsr sfenceCsr sfenceEnc)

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

/-! ## Translation

`ISem` has no statement for an address translation, so a term translates once per access it makes (`ISemIface.lean`:
a TLB fill before a read, the write's own translation, SC's check against its translation), where Sail's instruction
translates once. The reading therefore needs these facts of Sail's translation of the instruction's address (each a
fact of Sail's TLB: a translation that walks fills the entry it found, and a second translation hits that entry or
walks to the same leaf and fills the same entry). -/

/-- Sail's translation of `va` for `acc` on `s` does not fail in Sail's monad, and its state (the TLB fill,
`sailFill`) is `s` with Sail's TLB register set (to its old value when nothing is filled). -/
def XlatFrame (s : St) (va : BitVec 64) (acc : AccessType Unit) : Prop :=
  ∃ r t, translateAddr (.Virtaddr va) acc s = .ok r (s.setReg Register.tlb t)

/-- **A data access's translation, as the reading needs it**: `XlatFrame`; translating again on the fill gives the
same result and leaves the fill; its fault, if any, is one `RV64_Arch_Model` names (`excOfSail`, then `excToSail`, gives
it back: the page faults and the access faults of the access types); and its physical address keeps the page offset
(the low 12 bits; LR's and SC's physical accesses check the physical address's alignment). -/
def XlatOK (s : St) (va : BitVec 64) (acc : AccessType Unit) : Prop :=
  XlatFrame s va acc ∧
  (∀ r, translateAddr (.Virtaddr va) acc s = .ok r (sailFill s va acc) →
    translateAddr (.Virtaddr va) acc (sailFill s va acc) = .ok r (sailFill s va acc)) ∧
  (∀ e, sailXlat s va acc = .Err e → excToSail (excOfSail e) = e) ∧
  ∀ pa, sailXlat s va acc = .Ok pa → pa.toNat % 4096 = va.toNat % 4096

/-- A load's (and LR's) side condition: its translation for a read is `XlatOK`, and the physical read of `w` bytes at
the translated address, on the fill, is `MemNT`. -/
def XlatNT (s : St) (va : BitVec 64) (w : Nat) : Prop :=
  XlatOK s va (AccessType.Read Data) ∧
  ∀ pa, sailXlat s va (AccessType.Read Data) = .Ok pa → MemNT (sailFill s va (AccessType.Read Data)) pa w

/-- A store's (and SC's) side condition: its translation for a write is `XlatOK`, and the physical write of `w` bytes
at the translated address, on the fill, is `WrNT`. -/
def XlatWNT (s : St) (va : BitVec 64) (w : Nat) : Prop :=
  XlatOK s va (AccessType.Write Data) ∧
  ∀ pa, sailXlat s va (AccessType.Write Data) = .Ok pa → WrNT (sailFill s va (AccessType.Write Data)) pa w

/-- An AMO's `ReadWrite` translation of `va` succeeds (`XlatFrame`), and on its fill a translation for a read and one
for a write find the same physical address and leave the fill (the AMO's term reads and writes through translating
accesses after the fill). -/
def AmoXlat (s : St) (va : BitVec 64) : Prop :=
  XlatFrame s va (AccessType.ReadWrite (Data, Data)) ∧
  ∃ pa, translateAddr (.Virtaddr va) (AccessType.ReadWrite (Data, Data)) s =
      .ok (.Ok (.Physaddr pa, ())) (sailFill s va (AccessType.ReadWrite (Data, Data))) ∧
    translateAddr (.Virtaddr va) (AccessType.Read Data) (sailFill s va (AccessType.ReadWrite (Data, Data))) =
      .ok (.Ok (.Physaddr pa, ())) (sailFill s va (AccessType.ReadWrite (Data, Data))) ∧
    translateAddr (.Virtaddr va) (AccessType.Write Data) (sailFill s va (AccessType.ReadWrite (Data, Data))) =
      .ok (.Ok (.Physaddr pa, ())) (sailFill s va (AccessType.ReadWrite (Data, Data)))

/-- The physical address of an AMO's translation (0 when it fails). -/
def amoPA (s : St) (va : BitVec 64) : BitVec 64 :=
  match sailXlat s va (AccessType.ReadWrite (Data, Data)) with
  | .Ok pa => pa
  | .Err _ => 0#64

/-- An AMO's side condition: its translation is `AmoXlat`, and the translated address is in RAM outside the MMIO
windows, aligned to `w` bytes, on the fill (`RamOK`). -/
def AmoOK (s : St) (va : BitVec 64) (w : Nat) : Prop :=
  AmoXlat s va ∧ RamOK (sailFill s va (AccessType.ReadWrite (Data, Data))) (amoPA s va) w

/-! ## Sail's loads and stores, as the reading steps through them -/

/-- **Sail's plain data load** (`vmem_read`, `res` false): the misalignment check, the TLB fill of the translation for
a read (`xlatRCsr`), then one read through `sailIface64` (a fault becomes Sail's `Memory_Exception` at the
address). -/
def vreadS (s : St) (vaddr : BitVec 64) (width : Nat) :
    EStateM.Result (Sail.Error exception) St (Sail.Result (BitVec (8 * width)) ExecutionResult) :=
  if !(vaddr % BitVec.ofNat 64 width == 0#64) then .ok (.Err (.Memory_Exception (.Virtaddr vaddr, .E_Load_Addr_Align ()))) s
  else
    let s1 := sailIface64.wrCsr s xlatRCsr vaddr
    match sailIface64.rdMem s1 width vaddr with
    | .error e => .ok (.Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))) s1
    | .ok v => .ok (.Ok v) s1

/-- **Sail's plain data store** (`vmem_write`, `res` false): the misalignment check, then one translating write. -/
def vwriteS (s : St) (vaddr : BitVec 64) (width : Nat) (data : BitVec (8 * width)) :
    EStateM.Result (Sail.Error exception) St (Sail.Result Bool ExecutionResult) :=
  if !(vaddr % BitVec.ofNat 64 width == 0#64) then .ok (.Err (.Memory_Exception (.Virtaddr vaddr, .E_SAMO_Addr_Align ()))) s
  else match sailIface64.wrMem s width vaddr data with
    | (some e, s') => .ok (.Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))) s'
    | (none, s') => .ok (.Ok true) s'

/-- **LR's load** (`vmem_read`, `res` true): the alignment check, the TLB fill, one read, then the reservation set at
the translated address (Sail's `load_reservation`: the address, then the valid bit). -/
def vreadResS (s : St) (vaddr : BitVec 64) (width : Nat) :
    EStateM.Result (Sail.Error exception) St (Sail.Result (BitVec (8 * width)) ExecutionResult) :=
  if !(vaddr % BitVec.ofNat 64 width == 0#64) then .ok (.Err (.Memory_Exception (.Virtaddr vaddr, .E_Load_Addr_Align ()))) s
  else
    let s1 := sailIface64.wrCsr s xlatRCsr vaddr
    match sailIface64.rdMem s1 width vaddr with
    | .error e => .ok (.Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))) s1
    | .ok v => .ok (.Ok v) (sailIface64.wrCsr (sailIface64.wrCsr s1 resAddrCsr vaddr) resValidCsr 1#64)

/-- **SC's store** (`vmem_write`, `res` true): the alignment check; the translation for a write (a write of 0 bytes:
its fault, or its TLB fill); the reservation checked against the translated address (`resChkCsr`'s write, the valid
bit read, then restored to its value before the instruction); without a match no write and `false`; else one write. -/
def vwriteResS (s : St) (vaddr : BitVec 64) (width : Nat) (data : BitVec (8 * width)) :
    EStateM.Result (Sail.Error exception) St (Sail.Result Bool ExecutionResult) :=
  if !(vaddr % BitVec.ofNat 64 width == 0#64) then .ok (.Err (.Memory_Exception (.Virtaddr vaddr, .E_SAMO_Addr_Align ()))) s
  else match sailIface64.wrMem s 0 vaddr 0#0 with
    | (some e, s1) => .ok (.Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))) s1
    | (none, s1) =>
      let s2 := sailIface64.wrCsr s1 resChkCsr vaddr
      let s3 := sailIface64.wrCsr s2 resValidCsr (sailIface64.rdCsr s resValidCsr)
      if sailIface64.rdCsr s2 resValidCsr == 1#64 then
        match sailIface64.wrMem s3 width vaddr data with
        | (some e, s4) => .ok (.Err (.Memory_Exception (.Virtaddr vaddr, excToSail e))) s4
        | (none, s4) => .ok (.Ok true) s4
      else .ok (.Ok false) s3

/-- An AMO's physical read (`ReadWrite`): one read through `sailIface64` at the virtual address, on the state after
the AMO's translation (the TLB holds the translation, so the read's translation finds the same address). -/
def amoReadS (s : St) (a : BitVec 64) (width : Nat) :
    EStateM.Result (Sail.Error exception) St (Sail.Result (BitVec (8 * width)) ExceptionType) :=
  match sailIface64.rdMem s width a with
  | .error e => .ok (.Err (excToSail e)) s
  | .ok v => .ok (.Ok v) s

/-- An AMO's physical write: one write through `sailIface64` at the virtual address. -/
def amoWriteS (s : St) (a : BitVec 64) (width : Nat) (data : BitVec (8 * width)) :
    EStateM.Result (Sail.Error exception) St (Sail.Result Bool ExceptionType) :=
  match sailIface64.wrMem s width a data with
  | (some e, s') => .ok (.Err (excToSail e)) s'
  | (none, s') => .ok (.Ok true) s'

/-! ## The equations about the state an instruction starts from -/

/-- Whether FIOM is active (Sail's `is_fiom_active`): never in Machine mode, `menvcfg.FIOM` in Supervisor mode,
`menvcfg.FIOM` or `senvcfg.FIOM` in User mode. -/
def sailFiom (s : St) : Bool :=
  (sailPriv s == .supervisor && (sailRdCsr s 0x30A#12).getLsbD 0) ||
  (sailPriv s == .user && ((sailRdCsr s 0x30A#12).getLsbD 0 || (sailRdCsr s 0x10A#12).getLsbD 0))

/-- **What the reading assumes of Sail's state `s`**: each primitive action of Sail's instruction bodies, as its
value and its state through `sailIface64`. -/
structure SailPrim (s : St) : Prop where
  rX : ∀ r : BitVec 5, rX_bits (regidx.Regidx r) s = .ok (sailRdReg s r) s
  readPC : (PreSail.readReg Register.PC : SailM (BitVec 64)) s = .ok (sailPc s) s
  archPc : get_arch_pc () s = .ok (sailPc s) s
  nextPc : get_next_pc () s = .ok (sailNpc s) s
  priv : (PreSail.readReg Register.cur_privilege : SailM Privilege) s = .ok (privToSail (sailPriv s)) s
  mstatus : (PreSail.readReg Register.mstatus : SailM (BitVec 64)) s = .ok (sailRdCsr s 0x300#12) s
  /-- S is enabled when misa.S is set (S is supported; Zicsr is on). -/
  cES : currentlyEnabled .Ext_S s = .ok ((sailRdCsr s 0x301#12).getLsbD 18) s
  /-- U is enabled when misa.U is set. -/
  cEU : currentlyEnabled .Ext_U s = .ok ((sailRdCsr s 0x301#12).getLsbD 20) s
  elp : ∀ r, update_elp_state r s = .ok () s
  fiom : is_fiom_active () s = .ok (sailFiom s) s
  jump : ∀ t : BitVec 64, t.getLsbD 0 = false →
    jump_to t s = if (t.getLsbD 1 && !(sailRdCsr s 0x301#12).getLsbD 2) = true then
        .ok (ExecutionResult.Memory_Exception (.Virtaddr t, .E_Fetch_Addr_Align ())) s
      else .ok (ExecutionResult.Retire_Success ()) (sailIface64.setPc s t)
  vread : ∀ (rs : BitVec 5) (off : BitVec 64) (w : Nat), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) →
    XlatNT s (sailRdReg s rs + off) w →
    vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s = vreadS s (sailRdReg s rs + off) w
  vwrite : ∀ (rs : BitVec 5) (off : BitVec 64) (w : Nat) (data : BitVec (8 * w)), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) →
    XlatWNT s (sailRdReg s rs + off) w →
    vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      vwriteS s (sailRdReg s rs + off) w data
  vreadRes : ∀ (rs : BitVec 5) (w : Nat) (aq rl : Bool), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) →
    XlatNT s (sailRdReg s rs) w →
    vmem_read (regidx.Regidx rs) 0#64 w (AccessType.Read Data) aq (aq && rl) true s = vreadResS s (sailRdReg s rs) w
  vwriteRes : ∀ (rs : BitVec 5) (w : Nat) (data : BitVec (8 * w)) (aq rl : Bool), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) →
    XlatWNT s (sailRdReg s rs) w →
    vmem_write (regidx.Regidx rs) 0#64 w data (AccessType.Write Data) (aq && rl) rl true s =
      vwriteResS s (sailRdReg s rs) w data
  amoAddr : ∀ (rs : BitVec 5) (w : Nat),
    ext_data_get_addr (regidx.Regidx rs) 0#64 (AccessType.ReadWrite (Data, Data)) w s =
      .ok (Ext_DataAddr_Check.Ext_DataAddr_OK (.Virtaddr (sailRdReg s rs))) s
  /-- A register read after an AMO's translation (Sail reads rs2 and rd after it; the TLB fill changes no
  register). -/
  rXrw : ∀ (r : BitVec 5) (a : BitVec 64), AmoXlat s a → rX_bits (regidx.Regidx r) (sailIface64.wrCsr s xlatRWCsr a) =
    .ok (sailRdReg s r) (sailIface64.wrCsr s xlatRWCsr a)
  amoTrans : ∀ a : BitVec 64, AmoXlat s a →
    translateAddr (.Virtaddr a) (AccessType.ReadWrite (Data, Data)) s =
      .ok (Sail.Result.Ok (.Physaddr (amoPA s a), ())) (sailIface64.wrCsr s xlatRWCsr a)
  amoEa : ∀ (a : BitVec 64) (w : Nat) (aq rl : Bool), AmoXlat s a →
    RamOK (sailFill s a (AccessType.ReadWrite (Data, Data))) (amoPA s a) w →
    mem_write_ea (.Physaddr (amoPA s a)) w (aq && rl) rl true (sailIface64.wrCsr s xlatRWCsr a) =
      .ok (Sail.Result.Ok ()) (sailIface64.wrCsr s xlatRWCsr a)
  amoRead : ∀ (a : BitVec 64) (w : Nat) (aq rl : Bool), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) → AmoXlat s a →
    RamOK (sailFill s a (AccessType.ReadWrite (Data, Data))) (amoPA s a) w →
    mem_read (AccessType.ReadWrite (Data, Data)) (.Physaddr (amoPA s a)) w aq (aq && rl) true
        (sailIface64.wrCsr s xlatRWCsr a) = amoReadS (sailIface64.wrCsr s xlatRWCsr a) a w
  amoWrite : ∀ (a : BitVec 64) (w : Nat) (data : BitVec (8 * w)) (aq rl : Bool), (w = 1 ∨ w = 2 ∨ w = 4 ∨ w = 8) →
    AmoXlat s a → RamOK (sailFill s a (AccessType.ReadWrite (Data, Data))) (amoPA s a) w →
    mem_write_value (.Physaddr (amoPA s a)) w data (aq && rl) rl true (sailIface64.wrCsr s xlatRWCsr a) =
      amoWriteS (sailIface64.wrCsr s xlatRWCsr a) a w data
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
  /-- Sail's SRET handler (`exception_handler … CTL_SRET`, at any privilege argument: the handler reads neither it nor
  its pc argument): the pc `sepc`'s read, the state `sretCsr`'s write. -/
  sret : ∀ p : Privilege, LeanRV64IMAC.Functions.exception_handler p (ctl_result.CTL_SRET ()) (sailPc s) s =
    .ok (sailRdCsr s 0x141#12) (sailIface64.wrCsr s sretCsr 0#64)
  /-- SFENCE.VMA's `flush_TLB`: the state of `sfenceCsr`'s write of its operands. -/
  flush : ∀ (asid : Option (BitVec 16)) (addr : Option (BitVec 64)),
    flush_TLB asid addr s = .ok () (sailIface64.wrCsr s sfenceCsr (sfenceEnc asid addr))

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
