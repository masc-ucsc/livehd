/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `RV32_Arch_Model`: the platform and the memory accesses

Mirrors Sail's platform (`Platform.lean`: the memory map, read from `Machine.plat`, the CLINT, HTIF,
`tick_clock`), its
physical memory accesses (`Mem.lean`, `PreludeMem.lean`), address translation (`Vmem.lean`, in
Bare mode) and the virtual accesses of loads and stores (`VmemUtils.lean`).

Simplifications, each exact in this configuration:
- The acquire, release and reserved flags (`aq`, `rl`, `res`) are always false: there is no A
  extension. The functions take no such arguments.
- There are no PMP entries (`sys_pmp_count = 0`), so `phys_access_check` never fails.
- Translation is always Bare: `satp` is 0, and Machine mode never translates.
- Misaligned accesses trap (`check_misaligned`), so Sail's split loop
  (`split_misaligned`, `untilFuelM`) always makes exactly one access of the full width.
- Memory is `LIFT.Mem`, total: every byte is present. Sail's memory map fails on a byte never
  written; the proofs (M2.4) assume every RAM byte present.
-/
import LIFTRV32Sail.RV32_Arch_Model.Csr

namespace LIFTRV32Sail.RV32_Arch_Model

open LIFTRV

/-- Sail's `physaddrbits`: 34 bits in RV32 (Sv32's physical address width). -/
abbrev physaddr := BitVec 34

/-! ## Bytes -/

/-- `n` bytes from address `a`, little-endian (byte `a` is bits 7..0). -/
def readBytes (mem : LIFT.Mem) : (n : Nat) → Nat → BitVec (8 * n)
  | 0, _ => 0
  | n + 1, a => ((readBytes mem n (a + 1)) ++ mem a).cast (by omega)

