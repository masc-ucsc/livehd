/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: loads and stores that trap (milestone M4: traps)

The loads and stores proved so far succeed: `MemOK` (RAM, `ExecMem.lean`) and `DevOK` (a device
register, `Device.lean`). Every other load or store of the 46 kinds traps, in both models:
- **misaligned** (`MisOK`): the address is not a multiple of the width (LH, LHU, LW, SH, SW). The load
  traps with `E_Load_Addr_Align`, the store with `E_SAMO_Addr_Align`, the value the address; no access
  is made (`RV32_Arch_Model/Mem.lean`, `vmem_read`/`vmem_write`; Sail's `VmemUtils.lean`, the same test before the
  access);
- **faulting** (`FaultOK`), aligned but refused: in a device's region (the CLINT, HTIF's window) at a
  width of 1 or 2 bytes or at another offset than the 7 registers `devReg` lists (every device access
  but `DevOK`'s), or where there is no device and no memory. An access fault (`E_Load_Access_Fault`,
  `E_SAMO_Access_Fault`); nothing changes.

`FaultOK.read_err` and `FaultOK.write_err` prove, against `RV32_Arch_Model`'s own code, that these accesses fault
and change nothing. Under `Rel`, Sail's code gives the same (`Rel.mem_read_fault`,
`Rel.mem_write_value_fault`, and the virtual accesses `Rel.vmem_read_fault`, `Rel.vmem_write_fault`,
`Rel.vmem_read_mis`, `Rel.vmem_write_mis`). The 4-byte accesses in a device's region reuse the device
lemmas (`Rel.mem_read_mmio`, `Rel.mem_write_value_mmio`, `Device.lean`), the state after a write being
Sail's own (`devWrite`); the 1- and 2-byte ones and those to no device are new.

The ROM stays out (both models read it as memory, and `Rel` does not relate its bytes): `FaultOK`'s
second case asks for no memory at all (`within_phys_mem` false).

Sail's monad is stepped by rewriting (`sail_rw`, `Device.lean`); no proof here unfolds `bind` or
`EStateM.bind`.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.Device

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-! ## The side conditions -/

/-- **A misaligned access** (next to `MemOK`, `DevOK`): a width of 1, 2 or 4 bytes, and an address that
is not a multiple of it (so 2 or 4 bytes). Such a load or store traps before any access. -/
structure MisOK (v : BitVec 32) (w : Nat) : Prop where
  width : w = 1 ∨ w = 2 ∨ w = 4
  misaligned : v.toNat % w ≠ 0

/-- **A faulting access** (next to `MemOK`, `DevOK`): a width of 1, 2 or 4 bytes, aligned, and either in
a device's region (the CLINT or HTIF's window) but not one of the 7 registers a 4-byte access reaches
(`devReg`), or where there is no device and no memory (not RAM, not the ROM). Such a load or store gets
an access fault in both models, and changes nothing (`FaultOK.read_err`, `FaultOK.write_err`). -/
structure FaultOK (a : RV32_Arch_Model.Machine) (v : BitVec 32) (w : Nat) : Prop where
  width : w = 1 ∨ w = 2 ∨ w = 4
  aligned : v.toNat % w = 0
  fault : (RV32_Arch_Model.within_mmio_readable a (v.zeroExtend 34) w = true ∧ ¬ (w = 4 ∧ devReg a (v.zeroExtend 34) = true)) ∨
    (RV32_Arch_Model.within_mmio_readable a (v.zeroExtend 34) w = false ∧ RV32_Arch_Model.within_phys_mem a.plat (v.zeroExtend 34) w = false)

/-- For the widths of a load or store, the readable and writable device regions are the same. -/
theorem mmio_writable_eq_readable (p : BitVec 34) {w : Nat} (hw : w = 1 ∨ w = 2 ∨ w = 4) :
    RV32_Arch_Model.within_mmio_writable a p w = RV32_Arch_Model.within_mmio_readable a p w := by
  unfold RV32_Arch_Model.within_mmio_writable RV32_Arch_Model.within_mmio_readable RV32_Arch_Model.within_htif_readable
  rcases hw with rfl | rfl | rfl <;> simp

