/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c stage 1): the start, the run loop and the commit log

What `lift_run64` (`sim/lift_run64.lean`) runs: the RV64 `Arch_Model` itself, step by step (Sail's `try_step` and
the clock, `Arch_Model.driverStep`). A fast engine for RV64 is not in stage 1: correctness first.
- **The start** is `lift_oracle64`'s (`Sail_Oracle/Start.lean`): the ELF's segments in memory (every other byte
  reads 0), the pc at its entry, HTIF at its `tohost` symbol when it has one, Sail's reset and
  `init_boot_requirements` (`Arch_Model.init`).
- **Memory** starts as the image's pages (4 KiB, in a hash map); `Arch_Model`'s memory is a function, so each
  store adds a layer (`LIFT.Mem.write`). Programs of riscv-tests' size run in well under a second.
- **The commit log** (`formats/commit_log.md`, "RV64"): Spike's `--log-commits` syntax at 64 bits, one line per
  retired instruction (the register it writes, its memory access, the CSR it writes), and since RV64 a line for each
  exception (` exception <cause>`) and each interrupt taken (` interrupt <cause>`), so that a core's RVFI trace,
  which reports traps, can be compared with it.
-/
import HDLProof.Run.Image
import LIFTRV64Sail.Arch_Model.Step

namespace LIFTRV64Sail.Run

open LIFTRV64Sail.Arch_Model LIFTRV

/-! ## The start -/

/-- The image's memory: 4 KiB pages in a hash map, every other byte 0. -/
def pagesOfImage (img : HDLProof.Run.Image) : Std.HashMap Nat ByteArray := Id.run do
  let mut pages : Std.HashMap Nat ByteArray := {}
  for seg in img.segments do
    for i in [0:seg.memsz] do
      let a := seg.addr + i
      let b : UInt8 := if i < seg.bytes.size then seg.bytes.get! i else 0
      let pg := pages.getD (a / 4096) (ByteArray.mk (Array.replicate 4096 0))
      pages := pages.insert (a / 4096) (pg.set! (a % 4096) b)
  return pages

def memOfImage (img : HDLProof.Run.Image) : LIFT.Mem :=
  let pages := pagesOfImage img
  fun a => match pages.get? (a / 4096) with
    | some pg => BitVec.ofNat 8 (pg.get! (a % 4096)).toNat
    | none => 0#8

/-- The machine at the start: `Arch_Model.init` on the image. -/
def start (img : HDLProof.Run.Image) (tohost : Option Nat) : Machine :=
  Arch_Model.init (BitVec.ofNat 64 img.entry) (tohost.map (BitVec.ofNat 64)) (memOfImage img)

/-! ## The commit log -/

def hexW (n d : Nat) : String :=
  let s := String.ofList (Nat.toDigits 16 n)
  "0x" ++ String.ofList (List.replicate (d - s.length) '0') ++ s

def privNum : Priv → Nat
  | .user => 0 | .supervisor => 1 | .machine => 3

def csrName : Nat → String
  | 0x300 => "mstatus" | 0x301 => "misa" | 0x304 => "mie" | 0x305 => "mtvec" | 0x320 => "mcountinhibit"
  | 0x340 => "mscratch" | 0x341 => "mepc" | 0x342 => "mcause" | 0x343 => "mtval" | 0x344 => "mip"
  | 0x7a0 => "tselect" | 0xb00 => "mcycle" | 0xb02 => "minstret"
  | n => s!"csr{n}"