/-- Write the `n` bytes of `v` from address `a`, little-endian, lowest address first. -/
def writeBytes (mem : LIFT.Mem) (a : Nat) : (n : Nat) → BitVec (8 * n) → LIFT.Mem
  | 0, _ => mem
  | n + 1, v => writeBytes (mem.write a (v.extractLsb' 0 8)) (a + 1) n (v.extractLsb' 8 (8 * n))

/-! ## The memory map (`within_*`) -/

/-- Sail's `within_phys_mem`: inside RAM or ROM of the platform `pl`. -/
def within_phys_mem (pl : Platform) (paddr : physaddr) (width : Nat) : Bool :=
  let addr := paddr.toNat
  (decide (pl.ram_base.toNat ≤ addr) && decide (addr + width ≤ pl.ram_base.toNat + pl.ram_size.toNat)) ||
  (decide (pl.rom_base.toNat ≤ addr) && decide (addr + width ≤ pl.rom_base.toNat + pl.rom_size.toNat))

/-- Sail's `within_clint`, on the platform `pl`. -/
def within_clint (pl : Platform) (paddr : physaddr) (width : Nat) : Bool :=
  let addr := paddr.toNat
  decide (pl.clint_base.toNat ≤ addr) && decide (addr + width ≤ pl.clint_base.toNat + pl.clint_size.toNat)

/-- Sail's `within_htif_writable`. Note Sail's test `addr + width ≥ base`: an access that ends
exactly at `tohost` counts as an HTIF access too (and then faults in `htif_store`). -/
def within_htif_writable (m : Machine) (paddr : physaddr) (width : Nat) : Bool :=
  match m.htif.tohost_base with
  | none => false
  | some base =>
    decide (paddr.toNat < (base + BitVec.ofNat 34 htif_tohost_size).toNat) &&
    decide ((paddr + BitVec.ofNat 34 width).toNat ≥ base.toNat)

/-- Sail's `within_htif_readable`. -/
def within_htif_readable (m : Machine) (paddr : physaddr) (width : Nat) : Bool :=
  within_htif_writable m paddr width

/-- Sail's `within_mmio_readable` (RVFI is off). -/
def within_mmio_readable (m : Machine) (paddr : physaddr) (width : Nat) : Bool :=
  within_clint m.plat paddr width || (within_htif_readable m paddr width && decide (1 ≤ width))

/-- Sail's `within_mmio_writable` (RVFI is off). -/
def within_mmio_writable (m : Machine) (paddr : physaddr) (width : Nat) : Bool :=
  within_clint m.plat paddr width || (within_htif_writable m paddr width && decide (width ≤ 8))

/-- The access fault of an access type (the last case of Sail's `clint_load`, `htif_load`,
`mmio_read`, `checked_mem_read`). -/
def accessFault : AccessType → ExceptionType
  | .InstructionFetch => .E_Fetch_Access_Fault
  | .Read => .E_Load_Access_Fault
  | .Write => .E_SAMO_Access_Fault

/-! ## CLINT -/

def MSIP_BASE : physaddr := 0x00000#34
def MTIMECMP_BASE : physaddr := 0x04000#34
def MTIMECMP_BASE_HI : physaddr := 0x04004#34
def MTIME_BASE : physaddr := 0x0BFF8#34
def MTIME_BASE_HI : physaddr := 0x0BFFC#34

/-- Sail's `clint_load`. Sail's 32-bit results are widened to `8 * width` bits (`setWidth`), as its
generated code does; the cases that give them have `width = 4`. -/
def clint_load (m : Machine) (t : AccessType) (paddr : physaddr) (width : Nat) :
    Result (BitVec (8 * width)) ExceptionType :=
  let addr := paddr - m.plat.clint_base
  if addr == MSIP_BASE && (width == 8 || width == 4) then
    .Ok ((_get_Minterrupts_MSI m.csr.mip).zeroExtend (8 * width))
  else if addr == MTIMECMP_BASE && width == 4 then
    .Ok (((m.csr.mtimecmp.extractLsb 31 0).zeroExtend 32).setWidth (8 * width))
  else if addr == MTIMECMP_BASE && width == 8 then
    .Ok ((m.csr.mtimecmp.zeroExtend 64).setWidth (8 * width))
  else if addr == MTIMECMP_BASE_HI && width == 4 then
    .Ok (((m.csr.mtimecmp.extractLsb 63 32).zeroExtend 32).setWidth (8 * width))
  else if addr == MTIME_BASE && width == 4 then
    .Ok (((m.csr.mtime.extractLsb 31 0).zeroExtend 32).setWidth (8 * width))
  else if addr == MTIME_BASE && width == 8 then
    .Ok ((m.csr.mtime.zeroExtend 64).setWidth (8 * width))
  else if addr == MTIME_BASE_HI && width == 4 then
    .Ok (((m.csr.mtime.extractLsb 63 32).zeroExtend 32).setWidth (8 * width))
  else .Err (accessFault t)

/-- Sail's `clint_dispatch`: `mip.MTI` follows `mtimecmp ≤ mtime`. Sstc is off, so `mip.STI` is
left alone. -/
def clint_dispatch (m : Machine) : Machine :=
  let mip := updateSubrange m.csr.mip 7 7 (bool_to_bits (decide (m.csr.mtimecmp.toNat ≤ m.csr.mtime.toNat)))
  m.setCsr { m.csr with mip := mip }

/-- Sail's `clint_store`. Sail widens or narrows `data` to the register's width (`setWidth`), as
its generated code does. -/
def clint_store (m : Machine) (paddr : physaddr) (width : Nat) (data : BitVec (8 * width)) :
    Result Bool ExceptionType × Machine :=
  let addr := paddr - m.plat.clint_base
  if addr == MSIP_BASE && (width == 8 || width == 4) then
    let m := m.setCsr { m.csr with mip := updateSubrange m.csr.mip 3 3 (access data 0) }
    (.Ok true, clint_dispatch m)
  else if addr == MTIMECMP_BASE && width == 8 then
    let m := m.setCsr { m.csr with mtimecmp := data.zeroExtend 64 }
    (.Ok true, clint_dispatch m)
  else if addr == MTIMECMP_BASE && width == 4 then
    let m := m.setCsr { m.csr with mtimecmp := updateSubrange m.csr.mtimecmp 31 0 (data.zeroExtend 32) }
    (.Ok true, clint_dispatch m)
  else if addr == MTIMECMP_BASE_HI && width == 4 then
    let m := m.setCsr { m.csr with mtimecmp := updateSubrange m.csr.mtimecmp 63 32 (data.zeroExtend 32) }
    (.Ok true, clint_dispatch m)
  else if addr == MTIME_BASE && width == 8 then
    let m := m.setCsr { m.csr with mtime := data.setWidth 64 }
    (.Ok true, clint_dispatch m)
  else if addr == MTIME_BASE && width == 4 then
    let m := m.setCsr { m.csr with mtime := updateSubrange m.csr.mtime 31 0 (data.setWidth 32) }
    (.Ok true, clint_dispatch m)
  else if addr == MTIME_BASE_HI && width == 4 then
    let m := m.setCsr { m.csr with mtime := updateSubrange m.csr.mtime 63 32 (data.setWidth 32) }
    (.Ok true, clint_dispatch m)
  else (.Err .E_SAMO_Access_Fault, m)

/-- Sail's `tick_clock`: one tick of `mcycle` (unless inhibited) and of `mtime`, then the timer
comparison. The driver calls it every `plat_insns_per_tick` steps. -/
def tick_clock (m : Machine) : Machine :=
  let m := if should_inc_mcycle m m.priv then m.setCsr { m.csr with mcycle := m.csr.mcycle + 1#64 } else m
  let m := m.setCsr { m.csr with mtime := m.csr.mtime + 1#64 }
  clint_dispatch m

/-! ## HTIF -/

/-- Sail's `reset_htif`. -/
def reset_htif (h : Htif) : Htif := { h with cmd_write := 0#1, payload_writes := 0#4, tohost := 0#64 }

/-- Sail's `htif_load`. Only reached inside the HTIF window, so `tohost_base` is set (Sail: an
internal error otherwise; `RV32_Arch_Model` uses 0). -/
def htif_load (m : Machine) (acc : AccessType) (paddr : physaddr) (width : Nat) :
    Result (BitVec (8 * width)) ExceptionType :=
  let base := m.htif.tohost_base.getD 0#34
  if width == 8 && paddr == base then .Ok ((m.htif.tohost.zeroExtend 64).setWidth (8 * width))
  else if width == 4 && paddr == base then
    .Ok (((m.htif.tohost.extractLsb 31 0).zeroExtend 32).setWidth (8 * width))
  else if width == 4 && paddr == base + 4#34 then
    .Ok (((m.htif.tohost.extractLsb 63 32).zeroExtend 32).setWidth (8 * width))
  else .Err (accessFault acc)

/-- Sail's `htif_store`: a write to `tohost` (low half, high half, or all 64 bits), then the
command when it is complete: device 0 with payload bit 0 set ends the run with exit code
`payload >> 1`; device 1 is the console (`plat_term_write`, a no-op here), after which HTIF
resets. A write elsewhere in the window is an access fault and changes nothing. -/
def htif_store (m : Machine) (paddr : physaddr) (width : Nat) (data : BitVec (8 * width)) :
    Result Bool ExceptionType × Machine :=
  let base := m.htif.tohost_base.getD 0#34
  let h := m.htif
  let r : Option Htif :=
    if width == 8 && paddr == base then
      some { h with cmd_write := 1#1, payload_writes := h.payload_writes + 1#4,
                    tohost := data.zeroExtend 64 }
    else if width == 4 && paddr == base then
      let pw := if data == (h.tohost.extractLsb 31 0).setWidth (8 * width) then h.payload_writes + 1#4 else 1#4
      some { h with payload_writes := pw, tohost := updateSubrange h.tohost 31 0 (data.setWidth 32) }
    else if width == 4 && paddr == base + 4#34 then
      let pw := if data.extractLsb 15 0 == h.tohost.extractLsb 47 32 then h.payload_writes + 1#4 else 1#4
      some { h with payload_writes := pw, cmd_write := 1#1,
                    tohost := updateSubrange h.tohost 63 32 (data.setWidth 32) }
    else none
  match r with
  | none => (.Err .E_SAMO_Access_Fault, m)
  | some h =>
    let h :=
      if (h.cmd_write == 1#1 && decide (h.payload_writes.toNat > 0)) || decide (h.payload_writes.toNat > 2) then
        let cmd := h.tohost
        let device := cmd.extractLsb 63 56
        let payload := cmd.extractLsb 47 0
        if device == 0x00#8 then
          if access payload 0 == 1#1 then { h with done := true, exit_code := payload.zeroExtend 64 >>> 1 }
          else h
        else if device == 0x01#8 then reset_htif h
        else h
      else h
    (.Ok true, { m with htif := h })

/-! ## MMIO and RAM -/

/-- Sail's `mmio_read`. -/
def mmio_read (m : Machine) (t : AccessType) (paddr : physaddr) (width : Nat) :
    Result (BitVec (8 * width)) ExceptionType :=
  if within_clint m.plat paddr width then clint_load m t paddr width
  else if within_htif_readable m paddr width then htif_load m t paddr width
  else .Err (accessFault t)

/-- Sail's `mmio_write`. -/
def mmio_write (m : Machine) (paddr : physaddr) (width : Nat) (data : BitVec (8 * width)) :
    Result Bool ExceptionType × Machine :=
  if within_clint m.plat paddr width then clint_store m paddr width data
  else if within_htif_writable m paddr width then htif_store m paddr width data
  else (.Err .E_SAMO_Access_Fault, m)

/-- Sail's `read_ram` (through lean-sail's `sail_mem_read`). -/
def read_ram (m : Machine) (paddr : physaddr) (width : Nat) : BitVec (8 * width) :=
  readBytes m.mem width paddr.toNat

/-- Sail's `write_ram` (through lean-sail's `sail_mem_write`). -/
def write_ram (m : Machine) (paddr : physaddr) (width : Nat) (data : BitVec (8 * width)) : Machine :=
  { m with mem := writeBytes m.mem paddr.toNat width data }

/-- Sail's `phys_mem_read` (a plain read always succeeds). -/
def phys_mem_read (m : Machine) (paddr : physaddr) (width : Nat) : Result (BitVec (8 * width)) ExceptionType :=
  .Ok (read_ram m paddr width)

/-- Sail's `checked_mem_read` (no PMP check: there are no entries). -/
def checked_mem_read (m : Machine) (t : AccessType) (paddr : physaddr) (width : Nat) :
    Result (BitVec (8 * width)) ExceptionType :=
  if within_mmio_readable m paddr width then mmio_read m t paddr width
  else if within_phys_mem m.plat paddr width then phys_mem_read m paddr width
  else .Err (accessFault t)

/-- Sail's `effectivePrivilege`: `mstatus.MPRV` redirects data accesses to `mstatus.MPP`. MPRV
is always 0 here (it is writable only with U). -/
def effectivePrivilege (t : AccessType) (mstatus : BitVec 64) (priv : Priv) : Priv :=
  if t != .InstructionFetch && _get_Mstatus_MPRV mstatus == 1#1 then privLevel_of_bits (_get_Mstatus_MPP mstatus)
  else priv

/-- Sail's `mem_read` (with `mem_read_priv` and `mem_read_priv_meta`; the privilege does not change
the result without PMP). -/
def mem_read (m : Machine) (typ : AccessType) (paddr : physaddr) (width : Nat) :
    Result (BitVec (8 * width)) ExceptionType :=
  checked_mem_read m typ paddr width

/-- Sail's `checked_mem_write` (no PMP check). -/
def checked_mem_write (m : Machine) (paddr : physaddr) (width : Nat) (data : BitVec (8 * width)) :
    Result Bool ExceptionType × Machine :=
  if within_mmio_writable m paddr width then mmio_write m paddr width data
  else if within_phys_mem m.plat paddr width then (.Ok true, write_ram m paddr width data)
  else (.Err .E_SAMO_Access_Fault, m)

/-- Sail's `mem_write_value` (with `mem_write_value_meta`, `mem_write_value_priv_meta`). -/
def mem_write_value (m : Machine) (paddr : physaddr) (width : Nat) (value : BitVec (8 * width)) :
    Result Bool ExceptionType × Machine :=
  checked_mem_write m paddr width value

/-! ## Translation and the virtual accesses -/

/-- Sail's `SATPMode`, the two modes RV32 has. -/
inductive SATPMode where | Bare | Sv32
  deriving Repr, DecidableEq

/-- Sail's `translationMode`: Bare in Machine mode; otherwise `satp.MODE`, and `satp` is 0 here. -/
def translationMode (priv : Priv) : SATPMode :=
  if priv == .machine then .Bare
  else if (0#32 : BitVec 32).extractLsb 31 31 == 1#1 then .Sv32 else .Bare

/-- Sail's `translateAddr`, Bare: the physical address is the virtual one, zero-extended. Sv32 is
never selected here. -/
def translateAddr (m : Machine) (vAddr : BitVec 32) (ac : AccessType) : Result physaddr ExceptionType :=
  match translationMode (effectivePrivilege ac m.csr.mstatus m.priv) with
  | .Bare => .Ok (vAddr.zeroExtend 34)
  | .Sv32 => .Ok (vAddr.zeroExtend 34)

/-- Sail's `is_aligned_vaddr`. -/
def is_aligned_vaddr (vaddr : BitVec 32) (width : Nat) : Bool := vaddr.toNat % width == 0

/-- Sail's `check_misaligned`. -/
def check_misaligned (vaddr : BitVec 32) (width : Nat) : Bool :=
  if plat_enable_misaligned_access then false else !is_aligned_vaddr vaddr width

/-- Sail's `ext_data_get_addr`: base register plus offset. -/
def ext_data_get_addr (m : Machine) (base : regidx) (offset : BitVec 32) : BitVec 32 :=
  rX_bits m base + offset

/-- Sail's `vmem_read`, for a plain load: the misalignment check, then one access (the split loop
runs once, since the access is aligned). -/
def vmem_read (m : Machine) (rs : regidx) (offset : BitVec 32) (width : Nat) (acc : AccessType) :
    Result (BitVec (8 * width)) ExecutionResult :=
  let vaddr := ext_data_get_addr m rs offset
  if check_misaligned vaddr width then .Err (.Memory_Exception vaddr .E_Load_Addr_Align)
  else
    match translateAddr m vaddr acc with
    | .Err e => .Err (.Memory_Exception vaddr e)
    | .Ok paddr =>
      match mem_read m acc paddr width with
      | .Err e => .Err (.Memory_Exception vaddr e)
      | .Ok v => .Ok v

/-- Sail's `vmem_write_addr`, one access (`mem_write_ea` always succeeds for a plain store). -/
def vmem_write_addr (m : Machine) (vaddr : BitVec 32) (width : Nat) (data : BitVec (8 * width)) (acc : AccessType) :
    Result Bool ExecutionResult × Machine :=
  match translateAddr m vaddr acc with
  | .Err e => (.Err (.Memory_Exception vaddr e), m)
  | .Ok paddr =>
    match mem_write_value m paddr width data with
    | (.Err e, m) => (.Err (.Memory_Exception vaddr e), m)
    | (.Ok s, m) => (.Ok (true && s), m)

/-- Sail's `vmem_write`, for a plain store: the misalignment check, then one access. -/
def vmem_write (m : Machine) (rs_addr : regidx) (offset : BitVec 32) (width : Nat) (data : BitVec (8 * width))
    (acc : AccessType) : Result Bool ExecutionResult × Machine :=
  let vaddr := ext_data_get_addr m rs_addr offset
  if check_misaligned vaddr width then (.Err (.Memory_Exception vaddr .E_SAMO_Addr_Align), m)
  else vmem_write_addr m vaddr width data acc

end LIFTRV32Sail.RV32_Arch_Model
