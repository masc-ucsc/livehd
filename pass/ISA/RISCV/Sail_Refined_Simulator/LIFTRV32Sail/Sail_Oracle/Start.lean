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

The start on another platform (a `Platform` value given by the caller, `RV32_Arch_Model/Machine.lean`):
- `initMemAt base img fillKiB` and `startStateAt base img fillKiB`: the same with the fill from
  `base` (`initMem` and `startState` fill from 0x80000000), for a platform whose RAM starts there;
- `startSeqOn p resetPc misa`: `sail_model_init`, then `p`'s memory map, the reset pc, `init_model`,
  and `misa` written. No HTIF and no `init_boot_requirements`. `RV32_Arch_Model.initOn p misa` is the
  machine it is meant to start (every register 0).
-/
import LeanRV32IMC
import HDLProof.Run.Image
import LIFTRV32Sail.Sail_Oracle.Regs
import LIFTRV32Sail.RV32_Arch_Model.Machine

open PreSail Sail LeanRV32IMC.Functions

namespace LIFTRV32Sail.Sail_Oracle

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

/-- **The start sequence on a platform given by the caller** (`p`: its six memory-map registers), for a
hart that resets at `resetPc` and whose `misa` is `misa` after the reset:
- `sail_model_init`, as in `startSeq`;
- the six memory-map registers take `p`'s values (for example RAM over the whole 32-bit space, with
  the ROM and the CLINT above 2^32, where no access reaches them);
- `set_pc_reset_address resetPc`;
- `init_model`: Sail's configuration check (it checks that RAM, ROM and CLINT do not overlap), the
  HTIF registers, and the reset (`reset_misa` gives 0x40001104: RV32, I, M, C);
- `misa` := `misa`. `misa` is writable in this configuration (`sys_enable_writable_misa`), so with
  M and C cleared (0x40000100) this is the state of a hart whose software cleared them right after
  reset; with 0x40001104 it writes the value the reset left.
No HTIF: a program ends some other way (a trap, a step count). No `init_boot_requirements`: x10
and x11 stay 0, as in `RV32_Arch_Model.initOn`. -/
def startSeqOn (p : RV32_Arch_Model.Platform) (resetPc : BitVec 64) (misa : BitVec 32) : SailM Unit := do
  sail_model_init ()
  Sail.writeReg Register.plat_ram_base p.ram_base
  Sail.writeReg Register.plat_ram_size p.ram_size
  Sail.writeReg Register.plat_rom_base p.rom_base
  Sail.writeReg Register.plat_rom_size p.rom_size
  Sail.writeReg Register.plat_clint_base p.clint_base
  Sail.writeReg Register.plat_clint_size p.clint_size
  set_pc_reset_address resetPc
  init_model ""
  Sail.writeReg Register.misa misa

end LIFTRV32Sail.Sail_Oracle
