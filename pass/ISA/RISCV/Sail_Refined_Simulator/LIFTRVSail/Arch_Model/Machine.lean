/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Arch_Model`: the machine, the configuration, the registers and the reset

`Machine` is the state `Arch_Model` steps: the shared RV32 state (`LIFTRV.State`: pc, x, CSRs,
privilege), the Sail registers that the step itself uses (`nextPC`, `minstret_increment`), the HTIF
device and the memory (`LIFT.Mem`).

## Sail registers that are constants here

Sail's model has 166 registers. In this configuration (`Sail/intake/configs/rv32imc_lift.json`)
most of them never change after `init_model`, because no instruction can reach a write to them:
the CSR is not accessible (`is_CSR_accessible` is false: S, U, F, V, PMP, Smcntrpmf, Zkr, Zicfilp
are off), or the register belongs to an unselected extension. `Arch_Model` uses their values as constants:

| Sail register | value | why it never changes |
|---|---|---|
| `medeleg`, `mideleg` | 0 | CSRs need S |
| `mcounteren`, `scounteren` | 0 | CSRs need U and S |
| `menvcfg`, `senvcfg`, `mseccfg` | 0 (`legalize_*` of 0 at init) | CSRs need U, S, Zkr or Zicfilp |
| `mcyclecfg`, `minstretcfg` | 0 | CSRs need Smcntrpmf |
| `satp` | 0 | CSR needs S |
| `elp` | 0 (`NO_LP_EXPECTED`) | written only by Zicfilp |
| `mvendorid`, `marchid`, `mimpid`, `mhartid`, `mconfigptr` | 0 | read-only CSRs |
| `hart_state` | `HART_ACTIVE` | WFI is a nop (`wait_is_nop WAIT_WFI`); no other wait exists |
| `plat_ram_*`, `plat_rom_*`, `plat_clint_*` | the platform's map (`Machine.plat`) | set once at the start (`sail_model_init`, or a start sequence after it); no instruction writes them |

The lockstep harness (`Sail_Oracle/Lockstep.lean`) checks these values on Sail's side after every step.

## The platform

The memory map is Sail's six registers `plat_ram_base` .. `plat_clint_size`. They are constant during
a run, but a start sequence may set them after `sail_model_init` (Sail's `init_model` then checks that
the regions do not overlap). `Machine.plat` holds them, so one `Arch_Model` serves every platform:
- `Platform.lift`, the configuration's map (`rv32imc_lift.json`: RAM at 0x80000000, 2 GiB; ROM at
  0x1000; CLINT at 0x2000000). It is `Machine.plat`'s default: route 1's engines and `archStart` use it;
- `Platform.pico`, PicoRV32's (milestone M3b): RAM the whole 32-bit space [0, 2^32), the ROM and
  the CLINT above it (physical addresses have 34 bits in RV32; a load, store or fetch reaches only
  the first 2^32).
-/
import LIFT.Mem
import LIFTRV.Arch
import LIFTRVSail.Arch_Model.Types

namespace LIFTRVSail.Arch_Model

open LIFTRV

/-! ## The configuration's constants (`rv32imc_lift.json`) -/

/-- RAM: `platform.ram`, base 0x80000000, size 2 GiB. -/
def plat_ram_base : Nat := 0x80000000
def plat_ram_size : Nat := 0x80000000
/-- ROM: `platform.rom`, base 0x1000, size 4 KiB. -/
def plat_rom_base : Nat := 0x1000
def plat_rom_size : Nat := 0x1000
/-- CLINT: `platform.clint`, base 0x2000000, size 0xC0000. -/
def plat_clint_base : BitVec 34 := 0x2000000#34
def plat_clint_size : Nat := 0xC0000
/-- `platform.instructions_per_tick`: the driver calls `tick_clock` every 2 retired steps. -/
def plat_insns_per_tick : Nat := 2
/-- `memory.misaligned.supported = false`: misaligned loads and stores trap. -/
def plat_enable_misaligned_access : Bool := false
/-- Sail's `htif_tohost_size`: the HTIF window is 8 bytes. -/
def htif_tohost_size : Nat := 8
/-- `base.writable_hpm_counters` (Sail's `sys_writable_hpm_counters`). -/
def sys_writable_hpm_counters : BitVec 32 := 0xFFFFFFFF#32
/-- `base.writable_misa`. -/
def sys_enable_writable_misa : Bool := true

/-! ## The platform: Sail's memory-map registers -/

/-- A platform's memory map: Sail's registers `plat_ram_base`, `plat_ram_size`, `plat_rom_base`,
`plat_rom_size`, `plat_clint_base` and `plat_clint_size` (34-bit physical addresses in RV32), with
two facts every platform here has: RAM ends at or below 2^32, and the ROM ends at or below 2^32 or
starts at or above it. A load, store or fetch reaches only the first 2^32 physical addresses (Bare
translation of a 32-bit address), so with them an access inside RAM or the ROM ends below 2^32. -/
structure Platform where
  ram_base   : BitVec 34
  ram_size   : BitVec 34
  rom_base   : BitVec 34
  rom_size   : BitVec 34
  clint_base : BitVec 34
  clint_size : BitVec 34
  ram_fits   : ram_base.toNat + ram_size.toNat ≤ 2 ^ 32
  rom_fits   : rom_base.toNat + rom_size.toNat ≤ 2 ^ 32 ∨ 2 ^ 32 ≤ rom_base.toNat

/-- Two platforms are equal when their six registers are. -/
theorem Platform.ext {p q : Platform} (h1 : p.ram_base = q.ram_base) (h2 : p.ram_size = q.ram_size)
    (h3 : p.rom_base = q.rom_base) (h4 : p.rom_size = q.rom_size) (h5 : p.clint_base = q.clint_base)
    (h6 : p.clint_size = q.clint_size) : p = q := by
  cases p; cases q; simp only at h1 h2 h3 h4 h5 h6; subst h1 h2 h3 h4 h5 h6; rfl

/-- The configuration's map (`rv32imc_lift.json`), the values `sail_model_init` writes: the constants
above. -/
def Platform.lift : Platform where
  ram_base := 0x80000000#34
  ram_size := 0x80000000#34
  rom_base := 0x1000#34
  rom_size := 0x1000#34
  clint_base := plat_clint_base
  clint_size := 0xC0000#34
  ram_fits := by decide
  rom_fits := by decide

/-- PicoRV32's map (milestone M3b): RAM is [0, 2^32), every address a load, store or fetch can
reach; the ROM (4 KiB) and the CLINT (Sail's size) sit above it, at 2^32 + 0x1000 and
2^32 + 0x2000000, where no access reaches them. -/
def Platform.pico : Platform where
  ram_base := 0#34
  ram_size := 0x100000000#34
  rom_base := 0x100001000#34
  rom_size := 0x1000#34
  clint_base := 0x102000000#34
  clint_size := 0xC0000#34
  ram_fits := by decide
  rom_fits := by decide

theorem Platform.lift_ram_base : Platform.lift.ram_base.toNat = plat_ram_base := rfl
theorem Platform.lift_ram_size : Platform.lift.ram_size.toNat = plat_ram_size := rfl
theorem Platform.lift_rom_base : Platform.lift.rom_base.toNat = plat_rom_base := rfl
theorem Platform.lift_rom_size : Platform.lift.rom_size.toNat = plat_rom_size := rfl
theorem Platform.lift_clint_base : Platform.lift.clint_base = plat_clint_base := rfl
theorem Platform.lift_clint_size : Platform.lift.clint_size.toNat = plat_clint_size := rfl

/-! ## The machine -/

/-- The HTIF device: Sail's registers `htif_tohost_base`, `htif_tohost`, `htif_done`,
`htif_exit_code`, `htif_cmd_write` and `htif_payload_writes`. -/
structure Htif where
  tohost_base    : Option (BitVec 34) := none
  tohost         : BitVec 64 := 0
  done           : Bool := false
  exit_code      : BitVec 64 := 0
  cmd_write      : BitVec 1 := 0
  payload_writes : BitVec 4 := 0
  deriving Repr, DecidableEq

/-- The state of `Arch_Model`. `toState.pc` is Sail's `PC`, `toState.priv` its `cur_privilege`. -/
structure Machine extends LIFTRV.State where
  /-- Sail's `nextPC`: where `tick_pc` moves `PC` at the end of a step -/
  nextPC             : BitVec 32
  /-- Sail's `minstret_increment`: set at the start of each step, cleared by a write to minstret -/
  minstret_increment : Bool
  htif               : Htif
  /-- physical memory, by byte address (Sail's memory map; every byte present) -/
  mem                : LIFT.Mem
  /-- the platform's memory map (Sail's `plat_*` registers); no step changes it -/
  plat               : Platform := Platform.lift

/-- A register index as a `Fin 32`. -/
def regFin (r : regidx) : Fin 32 := ⟨r.toNat, r.isLt⟩

/-- Sail's `rX_bits`: register `r`, with `x0` reading 0. -/
def rX_bits (m : Machine) (r : regidx) : BitVec 32 := m.toState.readX (regFin r)

/-- Sail's `wX_bits`: write register `r`; a write to `x0` changes nothing. -/
def wX_bits (m : Machine) (r : regidx) (v : BitVec 32) : Machine :=
  { m with toState := m.toState.writeX (regFin r) v }

/-- Replace the CSRs. -/
def Machine.setCsr (m : Machine) (c : Csr) : Machine := { m with csr := c }

/-- Sail's `set_next_pc`. -/
def set_next_pc (m : Machine) (pc : BitVec 32) : Machine := { m with nextPC := pc }

/-- Sail's `tick_pc`: `PC` takes `nextPC`. -/
def tick_pc (m : Machine) : Machine := { m with pc := m.nextPC }

/-! ## Privilege levels (Sail's `privLevel_to_bits`, `privLevel_bits_forwards`) -/

/-- Sail's `privLevel_to_bits`. -/
def privLevel_to_bits : Priv → BitVec 2
  | .user => 0b00#2
  | .supervisor => 0b01#2
  | .machine => 0b11#2

/-- Sail's `privLevel_bits_forwards (b, 0)`. `0b10` is an internal error in Sail; it cannot occur
here (`mstatus.MPP` only ever holds 0b00 or 0b11), and `Arch_Model` maps it to `machine`. -/
def privLevel_of_bits (b : BitVec 2) : Priv :=
  if b = 0b00#2 then .user else if b = 0b01#2 then .supervisor else .machine

/-! ## Reset (Sail's `sail_model_init`, `init_model`, `init_boot_requirements`) -/

/-- Sail's `reset_misa`, on the value `sail_model_init` left in `misa`. -/
def reset_misa (misa : BitVec 32) : BitVec 32 :=
  let misa := _update_Misa_A misa 0#1        -- hartSupports Ext_A = false
  let misa := _update_Misa_C misa 1#1        -- hartSupports Ext_C = true
  let misa := _update_Misa_B misa 0#1        -- hartSupports Ext_B = false
  let misa := _update_Misa_M misa 1#1        -- hartSupports Ext_M = true
  let misa := _update_Misa_U misa 0#1        -- hartSupports Ext_U = false
  let misa := _update_Misa_S misa 0#1        -- hartSupports Ext_S = false
  let misa := _update_Misa_V misa 0#1        -- hartSupports Ext_V = false
  let misa := _update_Misa_E misa 0#1        -- base_E_enabled = false
  let misa := _update_Misa_I misa (~~~(_get_Misa_E misa))
  let misa := _update_Misa_F misa 0#1        -- hartSupports Ext_F = false
  _update_Misa_D misa 0#1

/-- The state after the oracle's start sequence (`Sail_Oracle/Main.lean`, the C emulator's
`init_sail`): every register at its default (zero), then `sail_model_init`,
`set_pc_reset_address entry`, `enable_htif tohost` (when the program has a `tohost`), `init_model`
(`init_platform`, then `reset`: `reset_sys`) and `init_boot_requirements`. The memory is given. -/
def init (entry : BitVec 32) (tohost : Option (BitVec 64)) (mem : LIFT.Mem) : Machine :=
  -- sail_model_init: misa.MXL := RV32 (0b01), mstatus := 0
  let misa : BitVec 32 := _update_Misa_MXL 0#32 0b01#2
  let mstatus : BitVec 64 := 0#64
  -- reset_sys: cur_privilege := Machine, mstatus.MIE := 0, mstatus.MPRV := 0, reset_misa,
  -- PC := nextPC := pc_reset_address, mcause := 0
  let mstatus := updateSubrange mstatus 3 3 0#1
  let mstatus := updateSubrange mstatus 17 17 0#1
  let misa := reset_misa misa
  let s : LIFTRV.State :=
    { pc := entry, x := fun _ => 0#32, csr := { mstatus := mstatus, misa := misa, mcause := 0#32 },
      priv := .machine }
  -- init_boot_requirements: x10 := mhartid (0), x11 := 4096
  let s := (s.writeX 10 0#32).writeX 11 (BitVec.ofNat 32 4096)
  { toState := s, nextPC := entry, minstret_increment := false,
    htif := { tohost_base := tohost.map (fun a => a.truncate 34) }, mem := mem }

/-- The start on platform `pl` with `misa` reset to `misa` and every register 0: `init`'s machine
without `init_boot_requirements` (x10 and x11 stay 0), with `misa` and the platform replaced. A
start sequence that runs `sail_model_init`, writes the platform registers, `set_pc_reset_address`,
`init_model` and then writes `misa` ends in it (`Sail_Bridge/OracleStart.lean`). -/
def initOn (pl : Platform) (misa : BitVec 32) (entry : BitVec 32) (tohost : Option (BitVec 64))
    (mem : LIFT.Mem) : Machine :=
  let m := init entry tohost mem
  { m with x := fun _ => 0#32, csr := { m.csr with misa := misa }, plat := pl }

end LIFTRVSail.Arch_Model
