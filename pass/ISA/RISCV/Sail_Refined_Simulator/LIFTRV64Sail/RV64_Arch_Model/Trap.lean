/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), `RV64_Arch_Model`: traps, MRET, SRET and interrupts

Route 1's RV32 `RV32_Arch_Model/Trap.lean` at RV64's widths (`mcause.IsInterrupt` is bit 63), with Supervisor mode.

Mirrors Sail's `exception_delegatee`, `trap_handler`, `prepare_trap_vector`, `exception_handler`,
`handle_exception`, `handle_interrupt`, `getPendingSet`, `findPendingInterrupt` and
`dispatchInterrupt` (`SysControl.lean`, `SysExceptions.lean`).

Since stage 2 an exception is delegated to Supervisor mode when its `medeleg` bit is set (and S is enabled), unless
the hart runs in Machine mode; an interrupt whose `mideleg` bit is set is pending for Supervisor mode. A
Supervisor trap records `scause`, `stval`, `sepc` and `mstatus.SPP`/`SPIE`/`SIE` and enters `stvec`; SRET returns
to `mstatus.SPP` at `sepc`. Sail's internal errors (a trap delegated to User, an S-mode trap from Machine mode)
are not reachable; `RV64_Arch_Model` leaves the state as it is for them.
-/
import LIFTRV64Sail.RV64_Arch_Model.Vmem

namespace LIFTRV64Sail.RV64_Arch_Model

open LIFTRV

/-- Sail's `exception_delegatee`: Supervisor when the exception's `medeleg` bit is set and S is enabled, never a
lower privilege than the current one. -/
def exception_delegatee (m : Machine) (e : ExceptionType) (p : Priv) : Priv :=
  let idx := (exceptionType_bits_forwards e).toNat
  let super := access m.csr.medeleg idx == 1#1
  let deleg : Priv := if currentlyEnabled m .Ext_S && super then .supervisor else .machine
  if (privLevel_to_bits deleg).toNat < (privLevel_to_bits p).toNat then p else deleg

/-- Sail's `tval`. -/
def tval (excinfo : Option (BitVec 64)) : BitVec 64 :=
  match excinfo with
  | some e => e
  | none => 0#64

/-- Sail's `prepare_trap_vector`: `mtvec` or `stvec` with the cause. `tvec_addr` is `none` only for a reserved
mode, which `legalize_tvec` never stores (Sail: an internal error; `RV64_Arch_Model` uses 0), and User is an internal
error too. -/
def prepare_trap_vector (m : Machine) (p : Priv) (cause : BitVec 64) : BitVec 64 :=
  let tvec := match p with
    | .machine => m.csr.mtvec
    | .supervisor => m.csr.stvec
    | .user => 0#64
  match tvec_addr tvec cause with
  | some epc => epc
  | none => 0#64

