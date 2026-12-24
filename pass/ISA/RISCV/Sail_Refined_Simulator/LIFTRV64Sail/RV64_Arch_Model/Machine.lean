/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), `RV64_Arch_Model`: the machine, the configuration, the registers, the reset

`Machine` is the state the RV64 `RV64_Arch_Model` steps: the pc, the 32 integer registers (64 bits), the machine- and
supervisor-mode CSRs, the privilege, the Sail registers the step itself uses (`nextPC`, `minstret_increment`), the
reservation of LR/SC (the two registers of the intake's RV64 patch, `lift_reservation_valid` and
`lift_reservation`), Sail's TLB (`tlb`, below), the HTIF device and the memory (`LIFT.Mem`).

As in route 1's RV32 `RV32_Arch_Model` (its `Machine.lean` has the table), some of Sail's registers never change after
`init_model` in this configuration (their CSRs need F, V, PMP, Smcntrpmf, Zkr or Zicfilp, all off), and
`RV64_Arch_Model` uses their values as constants: `mseccfg`, `mcyclecfg`, `minstretcfg` are 0; `mvendorid`, `marchid`,
`mimpid`, `mhartid`, `mconfigptr` are 0; `hart_state` is active (WFI is a nop). Since stage 2 (S, U, Sv39) the
delegation registers `medeleg` and `mideleg`, the counter enables `mcounteren` and `scounteren`, `menvcfg`,
`senvcfg` and the supervisor CSRs (`stvec`, `sscratch`, `sepc`, `scause`, `stval`, `satp`) are state.
The platform is the configuration's map (`rv64imac_lift.json`): RAM at 0x80000000 (2 GiB), ROM at 0x1000 (4 KiB),
the CLINT at 0x2000000; physical addresses have 64 bits in RV64.

**The TLB.** Sail's model keeps a TLB (`sys/vmem_tlb.sail`: 64 entries, indexed by the low six bits of the virtual
page number, filled by a page walk that needs no A/D update, emptied by `SFENCE.VMA` and at reset). Its state
changes what an instruction does: an entry stays in use after the page table changes until `SFENCE.VMA` removes
it, and a hit checks the permissions of the cached PTE. `RV64_Arch_Model` keeps the same TLB (`TLB_Entry`, `tlb`) and
fills, looks up and flushes it as Sail does (`Vmem.lean`), so that a run of `RV64_Arch_Model` is a run of Sail's model.
-/
import LIFT.Mem
import LIFTRV64Sail.RV64_Arch_Model.Types

namespace LIFTRV64Sail.RV64_Arch_Model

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

/-- The CSRs (RV64). `mcountinhibit`, `mcounteren` and `scounteren` are 32 bits, as in Sail; `tselect` is the
trigger select (no triggers exist; Sail reads it back complemented). `sstatus`, `sie` and `sip` are views of
`mstatus`, `mie` and `mip` (no state of their own, as in Sail). -/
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
  medeleg       : BitVec 64 := 0
  mideleg       : BitVec 64 := 0
  mcounteren    : BitVec 32 := 0
  scounteren    : BitVec 32 := 0
  menvcfg       : BitVec 64 := 0
  senvcfg       : BitVec 64 := 0
  stvec         : BitVec 64 := 0
  sscratch      : BitVec 64 := 0
  sepc          : BitVec 64 := 0
  scause        : BitVec 64 := 0
  stval         : BitVec 64 := 0
  satp          : BitVec 64 := 0
deriving Repr, DecidableEq

/-- Sail's `TLB_Entry` (`sys/vmem_tlb.sail`): one TLB entry, sized for Sv57 as in Sail. -/
structure TLB_Entry where
  asid      : BitVec 16
  global    : Bool
  vpn       : BitVec 45
  levelMask : BitVec 45
  ppn       : BitVec 44
  pte       : BitVec 64
  pteAddr   : BitVec 64
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `num_tlb_entries`. -/
def num_tlb_entries : Nat := 64

/-- Sail's TLB register: 64 entries, each empty or an entry. -/
abbrev TLB := Vector (Option TLB_Entry) 64

