/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the `pico` profile is `Arch_Model` on the pico platform (milestone M3b, R1-L6)

`Pico_Profile.lean` defines the `pico` profile, PicoRV32's RV32I with traps that halt, as its own
reference `Pico.ref`. This module relates it to `Arch_Model`, route 1's model of Sail's RISC-V
(proved equal to Sail's model by the bridge, `Sail_Bridge/`), on the pico platform
(`Arch_Model.Platform.pico`: RAM the whole 32-bit space, `misa` I only, reset at 0, no HTIF).

## The definitions

- `archStart img`: `Arch_Model`'s start on the pico platform: pc 0, every register 0, `misa` RV32I
  (`misaPico`), the image's memory (`imageByte`, as `Pico.start`).
- `view a`: the pico state that shows `Arch_Model`'s machine `a`: running at `a.pc`, its word the
  word at `a.pc` kept by `tw`, the registers and the memory.
- `archTxs a`: the record of `Arch_Model`'s step from `a`, a fixed function of that step: the fetch at
  the next pc (or the branch or jump target), in PicoRV32's order; the load or store address
  `Arch_Model` computes, its strobes and the store data in PicoRV32's lanes; and the retirement (pc,
  the word kept by `tw`, whether `Arch_Model`'s step traps). Each response is the memory's word at
  the request's address before the step's store. The bus conventions (`fetch`, `wordAddr`,
  `strobes`, `lanes`, `tw`, `misTarget`) are PicoRV32's; every ISA quantity (the decoded instruction,
  the target, the branch condition, the address, the value, the trap) is `Arch_Model`'s.
- `wordOK w`: the words on which PicoRV32 and RISC-V differ other than by a trap that halts are
  left out: the CSR instructions (Zicsr; PicoRV32 implements no CSR), MRET and WFI (privileged), the
  MISC-MEM words with funct3 001 (FENCE.I, Zifencei), and the MISC-MEM words with funct3 000, fm 1000
  and rs1 = rd = 0 that are not FENCE.TSO (Sail's model rejects them; PicoRV32 runs them as FENCE, as
  RISC-V's FENCE text recommends for reserved fences).
- `stepOK a`: the step's word is `wordOK`, and a store does not write the word at pc + 4 (PicoRV32
  has prefetched it before the store; RISC-V without FENCE.I does not require a fetch to see it, and
  Sail's model fetches after the store).
- `PicoRun n p`: each of the first `n` driver steps of `Arch_Model`'s run from `p` is `stepOK`, and
  none but the last traps.
- `archRecord n p`: the records `archTxs` of those `n` steps, in order; `resetTx img` is the reset
  fetch at the reset pc 0.
-/
import LIFTRVSail.Pico_Profile
import LIFTRVSail.Arch_Model.Step
import LIFTRVSail.Fast_Arch_Proof.Frame

namespace LIFTRVSail.Pico

open LIFT LIFTRV Arch_Model

/-! ## The pico platform's start -/

/-- `misa` on the pico platform: RV32 (MXL = 01) and I. It is `reset_misa`'s value 0x40001104 with M
(bit 12) and C (bit 2) cleared: a hart of this configuration whose software cleared them (`misa` is
writable), or whose reset leaves them clear. -/
def misaPico : BitVec 32 := 0x40000100#32

/-- **`Arch_Model`'s start on the pico platform** for a program image: pc 0, every register 0 (no
`init_boot_requirements`), `misa` = `misaPico`, no HTIF, the memory the image's (`imageByte`, the
memory of `Pico.start`). -/
def archStart (img : HDLProof.Run.Image) : Machine :=
  initOn Platform.pico misaPico 0#32 none (imageByte img)

/-! ## The view -/

/-- **The pico state that shows `Arch_Model`'s machine `a`**: running at `a.pc`, its word the word
at `a.pc` kept by `tw` (PicoRV32 has fetched it), the registers x1..x31 and the memory. -/
def view (a : Machine) : State where
  status := .run
  pc := a.pc
  w := tw (rd32 a.mem a.pc)
  x := Vector.ofFn (fun i : Fin 31 => a.x ⟨i.val + 1, by omega⟩)
  mem := a.mem

/-! ## Arch_Model's step, as PicoRV32 shows it -/

/-- `Arch_Model`'s step traps: `run_hart_active` gives anything but a retirement (an exception, a trap,
an illegal instruction, a fetch fault, an interrupt). -/
def archTraps (a : Machine) : Bool :=
  match (run_hart_active { a with minstret_increment := should_inc_minstret a a.priv }).1 with
  | .Step_Execute .Retire_Success _ => false
  | _ => true

/-- `Arch_Model`'s branch condition (`execute_BTYPE`'s `taken`). -/
def archTaken (op : bop) (a b : BitVec 32) : Bool :=
  match op with
  | .BEQ => a == b
  | .BNE => a != b
  | .BLT => decide (a.toInt < b.toInt)
  | .BGE => decide (a.toInt ≥ b.toInt)
  | .BLTU => decide (a.toNat < b.toNat)
  | .BGEU => decide (a.toNat ≥ b.toNat)

/-- PicoRV32's access width of `Arch_Model`'s byte count (1, 2, 4). -/
def widthOf : Nat → Width
  | 1 => .b
  | 2 => .h
  | _ => .w

/-- The fetch of the word at `t`, answered from `m`. -/
def fetchTx (m : LIFT.Mem) (t : BitVec 32) : Tx := .bus (fetch t) (rd32 m (wordAddr t))

