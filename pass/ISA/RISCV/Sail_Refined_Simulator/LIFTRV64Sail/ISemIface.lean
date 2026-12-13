/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c stage 1): `Arch_Model`'s machine as an `ISem` state

As route 1's RV32 `ISemIface.lean`, this module gives the RV64 `Arch_Model`'s machine `ISem`'s interface
(`pass/ISA/Shared/LIFT/ISem.lean`), so that an instruction's term runs on it (`archRun`):
- the pc is `PC`, the fall-through pc Sail's `nextPC`, a pc update `set_next_pc`;
- registers are `rX_bits` and `wX_bits`;
- a memory read is a data read (`mem_read`, `Read`), a write `mem_write_value`, both through the memory map
  (RAM, ROM, the CLINT, HTIF, or an access fault); translation is Bare;
- CSRs are `read_CSR` and `write_CSR`; the privilege is `privLevel_to_bits`, the CSR access check `check_CSR`,
  the return from a trap handler MRET's `exception_handler … CTL_MRET`;
- **the reservation of LR/SC** is read and written as two CSR numbers that no CSR instruction can reach
  (`resValidCsr` 0x8C0, `resAddrCsr` 0x8C1: custom read/write numbers, which `check_CSR` refuses here, so a CSR
  instruction on them is illegal). `ISem` has no other state than the pc, the registers, memory and CSRs; the
  reservation is the one piece of RV64IMAC's state outside them. Sail keeps it in two registers (the intake's RV64
  patch), and its interface (`Sail_Bridge/Iface.lean`) maps the same two numbers to them. Reading the valid bit
  gives 1 or 0.

`toResult` turns an outcome into Sail's `ExecutionResult`, as in RV32.
-/
import LIFT.ISemTable
import LIFTRV64Sail.Arch_Model.Trap

namespace LIFTRV64Sail.ISem

open LIFT.ISem LIFTRV64Sail.Arch_Model LIFTRV

/-- RV64's widths for `ISem`: 64-bit registers, pc and addresses, 5-bit register numbers, 12-bit CSR numbers. -/
abbrev isemSig64 : LIFT.ISem.Sig := { xlen := 64, rw := 5, cw := 12 }

/-- The CSR number the reservation's valid bit is read and written at (not a CSR any instruction reaches). -/
def resValidCsr : BitVec 12 := 0x8C0#12
/-- The CSR number the reservation's address is read and written at. -/
def resAddrCsr : BitVec 12 := 0x8C1#12

/-- `Arch_Model`'s CSR read, with the reservation at its two numbers. -/
def archRdCsr (m : Machine) (c : BitVec 12) : BitVec 64 :=
  if c == resValidCsr then (if m.res_valid then 1#64 else 0#64)
  else if c == resAddrCsr then m.res_addr
  else read_CSR m c

/-- `Arch_Model`'s CSR write, with the reservation at its two numbers. -/
def archWrCsr (m : Machine) (c : BitVec 12) (v : BitVec 64) : Machine :=
  if c == resValidCsr then { m with res_valid := v != 0#64 }
  else if c == resAddrCsr then { m with res_addr := v }
  else (write_CSR m c v).2

/-- The RV64 `Arch_Model`'s machine, seen through `ISem`'s interface. -/
def archIface : Iface isemSig64 ExceptionType Machine where
  pc m := m.pc
  npc m := m.nextPC
  setPc := set_next_pc
  rdReg := rX_bits
  wrReg := wX_bits
  rdMem m n a := match mem_read m .Read a n with
    | .Ok v => .ok v
    | .Err e => .error e
  wrMem m n a v := match mem_write_value m a n v with
    | (.Ok _, m') => (none, m')
    | (.Err e, m') => (some e, m')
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

/-- An `ISem` term run on `Arch_Model`'s machine, in the form of `Arch_Model.execute`'s result. -/
def archRun {Γ : List Ty} (t : Stmt isemSig64 ExceptionType Γ) (env : Env Γ) (m : Machine) :
    ExecutionResult × Machine :=
  let r := t.run archIface env m
  (toResult r.1, r.2)

end LIFTRV64Sail.ISem