theorem FaultOK.congr {a' : RV32_Arch_Model.Machine} {v : BitVec 32} {w : Nat} (hf : FaultOK a v w) (hh : a'.htif = a.htif)
    (hp : a'.plat = a.plat := by rfl) : FaultOK a' v w where
  width := hf.width
  aligned := hf.aligned
  fault := by
    have hr : RV32_Arch_Model.within_mmio_readable a' (v.zeroExtend 34) w = RV32_Arch_Model.within_mmio_readable a (v.zeroExtend 34) w := by
      unfold RV32_Arch_Model.within_mmio_readable RV32_Arch_Model.within_htif_readable RV32_Arch_Model.within_htif_writable; rw [hh, hp]
    have hd : devReg a' (v.zeroExtend 34) = devReg a (v.zeroExtend 34) := by unfold devReg; rw [hh, hp]
    rw [hr, hd, hp]; exact hf.fault

/-- A misaligned access, in the form the `ISem` terms test it: the branch to the trap is taken. -/
theorem MisOK.urem_beq {v : BitVec 32} {w : Nat} (hm : MisOK v w) : (v % BitVec.ofNat 32 w == 0#32) = false := by
  have hw : w < 2 ^ 32 := by rcases hm.width with rfl | rfl | rfl <;> decide
  rw [← LIFT.ISem.toNat_mod_beq_zero v w hw]
  simpa using hm.misaligned

/-- The same, as a proposition. -/
theorem MisOK.urem_ne {v : BitVec 32} {w : Nat} (hm : MisOK v w) : v % BitVec.ofNat 32 w ≠ 0#32 := by
  have := hm.urem_beq
  simpa using this

/-- A 1-byte access is never misaligned. -/
theorem MisOK.width_ne_one {v : BitVec 32} (hm : MisOK v 1) : False := hm.misaligned (Nat.mod_one _)

/-- A faulting access is aligned, in the form the `ISem` terms test it. -/
theorem FaultOK.urem_beq {v : BitVec 32} {w : Nat} (hf : FaultOK a v w) : (v % BitVec.ofNat 32 w == 0#32) = true := by
  have hw : w < 2 ^ 32 := by rcases hf.width with rfl | rfl | rfl <;> decide
  rw [← LIFT.ISem.toNat_mod_beq_zero v w hw, hf.aligned]
  rfl

/-! ## `RV32_Arch_Model`'s side: these accesses fault and change nothing -/

/-- In HTIF's window, at a width of 1 or 2, or at width 4 away from `tohost`'s two halves, `RV32_Arch_Model`'s
HTIF load faults. -/
theorem htif_load_err {p b : BitVec 34} {w : Nat} (hb : a.htif.tohost_base = some b) (hw : w = 1 ∨ w = 2 ∨ w = 4)
    (hn : ¬ (w = 4 ∧ (p = b ∨ p = b + 4#34))) : RV32_Arch_Model.htif_load a .Read p w = .Err .E_Load_Access_Fault := by
  unfold RV32_Arch_Model.htif_load
  rcases hw with rfl | rfl | rfl
  · simp [hb, RV32_Arch_Model.accessFault]
  · simp [hb, RV32_Arch_Model.accessFault]
  · have h1 : p ≠ b := fun h => hn ⟨rfl, Or.inl h⟩
    have h2 : p ≠ b + 4#34 := fun h => hn ⟨rfl, Or.inr h⟩
    simp [hb, h1, h2, RV32_Arch_Model.accessFault]

/-- The same for HTIF's store: a fault, the machine unchanged. -/
theorem htif_store_err {p b : BitVec 34} {w : Nat} (hb : a.htif.tohost_base = some b) (hw : w = 1 ∨ w = 2 ∨ w = 4)
    (hn : ¬ (w = 4 ∧ (p = b ∨ p = b + 4#34))) (d : BitVec (8 * w)) :
    RV32_Arch_Model.htif_store a p w d = (.Err .E_SAMO_Access_Fault, a) := by
  unfold RV32_Arch_Model.htif_store
  rcases hw with rfl | rfl | rfl
  · simp [hb]
  · simp [hb]
  · have h1 : p ≠ b := fun h => hn ⟨rfl, Or.inl h⟩
    have h2 : p ≠ b + 4#34 := fun h => hn ⟨rfl, Or.inr h⟩
    simp [hb, h1, h2]

/-- What `devReg` false says in the CLINT, as the five offset tests. -/
def clintOff (pl : RV32_Arch_Model.Platform) (p : BitVec 34) : Prop :=
  p - pl.clint_base ≠ RV32_Arch_Model.MSIP_BASE ∧ p - pl.clint_base ≠ RV32_Arch_Model.MTIMECMP_BASE ∧
    p - pl.clint_base ≠ RV32_Arch_Model.MTIMECMP_BASE_HI ∧ p - pl.clint_base ≠ RV32_Arch_Model.MTIME_BASE ∧
    p - pl.clint_base ≠ RV32_Arch_Model.MTIME_BASE_HI

/-- In the CLINT, at a width of 1 or 2, or at width 4 away from its registers, `RV32_Arch_Model`'s CLINT load
faults. -/
theorem clint_load_err {p : BitVec 34} {w : Nat} (hw : w = 1 ∨ w = 2 ∨ w = 4) (hn : ¬ (w = 4 ∧ ¬ clintOff a.plat p)) :
    RV32_Arch_Model.clint_load a .Read p w = .Err .E_Load_Access_Fault := by
  unfold RV32_Arch_Model.clint_load
  rcases hw with rfl | rfl | rfl
  · simp [RV32_Arch_Model.accessFault]
  · simp [RV32_Arch_Model.accessFault]
  · have ho : clintOff a.plat p := by simpa using hn
    obtain ⟨o1, o2, o3, o4, o5⟩ := ho
    simp [o1, o2, o3, o4, o5, RV32_Arch_Model.accessFault]

/-- The same for the CLINT's store: a fault, the machine unchanged. -/
theorem clint_store_err {p : BitVec 34} {w : Nat} (hw : w = 1 ∨ w = 2 ∨ w = 4) (hn : ¬ (w = 4 ∧ ¬ clintOff a.plat p))
    (d : BitVec (8 * w)) : RV32_Arch_Model.clint_store a p w d = (.Err .E_SAMO_Access_Fault, a) := by
  unfold RV32_Arch_Model.clint_store
  rcases hw with rfl | rfl | rfl
  · simp
  · simp
  · have ho : clintOff a.plat p := by simpa using hn
    obtain ⟨o1, o2, o3, o4, o5⟩ := ho
    simp [o1, o2, o3, o4, o5]

/-- `devReg` false, where the access is in the CLINT: the offset is none of the registers'. -/
theorem clintOff_of_devReg {p : BitVec 34} (hc : RV32_Arch_Model.within_clint a.plat p 4 = true) (hd : devReg a p = false) :
    clintOff a.plat p := by
  unfold devReg at hd
  simp only [hc, ↓reduceIte, Bool.or_eq_false_iff, beq_eq_false_iff_ne] at hd
  obtain ⟨⟨⟨⟨o1, o2⟩, o3⟩, o4⟩, o5⟩ := hd
  exact ⟨o1, o2, o3, o4, o5⟩

/-- `devReg` false, where the access is in HTIF's window: not `tohost`'s halves. -/
theorem htifOff_of_devReg {p b : BitVec 34} (hc : RV32_Arch_Model.within_clint a.plat p 4 = false) (hb : a.htif.tohost_base = some b)
    (hd : devReg a p = false) : ¬ (p = b ∨ p = b + 4#34) := by
  unfold devReg at hd
  simp only [hc, hb, Bool.false_eq_true, ↓reduceIte, Bool.or_eq_false_iff, beq_eq_false_iff_ne] at hd
  rintro (h | h)
  · exact hd.1 h
  · exact hd.2 h

/-- **A faulting load faults in `RV32_Arch_Model`**, with `E_Load_Access_Fault`. -/
theorem FaultOK.read_err {v : BitVec 32} {w : Nat} (hf : FaultOK a v w) :
    RV32_Arch_Model.mem_read a .Read (v.zeroExtend 34) w = .Err .E_Load_Access_Fault := by
  obtain ⟨hw, -, hfault⟩ := hf
  unfold RV32_Arch_Model.mem_read RV32_Arch_Model.checked_mem_read
  rcases hfault with ⟨hm, hnd⟩ | ⟨hm, hp⟩
  · simp only [hm, ↓reduceIte]
    unfold RV32_Arch_Model.mmio_read
    cases hc : RV32_Arch_Model.within_clint a.plat (v.zeroExtend 34) w
    · have hh : RV32_Arch_Model.within_htif_readable a (v.zeroExtend 34) w = true := by
        simp only [RV32_Arch_Model.within_mmio_readable, hc, Bool.false_or, Bool.and_eq_true] at hm; exact hm.1
      obtain ⟨b, hb⟩ := htif_base_of (a := a) (p := v.zeroExtend 34) (w := w) hh
      simp only [hh, Bool.false_eq_true, ↓reduceIte]
      apply htif_load_err hb hw
      rintro ⟨rfl, hpb⟩
      exact hnd ⟨rfl, by
        unfold devReg
        simp only [hc, hb, Bool.false_eq_true, ↓reduceIte, Bool.or_eq_true, beq_iff_eq]
        exact hpb⟩
    · simp only [↓reduceIte]
      apply clint_load_err hw
      rintro ⟨rfl, hco⟩
      apply hnd ⟨rfl, ?_⟩
      cases hd : devReg a (v.zeroExtend 34)
      · exact absurd (clintOff_of_devReg hc hd) hco
      · rfl
  · simp only [hm, hp, Bool.false_eq_true, ↓reduceIte, RV32_Arch_Model.accessFault]

/-- **A faulting store faults in `RV32_Arch_Model`**, with `E_SAMO_Access_Fault`, and leaves the machine alone. -/
theorem FaultOK.write_err {v : BitVec 32} {w : Nat} (hf : FaultOK a v w) (d : BitVec (8 * w)) :
    RV32_Arch_Model.mem_write_value a (v.zeroExtend 34) w d = (.Err .E_SAMO_Access_Fault, a) := by
  obtain ⟨hw, -, hfault⟩ := hf
  unfold RV32_Arch_Model.mem_write_value RV32_Arch_Model.checked_mem_write
  rw [mmio_writable_eq_readable _ hw]
  rcases hfault with ⟨hm, hnd⟩ | ⟨hm, hp⟩
  · simp only [hm, ↓reduceIte]
    unfold RV32_Arch_Model.mmio_write
    cases hc : RV32_Arch_Model.within_clint a.plat (v.zeroExtend 34) w
    · have hh : RV32_Arch_Model.within_htif_writable a (v.zeroExtend 34) w = true := by
        simp only [RV32_Arch_Model.within_mmio_readable, RV32_Arch_Model.within_htif_readable, hc, Bool.false_or, Bool.and_eq_true] at hm
        exact hm.1
      obtain ⟨b, hb⟩ := htif_base_of (a := a) (p := v.zeroExtend 34) (w := w) hh
      simp only [hh, Bool.false_eq_true, ↓reduceIte]
      apply htif_store_err hb hw
      rintro ⟨rfl, hpb⟩
      exact hnd ⟨rfl, by
        unfold devReg
        simp only [hc, hb, Bool.false_eq_true, ↓reduceIte, Bool.or_eq_true, beq_iff_eq]
        exact hpb⟩
    · simp only [↓reduceIte]
      apply clint_store_err hw
      rintro ⟨rfl, hco⟩
      apply hnd ⟨rfl, ?_⟩
      cases hd : devReg a (v.zeroExtend 34)
      · exact absurd (clintOff_of_devReg hc hd) hco
      · rfl
  · simp only [hm, hp, Bool.false_eq_true, ↓reduceIte]

/-- `RV32_Arch_Model`'s misaligned load traps with `E_Load_Addr_Align` at the address. -/
theorem arch_vmem_read_mis {rs : BitVec 5} {off : BitVec 32} {w : Nat} (hm : MisOK (RV32_Arch_Model.rX_bits a rs + off) w) :
    RV32_Arch_Model.vmem_read a rs off w .Read = .Err (.Memory_Exception (RV32_Arch_Model.rX_bits a rs + off) .E_Load_Addr_Align) := by
  have hb : ((RV32_Arch_Model.rX_bits a rs + off).toNat % w == 0) = false := by simpa using hm.misaligned
  simp only [RV32_Arch_Model.vmem_read, RV32_Arch_Model.ext_data_get_addr, RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access,
    RV32_Arch_Model.is_aligned_vaddr, hb, Bool.not_false, Bool.false_eq_true, ↓reduceIte]

/-- `RV32_Arch_Model`'s misaligned store traps with `E_SAMO_Addr_Align` at the address, machine unchanged. -/
theorem arch_vmem_write_mis {rs : BitVec 5} {off : BitVec 32} {w : Nat} (hm : MisOK (RV32_Arch_Model.rX_bits a rs + off) w)
    (d : BitVec (8 * w)) :
    RV32_Arch_Model.vmem_write a rs off w d .Write =
      (.Err (.Memory_Exception (RV32_Arch_Model.rX_bits a rs + off) .E_SAMO_Addr_Align), a) := by
  have hb : ((RV32_Arch_Model.rX_bits a rs + off).toNat % w == 0) = false := by simpa using hm.misaligned
  simp only [RV32_Arch_Model.vmem_write, RV32_Arch_Model.ext_data_get_addr, RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access,
    RV32_Arch_Model.is_aligned_vaddr, hb, Bool.not_false, Bool.false_eq_true, ↓reduceIte]

/-- `RV32_Arch_Model`'s faulting load: the access fault at the address. -/
theorem arch_vmem_read_fault {rs : BitVec 5} {off : BitVec 32} {w : Nat} (hf : FaultOK a (RV32_Arch_Model.rX_bits a rs + off) w) :
    RV32_Arch_Model.vmem_read a rs off w .Read = .Err (.Memory_Exception (RV32_Arch_Model.rX_bits a rs + off) .E_Load_Access_Fault) := by
  have he := hf.read_err
  simp only [RV32_Arch_Model.vmem_read, RV32_Arch_Model.ext_data_get_addr, RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access,
    RV32_Arch_Model.is_aligned_vaddr, hf.aligned, arch_translateAddr, he]
  rfl

/-- `RV32_Arch_Model`'s faulting store: the access fault at the address, machine unchanged. -/
theorem arch_vmem_write_fault {rs : BitVec 5} {off : BitVec 32} {w : Nat} (hf : FaultOK a (RV32_Arch_Model.rX_bits a rs + off) w)
    (d : BitVec (8 * w)) :
    RV32_Arch_Model.vmem_write a rs off w d .Write =
      (.Err (.Memory_Exception (RV32_Arch_Model.rX_bits a rs + off) .E_SAMO_Access_Fault), a) := by
  have he := hf.write_err d
  simp only [RV32_Arch_Model.vmem_write, RV32_Arch_Model.ext_data_get_addr, RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access,
    RV32_Arch_Model.is_aligned_vaddr, hf.aligned, RV32_Arch_Model.vmem_write_addr, arch_translateAddr, he]
  rfl

/-! ## Sail's side: misaligned accesses trap before any access -/

theorem MisOK.tmod {v : BitVec 32} {w : Nat} (hm : MisOK v w) : (Int.tmod (v.toNat : Int) (w : Int) == 0) = false := by
  have := hm.misaligned
  rw [tmod_nat]; simp only [beq_eq_false_iff_ne, ne_eq]; omega

/-- **A misaligned load** (`MisOK`): Sail's `vmem_read` traps with `E_Load_Addr_Align` at the address,
before any access, state unchanged. -/
theorem Rel.vmem_read_mis {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hm : MisOK (RV32_Arch_Model.rX_bits a rs + off) w) :
    LeanRV32IMC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      .ok (Sail.Result.Err (ExecutionResult.Memory_Exception (.Virtaddr (RV32_Arch_Model.rX_bits a rs + off),
        .E_Load_Addr_Align ()))) s := by
  have hmis := hm.tmod
  sail_rw [LeanRV32IMC.Functions.vmem_read, ext_data_get_addr, h.rX_bits, check_misaligned,
    LeanRV32IMC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast,
    hmis, LeanRV32IMC.Functions.not, Bool.not_false, Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw,
    throwThe]

/-- **A misaligned store** (`MisOK`): Sail's `vmem_write` traps with `E_SAMO_Addr_Align` at the address,
before any access, state unchanged. -/
theorem Rel.vmem_write_mis {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hm : MisOK (RV32_Arch_Model.rX_bits a rs + off) w) (data : BitVec (8 * w)) :
    LeanRV32IMC.Functions.vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      .ok (Sail.Result.Err (ExecutionResult.Memory_Exception (.Virtaddr (RV32_Arch_Model.rX_bits a rs + off),
        .E_SAMO_Addr_Align ()))) s := by
  have hmis := hm.tmod
  sail_rw [LeanRV32IMC.Functions.vmem_write, ext_data_get_addr, h.rX_bits, check_misaligned,
    LeanRV32IMC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast,
    hmis, LeanRV32IMC.Functions.not, Bool.not_false, Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw,
    throwThe]

/-! ## Sail's side: the physical accesses that fault -/

/-- A data read where there is no device and no memory: Sail's `mem_read` gives an access fault and
leaves the state alone. -/
theorem Rel.mem_read_none (h : Rel a s) (p : BitVec 34) (w : Nat) (hm : RV32_Arch_Model.within_mmio_readable a p w = false)
    (hp : RV32_Arch_Model.within_phys_mem a.plat p w = false) :
    LeanRV32IMC.Functions.mem_read (AccessType.Read Data) (.Physaddr p) w false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_Load_Access_Fault ())) s := by
  sail_rw [LeanRV32IMC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_readable, hm, h.within_phys_mem, hp, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true, MemoryOpResult_drop_meta]

/-- A data write where there is no device and no memory: Sail's `mem_write_value` gives an access fault
and leaves the state alone. -/
theorem Rel.mem_write_value_none (h : Rel a s) (p : BitVec 34) (w : Nat) (d : BitVec (8 * w))
    (hm : RV32_Arch_Model.within_mmio_writable a p w = false) (hp : RV32_Arch_Model.within_phys_mem a.plat p w = false) :
    LeanRV32IMC.Functions.mem_write_value (.Physaddr p) w d false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_SAMO_Access_Fault ())) s := by
  sail_rw [LeanRV32IMC.Functions.mem_write_value, mem_write_value_meta, h.readReg .mstatus _ rfl,
    h.readReg .cur_privilege _ rfl, h.effectivePrivilege, mem_write_value_priv_meta, checked_mem_write,
    phys_access_check, LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_writable, hm, h.within_phys_mem, hp,
    Bool.false_or, Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]

/-- Sail's CLINT load of 1 or 2 bytes faults (the CLINT answers 4 and 8 only), state unchanged. -/
theorem Rel.clint_load_narrow (h : Rel a s) (p : BitVec 34) {w : Nat} (hw : w = 1 ∨ w = 2) :
    LeanRV32IMC.Functions.clint_load (AccessType.Read Data) (.Physaddr p) w s =
      .ok (Sail.Result.Err (ExceptionType.E_Load_Access_Fault ())) s := by
  rcases hw with rfl | rfl <;>
  sail_rw [LeanRV32IMC.Functions.clint_load, h.readReg .plat_clint_base _ rfl, Nat.reduceBEq, Bool.or_false,
    Bool.and_false]

/-- Sail's HTIF load of 1 or 2 bytes faults (HTIF answers 4 and 8 only), state unchanged. -/
theorem Rel.htif_load_narrow (h : Rel a s) (p b : BitVec 34) (hb : a.htif.tohost_base = some b) {w : Nat}
    (hw : w = 1 ∨ w = 2) :
    LeanRV32IMC.Functions.htif_load (AccessType.Read Data) (.Physaddr p) w s =
      .ok (Sail.Result.Err (ExceptionType.E_Load_Access_Fault ())) s := by
  have hbr := h.readReg .htif_tohost_base _ rfl
  simp only [expect, hb] at hbr
  rcases hw with rfl | rfl <;>
  sail_rw [LeanRV32IMC.Functions.htif_load, hbr, Nat.reduceBEq, Bool.false_and]

/-- **A 1- or 2-byte data read in a device's region**: Sail's `mem_read` gives an access fault, state
unchanged. -/
theorem Rel.mem_read_mmio_narrow (h : Rel a s) (p : BitVec 34) {w : Nat} (hw : w = 1 ∨ w = 2)
    (hm : RV32_Arch_Model.within_mmio_readable a p w = true) :
    LeanRV32IMC.Functions.mem_read (AccessType.Read Data) (.Physaddr p) w false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_Load_Access_Fault ())) s := by
  have hmr : LeanRV32IMC.Functions.mmio_read (AccessType.Read Data) (.Physaddr p) w s =
      .ok (Sail.Result.Err (ExceptionType.E_Load_Access_Fault ())) s := by
    cases hc : RV32_Arch_Model.within_clint a.plat p w
    · have hh : RV32_Arch_Model.within_htif_readable a p w = true := by
        simp only [RV32_Arch_Model.within_mmio_readable, hc, Bool.false_or, Bool.and_eq_true] at hm; exact hm.1
      obtain ⟨b, hb⟩ := htif_base_of (a := a) (p := p) (w := w) hh
      sail_rw [LeanRV32IMC.Functions.mmio_read, h.within_clint, hc, h.within_htif_readable, hh,
        h.htif_load_narrow p b hb hw]
    · sail_rw [LeanRV32IMC.Functions.mmio_read, h.within_clint, hc, h.clint_load_narrow p hw]
  sail_rw [LeanRV32IMC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_readable, hm, hmr, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true, MemoryOpResult_add_meta, MemoryOpResult_drop_meta]

/-- Sail's CLINT store of 1 or 2 bytes faults, state unchanged. -/
theorem Rel.clint_store_narrow (h : Rel a s) (p : BitVec 34) {w : Nat} (hw : w = 1 ∨ w = 2) (d : BitVec (8 * w)) :
    LeanRV32IMC.Functions.clint_store (.Physaddr p) w d s =
      .ok (Sail.Result.Err (ExceptionType.E_SAMO_Access_Fault ())) s := by
  rcases hw with rfl | rfl <;>
  sail_rw [LeanRV32IMC.Functions.clint_store, h.readReg .plat_clint_base _ rfl, Nat.reduceBEq, Bool.or_false,
    Bool.and_false]

/-- Sail's HTIF store of 1 or 2 bytes faults (an early return before any write), state unchanged. -/
theorem Rel.htif_store_narrow (h : Rel a s) (p b : BitVec 34) (hb : a.htif.tohost_base = some b) {w : Nat}
    (hw : w = 1 ∨ w = 2) (d : BitVec (8 * w)) :
    LeanRV32IMC.Functions.htif_store (.Physaddr p) w d s =
      .ok (Sail.Result.Err (ExceptionType.E_SAMO_Access_Fault ())) s := by
  have hbr := h.readReg .htif_tohost_base _ rfl
  simp only [expect, hb] at hbr
  rcases hw with rfl | rfl <;>
  sail_rw [LeanRV32IMC.Functions.htif_store, hbr, Nat.reduceBEq, Bool.false_and, Sail.SailME.throw,
    PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe]

/-- **A 1- or 2-byte data write in a device's region**: Sail's `mem_write_value` gives an access fault,
state unchanged. -/
theorem Rel.mem_write_value_mmio_narrow (h : Rel a s) (p : BitVec 34) {w : Nat} (hw : w = 1 ∨ w = 2)
    (d : BitVec (8 * w)) (hm : RV32_Arch_Model.within_mmio_writable a p w = true) :
    LeanRV32IMC.Functions.mem_write_value (.Physaddr p) w d false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_SAMO_Access_Fault ())) s := by
  have hmw : LeanRV32IMC.Functions.mmio_write (.Physaddr p) w d s =
      .ok (Sail.Result.Err (ExceptionType.E_SAMO_Access_Fault ())) s := by
    cases hc : RV32_Arch_Model.within_clint a.plat p w
    · have hh : RV32_Arch_Model.within_htif_writable a p w = true := by
        simp only [RV32_Arch_Model.within_mmio_writable, hc, Bool.false_or, Bool.and_eq_true] at hm; exact hm.1
      obtain ⟨b, hb⟩ := htif_base_of (a := a) (p := p) (w := w) hh
      sail_rw [LeanRV32IMC.Functions.mmio_write, h.within_clint, hc, h.within_htif_writable, hh,
        h.htif_store_narrow p b hb hw d]
    · sail_rw [LeanRV32IMC.Functions.mmio_write, h.within_clint, hc, h.clint_store_narrow p hw d]
  sail_rw [LeanRV32IMC.Functions.mem_write_value, mem_write_value_meta, h.readReg .mstatus _ rfl,
    h.readReg .cur_privilege _ rfl, h.effectivePrivilege, mem_write_value_priv_meta, checked_mem_write,
    phys_access_check, LeanRV32IMC.Functions.sys_pmp_count, h.within_mmio_writable, hm, hmw, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]

/-- **A faulting load's physical read** (`FaultOK`): Sail's `mem_read` gives an access fault, state
unchanged. A 4-byte read in a device's region is the device lemma's (`Rel.mem_read_mmio`) with `RV32_Arch_Model`'s
fault (`FaultOK.read_err`). -/
theorem Rel.mem_read_fault (h : Rel a s) {x : BitVec 32} {n : Nat} (hf : FaultOK a x n) :
    LeanRV32IMC.Functions.mem_read (AccessType.Read Data) (.Physaddr (x.zeroExtend 34)) n false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_Load_Access_Fault ())) s := by
  have he := hf.read_err
  rcases hf.fault with ⟨hm, -⟩ | ⟨hm, hp⟩
  · rcases hf.width with rfl | rfl | rfl
    · exact h.mem_read_mmio_narrow _ (Or.inl rfl) hm
    · exact h.mem_read_mmio_narrow _ (Or.inr rfl) hm
    · simp only [RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hm, ↓reduceIte] at he
      rw [h.mem_read_mmio _ hm, he]
      rfl
  · exact h.mem_read_none _ _ hm hp

