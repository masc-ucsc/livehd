/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine`: the state, its view as `Arch_Model`'s state, and the way back

RV32's `Fast_Engine` state (`LIFTRV32Sail/Fast_Engine/State.lean`) at RV64. The state holds the same information as the
RV64 `Arch_Model`'s (`Arch_Model.Machine`, plus the driver's count of steps since the last clock tick), in machine
words:

- `pc`, and the registers in a `Vector UInt64 33` (`Regs`): entries 0..31 are x0..x31, with entry 0 always 0, so a
  read needs no test for x0; entry 32 keeps `Arch_Model`'s stored `x 0`, which `Arch_Model` never reads, so that the
  conversion back from `Arch_Model` loses nothing. A register number is a `Reg`: a `UInt32` with a proof that it is
  below 32, so a register read or write is one array access with no bound check;
- memory in RV32's pages (`LIFTRV32Sail/Fast_Engine/Mem.lean`: 2^20 pages of 4 KiB, the 32-bit physical space, which
  holds RV64's RAM, ROM and MMIO windows);
- the fields the fast path changes: `minstret`, `mcycle`, `mtime`, `mip`, Sail's `minstret_increment` (`minc`) and
  the driver's tick count (`cnt`: one step since the last tick);
- everything else in `K`: `K.a` is the RV64 machine itself, with every field the fast path never changes (the other
  CSRs, the privilege, Sail's TLB, the reservation, the profile, HTIF), and `K.hot` the fields the fast path reads,
  computed from `K.a` (`hotOf`: the interrupt enables, the counter flags, `mtimecmp`, misa's bits, the HTIF window,
  HTIF's `done`, the translation flags and the software TLB of `Fast_Engine/Tlb.lean`).

`K.a`'s `pc`, `nextPC`, `x`, `minstret_increment`, its four CSRs above and its memory below 2^32 are not read: the
state's fields stand for them. Its memory at and above 2^32 is the machine's memory there (nothing writes there).
`ofArch` stores `K.a` with the registers zero and the memory above 2^32 given by the caller, so `K` keeps no closure
over old pages or old registers.

`view` gives `Arch_Model`'s state; `ofArch` goes back. The slow path (`Fast_Engine/Step.lean`) is `ofArch` of
`Arch_Model`'s own step on the `view`. Nothing is proved here yet.
-/
import LIFTRV32Sail.Fast_Engine.Mem
import LIFTRV64Sail.Fast_Engine.Tlb

namespace LIFTRV64Sail.Fast_Engine

open LIFTRV LIFTRV32Sail.Fast_Engine

/-! ## Registers -/

/-- A register number, 0..31, with its bound. At run time it is a `UInt32` (the bound is a proof, and erased), so a
read or write at it is one array access with no bound check (`rget`, `rset`). -/
structure Reg where
  val : UInt32
  lt  : val.toNat < 32

instance : Repr Reg := ⟨fun r p => reprPrec r.val p⟩

instance : BEq Reg := ⟨fun a b => a.val == b.val⟩

/-- x0, the register number 0. -/
instance : OfNat Reg 0 := ⟨⟨0, by decide⟩⟩

/-- A value masked to its low 5 bits is below 32. -/
theorem and31_lt (v : UInt32) : (v &&& 31).toNat < 32 := by
  rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)

/-- The register numbered by the low 5 bits of `r`. -/
@[inline] def Reg.ofLow (r : UInt32) : Reg := ⟨r &&& 31, and31_lt r⟩

/-- A register number as an index into the register file: below 33. -/
theorem Reg.idx_lt (r : Reg) : r.val.toUSize.toNat < 33 := by
  rw [UInt32.toNat_toUSize]; have := r.lt; omega

/-- The register file: 33 entries (entries 0..31 are x0..x31, entry 0 always 0; entry 32 is `Arch_Model`'s stored
`x 0`), its size in its type. -/
abbrev Regs := Vector UInt64 33

/-- Register `r`; entry 0 is always 0. One array access: `r` is below 32 and the file has 33 entries. -/
@[inline] def rget (x : Regs) (r : Reg) : UInt64 :=
  x.uget r.val.toUSize r.idx_lt

/-- Write register `r`; a write to x0 changes nothing. One array write, no bound check. -/
@[inline] def rset (x : Regs) (r : Reg) (v : UInt64) : Regs :=
  if r.val == 0 then x else
  ⟨x.toArray.uset r.val.toUSize v (by rw [x.size_toArray]; exact r.idx_lt), by simp⟩

/-! ## The HTIF window -/

/-- The bounds `(hlo, hhi)` of the HTIF window: `[tohost, tohost + 8)`, as Sail's `within_htif_writable` computes it
(`tohost + 8` on 64 bits). Without HTIF, `(0, 0)`: every access is outside. -/
def hBounds : Option (BitVec 64) → UInt64 × UInt64
  | none => (0, 0)
  | some b => (⟨b⟩, ⟨b + BitVec.ofNat 64 Arch_Model.htif_tohost_size⟩)

/-! ## The fields the fast path reads -/

/-- What the fast path reads of `K.a`, computed from it (`hotOf`). -/
structure Hot where
  /-- `mie` -/
  mie      : UInt64
  /-- Machine mode with `mstatus.MIE` off: no interrupt can be taken -/
  irqOff   : Bool
  /-- Sail's `should_inc_minstret` in the current privilege -/
  mincB    : Bool
  /-- Sail's `should_inc_mcycle` in the current privilege -/
  mcycB    : Bool
  mtimecmp : UInt64
  /-- misa.C: a jump to a 2-aligned address does not fault -/
  misaC    : Bool
  /-- M is on (`currentlyEnabled Ext_M`): the decoder knows M -/
  misaM    : Bool
  /-- A is on (`currentlyEnabled Ext_A`) -/
  misaA    : Bool
  /-- an access `[a, a + 8)` with `a + 8 < hlo` or `a ≥ hhi` is outside the HTIF window -/
  hlo      : UInt64
  hhi      : UInt64
  /-- HTIF has reported the end -/
  done     : Bool
  /-- fetches are not translated -/
  bareF    : Bool
  /-- data accesses are not translated -/
  bareD    : Bool
  /-- the software TLB (`Fast_Engine/Tlb.lean`) -/
  tags     : Vector UInt64 64
  pas      : Vector UInt64 64

/-- The fields the fast path reads, from the machine. -/
def hotOf (a : Arch_Model.Machine) : Hot :=
  { mie := ⟨a.csr.mie⟩,
    irqOff := (match a.priv with
      | .machine => Arch_Model._get_Mstatus_MIE a.csr.mstatus == 0#1
      | _ => false),
    mincB := Arch_Model.should_inc_minstret a a.priv,
    mcycB := Arch_Model.should_inc_mcycle a a.priv,
    mtimecmp := ⟨a.csr.mtimecmp⟩,
    misaC := a.csr.misa.getLsbD 2,
    misaM := Arch_Model.currentlyEnabled a .Ext_M,
    misaA := Arch_Model.currentlyEnabled a .Ext_A,
    hlo := (hBounds a.htif.tohost_base).1,
    hhi := (hBounds a.htif.tohost_base).2,
    done := a.htif.done,
    bareF := bareFOf a,
    bareD := bareDOf a,
    tags := tagsOf a,
    pas := pasOf a }

/-! ## Translation on the fast path -/

/-- The physical address of a fetch at `va`: `va` in Bare mode, else a software TLB hit for fetch (0 on a miss). -/
@[inline] def xlF (h : Hot) (va : UInt64) : UInt64 := if h.bareF then va else look h.tags h.pas 1 va

/-- The physical address of a load at `va`: `va` in Bare mode, else a software TLB hit for read (0 on a miss). -/
@[inline] def xlR (h : Hot) (va : UInt64) : UInt64 := if h.bareD then va else look h.tags h.pas 2 va

/-- The physical address of a store at `va`: `va` in Bare mode, else a software TLB hit for write (0 on a miss). -/
@[inline] def xlW (h : Hot) (va : UInt64) : UInt64 := if h.bareD then va else look h.tags h.pas 4 va

/-! ## The state -/

/-- What the fast path never changes: the rest of the machine, and the fields the fast path reads from it. -/
structure K where
  a   : Arch_Model.Machine
  hot : Hot

/-- The state of `Fast_Engine`, as a record (the run loop takes its fields as arguments). -/
structure M where
  pc       : UInt64
  x        : Regs
  pages    : Pages
  minstret : UInt64
  mcycle   : UInt64
  mtime    : UInt64
  mip      : UInt64
  /-- Sail's `minstret_increment` -/
  minc     : Bool
  /-- the driver's count of steps since the last tick: true for one -/
  cnt      : Bool
  k        : K

/-! ## The view of the registers -/

/-- `Arch_Model`'s registers: x1..x31 from entries 1..31, and its stored `x 0` from entry 32. -/
def viewX (x : Regs) : Fin 32 → BitVec 64 :=
  fun i => if i.val = 0 then (x.toArray[32]?.getD 0).toBitVec else (x.toArray[i.val]?.getD 0).toBitVec

/-- The registers from `Arch_Model`'s: entry 0 is 0, entry 32 is `Arch_Model`'s stored `x 0`. -/
def xOfArch (f : Fin 32 → BitVec 64) : Regs :=
  ⟨Array.ofFn (n := 33) fun i =>
    if h : i.val = 32 then ⟨f 0⟩ else if i.val = 0 then 0 else ⟨f ⟨i.val, by omega⟩⟩, Array.size_ofFn⟩

/-! ## The view as `Arch_Model`'s state -/

/-- The memory as `Arch_Model` sees it: below 2^32 the pages, at and above 2^32 `hi`. -/
def viewMem64 (pages : Pages) (hi : LIFT.Mem) : LIFT.Mem :=
  fun a => if a < 2 ^ 32 then (byteAt pages a).toBitVec else hi a

/-- `Arch_Model`'s state, and the driver's count of steps since the last tick. -/
def view (m : M) : Arch_Model.Machine × Nat :=
  ({ m.k.a with
      pc := m.pc.toBitVec, nextPC := m.pc.toBitVec, x := viewX m.x, minstret_increment := m.minc,
      csr := { m.k.a.csr with minstret := m.minstret.toBitVec, mcycle := m.mcycle.toBitVec,
                              mtime := m.mtime.toBitVec, mip := m.mip.toBitVec },
      mem := viewMem64 m.pages m.k.a.mem },
   if m.cnt then 1 else 0)

/-- `K` from `Arch_Model`'s state, with the memory at and above 2^32 given (`hi`): the registers zero, so no closure
over them is kept. -/
def kOfArch (hi : LIFT.Mem) (a : Arch_Model.Machine) : K :=
  let ka : Arch_Model.Machine := { a with x := fun _ => 0, mem := hi }
  { a := ka, hot := hotOf ka }

/-- The state from `Arch_Model`'s state, with the given pages and the memory at and above 2^32 (`hi`; the caller
brings the pages up to date: `Arch_Model`'s memory is a function and cannot be read back whole). -/
def ofArch (pages : Pages) (hi : LIFT.Mem) (a : Arch_Model.Machine) (n : Nat) : M :=
  { pc := ⟨a.pc⟩, x := xOfArch a.x, pages := pages, minstret := ⟨a.csr.minstret⟩, mcycle := ⟨a.csr.mcycle⟩,
    mtime := ⟨a.csr.mtime⟩, mip := ⟨a.csr.mip⟩, minc := a.minstret_increment, cnt := n == 1, k := kOfArch hi a }

end LIFTRV64Sail.Fast_Engine
