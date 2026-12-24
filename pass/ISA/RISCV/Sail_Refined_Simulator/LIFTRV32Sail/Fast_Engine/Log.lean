/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine`: loading a program, and the commit log

`load` puts a program image into pages and starts `Fast_Engine` as `RV32_Arch_Model.init` does (`Fast_Engine.init`).

`logRun` runs `Fast_Engine` one step at a time and writes one line per retired instruction, in the format
of Spike's `--log-commits` (`formats/commit_log.md`):

    core   0: <priv> 0x<pc> (0x<insn>)[ x<rd> 0x<value>][ c<n>_<name> 0x<value>]...[ mem 0x<addr>[ 0x<value>]]

- `<priv>` is the privilege the instruction ran in (3 Machine, 0 User);
- the register written (not x0), with its new value;
- the CSRs written, by number and name: a CSR instruction's own CSR when it writes it, with the
  value Sail's `write_CSR` returns (the value stored, as Sail's trace prints it: for `tselect` the
  stored value, not its complement that reads give); `mstatus` and `mstatush` for MRET, as they read
  after it;
- a load's address (`mem 0x<addr>`), or a store's address and value (as many hex digits as bytes
  stored, two each).

A compressed instruction (milestone M4) has `<insn>` of 4 hex digits, and the items of its base
instruction (`RV32_Arch_Model.expandC`: C.LW is a load, C.SW a store, C.JAL and C.JALR write x1, C.MV, C.LI, ...
write their register).

A step that does not retire an instruction (an interrupt, or an instruction that traps) has no
line, as in Spike. The line is `commitLineOf` on `RV32_Arch_Model`'s state before the step, so every engine
(`LIFTRV32Sail/Engine.lean`) writes the same log; `lift_run` writes it with `IsaEngine.logRun`. The state comes from `Fast_Engine`; `RV32_Arch_Model` only says which instruction the step ran
and whether it retired (`RV32_Arch_Model.run_hart_active` on the view), and gives the CSR values (Sail's
`write_CSR` on the state before the instruction, before the step's clock tick, as Sail's trace
prints them).
-/
import HDLProof.Run.Image
import LIFTRV32Sail.Fast_Engine.Step

namespace LIFTRV32Sail.Fast_Engine

open LIFTRV

/-- The pages holding a program image (bytes at or above 2^32 are dropped). -/
def pagesOf (img : HDLProof.Run.Image) : Pages := Id.run do
  let mut p := emptyPages
  for seg in img.segments do
    p := writeBytesFrom p seg.addr seg.bytes seg.memsz
  return p

/-- The start state for a program image, with HTIF at `tohost` when given. -/
def load (img : HDLProof.Run.Image) (tohost : Option Nat) : M :=
  init img.entry.toUInt32 (tohost.map (·.toUInt64)) (pagesOf img)

/-- `n` in hex with `d` digits (more when `n` needs them), with `0x`. -/
def hexW (n d : Nat) : String :=
  let s := String.ofList (Nat.toDigits 16 n)
  "0x" ++ String.ofList (List.replicate (d - s.length) '0') ++ s

/-- The names Spike and Sail give the CSRs this configuration can write. -/
def csrName : Nat → String
  | 0x300 => "mstatus" | 0x301 => "misa" | 0x304 => "mie" | 0x305 => "mtvec" | 0x310 => "mstatush"
  | 0x320 => "mcountinhibit" | 0x340 => "mscratch" | 0x341 => "mepc" | 0x342 => "mcause"
  | 0x343 => "mtval" | 0x344 => "mip" | 0x7A0 => "tselect" | 0xB00 => "mcycle" | 0xB02 => "minstret"
  | 0xB80 => "mcycleh" | 0xB82 => "minstreth" | n => s!"csr{hexW n 3}"

/-- Register `r` (0..31) of a state. -/
def xOf (m : M) (r : Nat) : UInt32 := rget m.x (Reg.ofLow r.toUInt32)

def privNum : Priv → Nat
  | .user => 0 | .supervisor => 1 | .machine => 3

/-- The log line of a step from `RV32_Arch_Model`'s state `a`, if it retired an instruction; `xAfter r` is
register `r` after the step (1 ≤ r ≤ 31). Every engine's log line is this one, on its view. -/
def commitLineOf (a : RV32_Arch_Model.Machine) (xAfter : Nat → UInt32) : Option String :=
  let a0 : RV32_Arch_Model.Machine := { a with minstret_increment := RV32_Arch_Model.should_inc_minstret a a.priv }
  match RV32_Arch_Model.run_hart_active a0 with
  | (.Step_Execute r w, a1) =>
    let retired := match r with
      | .Retire_Success => true
      | .Enter_Wait _ => true
      | _ => false
    if !retired then none else
    let insn := if w.toNat < 0x10000 && w.toNat &&& 3 != 3 then hexW w.toNat 4 else hexW w.toNat 8
    let head := s!"core   0: {privNum a.priv} {hexW a.pc.toNat 8} ({insn})"
    let rvc := w.toNat < 0x10000 && w.toNat &&& 3 != 3
    -- the instruction, as the step decoded it; a compressed one by its base instruction
    let i := if rvc then RV32_Arch_Model.expandC (RV32_Arch_Model.ext_decode_compressed (w.extractLsb 15 0)) else RV32_Arch_Model.ext_decode a0 w
    let reg (rd : BitVec 5) : String :=
      if rd.toNat == 0 then "" else
      let r := s!"x{rd.toNat}"
      s!" {r}{String.ofList (List.replicate (3 - r.length) ' ')} {hexW (xAfter rd.toNat).toNat 8}"
    let csrR (c : BitVec 12) : String := s!" c{c.toNat}_{csrName c.toNat} {hexW (RV32_Arch_Model.read_CSR a1 c).toNat 8}"
    -- Sail's `doCSR`: the value written, then `write_CSR`'s result, on the state before `execute`
    let pre := RV32_Arch_Model.set_next_pc a0 (a0.pc + 4#32)
    let csrW (c : BitVec 12) (src : BitVec 32) (rd : BitVec 5) (op : RV32_Arch_Model.csrop) (write : Bool) : String :=
      if !write then "" else
      let old := if op == .CSRRW && rd == 0#5 then 0#32 else RV32_Arch_Model.read_CSR pre c
      let v := match op with
        | .CSRRW => src
        | .CSRRS => old ||| src
        | .CSRRC => old &&& ~~~src
      s!" c{c.toNat}_{csrName c.toNat} {hexW (RV32_Arch_Model.write_CSR pre c v).1.toNat 8}"
    let ea (rs1 : BitVec 5) (imm : BitVec 12) : Nat := (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32).toNat
    let items : String := match i with
      | .UTYPE _ rd _ | .JAL _ rd | .JALR _ _ rd | .ITYPE _ _ rd _ | .SHIFTIOP _ _ rd _
      | .RTYPE _ _ rd _ | .MUL _ _ rd _ | .DIV _ _ rd _ | .REM _ _ rd _ => reg rd
      | .LOAD imm rs1 rd _ _ => reg rd ++ s!" mem {hexW (ea rs1 imm) 8}"
      | .STORE imm rs2 rs1 width =>
        let v := (RV32_Arch_Model.rX_bits a rs2).toNat % 2 ^ (8 * width)
        s!" mem {hexW (ea rs1 imm) 8} {hexW v (2 * width)}"
      | .CSRReg csr rs1 rd op => reg rd ++ csrW csr (RV32_Arch_Model.rX_bits a rs1) rd op (op == .CSRRW || rs1 != 0#5)
      | .CSRImm csr imm rd op => reg rd ++ csrW csr (imm.zeroExtend 32) rd op (op == .CSRRW || imm != 0#5)
      | .MRET => csrR 0x300#12 ++ csrR 0x310#12
      | _ => ""
    some (head ++ items)
  | _ => none

/-- The log line of the step from `m` to `m'`, if it retired an instruction. -/
def commitLine (m m' : M) : Option String := commitLineOf (view m).1 (xOf m')

/-- Run at most `n` steps one at a time, with the commit log written to `h`. -/
partial def logRun (h : IO.FS.Handle) (m : M) (n : Nat) : IO (M × Stop × Nat) := do
  let mut m := m
  let mut left := n
  while true do
    if left == 0 then return (m, .fuel, 0)
    if m.k.htif.done then return (m, .done, left)
    match step m with
    | none => return (m, .unsupported, left)
    | some m' =>
      if let some l := commitLine m m' then h.putStrLn l
      m := m'
      left := left - 1
  return (m, .fuel, left)

end LIFTRV32Sail.Fast_Engine
