/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c): the start, the run loop and the commit log

What `lift_run64` (`sim/lift_run64.lean`) runs: the RV64 `RV64_Arch_Model` itself, step by step (Sail's `try_step` and
the clock, `RV64_Arch_Model.driverStep`). A fast engine for RV64 is not in stage 1: correctness first.
- **The start** is `lift_oracle64`'s (`Sail_Oracle/Start.lean`): the ELF's segments in memory (every other byte
  reads 0), the pc at its entry, HTIF at its `tohost` symbol when it has one, Sail's reset and
  `init_boot_requirements` (`RV64_Arch_Model.init`).
- **Memory** starts as the image's pages (4 KiB, in a hash map). `RV64_Arch_Model`'s memory is a function, so each
  store adds a layer (`LIFT.Mem.write`) that every later read, page-walk reads among them, goes through. The run
  loop folds each retired store's bytes back into the page table and gives the machine the table's function again
  (`fold`): the same function (only store instructions write RAM: no PTE is written, A/D updates are off), with
  at most one store's layers.
- **The commit log** (`formats/commit_log.md`, "RV64"): Spike's `--log-commits` syntax at 64 bits, one line per
  retired instruction (the register it writes, its memory access at its physical address, the CSR it writes; with
  translation on, the access's virtual address and every PTE the step's page walks read), and a line for each
  exception (` exception <cause>`) and each interrupt taken (` interrupt <cause>`), so that a core's RVFI trace,
  which reports traps, can be compared with it.
-/
import HDLProof.Run.Image
import LIFTRV64Sail.RV64_Arch_Model.Step

namespace LIFTRV64Sail.Run

open LIFTRV64Sail.RV64_Arch_Model LIFTRV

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

/-- The memory of a page table: every byte of a page the table holds, 0 elsewhere. -/
def memOfPages (pages : Std.HashMap Nat ByteArray) : LIFT.Mem :=
  fun a => match pages.get? (a / 4096) with
    | some pg => BitVec.ofNat 8 (pg.get! (a % 4096)).toNat
    | none => 0#8

def memOfImage (img : HDLProof.Run.Image) : LIFT.Mem := memOfPages (pagesOfImage img)

/-- The machine at the start: `RV64_Arch_Model.init` on the image, with a core profile's settings (Sail's by default). -/
def start (img : HDLProof.Run.Image) (tohost : Option Nat) (prof : Profile64 := {}) : Machine :=
  RV64_Arch_Model.init (BitVec.ofNat 64 img.entry) (tohost.map (BitVec.ofNat 64)) (memOfImage img) prof

/-! ## The commit log -/

def hexW (n d : Nat) : String :=
  let s := String.ofList (Nat.toDigits 16 n)
  "0x" ++ String.ofList (List.replicate (d - s.length) '0') ++ s

def privNum : Priv → Nat
  | .user => 0 | .supervisor => 1 | .machine => 3

def csrName : Nat → String
  | 0x300 => "mstatus" | 0x301 => "misa" | 0x304 => "mie" | 0x305 => "mtvec" | 0x320 => "mcountinhibit"
  | 0x340 => "mscratch" | 0x341 => "mepc" | 0x342 => "mcause" | 0x343 => "mtval" | 0x344 => "mip"
  | 0x7a0 => "tselect" | 0xb00 => "mcycle" | 0xb02 => "minstret" | 0x302 => "medeleg" | 0x303 => "mideleg"
  | 0x306 => "mcounteren" | 0x30a => "menvcfg" | 0x100 => "sstatus" | 0x104 => "sie" | 0x105 => "stvec"
  | 0x106 => "scounteren" | 0x10a => "senvcfg" | 0x140 => "sscratch" | 0x141 => "sepc" | 0x142 => "scause"
  | 0x143 => "stval" | 0x144 => "sip" | 0x180 => "satp"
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

/-- The access type of an instruction's memory access (Sail's translation of it). -/
def accOf : Instr → AccessType
  | .STORE .. | .STORECON .. | .C_SW .. | .C_SD .. | .C_SWSP .. | .C_SDSP .. => .Write
  | .AMO .. => .ReadWrite
  | _ => .Read