/-- **A faulting store's physical write** (`FaultOK`): Sail's `mem_write_value` gives an access fault; its
state (`devWrite`, Sail's own) is related to `RV32_Arch_Model`'s unchanged machine, frame kept. A 4-byte write in a
device's region is the device lemma's (`Rel.mem_write_value_mmio`) with `RV32_Arch_Model`'s fault
(`FaultOK.write_err`); the others leave Sail's state unchanged. -/
theorem Rel.mem_write_value_fault (h : Rel a s) {x : BitVec 32} {n : Nat} (hf : FaultOK a x n) (d : BitVec (8 * n)) :
    LeanRV32IMC.Functions.mem_write_value (.Physaddr (x.zeroExtend 34)) n d false false false s =
        .ok (Sail.Result.Err (ExceptionType.E_SAMO_Access_Fault ())) (devWrite s x n d) ∧
      Rel a (devWrite s x n d) ∧ Frame s (devWrite s x n d) := by
  suffices H : ∃ s', LeanRV32IMC.Functions.mem_write_value (.Physaddr (x.zeroExtend 34)) n d false false false s =
      .ok (Sail.Result.Err (ExceptionType.E_SAMO_Access_Fault ())) s' ∧ Rel a s' ∧ Frame s s' by
    obtain ⟨s', e, hr, hfr⟩ := H
    have hd : devWrite s x n d = s' := by simp only [devWrite, e]
    rw [hd]
    exact ⟨e, hr, hfr⟩
  have he := hf.write_err d
  have hw' := mmio_writable_eq_readable (a := a) (x.zeroExtend 34) hf.width
  rcases hf.fault with ⟨hm, -⟩ | ⟨hm, hp⟩
  · rcases hf.width with rfl | rfl | rfl
    · exact ⟨s, h.mem_write_value_mmio_narrow _ (Or.inl rfl) d (hw'.trans hm), h, Frame.refl s⟩
    · exact ⟨s, h.mem_write_value_mmio_narrow _ (Or.inr rfl) d (hw'.trans hm), h, Frame.refl s⟩
    · obtain ⟨s', e, hr, hfr⟩ := h.mem_write_value_mmio _ d (hw'.trans hm)
      simp only [RV32_Arch_Model.mem_write_value, RV32_Arch_Model.checked_mem_write, hw'.trans hm, ↓reduceIte] at he
      rw [he] at e hr
      exact ⟨s', e, hr, hfr⟩
  · exact ⟨s, h.mem_write_value_none _ _ d (hw'.trans hm) hp, h, Frame.refl s⟩

/-! ## Sail's side: the virtual accesses that fault -/

/-- An address aligned to 2, in the form Sail's alignment test has (`tmod_four`, `Device.lean`, for 4). -/
theorem tmod_two {v : BitVec 32} (hal : v.toNat % 2 = 0) : Int.tmod (v.toNat : Int) 2 = 0 := by
  have := tmod_nat v.toNat 2
  simp only [Int.cast_ofNat_Int] at this
  rw [this, hal]; rfl

/-- Sail's `vmem_read` of an aligned access whose one physical read faults: the fault, as a
`Memory_Exception` at the address, state unchanged. -/
theorem vmem_read_of_mem_read_err (h : Rel a s) (rs : BitVec 5) (off v : BitVec 32) (hv : RV32_Arch_Model.rX_bits a rs + off = v)
    {w : Nat} (hw : w = 1 ∨ w = 2 ∨ w = 4) (hal : v.toNat % w = 0) (e : ExceptionType)
    (hr : LeanRV32IMC.Functions.mem_read (AccessType.Read Data) (.Physaddr (v.zeroExtend 34)) w false false false s =
      .ok (Sail.Result.Err e) s) :
    LeanRV32IMC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      .ok (Sail.Result.Err (ExecutionResult.Memory_Exception (.Virtaddr v, e))) s := by
  rcases hw with rfl | rfl | rfl <;>
  (first
    | have hal' : Int.tmod (v.toNat : Int) 4 = 0 := tmod_four hal
    | have hal' : Int.tmod (v.toNat : Int) 2 = 0 := tmod_two hal
    | have hal' : Int.tmod (v.toNat : Int) 1 = 0 := Int.tmod_one _) <;>
  sail_rw [LeanRV32IMC.Functions.vmem_read, ext_data_get_addr, h.rX_bits, hv, check_misaligned,
    LeanRV32IMC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, split_misaligned, misaligned_order,
    untilFuelM, untilFuelM.go, h.translateAddr, hr, bits_of_virtaddr, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast,
    hal', sys_misaligned_order_decreasing, Sail.BitVec.addInt, zeros, Sail.BitVec.updateSubrange,
    Sail.BitVec.updateSubrange', LeanRV32IMC.Functions.not, assert_true, Int.natCast_zero, beq_self_eq_true,
    Bool.not_true, Bool.true_or, Bool.or_true, Int.reduceToNat, Int.cast_ofNat_Int, Int.zero_mul, BitVec.add_zero,
    ofInt_zero', Int.toNat_natCast, Int.reduceAdd, Int.reduceSub, Int.reduceMul, Nat.reduceAdd, Nat.reduceSub,
    Nat.reduceMul, Nat.reduceBEq, BitVec.shiftLeft_zero, BitVec.setWidth_eq, Sail.SailME.throw,
    PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe]

/-- **A faulting load** (`FaultOK`): Sail's `vmem_read` gives the access fault at the address, state
unchanged. -/
theorem Rel.vmem_read_fault {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hf : FaultOK a (RV32_Arch_Model.rX_bits a rs + off) w) :
    LeanRV32IMC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      .ok (Sail.Result.Err (ExecutionResult.Memory_Exception (.Virtaddr (RV32_Arch_Model.rX_bits a rs + off),
        .E_Load_Access_Fault ()))) s :=
  vmem_read_of_mem_read_err h rs off _ rfl hf.width hf.aligned _ (h.mem_read_fault hf)

/-- The low byte of a byte, as the byte: what Sail's store loop writes in its one access. -/
theorem extractLsb_all1 (d : BitVec (8 * 1)) : BitVec.setWidth 8 (Sail.BitVec.extractLsb d 7 0) = d := by
  apply BitVec.eq_of_toNat_eq
  have := d.isLt
  simp [Sail.BitVec.extractLsb, BitVec.extractLsb_toNat] at this ⊢
  omega

/-- The low 16 bits of a half-word, as the half-word. -/
theorem extractLsb_all2 (d : BitVec (8 * 2)) : BitVec.setWidth 16 (Sail.BitVec.extractLsb d 15 0) = d := by
  apply BitVec.eq_of_toNat_eq
  have := d.isLt
  simp [Sail.BitVec.extractLsb, BitVec.extractLsb_toNat] at this ⊢
  omega

/-- Sail's `vmem_write` of an aligned store whose one physical write faults: the fault, as a
`Memory_Exception` at the address, in Sail's state after that write. -/
theorem vmem_write_of_mem_write_value_err (h : Rel a s) (rs : BitVec 5) (off v : BitVec 32)
    (hv : RV32_Arch_Model.rX_bits a rs + off = v) {w : Nat} (hw : w = 1 ∨ w = 2 ∨ w = 4) (hal : v.toNat % w = 0)
    (d : BitVec (8 * w)) (e : ExceptionType) (s' : St)
    (hwr : LeanRV32IMC.Functions.mem_write_value (.Physaddr (v.zeroExtend 34)) w d false false false s =
      .ok (Sail.Result.Err e) s') :
    LeanRV32IMC.Functions.vmem_write (regidx.Regidx rs) off w d (AccessType.Write Data) false false false s =
      .ok (Sail.Result.Err (ExecutionResult.Memory_Exception (.Virtaddr v, e))) s' := by
  rcases hw with rfl | rfl | rfl <;>
  (first
    | have hal' : Int.tmod (v.toNat : Int) 4 = 0 := tmod_four hal
    | have hal' : Int.tmod (v.toNat : Int) 2 = 0 := tmod_two hal
    | have hal' : Int.tmod (v.toNat : Int) 1 = 0 := Int.tmod_one _) <;>
  sail_rw [LeanRV32IMC.Functions.vmem_write, vmem_write_addr, ext_data_get_addr, h.rX_bits, hv, check_misaligned,
    LeanRV32IMC.Functions.plat_enable_misaligned_access, is_aligned_vaddr, split_misaligned, misaligned_order,
    untilFuelM, untilFuelM.go, h.translateAddr, bits_of_virtaddr, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast, hal',
    sys_misaligned_order_decreasing, Sail.BitVec.addInt, LeanRV32IMC.Functions.not, assert_true, Int.natCast_zero,
    beq_self_eq_true, Bool.not_true, Bool.true_or, Bool.or_true, Int.reduceToNat, Int.cast_ofNat_Int,
    Int.zero_mul, BitVec.add_zero, ofInt_zero', Int.toNat_natCast, Int.reduceAdd, Int.reduceSub, Int.reduceMul,
    Nat.reduceAdd, Nat.reduceSub, Nat.reduceMul, Nat.reduceBEq, mem_write_ea, write_kind_of_flags, write_ram_ea,
    match_reservation, Bool.false_and, Bool.false_or, extractLsb_all, extractLsb_all1, extractLsb_all2, hwr,
    Bool.true_and, Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe]

/-- **A faulting store** (`FaultOK`): Sail's `vmem_write` gives the access fault at the address, in Sail's
own state after the faulting write (`devWrite`, related to `RV32_Arch_Model`'s unchanged machine:
`Rel.mem_write_value_fault`). -/
theorem Rel.vmem_write_fault {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hf : FaultOK a (RV32_Arch_Model.rX_bits a rs + off) w) (data : BitVec (8 * w)) :
    LeanRV32IMC.Functions.vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      .ok (Sail.Result.Err (ExecutionResult.Memory_Exception (.Virtaddr (RV32_Arch_Model.rX_bits a rs + off),
        .E_SAMO_Access_Fault ()))) (devWrite s (RV32_Arch_Model.rX_bits a rs + off) w data) :=
  vmem_write_of_mem_write_value_err h rs off _ rfl hf.width hf.aligned data _ _ (h.mem_write_value_fault hf data).1

end LIFTRV32Sail.Sail_Bridge
