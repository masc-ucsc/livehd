/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c): `RV64_Arch_Model`'s machine as an `ISem` state

As route 1's RV32 `ISemIface.lean`, this module gives the RV64 `RV64_Arch_Model`'s machine `ISem`'s interface
(`pass/ISA/Shared/LIFT/ISem.lean`), so that an instruction's term runs on it (`archRun`):
- the pc is `PC`, the fall-through pc Sail's `nextPC`, a pc update `set_next_pc`;
- registers are `rX_bits` and `wX_bits`;
- **a memory read** is a data read at the address's translation (`xlatPA … Read`: Sail's `translateAddr`, its
  TLB fill dropped), through the memory map (`mem_read`); a translation fault is the read's fault. **A memory
  write** translates for a write, keeps the translation's TLB fill (Sail's `vmem_write_addr` translates before it
  writes), then writes through the memory map (`mem_write_value`); a write of 0 bytes only translates (SC's check
  that its address translates, below);
- CSRs are `read_CSR` and `write_CSR`; the privilege is `privLevel_to_bits`, the CSR access check `check_CSR`,
  the return from a trap handler MRET's `exception_handler … CTL_MRET`;
- **the effects `ISem` has no statement for** are writes to CSR numbers that no CSR instruction reaches (custom
  read/write numbers 0x8C0-0x8C6, which `check_CSR` refuses, so a CSR instruction on them is illegal). `ISem` has
  no other state than the pc, the registers, memory and CSRs. Sail's interface (`Sail_Bridge/Iface.lean`) maps
  the same numbers to the same effects on Sail's state:
  - 0x8C0 `resValidCsr`, 0x8C1 `resAddrCsr`: the reservation of LR/SC (Sail keeps it in two registers, the
    intake's RV64 patch). Reading the valid bit gives 1 or 0. A write of the address stores its translation
    (`xlatPA … Read`): the reservation holds a physical address, as Sail's `load_reservation` does;
  - 0x8C2 `xlatRCsr`, 0x8C3 `xlatRWCsr`: a write of an address is the TLB fill of its translation for a read, or
    for an AMO's read and write (`xlatFill`), as Sail translates before it reads (the loads, LR and the AMOs
    write it before their read);
  - 0x8C4 `resChkCsr`: a write of an address clears the reservation's valid bit unless the reservation is the
    address's translation for a write (SC reads the valid bit after it, then restores it);
  - 0x8C5 `sretCsr`: a write is SRET's part of `exception_handler … CTL_SRET` (its pc is `sepc`'s read);
  - 0x8C6 `sfenceCsr`: a write of `sfenceEnc asid addr` is `flush_TLB asid addr` (SFENCE.VMA).

`toResult` turns an outcome into Sail's `ExecutionResult`, as in RV32.
-/
import LIFT.ISemTable
import LIFTRV64Sail.RV64_Arch_Model.Trap

namespace LIFTRV64Sail.ISem

open LIFT.ISem LIFTRV64Sail.RV64_Arch_Model LIFTRV

/-- RV64's widths for `ISem`: 64-bit registers, pc and addresses, 5-bit register numbers, 12-bit CSR numbers. -/
abbrev isemSig64 : LIFT.ISem.Sig := { xlen := 64, rw := 5, cw := 12 }

/-- The CSR number the reservation's valid bit is read and written at (not a CSR any instruction reaches). -/
def resValidCsr : BitVec 12 := 0x8C0#12
/-- The CSR number the reservation's address is read and written at. -/
def resAddrCsr : BitVec 12 := 0x8C1#12
/-- The CSR number whose write of an address is the TLB fill of its translation for a read. -/
def xlatRCsr : BitVec 12 := 0x8C2#12
/-- The CSR number whose write of an address is the TLB fill of its translation for an AMO (`ReadWrite`). -/
def xlatRWCsr : BitVec 12 := 0x8C3#12
/-- The CSR number whose write of an address checks the reservation against its translation for a write. -/
def resChkCsr : BitVec 12 := 0x8C4#12
/-- The CSR number whose write is SRET's trap return. -/
def sretCsr : BitVec 12 := 0x8C5#12
/-- The CSR number whose write is SFENCE.VMA's TLB flush (`sfenceEnc`). -/
def sfenceCsr : BitVec 12 := 0x8C6#12

/-- SFENCE.VMA's operands in one value: bit 62 an ASID is given, bit 61 an address is given, bits 60..45 the ASID,
bits 44..0 bits 56..12 of the address (the only bits `flush_TLB_Entry` reads). -/
def sfenceEnc (asid : Option (BitVec 16)) (addr : Option (BitVec 64)) : BitVec 64 :=
  let fs : BitVec 1 := match asid with | some _ => 1#1 | none => 0#1
  let fa : BitVec 1 := match addr with | some _ => 1#1 | none => 0#1
  let a : BitVec 45 := match addr with | some v => v.extractLsb 56 12 | none => 0#45
  let s : BitVec 16 := match asid with | some x => x | none => 0#16
  ((fs ++ fa) ++ (s ++ a)).zeroExtend 64

