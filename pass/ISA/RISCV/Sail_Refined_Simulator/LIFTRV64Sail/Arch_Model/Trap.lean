/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c stage 1), `Arch_Model`: traps, MRET and interrupts

Route 1's RV32 `Arch_Model/Trap.lean` at RV64's widths (`mcause.IsInterrupt` is bit 63).


Mirrors Sail's `exception_delegatee`, `trap_handler`, `prepare_trap_vector`, `exception_handler`,
`handle_exception`, `handle_interrupt`, `getPendingSet`, `findPendingInterrupt` and
`dispatchInterrupt` (`SysControl.lean`, `SysExceptions.lean`).

Every trap goes to Machine mode here: S mode is off, so nothing is delegated (`medeleg` and
`mideleg` are 0). The privilege `cur_privilege` is Machine, or User after an `MRET` while
`mstatus.MPP` still holds its reset value 0b00 (Sail resets `mstatus` to 0, and its `MRET` then
enters User mode even though U is not supported; `mstatus.MPP` is legal, 0b11, after any write or
trap). Supervisor is never reached; its cases are kept where Sail has them and are marked.
-/
import LIFTRV64Sail.Arch_Model.Mem

namespace LIFTRV64Sail.Arch_Model

open LIFTRV

/-- Sail's `exception_delegatee`. `medeleg` is 0 and S is off, so the result is Machine. -/
def exception_delegatee (m : Machine) (e : ExceptionType) (p : Priv) : Priv :=
  let idx := (exceptionType_bits_forwards e).toNat
  let super := access (0#64 : BitVec 64) idx == 1#1   -- medeleg is 0
  let deleg : Priv := if currentlyEnabled m .Ext_S && super then .supervisor else .machine
  if (privLevel_to_bits deleg).toNat < (privLevel_to_bits p).toNat then p else deleg

/-- Sail's `tval`. -/
def tval (excinfo : Option (BitVec 64)) : BitVec 64 :=
  match excinfo with
  | some e => e
  | none => 0#64

/-- Sail's `prepare_trap_vector` for Machine mode. `tvec_addr` is `none` only for a reserved mode,
which `legalize_tvec` never stores (Sail: an internal error; `Arch_Model` uses 0). -/
def prepare_trap_vector (m : Machine) (_p : Priv) (cause : BitVec 64) : BitVec 64 :=
  match tvec_addr m.csr.mtvec cause with
  | some epc => epc
  | none => 0#64

/-- Sail's `trap_handler`: record the trap in `mcause`, `mstatus`, `mtval` and `mepc`, enter the
delegated privilege, and return the trap vector. Only Machine is reached here (Sail asserts S for
a Supervisor trap; `Arch_Model` leaves the state as it is for the unreachable cases). -/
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
  | .supervisor => (0#64, m)
  | .user => (0#64, m)

/-- Sail's `exception_handler`: a trap, or `MRET`. `CTL_SRET` is never reached here (`SRET` is
illegal without S); `Arch_Model` leaves the state as it is for it. -/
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
  | .CTL_SRET => (0#64, m)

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

/-- Sail's `getPendingSet`. `mideleg` is 0 (Sail asserts it without S). -/
def getPendingSet (m : Machine) (priv : Priv) : Option (BitVec 64 × Priv) :=
  let mideleg : BitVec 64 := 0#64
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

end LIFTRV64Sail.Arch_Model