/-- A compressed register (x8..x15). -/
def creg (r : cregidx) : regidx := (1#1 ++ r).setWidth 5

/-- The register an instruction writes (its base instruction's, for a compressed one), if any. -/
def rdOf : Instr → Option regidx
  | .UTYPE _ rd _ | .JAL _ rd | .JALR _ _ rd | .ITYPE _ _ rd _ | .SHIFTIOP _ _ rd _ | .RTYPE _ _ rd _
  | .LOAD _ _ rd _ _ | .ADDIW _ _ rd | .RTYPEW _ _ rd _ | .SHIFTIWOP _ _ rd _ | .AMO _ _ _ _ _ _ rd
  | .LOADRES _ _ _ _ rd | .STORECON _ _ _ _ _ rd | .MUL _ _ rd _ | .DIV _ _ rd _ | .REM _ _ rd _
  | .MULW _ _ rd | .DIVW _ _ rd _ | .REMW _ _ rd _ | .CSRReg _ _ rd _ | .CSRImm _ _ rd _ => some rd
  | .C_ADDI4SPN rdc _ | .C_LW _ _ rdc | .C_LD _ _ rdc => some (creg rdc)
  | .C_ADDI _ rd | .C_ADDIW _ rd | .C_LI _ rd | .C_LUI _ rd | .C_SLLI _ rd | .C_LWSP _ rd | .C_LDSP _ rd
  | .C_MV rd _ | .C_ADD rd _ => some rd
  | .C_ADDI16SP _ => some 2#5
  | .C_SRLI _ r | .C_SRAI _ r | .C_ANDI _ r | .C_SUB r _ | .C_XOR r _ | .C_OR r _ | .C_AND r _ | .C_SUBW r _
  | .C_ADDW r _ => some (creg r)
  | .C_JALR _ => some 1#5
  | _ => none

/-- An instruction's memory access on the machine `m` before it: the address, and for a store the value and its
width in bytes. -/
def memOf (m : Machine) : Instr → Option (Nat × Option (Nat × Nat))
  | .LOAD imm rs1 _ _ _ => some ((rX_bits m rs1 + imm.signExtend 64).toNat, none)
  | .STORE imm rs2 rs1 w => some ((rX_bits m rs1 + imm.signExtend 64).toNat, some ((rX_bits m rs2).toNat % 2 ^ (8 * w), w))
  | .LOADRES _ _ rs1 _ _ => some ((rX_bits m rs1).toNat, none)
  | .STORECON _ _ rs2 rs1 w _ => some ((rX_bits m rs1).toNat, some ((rX_bits m rs2).toNat % 2 ^ (8 * w), w))
  | .AMO _ _ _ _ rs1 _ _ => some ((rX_bits m rs1).toNat, none)
  | .C_LW u r _ => some ((rX_bits m (creg r) + ((u ++ 0b00#2).setWidth 64)).toNat, none)
  | .C_LD u r _ => some ((rX_bits m (creg r) + ((u ++ 0b000#3).setWidth 64)).toNat, none)
  | .C_SW u r1 r2 => some ((rX_bits m (creg r1) + ((u ++ 0b00#2).setWidth 64)).toNat,
      some ((rX_bits m (creg r2)).toNat % 2 ^ 32, 4))
  | .C_SD u r1 r2 => some ((rX_bits m (creg r1) + ((u ++ 0b000#3).setWidth 64)).toNat,
      some ((rX_bits m (creg r2)).toNat, 8))
  | .C_LWSP u _ => some ((rX_bits m 2#5 + ((u ++ 0b00#2).setWidth 64)).toNat, none)
  | .C_LDSP u _ => some ((rX_bits m 2#5 + ((u ++ 0b000#3).setWidth 64)).toNat, none)
  | .C_SWSP u r2 => some ((rX_bits m 2#5 + ((u ++ 0b00#2).setWidth 64)).toNat, some ((rX_bits m r2).toNat % 2 ^ 32, 4))
  | .C_SDSP u r2 => some ((rX_bits m 2#5 + ((u ++ 0b000#3).setWidth 64)).toNat, some ((rX_bits m r2).toNat, 8))
  | _ => none

/-- The commit-log line of a step from `m` to `m'` with Sail's step result `st`: a retired instruction's line (its
register write, memory access and CSR writes), an exception's or an interrupt's line, or none. -/
def commitLine (m : Machine) (st : Step) (m' : Machine) : Option String :=
  match st with
  | .Step_Pending_Interrupt i _ => some s!"core   0: {privNum m.priv} {hexW m.pc.toNat 16} interrupt {(interruptType_bits_forwards i).toNat}"
  | .Step_Fetch_Failure _ e => some s!"core   0: {privNum m.priv} {hexW m.pc.toNat 16} exception {(exceptionType_bits_forwards e).toNat}"
  | .Step_Execute r w =>
    let rvc := w.toNat < 0x10000 && w.toNat &&& 3 != 3
    let head := s!"core   0: {privNum m.priv} {hexW m.pc.toNat 16} ({if rvc then hexW w.toNat 4 else hexW w.toNat 8})"
    match r with
    | .Retire_Success | .Enter_Wait _ =>
      let i := if rvc then ext_decode_compressed (w.extractLsb 15 0) else ext_decode m w
      let reg := match rdOf i with
        | some rd => if rd == 0#5 then "" else
          let n := s!"x{rd.toNat}"
          s!" {n}{String.ofList (List.replicate (3 - n.length) ' ')} {hexW (rX_bits m' rd).toNat 16}"
        | none => ""
      let mem := match memOf m i with
        | some (a, none) => s!" mem {hexW a 16}"
        | some (a, some (v, wd)) =>
          -- an SC that failed writes nothing
          match i with
          | .STORECON _ _ _ _ _ rd => if rX_bits m' rd == 0#64 then s!" mem {hexW a 16} {hexW v (2 * wd)}" else ""
          | _ => s!" mem {hexW a 16} {hexW v (2 * wd)}"
        | none => ""
      -- an AMO also stores: the value it left in memory
      let mem := match i with
        | .AMO _ _ _ _ _ w _ => match memOf m i with
          | some (a, _) => mem ++ s!" mem {hexW a 16} {hexW (readBytes m'.mem w a).toNat (2 * w)}"
          | none => mem
        | _ => mem
      -- a CSR the instruction writes: Sail's `doCSR` writes `write_CSR`'s value
      let pre := set_next_pc { m with minstret_increment := should_inc_minstret m m.priv } (m.pc + 4#64)
      let csrW (c : BitVec 12) (src : BitVec 64) (rd : BitVec 5) (op : csrop) (write : Bool) : String :=
        if !write then "" else
        let old := if op == .CSRRW && rd == 0#5 then 0#64 else read_CSR pre c
        let v := match op with
          | .CSRRW => src
          | .CSRRS => old ||| src
          | .CSRRC => old &&& ~~~src
        s!" c{c.toNat}_{csrName c.toNat} {hexW (write_CSR pre c v).1.toNat 16}"
      let csr := match i with
        | .CSRReg c rs1 rd op => csrW c (rX_bits m rs1) rd op (op == .CSRRW || rs1 != 0#5)
        | .CSRImm c imm rd op => csrW c (imm.zeroExtend 64) rd op (op == .CSRRW || imm != 0#5)
        | .MRET => s!" c768_mstatus {hexW m'.csr.mstatus.toNat 16}"
        | _ => ""
      some (head ++ reg ++ csr ++ mem)
    | .Memory_Exception _ e => some (head ++ s!" exception {(exceptionType_bits_forwards e).toNat}")
    | .Illegal_Instruction => some (head ++ " exception 2")
    | .Trap _ (.CTL_TRAP e) _ => some (head ++ s!" exception {(exceptionType_bits_forwards e.trap).toNat}")
    | .Trap _ _ _ => none

/-! ## The run loop -/

/-- Why a run stopped. -/
inductive Stop where | done | fuel
  deriving DecidableEq

/-- Run at most `n` steps (`driverStep`), until HTIF reports the end. -/
def run (m : Machine) (cnt : Nat) : Nat → Machine × Nat × Stop
  | 0 => (m, 0, .fuel)
  | n + 1 =>
    if m.htif.done then (m, n + 1, .done)
    else
      let (_, m', cnt') := driverStep m cnt
      run m' cnt' n

end LIFTRV64Sail.Run
