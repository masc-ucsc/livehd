/-
# lift_oracle's start: the memory, the registers and Sail's start sequence

What `lift_oracle` (`Sail_Oracle/Main.lean`) runs before its first step, as definitions the bridge's
start theorem (`Sail_Bridge/Reset.lean`) names:
- `initMem img fillKiB`: Sail's memory map. The first `fillKiB` KiB of RAM at 0x80000000 are
  zero, then the image's segments are written, one byte at a time. Sail's memory reads fail on a
  byte never written.
- `startState img fillKiB`: Sail's state before the start sequence: every register at its default
  (`initRegs`, as the C emulator starts them at zero) and the memory `initMem img fillKiB`.
- `startSeq entry tohost`: the start sequence of the C emulator's `init_sail`: `sail_model_init`,
  `set_pc_reset_address entry`, `enable_htif tohost` (when the program has a `tohost`),
  `init_model` and `init_boot_requirements`.
-/
import LeanRV32IMC
import HDLProof.Run.Image
import LIFTRVSail.Sail_Oracle.Regs

open PreSail Sail LeanRV32IMC.Functions

namespace LIFTRVSail.Sail_Oracle

abbrev St := SequentialState RegisterType trivialChoiceSource

/-- Sail's start memory: `fillKiB` KiB of zeros from 0x80000000, then the image's segments. -/
def initMem (img : HDLProof.Run.Image) (fillKiB : Nat) : Std.ExtHashMap Nat (BitVec 8) := Id.run do
  let mut m : Std.ExtHashMap Nat (BitVec 8) := ∅
  for i in [0:fillKiB * 1024] do
    m := m.insert (0x80000000 + i) 0
  for seg in img.segments do
    for i in [0:seg.memsz] do
      let v : UInt8 := if i < seg.bytes.size then seg.bytes.get! i else 0
      m := m.insert (seg.addr + i) (BitVec.ofNat 8 v.toNat)
  return m

/-- Sail's state before the start sequence: every register at its default, the memory
`initMem img fillKiB`. -/
def startState (img : HDLProof.Run.Image) (fillKiB : Nat) : St :=
  { regs := initRegs, choiceState := (), mem := initMem img fillKiB,
    tags := (), cycleCount := 0, sailOutput := #[] }

/-- The start sequence (the C emulator's `init_sail`), for a program entering at `entry` with
HTIF at `tohost` when given. -/
def startSeq (entry : Nat) (tohost : Option Nat) : SailM Unit := do
  sail_model_init ()
  set_pc_reset_address (BitVec.ofNat 64 entry)
  if let some th := tohost then enable_htif (BitVec.ofNat 64 th)
  init_model ""
  init_boot_requirements ()

end LIFTRVSail.Sail_Oracle
