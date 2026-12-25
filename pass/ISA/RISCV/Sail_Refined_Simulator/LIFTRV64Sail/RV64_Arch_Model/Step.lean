/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), `RV64_Arch_Model`: one step

`RV64_Arch_Model` is LIFT's model of RISC-V RV64IMAC, read off Sail's model. This module is its top module.

Route 1's RV32 `RV32_Arch_Model/Step.lean` at RV64: Sail's `fetch`, `run_hart_active` and `try_step`, and the driver
loop of the C emulator (`lift_oracle64` follows it): `try_step`, and `tick_clock` every `plat_insns_per_tick` steps.
1. `minstret_increment` is set from `mcountinhibit.IR`.
2. A pending, enabled interrupt is taken; otherwise the instruction is fetched (two 16-bit parcels, each translated
   for an instruction fetch, filling the TLB as Sail does, and each of which can fault), decoded and executed. `nextPC` is the next instruction before `execute`; a jump, a trap or `MRET`
   moves it.
3. A trap result is handled (`handle_exception`, `exception_handler`).
4. `PC` takes `nextPC`, and `minstret` counts the instruction if it retired and nothing cleared
   `minstret_increment`.
The hart never waits here: WFI is a nop (`wait_is_nop WAIT_WFI`).
-/
import LIFTRV64Sail.RV64_Arch_Model.Exec
import LIFTRV64Sail.RV64_Arch_Model.Decode

namespace LIFTRV64Sail.RV64_Arch_Model

open LIFTRV

/-- Sail's `fetch`: two 16-bit reads, each at its translated address (the translation may fill the TLB: the
machine after the fetch); a compressed parcel is the whole instruction. -/
def fetch (m : Machine) : FetchResult × Machine :=
  if access m.pc 0 != 0#1 || (access m.pc 1 != 0#1 && !currentlyEnabled m .Ext_Zca) then
    (.F_Error .E_Fetch_Addr_Align m.pc, m)
  else
    match translateAddr m m.pc .InstructionFetch with
    | (.Err e, m) => (.F_Error e m.pc, m)
    | (.Ok ppclo, m) =>
      match mem_read m .InstructionFetch ppclo 2 with
      | .Err e => (.F_Error e m.pc, m)
      | .Ok ilo =>
        if isRVC ilo then (.F_RVC ilo, m)
        else
          let PC_hi := m.pc + 2#64
          match translateAddr m PC_hi .InstructionFetch with
          | (.Err e, m) => (.F_Error e PC_hi, m)
          | (.Ok ppchi, m) =>
            match mem_read m .InstructionFetch ppchi 2 with
            | .Err e => (.F_Error e PC_hi, m)
            | .Ok ihi => (.F_Base (ihi ++ ilo), m)

/-- Sail's `run_hart_active`: an interrupt, a fetch failure, or one executed instruction. A compressed parcel is
decoded and, when C is on (Zca), executed with `nextPC = pc + 2`; when C is off, it is an illegal instruction. -/
def run_hart_active (m : Machine) : Step × Machine :=
  match dispatchInterrupt m m.priv with
  | some (intr, priv) => (.Step_Pending_Interrupt intr priv, m)
  | none =>
    match fetch m with
    | (.F_Error e addr, m) => (.Step_Fetch_Failure addr e, m)
    | (.F_RVC h, m) =>
      let instbits : BitVec 32 := h.zeroExtend 32
      if currentlyEnabled m .Ext_Zca then
        let m := set_next_pc m (m.pc + 2#64)
        let (r, m) := execute m (ext_decode_compressed h)
        (.Step_Execute r instbits, m)
      else (.Step_Execute .Illegal_Instruction instbits, m)
    | (.F_Base w, m) =>
      let instruction := ext_decode m w
      let m := set_next_pc m (m.pc + 4#64)
      let (r, m) := execute m instruction
      (.Step_Execute r w, m)

def wait_is_nop : WaitReason → Bool
  | .WAIT_WFI => true

/-- Sail's `try_step`: the step's result (for the commit log) and the new machine. -/
def try_step (m : Machine) : Step × Machine :=
  let m := { m with minstret_increment := should_inc_minstret m m.priv }
  let (step_val, m) := run_hart_active m
  let m :=
    match step_val with
    | .Step_Pending_Interrupt intr priv => handle_interrupt m intr priv
    | .Step_Fetch_Failure vaddr e => handle_exception m vaddr e
    | .Step_Execute .Retire_Success _ => m
    | .Step_Execute (.Trap priv ctl pc) _ =>
      let (pc, m) := exception_handler m priv ctl pc
      set_next_pc m pc
    | .Step_Execute (.Memory_Exception vaddr e) _ => handle_exception m vaddr e
    | .Step_Execute .Illegal_Instruction instbits => handle_exception m (instbits.zeroExtend 64) .E_Illegal_Instr
    | .Step_Execute (.Enter_Wait _) _ => m
  let m := tick_pc m
  let retired : Bool := match step_val with
    | .Step_Execute .Retire_Success _ => true
    | .Step_Execute (.Enter_Wait wr) _ => wait_is_nop wr
    | _ => false
  let m := if retired && m.minstret_increment then
      m.setCsr { m.csr with minstret := m.csr.minstret + 1#64 } else m
  (step_val, m)

/-- One iteration of the driver loop: `try_step`, then `tick_clock` when this is the `plat_insns_per_tick`-th step
since the last tick. `insnCnt` counts those steps. -/
def driverStep (m : Machine) (insnCnt : Nat) : Step × Machine × Nat :=
  let (st, m) := try_step m
  let insnCnt := insnCnt + 1
  if insnCnt == plat_insns_per_tick then (st, tick_clock m, 0) else (st, m, insnCnt)

end LIFTRV64Sail.RV64_Arch_Model
