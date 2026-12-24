/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `RV32_Arch_Model`: one step

`RV32_Arch_Model` is LIFT's model of RISC-V RV32IMC, read off Sail's model. This module is its top module.

Mirrors Sail's `fetch` (`Fetch.lean`), `run_hart_active` and `try_step` (`Step.lean`), and the
driver loop of the C emulator, which `lift_oracle` follows: `try_step`, and `tick_clock` every
`plat_insns_per_tick` steps that did not wait.

What a step does, as in Sail:
1. `minstret_increment` is set from `mcountinhibit.IR`.
2. A pending, enabled interrupt is taken; otherwise the instruction is fetched (two 16-bit
   parcels, each of which can fault), decoded and executed. `nextPC` is the next instruction
   before `execute`; a jump, a trap or `MRET` moves it.
3. A trap result is handled (`handle_exception`, `exception_handler`).
4. `PC` takes `nextPC`, and `minstret` counts the instruction if it retired and nothing cleared
   `minstret_increment`.

The hart never waits here: `WFI` is a nop (`wait_is_nop WAIT_WFI`), so Sail's `hart_state` stays
`HART_ACTIVE` and `run_hart_waiting` is never called.
-/
import LIFTRV32Sail.RV32_Arch_Model.Exec

namespace LIFTRV32Sail.RV32_Arch_Model

open LIFTRV

/-- Sail's `fetch`: two 16-bit reads; a compressed parcel is the whole instruction. A misaligned
pc faults (bit 0, or bit 1 when C is off); a parcel that cannot be read faults at its address. -/
def fetch (m : Machine) : FetchResult :=
  if access m.pc 0 != 0#1 || (access m.pc 1 != 0#1 && !currentlyEnabled m .Ext_Zca) then
    .F_Error .E_Fetch_Addr_Align m.pc
  else
    match translateAddr m m.pc .InstructionFetch with
    | .Err e => .F_Error e m.pc
    | .Ok ppclo =>
      match mem_read m .InstructionFetch ppclo 2 with
      | .Err e => .F_Error e m.pc
      | .Ok ilo =>
        if isRVC ilo then .F_RVC ilo
        else
          let PC_hi := m.pc + 2#32
          match translateAddr m PC_hi .InstructionFetch with
          | .Err e => .F_Error e PC_hi
          | .Ok ppchi =>
            match mem_read m .InstructionFetch ppchi 2 with
            | .Err e => .F_Error e PC_hi
            | .Ok ihi => .F_Base (ihi ++ ilo)

/-- Sail's `is_landing_pad_expected`: false (`elp` is `NO_LP_EXPECTED`; Zicfilp is off). -/
def is_landing_pad_expected (_m : Machine) : Bool := false

/-- Sail's `run_hart_active`: an interrupt, a fetch failure, or one executed instruction. A
compressed parcel is decoded (`ext_decode_compressed`) and, when C is on (Zca), executed with
`nextPC = pc + 2`; when C is off, it is an illegal instruction, as in Sail. The `C_UNSUPPORTED`
branch (`Step_Unsupported_C`) is unreachable since M4's C slice: no parcel decodes to it. -/
def run_hart_active (m : Machine) : Step × Machine :=
  match dispatchInterrupt m m.priv with
  | some (intr, priv) => (.Step_Pending_Interrupt intr priv, m)
  | none =>
    match fetch m with
    | .F_Error e addr => (.Step_Fetch_Failure addr e, m)
    | .F_RVC h =>
      let instbits : BitVec 32 := h.zeroExtend 32
      let instruction := ext_decode_compressed h
      if currentlyEnabled m .Ext_Zca then
        match instruction with
        | .C_UNSUPPORTED h => (.Step_Unsupported_C h, m)
        | instruction =>
          let m := set_next_pc m (m.pc + 2#32)
          let (r, m) := execute m instruction
          (.Step_Execute r instbits, m)
      else (.Step_Execute .Illegal_Instruction instbits, m)
    | .F_Base w =>
      let instruction := ext_decode m w
      let m := set_next_pc m (m.pc + 4#32)
      let (r, m) := execute m instruction
      (.Step_Execute r w, m)

/-- Sail's `wait_is_nop` (`platform.wfi_is_nop`). -/
def wait_is_nop : WaitReason → Bool
  | .WAIT_WFI => true

/-- The result of `try_step`. -/
inductive TryStep where
  /-- Sail's result: whether the hart now waits (never, here), and the new machine -/
  | stepped (waiting : Bool) (m : Machine)
  /-- a compressed instruction `RV32_Arch_Model` did not model before M4's C slice; unreachable since
  (`Fast_Arch_Proof.try_step_ne_unsupported`) -/
  | unsupported (h : BitVec 16)

/-- Sail's `try_step`. -/
def try_step (m : Machine) : TryStep :=
  let m := { m with minstret_increment := should_inc_minstret m m.priv }
  let (step_val, m) := run_hart_active m
  let handled : Option Machine :=
    match step_val with
    | .Step_Unsupported_C _ => none
    | .Step_Pending_Interrupt intr priv => some (handle_interrupt m intr priv)
    | .Step_Fetch_Failure vaddr e => some (handle_exception m vaddr e)
    | .Step_Execute .Retire_Success _ => some m
    | .Step_Execute (.Trap priv ctl pc) _ =>
      let (pc, m) := exception_handler m priv ctl pc
      some (set_next_pc m pc)
    | .Step_Execute (.Memory_Exception vaddr e) _ => some (handle_exception m vaddr e)
    | .Step_Execute .Illegal_Instruction instbits => some (handle_exception m instbits .E_Illegal_Instr)
    | .Step_Execute (.Enter_Wait _) _ => some m
  match handled, step_val with
  | none, .Step_Unsupported_C h => .unsupported h
  | none, _ => .unsupported 0#16
  | some m, _ =>
    let m := tick_pc m
    let retired : Bool := match step_val with
      | .Step_Execute .Retire_Success _ => true
      | .Step_Execute (.Enter_Wait wr) _ => wait_is_nop wr
      | _ => false
    let m := if retired && m.minstret_increment then
        m.setCsr { m.csr with minstret := m.csr.minstret + 1#64 } else m
    .stepped false m

/-- One iteration of the driver loop (`lift_oracle`, the C emulator): `try_step`, then
`tick_clock` when this is the `plat_insns_per_tick`-th step since the last tick that did not wait.
`insnCnt` counts those steps. `none` on an unsupported instruction (never since M4's C slice:
`Fast_Arch_Proof.driverStep_isSome`). -/
def driverStep (m : Machine) (insnCnt : Nat) : Option (Machine × Nat) :=
  match try_step m with
  | .unsupported _ => none
  | .stepped waiting m =>
    let insnCnt := if waiting then insnCnt else insnCnt + 1
    if insnCnt == plat_insns_per_tick then some (tick_clock m, 0) else some (m, insnCnt)

end LIFTRV32Sail.RV32_Arch_Model
