/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the engine `arch`: a driver step that gives the bytes it can write

After each step, the engine `arch` (`Engine.lean`) folds the bytes the step can write into its page table
(`Pages.lean`). Those are the bytes of the step's store: none unless the step runs a store (a 32-bit one, or C.SW or
C.SWSP, whose base instruction `expandC` is a store). Read from the machine before the step
(`Fast_Engine.footprint`), they cost a second fetch and a second decode of the instruction the step has just run.
`driverStepFP` takes them from the step itself: it is `RV32_Arch_Model.driverStep` written as three parts, and the
first part also gives the bytes of the store of the instruction it decoded.

- `storeBytes m i`: the bytes the instruction `i` can write when it runs on the machine `m`: those of its store when
  its base instruction (`expandC i`) is a store, else none;
- `runHartFP m`: `run_hart_active m` (an interrupt, a fetch failure, or one fetched, decoded and executed
  instruction), and `storeBytes` of the instruction it executed, on the machine it executed it on (none when it
  executed none);
- `tryStepAfter r`: the rest of `try_step`, from `run_hart_active`'s result `r`;
- `driverStepAfter t n`: the rest of `driverStep`, from `try_step`'s result `t`;
- `driverStepFP m n`: `driverStep m n` from these parts, and `runHartFP`'s bytes.

The proofs (`Arch_Engine/Fold.lean`, kernel-only): `try_step` and `driverStep` are these parts (`try_step_eq`,
`driverStep_eq`, by definition) and `runHartFP`'s step is `run_hart_active` (`runHartFP_fst`), so `driverStepFP`'s
step is `driverStep` (`driverStepFP_fst`); the step changes memory only at `driverStepFP`'s bytes
(`driverStepFP_frame`).
-/
import LIFTRV32Sail.RV32_Arch_Model.Step

namespace LIFTRV32Sail.Arch_Engine

open LIFTRV LIFTRV32Sail.RV32_Arch_Model

/-- The bytes the instruction `i` can write when it runs on `m`: the bytes of its store, when its base instruction
(`expandC i`: itself, or the base instruction of a compressed one) is a store; else none. -/
def storeBytes (m : Machine) (i : Instr) : List Nat :=
  match expandC i with
  | .STORE imm _ rs1 width => (List.range width).map ((rX_bits m rs1 + imm.signExtend 32).toNat + ·)
  | _ => []

/-- `run_hart_active m`, and the bytes its instruction can write (`storeBytes` of the instruction it decoded, on the
machine it executes it on; none for an interrupt, a fetch failure, an unsupported or an illegal parcel). The
instruction is fetched and decoded once. -/
def runHartFP (m : Machine) : (Step × Machine) × List Nat :=
  match dispatchInterrupt m m.priv with
  | some (intr, priv) => ((.Step_Pending_Interrupt intr priv, m), [])
  | none =>
    match fetch m with
    | .F_Error e addr => ((.Step_Fetch_Failure addr e, m), [])
    | .F_RVC h =>
      let instbits : BitVec 32 := h.zeroExtend 32
      let instruction := ext_decode_compressed h
      if currentlyEnabled m .Ext_Zca then
        match instruction with
        | .C_UNSUPPORTED h => ((.Step_Unsupported_C h, m), [])
        | instruction =>
          let m := set_next_pc m (m.pc + 2#32)
          let (r, m') := execute m instruction
          ((.Step_Execute r instbits, m'), storeBytes m instruction)
      else ((.Step_Execute .Illegal_Instruction instbits, m), [])
    | .F_Base w =>
      let instruction := ext_decode m w
      let m := set_next_pc m (m.pc + 4#32)
      let (r, m') := execute m instruction
      ((.Step_Execute r w, m'), storeBytes m instruction)

/-- The rest of Sail's `try_step` after `run_hart_active`, from its result (`try_step_eq`). -/
def tryStepAfter (r : Step × Machine) : TryStep :=
  let (step_val, m) := r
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

/-- The rest of the driver step after `try_step`, from its result (`driverStep_eq`). -/
def driverStepAfter (t : TryStep) (insnCnt : Nat) : Option (Machine × Nat) :=
  match t with
  | .unsupported _ => none
  | .stepped waiting m =>
    let insnCnt := if waiting then insnCnt else insnCnt + 1
    if insnCnt == plat_insns_per_tick then some (tick_clock m, 0) else some (m, insnCnt)

/-- **The driver step with the bytes it can write**: `driverStep m n` (`driverStepFP_fst`), and the bytes of the store
of the instruction the step executed (`runHartFP`), the only bytes it can change (`driverStepFP_frame`). -/
def driverStepFP (m : Machine) (n : Nat) : Option (Machine × Nat) × List Nat :=
  let r := runHartFP { m with minstret_increment := should_inc_minstret m m.priv }
  (driverStepAfter (tryStepAfter r.1) n, r.2)

end LIFTRV32Sail.Arch_Engine
