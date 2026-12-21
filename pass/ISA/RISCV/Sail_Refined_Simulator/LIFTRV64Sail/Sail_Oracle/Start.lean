/-
# lift_oracle64's start: the memory, the registers and Sail's start sequence (LIFT G5c, RV64IMAC)

What `lift_oracle64` (`Sail_Oracle/Main.lean`) runs before its first step: route 1's RV32 oracle start
(`LIFTRV32Sail/Sail_Oracle/Start.lean`) on Sail's RV64IMAC model (`LeanRV64IMAC`), without the start on
another platform (`startSeqOn`).
- `initMem img fillKiB`: Sail's memory map. The first `fillKiB` KiB of RAM at 0x80000000 are
  zero, then the image's segments are written, one byte at a time. Sail's memory reads fail on a
  byte never written.
- `startState img fillKiB`: Sail's state before the start sequence: every register at its default
  (`initRegs`, as the C emulator starts them at zero) and the memory `initMem img fillKiB`.
- `startSeq entry tohost`: the start sequence of the C emulator's `init_sail`: `sail_model_init`,
  `set_pc_reset_address entry`, `enable_htif tohost` (when the program has a `tohost`),
  `init_model` and `init_boot_requirements`.
-/
import LeanRV64IMAC
import HDLProof.Run.Image
import LIFTRV64Sail.Sail_Oracle.Regs

open PreSail Sail LeanRV64IMAC.Functions

namespace LIFTRV64Sail.Sail_Oracle

abbrev St := SequentialState RegisterType trivialChoiceSource

/-- Sail's start memory with the fill from `base`: `fillKiB` KiB of zeros from `base`, then the
image's segments. -/
def initMemAt (base : Nat) (img : HDLProof.Run.Image) (fillKiB : Nat) : Std.ExtHashMap Nat (BitVec 8) := Id.run do
  let mut m : Std.ExtHashMap Nat (BitVec 8) := ∅
  for i in [0:fillKiB * 1024] do
    m := m.insert (base + i) 0
  for seg in img.segments do
    for i in [0:seg.memsz] do
      let v : UInt8 := if i < seg.bytes.size then seg.bytes.get! i else 0
      m := m.insert (seg.addr + i) (BitVec.ofNat 8 v.toNat)
  return m

/-- Sail's start memory: `fillKiB` KiB of zeros from 0x80000000, then the image's segments. -/
def initMem (img : HDLProof.Run.Image) (fillKiB : Nat) : Std.ExtHashMap Nat (BitVec 8) :=
  initMemAt 0x80000000 img fillKiB

/-- Sail's state before the start sequence, with the fill from `base`: every register at its
default, the memory `initMemAt base img fillKiB`. -/
def startStateAt (base : Nat) (img : HDLProof.Run.Image) (fillKiB : Nat) : St :=
  { regs := initRegs, choiceState := (), mem := initMemAt base img fillKiB,
    tags := (), cycleCount := 0, sailOutput := #[] }

/-- Sail's state before the start sequence: every register at its default, the memory
`initMem img fillKiB`. -/
def startState (img : HDLProof.Run.Image) (fillKiB : Nat) : St :=
  startStateAt 0x80000000 img fillKiB

/-- The start sequence (the C emulator's `init_sail`), for a program entering at `entry` with
HTIF at `tohost` when given. -/
def startSeq (entry : Nat) (tohost : Option Nat) : SailM Unit := do
  sail_model_init ()
  set_pc_reset_address (BitVec.ofNat 64 entry)
  if let some th := tohost then enable_htif (BitVec.ofNat 64 th)
  init_model ""
  init_boot_requirements ()

end LIFTRV64Sail.Sail_Oracle
