/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine`: the state, its view as `RV64_Arch_Model`'s state, and the way back

RV32's `Fast_Engine` state (`LIFTRV32Sail/Fast_Engine/State.lean`) at RV64. The state holds the same information as the
RV64 `RV64_Arch_Model`'s (`RV64_Arch_Model.Machine`, plus the driver's count of steps since the last clock tick), in machine
words:

- `pc`, and the registers in a `Vector UInt32 66` (`Regs`): register `r` (0..32) is the pair of entries `r` (its
  low half) and `33 + r` (its high half). Registers 0..31 are x0..x31, with x0 always 0, so a read needs no test for
  x0; register 32 keeps `RV64_Arch_Model`'s stored `x 0`, which `RV64_Arch_Model` never reads, so that the conversion back from
  `RV64_Arch_Model` loses nothing. A `UInt32` is a scalar in an array, so a register write allocates nothing (a
  `Vector UInt64 33` would put each value in a heap cell). A register number is a `Reg`: a `UInt32` with a proof that
  it is below 32, so a register read or write is two array accesses with no bound check. The two halves are 33
  entries apart, not side by side: side by side, GCC loaded both halves of a read with one vector load and joined
  them with vector shuffles, which lengthened every instruction's wait for the register the one before it wrote
  (the block engines ran 2% to 27% slower). Only `rget`, `rset`, `rgetN`, `viewX` and `xOfArch` know this layout
  (their lemmas: `Fast_Arch_Proof/Regs.lean`);
- memory in RV32's pages (`LIFTRV32Sail/Fast_Engine/Mem.lean`: 2^20 pages of 4 KiB, the 32-bit physical space, which
  holds RV64's RAM, ROM and MMIO windows);
- the fields the fast path changes: `minstret`, `mcycle`, `mtime`, `mip`, Sail's `minstret_increment` (`minc`) and
  the driver's tick count (`cnt`: one step since the last tick);
- everything else in `K`: `K.a` is the RV64 machine itself, with every field the fast path never changes (the other
  CSRs, the privilege, Sail's TLB, the reservation, the profile, HTIF), and `K.hot` the fields the fast path reads,
  computed from `K.a` (`hotOf`: the interrupt enables, the counter flags, `mtimecmp`, misa's bits, the HTIF window,
  HTIF's `done`, the translation flags and the software TLB of `Fast_Engine/Tlb.lean`, its superpage included).

`K.a`'s `pc`, `nextPC`, `x`, `minstret_increment`, its four CSRs above and its memory below 2^32 are not read: the
state's fields stand for them. Its memory at and above 2^32 is the machine's memory there (nothing writes there).
`ofArch` stores `K.a` with the registers zero and the memory above 2^32 given by the caller, so `K` keeps no closure
over old pages or old registers.

`view` gives `RV64_Arch_Model`'s state; `ofArch` goes back. The slow path (`Fast_Engine/Step.lean`) is `ofArch` of
`RV64_Arch_Model`'s own step on the `view`. Proved here: the bounds of the register file's indices; the register lemmas
are in `Fast_Arch_Proof/Regs.lean`.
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

/-- Two register numbers are equal when their values are (the bound is a proof). -/
instance : DecidableEq Reg := fun a b =>
  if h : a.val = b.val then isTrue (by cases a; cases b; simp only at h; subst h; rfl)
  else isFalse (fun e => h (by rw [e]))

/-- x0, the register number 0. -/
instance : OfNat Reg 0 := ⟨⟨0, by decide⟩⟩

/-- A value masked to its low 5 bits is below 32. -/
theorem and31_lt (v : UInt32) : (v &&& 31).toNat < 32 := by
  rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)

/-- The register numbered by the low 5 bits of `r`. -/
@[inline] def Reg.ofLow (r : UInt32) : Reg := ⟨r &&& 31, and31_lt r⟩

/-- The index of register `r`'s low half: `r`. -/
theorem Reg.lo_toNat (r : Reg) : r.val.toUSize.toNat = r.val.toNat := UInt32.toNat_toUSize _

/-- The index of register `r`'s high half: `33 + r`. -/
theorem Reg.hi_toNat (r : Reg) : (r.val + 33).toUSize.toNat = r.val.toNat + 33 := by
  rw [UInt32.toNat_toUSize, UInt32.toNat_add]; have := r.lt
  rw [show (33 : UInt32).toNat = 33 from rfl]; omega

theorem Reg.lo_lt (r : Reg) : r.val.toUSize.toNat < 66 := by rw [r.lo_toNat]; have := r.lt; omega

theorem Reg.hi_lt (r : Reg) : (r.val + 33).toUSize.toNat < 66 := by rw [r.hi_toNat]; have := r.lt; omega

/-- The register file: 33 registers (x0..x31, x0 always 0, and register 32: `RV64_Arch_Model`'s stored `x 0`), each as two
`UInt32` halves, register `r` at entries `r` (low) and `33 + r` (high), its size in its type. -/
abbrev Regs := Vector UInt32 66

/-- Register `n` (0..32): its two halves joined. The proofs' form of `rget`. -/
def rgetN (x : Regs) (n : Nat) (h : n < 33) : UInt64 :=
  (x[n]'(by omega)).toUInt64 ||| ((x[n + 33]'(by omega)).toUInt64 <<< 32)

/-- Register `r`; x0 is always 0. Two array accesses, no bound check: `r` is below 32 and the file has 66 entries. -/
@[inline] def rget (x : Regs) (r : Reg) : UInt64 :=
  (x.uget r.val.toUSize r.lo_lt).toUInt64 ||| ((x.uget (r.val + 33).toUSize r.hi_lt).toUInt64 <<< 32)

/-- Write register `r`; a write to x0 changes nothing. Two array writes, no bound check, in place when the file is
not shared. -/
@[inline] def rset (x : Regs) (r : Reg) (v : UInt64) : Regs :=
  if r.val == 0 then x else
  ⟨(x.toArray.uset r.val.toUSize v.toUInt32 (by rw [x.size_toArray]; exact r.lo_lt)).uset
      (r.val + 33).toUSize (v >>> 32).toUInt32 (by rw [Array.size_uset, x.size_toArray]; exact r.hi_lt),
    by simp⟩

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
  /-- the software TLB's superpage -/
  sp       : Sp

/-- The fields the fast path reads, from the machine. -/
def hotOf (a : RV64_Arch_Model.Machine) : Hot :=
  { mie := ⟨a.csr.mie⟩,
    irqOff := (match a.priv with
      | .machine => RV64_Arch_Model._get_Mstatus_MIE a.csr.mstatus == 0#1
      | _ => false),
    mincB := RV64_Arch_Model.should_inc_minstret a a.priv,
    mcycB := RV64_Arch_Model.should_inc_mcycle a a.priv,
    mtimecmp := ⟨a.csr.mtimecmp⟩,
    misaC := a.csr.misa.getLsbD 2,
    misaM := RV64_Arch_Model.currentlyEnabled a .Ext_M,
    misaA := RV64_Arch_Model.currentlyEnabled a .Ext_A,
    hlo := (hBounds a.htif.tohost_base).1,
    hhi := (hBounds a.htif.tohost_base).2,
    done := a.htif.done,
    bareF := bareFOf a,
    bareD := bareDOf a,
    tags := tagsOf a,
    pas := pasOf a,
    sp := spOf a }

/-! ## Translation on the fast path -/

/-- The physical address of a fetch at `va`: `va` in Bare mode, else a hit of the software TLB for fetch (0 on a
miss). The pages are read only by the superpage's lookup (its PTEs). -/
@[inline] def xlF (h : Hot) (pages : Pages) (va : UInt64) : UInt64 :=
  if h.bareF then va else look h.tags h.pas h.sp pages 1 va

/-- The physical address of a fetch at `va` without the superpage: `va` in Bare mode, else a hit of the 4 KiB table
for fetch (0 on a miss). It reads no memory, so it holds while `K` does: the block dispatch keeps it for a run of
blocks, during which stores may change the superpage's PTEs. -/
@[inline] def xlF4 (h : Hot) (va : UInt64) : UInt64 :=
  if h.bareF then va else look4 h.tags h.pas 1 va

/-- The physical address of a load at `va`: `va` in Bare mode, else a hit of the software TLB for read (0 on a
miss). -/
@[inline] def xlR (h : Hot) (pages : Pages) (va : UInt64) : UInt64 :=
  if h.bareD then va else look h.tags h.pas h.sp pages 2 va

/-- The physical address of a store at `va`: `va` in Bare mode, else a hit of the software TLB for write (0 on a
miss). -/
@[inline] def xlW (h : Hot) (pages : Pages) (va : UInt64) : UInt64 :=
  if h.bareD then va else look h.tags h.pas h.sp pages 4 va

/-! ## The state -/

/-- What the fast path never changes: the rest of the machine, and the fields the fast path reads from it. -/
structure K where
  a   : RV64_Arch_Model.Machine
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

/-- `RV64_Arch_Model`'s registers: x1..x31 from registers 1..31, and its stored `x 0` from register 32. -/
def viewX (x : Regs) : Fin 32 → BitVec 64 :=
  fun i => if i.val = 0 then (rgetN x 32 (by decide)).toBitVec else (rgetN x i.val (by omega)).toBitVec

/-- The registers from `RV64_Arch_Model`'s: register 0 is 0, register 32 is `RV64_Arch_Model`'s stored `x 0`; each split into
its halves (entry `i` is a half of register `i % 33`, the low half below 33). -/
def xOfArch (f : Fin 32 → BitVec 64) : Regs :=
  Vector.ofFn fun i =>
    let w : UInt64 :=
      if h : i.val % 33 = 32 then ⟨f 0⟩ else if i.val % 33 = 0 then 0 else ⟨f ⟨i.val % 33, by omega⟩⟩
    if i.val < 33 then w.toUInt32 else (w >>> 32).toUInt32

/-! ## The view as `RV64_Arch_Model`'s state -/

/-- The memory as `RV64_Arch_Model` sees it: below 2^32 the pages, at and above 2^32 `hi`. -/
def viewMem64 (pages : Pages) (hi : LIFT.Mem) : LIFT.Mem :=
  fun a => if a < 2 ^ 32 then (byteAt pages a).toBitVec else hi a

/-- `RV64_Arch_Model`'s state, and the driver's count of steps since the last tick. -/
def view (m : M) : RV64_Arch_Model.Machine × Nat :=
  ({ m.k.a with
      pc := m.pc.toBitVec, nextPC := m.pc.toBitVec, x := viewX m.x, minstret_increment := m.minc,
      csr := { m.k.a.csr with minstret := m.minstret.toBitVec, mcycle := m.mcycle.toBitVec,
                              mtime := m.mtime.toBitVec, mip := m.mip.toBitVec },
      mem := viewMem64 m.pages m.k.a.mem },
   if m.cnt then 1 else 0)

/-- `K` from `RV64_Arch_Model`'s state, with the memory at and above 2^32 given (`hi`): the registers zero, so no closure
over them is kept. -/
def kOfArch (hi : LIFT.Mem) (a : RV64_Arch_Model.Machine) : K :=
  let ka : RV64_Arch_Model.Machine := { a with x := fun _ => 0, mem := hi }
  { a := ka, hot := hotOf ka }

/-- The state from `RV64_Arch_Model`'s state, with the given pages and the memory at and above 2^32 (`hi`; the caller
brings the pages up to date: `RV64_Arch_Model`'s memory is a function and cannot be read back whole). -/
def ofArch (pages : Pages) (hi : LIFT.Mem) (a : RV64_Arch_Model.Machine) (n : Nat) : M :=
  { pc := ⟨a.pc⟩, x := xOfArch a.x, pages := pages, minstret := ⟨a.csr.minstret⟩, mcycle := ⟨a.csr.mcycle⟩,
    mtime := ⟨a.csr.mtime⟩, mip := ⟨a.csr.mip⟩, minc := a.minstret_increment, cnt := n == 1, k := kOfArch hi a }

end LIFTRV64Sail.Fast_Engine