/-- **The record of `Arch_Model`'s step from `a`**, in PicoRV32's order (`Pico_Profile.lean`, rule
5): the requests and the retirement. Every ISA quantity is `Arch_Model`'s: the word fetched at the
pc, its decoding (`ext_decode`), the jump target, the branch condition (`archTaken`, as
`execute_BTYPE`), the effective address (`ext_data_get_addr`), the misalignment check
(`check_misaligned`), the value stored (`rX_bits` of rs2) and whether the step traps (`archTraps`).
Each response is the memory's word before the step's store. -/
def archTxs (a : Machine) : List Tx :=
  let pc := a.pc
  let w := rd32 a.mem pc
  let cm (trap : Bool) : Tx := .commit pc (tw w) trap
  let nxt := pc + 4#32
  if w.extractLsb 1 0 != 0b11#2 then
    -- a compressed parcel, with C off: illegal in both
    [cm true, fetchTx a.mem nxt]
  else
    match ext_decode a w with
    | .JAL imm _ =>
      let t := pc + imm.signExtend 32
      if misTarget t then [cm true, fetchTx a.mem t] else [fetchTx a.mem t, cm false]
    | .JALR imm rs1 _ =>
      let t := updateSubrange (rX_bits a rs1 + imm.signExtend 32) 0 0 0#1
      if misTarget t then [cm true, fetchTx a.mem t] else [fetchTx a.mem t, cm false]
    | .BTYPE imm rs2 rs1 op =>
      let t := pc + imm.signExtend 32
      if !archTaken op (rX_bits a rs1) (rX_bits a rs2) then [fetchTx a.mem nxt, cm false]
      else if misTarget t then [fetchTx a.mem nxt, cm true, fetchTx a.mem t]
      else [fetchTx a.mem nxt, fetchTx a.mem t, cm false]
    | .LOAD imm rs1 _ _ width =>
      let ad := ext_data_get_addr a rs1 (imm.signExtend 32)
      if check_misaligned ad width then [fetchTx a.mem nxt, cm true]
      else
        let q : Req := ⟨false, wordAddr ad, 0, 0⟩
        [fetchTx a.mem nxt, .bus q (rd32 a.mem q.addr), cm false]
    | .STORE imm rs2 rs1 width =>
      let ad := ext_data_get_addr a rs1 (imm.signExtend 32)
      if check_misaligned ad width then [fetchTx a.mem nxt, cm true]
      else
        let q : Req := ⟨false, wordAddr ad, strobes (widthOf width) ad,
          lanes (widthOf width) ad (rX_bits a rs2)⟩
        [fetchTx a.mem nxt, .bus q (rd32 a.mem q.addr), cm false]
    | _ =>
      if archTraps a then [cm true, fetchTx a.mem nxt] else [fetchTx a.mem nxt, cm false]

/-! ## The class -/

/-- **A word PicoRV32 runs as RISC-V does, or on which both trap.** Left out (false):
- SYSTEM: the CSR instructions (funct3 not 000 or 100; Zicsr: PicoRV32 has no CSR), MRET and WFI
  (Sail returns or waits; PicoRV32 traps). ECALL, EBREAK, SRET (illegal without S) and the other
  SYSTEM words trap in both;
- MISC-MEM with funct3 001: FENCE.I and its reserved forms (Zifencei: Sail runs them as no-ops;
  PicoRV32 traps);
- MISC-MEM with funct3 000, fm 1000, rs1 = rd = 0, not FENCE.TSO (Sail: illegal; PicoRV32: FENCE). -/
def wordOK (w : BitVec 32) : Bool :=
  let opc : BitVec 7 := w.extractLsb 6 0
  let f3 : BitVec 3 := w.extractLsb 14 12
  if opc = 0b1110011#7 then
    f3.extractLsb 1 0 == 0#2 && w != 0x30200073#32 && w != 0x10500073#32
  else if opc = 0b0001111#7 then
    if f3 = 1#3 then false
    else if f3 = 0#3 then
      !(w.extractLsb 31 28 == 0b1000#4 && w.extractLsb 19 15 == 0#5 && w.extractLsb 11 7 == 0#5 &&
        w != 0x8330000F#32)
    else true
  else true

/-- A store of the step from `a` does not write the word at pc + 4. -/
def noStoreNext (a : Machine) : Bool :=
  let w := rd32 a.mem a.pc
  if w.extractLsb 1 0 != 0b11#2 then true
  else
    match ext_decode a w with
    | .STORE imm _ rs1 _ => wordAddr (ext_data_get_addr a rs1 (imm.signExtend 32)) != wordAddr (a.pc + 4#32)
    | _ => true

/-- **A step of `Arch_Model` in the pico class**: its word is `wordOK` and its store (if any) does not
write the next word. -/
def stepOK (a : Machine) : Bool := wordOK (rd32 a.mem a.pc) && noStoreNext a

/-- **The pico class on `Arch_Model`'s run**: each of the first `n` driver steps from `p` is `stepOK`,
and none but the last traps. A predicate on `Arch_Model`'s run alone. -/
def PicoRun : Nat → Machine × Nat → Prop
  | 0, _ => True
  | n + 1, (a, i) =>
    stepOK a = true ∧ (n ≠ 0 → archTraps a = false) ∧ ∀ p, driverStep a i = some p → PicoRun n p

/-- The reset fetch: the word at the reset pc 0. -/
def resetTx (img : HDLProof.Run.Image) : Tx := fetchTx (imageByte img) 0#32

/-- **The record of `Arch_Model`'s run**: `archTxs` of each of the first `n` driver steps from `p`. -/
def archRecord : Nat → Machine × Nat → List Tx
  | 0, _ => []
  | n + 1, (a, i) => archTxs a ++ (match driverStep a i with | some p => archRecord n p | none => [])

end LIFTRVSail.Pico