/-- An empty TLB (Sail's `vector_init(None())`). -/
def emptyTLB : TLB := Vector.replicate 64 none

/-- **A core profile's settings**: what a core's profile may change in `RV64_Arch_Model`, each `true` in Sail's
configuration (`Profile64.sail`, the default). A profile that turns one off runs a core's deviation from Sail, so that
a comparison with that core reports it as a profile difference rather than a divergence. The proofs about `RV64_Arch_Model`
and Sail are about Sail's settings. -/
structure Profile64 where
  /-- `misa` is writable (`base.writable_misa`); off: a write to `misa` changes nothing -/
  misaWritable : Bool := true
  /-- the trigger select CSR `tselect` exists (Sail's has it and reads it back complemented: no trigger); off: it is
  not accessible, as on a core without debug triggers -/
  triggers : Bool := true
  deriving Repr, DecidableEq, Inhabited

/-- Sail's settings. -/
def Profile64.sail : Profile64 := {}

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

/-- The state of the RV64 `RV64_Arch_Model`. `pc` is Sail's `PC`, `priv` its `cur_privilege`. -/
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
  /-- Sail's `tlb` -/
  tlb                : TLB := emptyTLB
  /-- the core profile's settings (Sail's by default) -/
  prof               : Profile64 := {}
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
here); `RV64_Arch_Model` maps it to `machine`. -/
def privLevel_of_bits (b : BitVec 2) : Priv :=
  if b = 0b00#2 then .user else if b = 0b01#2 then .supervisor else .machine

/-! ## Reset (Sail's `sail_model_init`, `init_model`, `init_boot_requirements`) -/

/-- Sail's `reset_misa`, on the value `sail_model_init` left in `misa` (MXL = RV64). -/
def reset_misa (misa : BitVec 64) : BitVec 64 :=
  let misa := _update_Misa_A misa 1#1        -- hartSupports Ext_A = true
  let misa := _update_Misa_C misa 1#1        -- hartSupports Ext_C = true
  let misa := _update_Misa_B misa 0#1
  let misa := _update_Misa_M misa 1#1        -- hartSupports Ext_M = true
  let misa := _update_Misa_U misa 1#1        -- hartSupports Ext_U = true
  let misa := _update_Misa_S misa 1#1        -- hartSupports Ext_S = true
  let misa := _update_Misa_V misa 0#1
  let misa := _update_Misa_E misa 0#1        -- base_E_enabled = false
  let misa := _update_Misa_I misa (~~~(_get_Misa_E misa))
  let misa := _update_Misa_F misa 0#1
  _update_Misa_D misa 0#1

/-- The state after the oracle's start sequence (`LIFTRV64Sail/Sail_Oracle/Start.lean`): every register zero,
then `sail_model_init` (misa.MXL := RV64; mstatus := SXL and UXL at RV64, since S and U are supported; `menvcfg`,
`senvcfg` legalized from 0, which is 0; the TLB empty), `set_pc_reset_address entry`, `enable_htif tohost`,
`init_model` (`reset_sys`: Machine, mstatus.MIE := 0, mstatus.MPRV := 0, `reset_misa`, the reservation cancelled,
PC := nextPC := entry, mcause := 0; `reset_vmem`: the TLB empty) and `init_boot_requirements` (x10 := mhartid =
0, x11 := 4096). The memory is given, and the profile's settings (Sail's by default). -/
def init (entry : BitVec 64) (tohost : Option (BitVec 64)) (mem : LIFT.Mem) (prof : Profile64 := {}) : Machine :=
  let misa : BitVec 64 := _update_Misa_MXL 0#64 0b10#2
  let mstatus : BitVec 64 := _update_Mstatus_UXL (_update_Mstatus_SXL 0#64 0b10#2) 0b10#2
  let mstatus := updateSubrange mstatus 3 3 0#1
  let mstatus := updateSubrange mstatus 17 17 0#1
  let misa := reset_misa misa
  let x : Fin 32 → BitVec 64 := fun j => if j = 11 then BitVec.ofNat 64 4096 else 0#64
  { pc := entry, x := x, csr := { mstatus := mstatus, misa := misa, mcause := 0#64 }, priv := .machine,
    nextPC := entry, minstret_increment := false, res_valid := false, res_addr := 0, tlb := emptyTLB,
    prof := prof, htif := { tohost_base := tohost }, mem := mem }

end LIFTRV64Sail.RV64_Arch_Model