/-- The PTE addresses a page walk reads for the page number `vpn` from the table at `base`, level `level` down: to
the leaf or the first invalid PTE (Sail's `pt_walk`). -/
def walkFrom (m : Machine) (vpn : BitVec 27) (base : BitVec 44) (level : Nat) : List Nat :=
  let vpn_i : BitVec 9 := vpn.extractLsb' (level * 9) 9
  let a : BitVec 64 := ((base ++ vpn_i) ++ 0#3).zeroExtend 64
  match mem_read m .Read a 8 with
  | .Err _ => [a.toNat]
  | .Ok pte =>
    let pte : BitVec 64 := pte.cast (by decide)
    let f : BitVec 8 := pte.extractLsb 7 0
    if pte_is_invalid m f (ext_bits_of_PTE pte) then [a.toNat]
    else if pte_is_non_leaf f then
      match level with
      | 0 => [a.toNat]
      | l + 1 => a.toNat :: walkFrom m vpn (PPN_of_PTE pte) l
    else [a.toNat]
termination_by level

/-- The PTE addresses a translation of `va` for `ac` reads on the machine `m` (Sail's `translateAddr`: none in Bare
mode, for a non-canonical address or on a TLB hit; else the page walk's reads). -/
def walkReads (m : Machine) (va : BitVec 64) (ac : AccessType) : List Nat :=
  let effPriv := effectivePrivilege ac m.csr.mstatus m.priv
  match translationMode m effPriv with
  | .Bare => []
  | _ =>
    let svAddr : BitVec 39 := va.extractLsb 38 0
    if va != svAddr.signExtend 64 then []
    else
      let vpn : BitVec 27 := svAddr.extractLsb 38 12
      match lookup_TLB m (_get_Satp64_Asid m.csr.satp) vpn with
      | some _ => []
      | none => walkFrom m vpn (_get_Satp64_PPN m.csr.satp) 2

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
      -- the step's page walks: the fetch of each parcel, then the data access, each after the fills before it
      let ptesF := walkReads m m.pc .InstructionFetch
      let m1 := xlatFill m m.pc .InstructionFetch
      let ptesF := if rvc then ptesF else ptesF ++ walkReads m1 (m.pc + 2#64) .InstructionFetch
      let mf := (fetch m).2
      let reg := match rdOf i with
        | some rd => if rd == 0#5 then "" else
          let n := s!"x{rd.toNat}"
          s!" {n}{String.ofList (List.replicate (3 - n.length) ' ')} {hexW (rX_bits m' rd).toNat 16}"
        | none => ""
      let acc := accOf i
      let paOf (va : Nat) : Nat := match xlatPA mf (BitVec.ofNat 64 va) acc with
        | .Ok pa => pa.toNat
        | .Err _ => va
      let ptesD := match memOf m i with
        | some (va, _) => walkReads mf (BitVec.ofNat 64 va) acc
        | none => []
      let vaItem := match memOf m i with
        | some (va, _) => if paOf va != va then s!" va {hexW va 16}" else ""
        | none => ""
      let mem := match memOf m i with
        | some (va, none) => s!" mem {hexW (paOf va) 16}"
        | some (va, some (v, wd)) =>
          -- an SC that failed writes nothing
          match i with
          | .STORECON _ _ _ _ _ rd => if rX_bits m' rd == 0#64 then s!" mem {hexW (paOf va) 16} {hexW v (2 * wd)}" else ""
          | _ => s!" mem {hexW (paOf va) 16} {hexW v (2 * wd)}"
        | none => ""
      -- an AMO also stores: the value it left in memory
      let mem := match i with
        | .AMO _ _ _ _ _ w _ => match memOf m i with
          | some (va, _) => mem ++ s!" mem {hexW (paOf va) 16} {hexW (readBytes m'.mem w (paOf va)).toNat (2 * w)}"
          | none => mem
        | _ => mem
      let ptes := String.join ((ptesF ++ ptesD).map fun a => s!" pte {hexW a 16}")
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
        | .MRET | .SRET => s!" c768_mstatus {hexW m'.csr.mstatus.toNat 16}"
        | _ => ""
      some (head ++ reg ++ csr ++ mem ++ vaItem ++ ptes)
    | .Memory_Exception _ e => some (head ++ s!" exception {(exceptionType_bits_forwards e).toNat}")
    | .Illegal_Instruction => some (head ++ " exception 2")
    | .Trap _ (.CTL_TRAP e) _ => some (head ++ s!" exception {(exceptionType_bits_forwards e.trap).toNat}")
    | .Trap _ _ _ => none

/-! ## The run loop -/

/-- Why a run stopped. -/
inductive Stop where | done | fuel
  deriving DecidableEq

/-- The bytes `[pa, pa + n)` of `mem` into the page table. -/
def setPages (pages : Std.HashMap Nat ByteArray) (mem : LIFT.Mem) (pa n : Nat) : Std.HashMap Nat ByteArray :=
  Id.run do
    let mut t := pages
    for i in [0:n] do
      let a := pa + i
      let pg := t.getD (a / 4096) (ByteArray.mk (Array.replicate 4096 0))
      t := t.insert (a / 4096) (pg.set! (a % 4096) (mem a).toNat.toUInt8)
    return t

/-- After a step from `m` to `m'` with result `st`: a retired store's bytes into the page table (at its physical
address, translated on the machine after the fetch, as the store translated it: the store may rewrite the PTE that
maps it), and `m'` with the table's memory. Other steps write no RAM. -/
def fold (pages : Std.HashMap Nat ByteArray) (m : Machine) (st : Step) (m' : Machine) :
    Std.HashMap Nat ByteArray × Machine :=
  match st with
  | .Step_Execute .Retire_Success w =>
    let rvc := w.toNat < 0x10000 && w.toNat &&& 3 != 3
    let i := if rvc then ext_decode_compressed (w.extractLsb 15 0) else ext_decode m w
    let mf := (fetch m).2
    match memOf m i with
    | some (va, some (_, wd)) =>
      let pa := match xlatPA mf (BitVec.ofNat 64 va) (accOf i) with | .Ok pa => pa.toNat | .Err _ => va
      let t := setPages pages m'.mem pa wd
      (t, { m' with mem := memOfPages t })
    | some (va, none) =>
      match i with
      | .AMO _ _ _ _ _ wd _ =>
        let pa := match xlatPA mf (BitVec.ofNat 64 va) .ReadWrite with | .Ok pa => pa.toNat | .Err _ => va
        let t := setPages pages m'.mem pa wd
        (t, { m' with mem := memOfPages t })
      | _ => (pages, m')
    | none => (pages, m')
  | _ => (pages, m')

/-- Run at most `n` steps (`driverStep`), until HTIF reports the end. -/
def run (pages : Std.HashMap Nat ByteArray) (m : Machine) (cnt : Nat) : Nat → Machine × Nat × Stop
  | 0 => (m, 0, .fuel)
  | n + 1 =>
    if m.htif.done then (m, n + 1, .done)
    else
      let (st, m', cnt') := driverStep m cnt
      let (pages, m') := fold pages m st m'
      run pages m' cnt' n

end LIFTRV64Sail.Run