/-- The ASID of `sfenceEnc`'s value. -/
def sfenceAsid (v : BitVec 64) : Option (BitVec 16) := if v.getLsbD 62 then some (v.extractLsb 60 45) else none

/-- The address of `sfenceEnc`'s value (its bits 56..12; the others 0). -/
def sfenceAddr (v : BitVec 64) : Option (BitVec 64) :=
  if v.getLsbD 61 then some (((v.extractLsb 44 0) ++ 0#12).zeroExtend 64) else none

/-- `RV64_Arch_Model`'s CSR read, with the reservation at its two numbers (the other effect numbers read 0). -/
def archRdCsr (m : Machine) (c : BitVec 12) : BitVec 64 :=
  if c == resValidCsr then (if m.res_valid then 1#64 else 0#64)
  else if c == resAddrCsr then m.res_addr
  else if c == xlatRCsr || c == xlatRWCsr || c == resChkCsr || c == sretCsr || c == sfenceCsr then 0#64
  else read_CSR m c

/-- `RV64_Arch_Model`'s CSR write, with the effects at their numbers. -/
def archWrCsr (m : Machine) (c : BitVec 12) (v : BitVec 64) : Machine :=
  if c == resValidCsr then { m with res_valid := v != 0#64 }
  else if c == resAddrCsr then
    { m with res_addr := match xlatPA m v .Read with | .Ok pa => pa | .Err _ => v }
  else if c == xlatRCsr then xlatFill m v .Read
  else if c == xlatRWCsr then xlatFill m v .ReadWrite
  else if c == resChkCsr then
    { m with res_valid := m.res_valid && match xlatPA m v .Write with | .Ok pa => m.res_addr == pa | .Err _ => false }
  else if c == sretCsr then (exception_handler m m.priv .CTL_SRET m.pc).2
  else if c == sfenceCsr then flush_TLB m (sfenceAsid v) (sfenceAddr v)
  else (write_CSR m c v).2

/-- A data read of `n` bytes at the virtual address `a`: its translation for a read (no TLB fill), then the memory
map. -/
def archRdMem (m : Machine) (n : Nat) (a : BitVec 64) : Except ExceptionType (BitVec (8 * n)) :=
  match xlatPA m a .Read with
  | .Err e => .error e
  | .Ok pa => match mem_read m .Read pa n with
    | .Ok v => .ok v
    | .Err e => .error e

/-- A data write of `n` bytes at the virtual address `a`: its translation for a write (with its TLB fill), then the
memory map; 0 bytes: the translation only. -/
def archWrMem (m : Machine) (n : Nat) (a : BitVec 64) (v : BitVec (8 * n)) : Option ExceptionType × Machine :=
  match translateAddr m a .Write with
  | (.Err e, m') => (some e, m')
  | (.Ok pa, m') =>
    if n == 0 then (none, m')
    else match mem_write_value m' pa n v with
      | (.Ok _, m'') => (none, m'')
      | (.Err e, m'') => (some e, m'')

/-- The RV64 `RV64_Arch_Model`'s machine, seen through `ISem`'s interface. -/
def archIface : Iface isemSig64 ExceptionType Machine where
  pc m := m.pc
  npc m := m.nextPC
  setPc := set_next_pc
  rdReg := rX_bits
  wrReg := wX_bits
  rdMem := archRdMem
  wrMem := archWrMem
  rdCsr := archRdCsr
  wrCsr := archWrCsr
  priv m := (privLevel_to_bits m.priv).setWidth 64
  csrOK m c w := check_CSR m c m.priv w
  xret m := exception_handler m m.priv .CTL_MRET m.pc

def trapPriv : ExceptionType → Priv
  | .E_U_EnvCall => .user
  | .E_S_EnvCall => .supervisor
  | _ => .machine

/-- An `ISem` outcome as Sail's `ExecutionResult` (route 1's RV32 `toResult` at 64 bits). -/
def toResult : Outcome ExceptionType 64 → ExecutionResult
  | .retire => .Retire_Success
  | .trap e v => .Memory_Exception v e
  | .illegal => .Illegal_Instruction
  | .wait => .Enter_Wait .WAIT_WFI
  | .trapAt e pc => .Trap (trapPriv e) (.CTL_TRAP { trap := e, excinfo := none }) pc

/-- An `ISem` term run on `RV64_Arch_Model`'s machine, in the form of `RV64_Arch_Model.execute`'s result. -/
def archRun {Γ : List Ty} (t : Stmt isemSig64 ExceptionType Γ) (env : Env Γ) (m : Machine) :
    ExecutionResult × Machine :=
  let r := t.run archIface env m
  (toResult r.1, r.2)

end LIFTRV64Sail.ISem
