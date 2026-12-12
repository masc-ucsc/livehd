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

The pico platform's start (milestone M3b; `Arch_Model.Platform.pico`, `LIFTRVSail/Pico_Arch.lean`):
- `initMemAt base img fillKiB` and `startStateAt base img fillKiB`: the same with the fill from
  `base` (`initMem` and `startState` fill from 0x80000000). The pico platform's RAM starts at 0;
- `startSeqPico`: `sail_model_init`, then the pico platform's memory map, the reset pc 0,
  `init_model`, and `misa` with M and C cleared. No HTIF and no `init_boot_requirements`.
-/
import LeanRV32IMC
import HDLProof.Run.Image
import LIFTRVSail.Sail_Oracle.Regs
import LIFTRVSail.Arch_Model.Machine

open PreSail Sail LeanRV32IMC.Functions

namespace LIFTRVSail.Sail_Oracle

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

/-- `misa` on the pico platform: RV32 (MXL = 01) and I, 0x40000100 (`LIFTRVSail.Pico.misaPico`). It is
`reset_misa`'s value 0x40001104 with M (bit 12) and C (bit 2) cleared. -/
def misaPico : BitVec 32 := 0x40000100#32

/-- **The start sequence on the pico platform** (PicoRV32: RAM the whole 32-bit space, reset at 0, RV32I):
- `sail_model_init`, as in `startSeq`;
- the six memory-map registers take `Arch_Model.Platform.pico`'s values: RAM [0, 2^32), the ROM and
  the CLINT above 2^32, where no access reaches them;
- `set_pc_reset_address 0`;
- `init_model`: Sail's configuration check (it checks that RAM, ROM and CLINT do not overlap), the
  HTIF registers, and the reset (`reset_misa` gives 0x40001104: RV32, I, M, C);
- `misa` := `misaPico`, M and C cleared. `misa` is writable in this configuration
  (`sys_enable_writable_misa`). So this is the state of a hart of this configuration whose software
  cleared M and C right after reset. A CSR write of 0x40000100 to `misa` legalizes to this value
  when the next pc is a multiple of 4 (Sail's `legalize_misa`; C may be cleared only then).
No HTIF: the program ends by trapping, not through `tohost`. No `init_boot_requirements`:
PicoRV32's registers start at 0, so x10 and x11 stay 0. -/
def startSeqPico : SailM Unit := do
  sail_model_init ()
  Sail.writeReg Register.plat_ram_base Arch_Model.Platform.pico.ram_base
  Sail.writeReg Register.plat_ram_size Arch_Model.Platform.pico.ram_size
  Sail.writeReg Register.plat_rom_base Arch_Model.Platform.pico.rom_base
  Sail.writeReg Register.plat_rom_size Arch_Model.Platform.pico.rom_size
  Sail.writeReg Register.plat_clint_base Arch_Model.Platform.pico.clint_base
  Sail.writeReg Register.plat_clint_size Arch_Model.Platform.pico.clint_size
  set_pc_reset_address 0#64
  init_model ""
  Sail.writeReg Register.misa misaPico

end LIFTRVSail.Sail_Oracle