/-- Sail's `trap_handler`: record the trap in `mcause`, `mstatus`, `mtval` and `mepc` (Machine) or in `scause`,
`mstatus`, `stval` and `sepc` (Supervisor), enter the delegated privilege, and return the trap vector. -/
def trap_handler (m : Machine) (del_priv : Priv) (intr : Bool) (c : BitVec 6) (pc : BitVec 64)
    (info : Option (BitVec 64)) : BitVec 64 × Machine :=
  match del_priv with
  | .machine =>
    let mcause := updateSubrange m.csr.mcause 63 63 (bool_to_bits intr)
    let mcause := updateSubrange mcause 62 0 (c.zeroExtend 63)
    let mstatus := updateSubrange m.csr.mstatus 7 7 (_get_Mstatus_MIE m.csr.mstatus)
    let mstatus := updateSubrange mstatus 3 3 0#1
    let mstatus := updateSubrange mstatus 12 11 (privLevel_to_bits m.priv)
    let m := { m with
      csr := { m.csr with mcause := mcause, mstatus := mstatus, mtval := tval info, mepc := pc },
      priv := del_priv }
    (prepare_trap_vector m del_priv m.csr.mcause, m)
  | .supervisor =>
    let scause := updateSubrange m.csr.scause 63 63 (bool_to_bits intr)
    let scause := updateSubrange scause 62 0 (c.zeroExtend 63)
    let mstatus := _update_Mstatus_SPIE m.csr.mstatus (_get_Mstatus_SIE m.csr.mstatus)
    let mstatus := _update_Mstatus_SIE mstatus 0#1
    -- Sail: Machine is an internal error (no S-mode trap from Machine mode, `exception_delegatee`)
    let mstatus := _update_Mstatus_SPP mstatus (if m.priv == .supervisor then 1#1 else 0#1)
    let m := { m with
      csr := { m.csr with scause := scause, mstatus := mstatus, stval := tval info, sepc := pc },
      priv := del_priv }
    (prepare_trap_vector m del_priv m.csr.scause, m)
  | .user => (0#64, m)

/-- Sail's `exception_handler`: a trap, `MRET` or `SRET`. -/
def exception_handler (m : Machine) (cur_priv : Priv) (ctl : ctl_result) (pc : BitVec 64) : BitVec 64 × Machine :=
  match ctl with
  | .CTL_TRAP e =>
    let del_priv := exception_delegatee m e.trap cur_priv
    trap_handler m del_priv false (exceptionType_bits_forwards e.trap) pc e.excinfo
  | .CTL_MRET =>
    let mstatus := updateSubrange m.csr.mstatus 3 3 (_get_Mstatus_MPIE m.csr.mstatus)
    let mstatus := updateSubrange mstatus 7 7 1#1
    let priv := privLevel_of_bits (_get_Mstatus_MPP mstatus)
    let m := { m with csr := { m.csr with mstatus := mstatus }, priv := priv }
    let mstatus := updateSubrange m.csr.mstatus 12 11
      (privLevel_to_bits (if currentlyEnabled m .Ext_U then .user else .machine))
    let mstatus := if m.priv != .machine then updateSubrange mstatus 17 17 0#1 else mstatus
    let m := { m with csr := { m.csr with mstatus := mstatus } }
    (get_xepc m .machine, m)
  | .CTL_SRET =>
    let mstatus := _update_Mstatus_SIE m.csr.mstatus (_get_Mstatus_SPIE m.csr.mstatus)
    let mstatus := _update_Mstatus_SPIE mstatus 1#1
    let priv : Priv := if _get_Mstatus_SPP mstatus == 1#1 then .supervisor else .user
    let mstatus := _update_Mstatus_SPP mstatus 0#1
    let mstatus := if priv != .machine then _update_Mstatus_MPRV mstatus 0#1 else mstatus
    let m := { m with csr := { m.csr with mstatus := mstatus }, priv := priv }
    (get_xepc m .supervisor, m)

/-- Sail's `xtval_exception_value`: every exception records its value here (`xtval_nonzero`). -/
def xtval_exception_value (_e : ExceptionType) (excinfo : BitVec 64) : Option (BitVec 64) := some excinfo

/-- Sail's `handle_exception`. -/
def handle_exception (m : Machine) (xtval : BitVec 64) (e : ExceptionType) : Machine :=
  let t : sync_exception := { trap := e, excinfo := xtval_exception_value e xtval }
  let (pc, m) := exception_handler m m.priv (.CTL_TRAP t) m.pc
  set_next_pc m pc

/-- Sail's `handle_interrupt`. -/
def handle_interrupt (m : Machine) (i : InterruptType) (del_priv : Priv) : Machine :=
  let (pc, m) := trap_handler m del_priv true (interruptType_bits_forwards i) m.pc none
  set_next_pc m pc

/-- Sail's `findPendingInterrupt`: the highest-priority pending interrupt. -/
def findPendingInterrupt (ip : BitVec 64) : Option InterruptType :=
  if _get_Minterrupts_MEI ip == 1#1 then some .I_M_External
  else if _get_Minterrupts_MSI ip == 1#1 then some .I_M_Software
  else if _get_Minterrupts_MTI ip == 1#1 then some .I_M_Timer
  else if _get_Minterrupts_SEI ip == 1#1 then some .I_S_External
  else if _get_Minterrupts_SSI ip == 1#1 then some .I_S_Software
  else if _get_Minterrupts_STI ip == 1#1 then some .I_S_Timer
  else none

/-- Sail's `getPendingSet`: the pending, enabled interrupts of Machine (not delegated) or of Supervisor
(delegated by `mideleg`), as the privilege's global enables allow. -/
def getPendingSet (m : Machine) (priv : Priv) : Option (BitVec 64 × Priv) :=
  let mideleg : BitVec 64 := m.csr.mideleg
  let pending_m := m.csr.mip &&& (m.csr.mie &&& ~~~mideleg)
  let pending_s := m.csr.mip &&& (m.csr.mie &&& mideleg)
  let mIE := (priv == .machine && _get_Mstatus_MIE m.csr.mstatus == 1#1) || (priv == .supervisor || priv == .user)
  let sIE := (priv == .supervisor && _get_Mstatus_SIE m.csr.mstatus == 1#1) || priv == .user
  if mIE && pending_m != 0#64 then some (pending_m, .machine)
  else if sIE && pending_s != 0#64 then some (pending_s, .supervisor)
  else none

/-- Sail's `dispatchInterrupt`. -/
def dispatchInterrupt (m : Machine) (priv : Priv) : Option (InterruptType × Priv) :=
  match getPendingSet m priv with
  | none => none
  | some (ip, p) =>
    match findPendingInterrupt ip with
    | none => none
    | some i => some (i, p)

end LIFTRV64Sail.RV64_Arch_Model
