/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine`: the state, its view as `RV32_Arch_Model`'s state, and the way back

`Fast_Engine`'s state holds the same information as `RV32_Arch_Model`'s (`RV32_Arch_Model.Machine`, plus the driver's count of
steps since the last clock tick), in machine words:

- `pc`, and the registers in a `Vector UInt32 33` (`Regs`, the size in the type): entries 0..31 are
  x0..x31, with entry 0 always 0, so a read needs no test for x0; entry 32 keeps `RV32_Arch_Model`'s stored
  `x 0`, which `RV32_Arch_Model` never reads (its `readX` gives 0 for x0), so that the conversion back from
  `RV32_Arch_Model` loses nothing. A register number is a `Reg`: a `UInt32` with a proof that it is below 32
  (the decoder makes it from a 5-bit field of the word), so a register read or write is one array access
  with no bound check and no fallback (since 2026-12-12; before, an `Array UInt32` and a test of the
  index against the array's size at every access);
- memory in pages (`Fast_Engine/Mem.lean`);
- the fields the fast path changes: `minstret`, `mcycle`, `mtime`, `mip`, Sail's
  `minstret_increment` (`minc`) and the driver's tick count (`cnt`: one step since the last tick);
- everything else in `K`, a record the fast path reads but never changes: the other CSRs, the
  privilege, the HTIF device, and the bounds of the HTIF window (`hlo`, `hhi`, computed from
  `tohost`).

Sail's `nextPC` is not kept: after every step it equals `pc` (`tick_pc`).

`view` gives `RV32_Arch_Model`'s state; `ofArch` goes back. The slow path (`Fast_Engine/Step.lean`) is `ofArch` of
`RV32_Arch_Model`'s own step on the `view`.
-/
import LIFTRV32Sail.Fast_Engine.Mem
import LIFTRV32Sail.RV32_Arch_Model.Step

namespace LIFTRV32Sail.Fast_Engine

open LIFTRV

/-! ## Registers -/

/-- A register number, 0..31, with its bound. At run time it is a `UInt32` (the bound is a proof, and
erased), so a read or write at it is one array access with no bound check (`rget`, `rset`). The decoder
makes it from a 5-bit field of the word (`Fast_Engine/Decode.lean`: `rdR`, `rs1R`, `rs2R`). -/
structure Reg where
  val : UInt32
  lt  : val.toNat < 32

instance : Repr Reg := ⟨fun r p => reprPrec r.val p⟩

/-- x0, the register number 0. -/
instance : OfNat Reg 0 := ⟨⟨0, by decide⟩⟩

/-- A value masked to its low 5 bits is below 32. -/
theorem and31_lt (v : UInt32) : (v &&& 31).toNat < 32 := by
  rw [UInt32.toNat_and]; exact Nat.lt_of_le_of_lt Nat.and_le_right (by decide)

/-- The register numbered by the low 5 bits of `r` (the generated code's register fields, which arrive as
`UInt32` words: `Generated_Engine/Iface.lean`). -/
@[inline] def Reg.ofLow (r : UInt32) : Reg := ⟨r &&& 31, and31_lt r⟩

/-- A register number as an index into the register file: below 33. -/
theorem Reg.idx_lt (r : Reg) : r.val.toUSize.toNat < 33 := by
  rw [UInt32.toNat_toUSize]; have := r.lt; omega

/-- The register file: 33 entries (entries 0..31 are x0..x31, entry 0 always 0; entry 32 is
`RV32_Arch_Model`'s stored `x 0`), its size in its type. -/
abbrev Regs := Vector UInt32 33

/-- Register `r`; entry 0 is always 0. One array access: `r` is below 32 and the file has 33 entries. -/
@[inline] def rget (x : Regs) (r : Reg) : UInt32 :=
  x.uget r.val.toUSize r.idx_lt

/-- Write register `r`; a write to x0 changes nothing. One array write, no bound check. -/
@[inline] def rset (x : Regs) (r : Reg) (v : UInt32) : Regs :=
  if r.val == 0 then x else
  ⟨x.toArray.uset r.val.toUSize v (by rw [x.size_toArray]; exact r.idx_lt), by simp⟩

/-- What the fast path never changes. -/
structure K where
  mstatus       : UInt64
  misa          : UInt32
  mie           : UInt32
  mtvec         : UInt32
  mscratch      : UInt32
  mepc          : UInt32
  mcause        : UInt32
  mtval         : UInt32
  mcountinhibit : UInt32
  mtimecmp      : UInt64
  tselect       : UInt32
  priv          : Priv
  htif          : RV32_Arch_Model.Htif
  /-- an access `[a, a + 4)` with `a + 4 < hlo` or `a ≥ hhi` is outside the HTIF window -/
  hlo           : UInt64
  hhi           : UInt64

/-- `k` with `misa` replaced by `v`: the `K` the decoder and the jump check read in a step folded to a fixed
`misa` (`Fast_Engine/Step.lean`: `stepFM`; `Profile_Fold.lean`). -/
@[inline] def K.withMisa (k : K) (v : UInt32) : K := { k with misa := v }

@[simp] theorem K.withMisa_self (k : K) : k.withMisa k.misa = k := rfl

theorem K.withMisa_of_eq {k : K} {v : UInt32} (h : k.misa = v) : k.withMisa v = k := by subst h; rfl

/-- The state of `Fast_Engine`, as a record (the run loop takes its fields as arguments). -/
structure M where
  pc       : UInt32
  x        : Regs
  pages    : Pages
  minstret : UInt64
  mcycle   : UInt64
  mtime    : UInt64
  mip      : UInt32
  /-- Sail's `minstret_increment` -/
  minc     : Bool
  /-- the driver's count of steps since the last tick: true for one -/
  cnt      : Bool
  k        : K

/-! ## The view of the registers -/

/-- `RV32_Arch_Model`'s registers: x1..x31 from entries 1..31, and its stored `x 0` from entry 32. -/
def viewX (x : Regs) : Fin 32 → BitVec 32 :=
  fun i => if i.val = 0 then (x.toArray[32]?.getD 0).toBitVec else (x.toArray[i.val]?.getD 0).toBitVec

/-- The registers from `RV32_Arch_Model`'s: entry 0 is 0, entry 32 is `RV32_Arch_Model`'s stored `x 0`. -/
def xOfArch (f : Fin 32 → BitVec 32) : Regs :=
  ⟨Array.ofFn (n := 33) fun i =>
    if h : i.val = 32 then ⟨f 0⟩ else if i.val = 0 then 0 else ⟨f ⟨i.val, by omega⟩⟩, Array.size_ofFn⟩

/-! ## The HTIF window -/

/-- The bounds `(hlo, hhi)` of the HTIF window: `[tohost, tohost + 8)`, as Sail's
`within_htif_writable` computes it (`tohost + 8` on 34 bits). Without HTIF, `(0, 0)`: every
access is outside. -/
def hBounds : Option (BitVec 34) → UInt64 × UInt64
  | none => (0, 0)
  | some b => (b.toNat.toUInt64, (b + 8#34).toNat.toUInt64)

/-- The access `[a, a + 4)` (or a narrower one at `a`) is outside the HTIF window. -/
@[inline] def hOK (k : K) (a : UInt32) : Bool :=
  a.toUInt64 + 4 < k.hlo || a.toUInt64 ≥ k.hhi

/-! ## The view as `RV32_Arch_Model`'s state -/

/-- The CSRs as `RV32_Arch_Model` keeps them. -/
def viewCsr (m : M) : Csr :=
  { mstatus := m.k.mstatus.toBitVec, misa := m.k.misa.toBitVec, mie := m.k.mie.toBitVec,
    mip := m.mip.toBitVec, mtvec := m.k.mtvec.toBitVec, mscratch := m.k.mscratch.toBitVec,
    mepc := m.k.mepc.toBitVec, mcause := m.k.mcause.toBitVec, mtval := m.k.mtval.toBitVec,
    mcountinhibit := m.k.mcountinhibit.toBitVec, mcycle := m.mcycle.toBitVec,
    minstret := m.minstret.toBitVec, mtime := m.mtime.toBitVec, mtimecmp := m.k.mtimecmp.toBitVec,
    tselect := m.k.tselect.toBitVec }

/-- `RV32_Arch_Model`'s state, and the driver's count of steps since the last tick. -/
def view (m : M) : RV32_Arch_Model.Machine × Nat :=
  ({ pc := m.pc.toBitVec, x := viewX m.x, csr := viewCsr m, priv := m.k.priv,
     nextPC := m.pc.toBitVec, minstret_increment := m.minc, htif := m.k.htif,
     mem := viewMem m.pages },
   if m.cnt then 1 else 0)

/-- `K` from `RV32_Arch_Model`'s state. -/
def kOfArch (a : RV32_Arch_Model.Machine) : K :=
  { mstatus := ⟨a.csr.mstatus⟩, misa := ⟨a.csr.misa⟩, mie := ⟨a.csr.mie⟩, mtvec := ⟨a.csr.mtvec⟩,
    mscratch := ⟨a.csr.mscratch⟩, mepc := ⟨a.csr.mepc⟩, mcause := ⟨a.csr.mcause⟩,
    mtval := ⟨a.csr.mtval⟩, mcountinhibit := ⟨a.csr.mcountinhibit⟩, mtimecmp := ⟨a.csr.mtimecmp⟩,
    tselect := ⟨a.csr.tselect⟩, priv := a.priv, htif := a.htif,
    hlo := (hBounds a.htif.tohost_base).1, hhi := (hBounds a.htif.tohost_base).2 }

/-- The state from `RV32_Arch_Model`'s state, with the given pages (the caller brings the pages up to date:
`RV32_Arch_Model`'s memory is a function and cannot be read back whole). -/
def ofArch (pages : Pages) (a : RV32_Arch_Model.Machine) (n : Nat) : M :=
  { pc := ⟨a.pc⟩, x := xOfArch a.x, pages := pages, minstret := ⟨a.csr.minstret⟩,
    mcycle := ⟨a.csr.mcycle⟩, mtime := ⟨a.csr.mtime⟩, mip := ⟨a.csr.mip⟩,
    minc := a.minstret_increment, cnt := n == 1, k := kOfArch a }

/-! ## The start -/

/-- The start state: `RV32_Arch_Model.init entry tohost (viewMem pages)` (the reset of Sail's
`init_sail` sequence), with x10 = mhartid = 0 and x11 = 4096 (`init_boot_requirements`). -/
def init (entry : UInt32) (tohost : Option UInt64) (pages : Pages) : M :=
  let a := RV32_Arch_Model.init entry.toBitVec (tohost.map (·.toBitVec)) (viewMem pages)
  ofArch pages a 0

end LIFTRV32Sail.Fast_Engine
