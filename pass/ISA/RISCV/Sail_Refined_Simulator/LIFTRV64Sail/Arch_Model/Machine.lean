/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c stage 1), `Arch_Model`: the machine, the configuration, the registers, the reset

`Machine` is the state the RV64 `Arch_Model` steps: the pc, the 32 integer registers (64 bits), the machine-mode
CSRs, the privilege, the Sail registers the step itself uses (`nextPC`, `minstret_increment`), the reservation of
LR/SC (the two registers of the intake's RV64 patch, `lift_reservation_valid` and `lift_reservation`), the HTIF
device and the memory (`LIFT.Mem`).

As in route 1's RV32 `Arch_Model` (its `Machine.lean` has the table), most of Sail's registers never change after
`init_model` in this configuration (their CSRs need S, U, F, V, PMP, Smcntrpmf, Zkr or Zicfilp, all off), and
`Arch_Model` uses their values as constants: `medeleg`, `mideleg`, `mcounteren`, `scounteren`, `menvcfg`, `senvcfg`,
`mseccfg`, `mcyclecfg`, `minstretcfg`, `satp` are 0; `mvendorid`, `marchid`, `mimpid`, `mhartid`, `mconfigptr` are 0;
`hart_state` is active (WFI is a nop). The platform is the configuration's map (`rv64imac_lift.json`): RAM at
0x80000000 (2 GiB), ROM at 0x1000 (4 KiB), the CLINT at 0x2000000; physical addresses have 64 bits in RV64.
-/
import LIFT.Mem
import LIFTRV64Sail.Arch_Model.Types

namespace LIFTRV64Sail.Arch_Model

open LIFTRV

/-! ## The configuration's constants (`rv64imac_lift.json`) -/

def plat_ram_base : Nat := 0x80000000
def plat_ram_size : Nat := 0x80000000
def plat_rom_base : Nat := 0x1000
def plat_rom_size : Nat := 0x1000
def plat_clint_base : Nat := 0x2000000
def plat_clint_size : Nat := 0xC0000
/-- `platform.instructions_per_tick`: the driver calls `tick_clock` every 2 retired steps. -/
def plat_insns_per_tick : Nat := 2
/-- `memory.misaligned.supported = false`: misaligned loads and stores trap. -/
def plat_enable_misaligned_access : Bool := false
def htif_tohost_size : Nat := 8
def sys_writable_hpm_counters : BitVec 32 := 0xFFFFFFFF#32
def sys_enable_writable_misa : Bool := true

/-! ## The machine -/

/-- The machine-mode CSRs (RV64). `mcountinhibit` is 32 bits, as in Sail; `tselect` is the trigger select (no
triggers exist; Sail reads it back complemented). -/
structure Csr where
  mstatus       : BitVec 64 := 0
  misa          : BitVec 64 := 0
  mie           : BitVec 64 := 0
  mip           : BitVec 64 := 0
  mtvec         : BitVec 64 := 0
  mscratch      : BitVec 64 := 0
  mepc          : BitVec 64 := 0
  mcause        : BitVec 64 := 0
  mtval         : BitVec 64 := 0
  mcountinhibit : BitVec 32 := 0
  mcycle        : BitVec 64 := 0
  minstret      : BitVec 64 := 0
  mtime         : BitVec 64 := 0
  mtimecmp      : BitVec 64 := 0
  tselect       : BitVec 64 := 0
deriving Repr, DecidableEq

/-- The HTIF device: Sail's registers `htif_tohost_base`, `htif_tohost`, `htif_done`, `htif_exit_code`,
`htif_cmd_write`, `htif_payload_writes`. -/
structure Htif where
  tohost_base    : Option (BitVec 64) := none
  tohost         : BitVec 64 := 0
  done           : Bool := false
  exit_code      : BitVec 64 := 0
  cmd_write      : BitVec 1 := 0
  payload_writes : BitVec 4 := 0
  deriving Repr, DecidableEq

/-- The state of the RV64 `Arch_Model`. `pc` is Sail's `PC`, `priv` its `cur_privilege`. -/
structure Machine where
  pc                 : BitVec 64
  /-- the stored registers; entry 0 is never read (`rX_bits`) -/
  x                  : Fin 32 → BitVec 64
  csr                : Csr
  priv               : Priv
  /-- Sail's `nextPC` -/
  nextPC             : BitVec 64
  /-- Sail's `minstret_increment` -/
  minstret_increment : Bool
  /-- the reservation of LR/SC (the intake's registers `lift_reservation_valid`, `lift_reservation`) -/
  res_valid          : Bool := false
  res_addr           : BitVec 64 := 0
  htif               : Htif
  /-- physical memory, by byte address (every byte present) -/
  mem                : LIFT.Mem

def regFin (r : regidx) : Fin 32 := ⟨r.toNat, r.isLt⟩

/-- Sail's `rX_bits`: register `r`, with `x0` reading 0. -/
def rX_bits (m : Machine) (r : regidx) : BitVec 64 := if r = 0 then 0 else m.x (regFin r)

/-- Sail's `wX_bits`: write register `r`; a write to `x0` changes nothing. -/
def wX_bits (m : Machine) (r : regidx) (v : BitVec 64) : Machine :=
  if r = 0 then m else { m with x := fun j => if j = regFin r then v else m.x j }

def Machine.setCsr (m : Machine) (c : Csr) : Machine := { m with csr := c }

def set_next_pc (m : Machine) (pc : BitVec 64) : Machine := { m with nextPC := pc }

def tick_pc (m : Machine) : Machine := { m with pc := m.nextPC }

/-! ## Privilege levels -/

def privLevel_to_bits : Priv → BitVec 2
  | .user => 0b00#2
  | .supervisor => 0b01#2
  | .machine => 0b11#2

/-- Sail's `privLevel_bits_forwards (b, 0)`; `0b10` is an internal error in Sail (`mstatus.MPP` never holds it
here); `Arch_Model` maps it to `machine`. -/
def privLevel_of_bits (b : BitVec 2) : Priv :=
  if b = 0b00#2 then .user else if b = 0b01#2 then .supervisor else .machine

/-! ## Reset (Sail's `sail_model_init`, `init_model`, `init_boot_requirements`) -/

/-- Sail's `reset_misa`, on the value `sail_model_init` left in `misa` (MXL = RV64). -/
def reset_misa (misa : BitVec 64) : BitVec 64 :=
  let misa := _update_Misa_A misa 1#1        -- hartSupports Ext_A = true
  let misa := _update_Misa_C misa 1#1        -- hartSupports Ext_C = true
  let misa := _update_Misa_B misa 0#1
  let misa := _update_Misa_M misa 1#1        -- hartSupports Ext_M = true
  let misa := _update_Misa_U misa 0#1
  let misa := _update_Misa_S misa 0#1
  let misa := _update_Misa_V misa 0#1
  let misa := _update_Misa_E misa 0#1        -- base_E_enabled = false
  let misa := _update_Misa_I misa (~~~(_get_Misa_E misa))
  let misa := _update_Misa_F misa 0#1
  _update_Misa_D misa 0#1

/-- The state after the oracle's start sequence (`LIFTRV64Sail/Sail_Oracle/Start.lean`): every register zero,
then `sail_model_init` (misa.MXL := RV64; mstatus := 0, since S and U are off its SXL and UXL stay 0),
`set_pc_reset_address entry`, `enable_htif tohost`, `init_model` (`reset_sys`: Machine, mstatus.MIE := 0,
mstatus.MPRV := 0, `reset_misa`, the reservation cancelled, PC := nextPC := entry, mcause := 0) and
`init_boot_requirements` (x10 := mhartid = 0, x11 := 4096). The memory is given. -/
def init (entry : BitVec 64) (tohost : Option (BitVec 64)) (mem : LIFT.Mem) : Machine :=
  let misa : BitVec 64 := _update_Misa_MXL 0#64 0b10#2
  let mstatus : BitVec 64 := 0#64
  let mstatus := updateSubrange mstatus 3 3 0#1
  let mstatus := updateSubrange mstatus 17 17 0#1
  let misa := reset_misa misa
  let x : Fin 32 → BitVec 64 := fun j => if j = 11 then BitVec.ofNat 64 4096 else 0#64
  { pc := entry, x := x, csr := { mstatus := mstatus, misa := misa, mcause := 0#64 }, priv := .machine,
    nextPC := entry, minstret_increment := false, res_valid := false, res_addr := 0,
    htif := { tohost_base := tohost }, mem := mem }

end LIFTRV64Sail.Arch_Model
