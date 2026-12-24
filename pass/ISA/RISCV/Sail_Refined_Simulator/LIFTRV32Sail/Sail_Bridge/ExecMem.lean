/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: loads and stores

`ExecRel a s i` for LB, LH, LW, LBU, LHU and SB, SH, SW, under `MemOK`: the width is one this
configuration decodes (1, 2 or 4 bytes), the address is aligned, every byte is in RAM, and the
access is neither the CLINT's nor HTIF's (those are devices, not memory; their bridge lemmas come
with milestone M4). Sail's `vmem_read`/`vmem_write` (`Mem.lean`) and `RV32_Arch_Model`'s give the same bytes.
-/
import LIFTRV32Sail.Sail_Bridge.Mem
import LIFTRV32Sail.Sail_Bridge.ExecCtl

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-- `RV32_Arch_Model`'s translation is the identity (Bare), for every privilege. -/
theorem arch_translateAddr (v : BitVec 32) (t : RV32_Arch_Model.AccessType) :
    RV32_Arch_Model.translateAddr a v t = .Ok (v.zeroExtend 34) := by
  unfold RV32_Arch_Model.translateAddr; split <;> rfl

/-- `RV32_Arch_Model`'s load from RAM, aligned, outside the CLINT and HTIF: the bytes. -/
theorem arch_vmem_read (rs : BitVec 5) (off v : BitVec 32) (hv : RV32_Arch_Model.rX_bits a rs + off = v) (w : Nat)
    (hal : v.toNat % w = 0) (hm : RV32_Arch_Model.within_mmio_readable a (v.zeroExtend 34) w = false)
    (hp : RV32_Arch_Model.within_phys_mem a.plat (v.zeroExtend 34) w = true) :
    RV32_Arch_Model.vmem_read a rs off w .Read = .Ok (RV32_Arch_Model.readBytes a.mem w v.toNat) := by
  have hz : (v.zeroExtend 34).toNat = v.toNat := by simp; omega
  simp [RV32_Arch_Model.vmem_read, RV32_Arch_Model.ext_data_get_addr, hv, RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access,
    RV32_Arch_Model.is_aligned_vaddr, hal, arch_translateAddr, RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hm, hp,
    RV32_Arch_Model.phys_mem_read, RV32_Arch_Model.read_ram, hz]

/-- `RV32_Arch_Model`'s store to RAM, aligned, outside the CLINT and HTIF: `writeBytes`. -/
theorem arch_vmem_write (rs : BitVec 5) (off v : BitVec 32) (hv : RV32_Arch_Model.rX_bits a rs + off = v) (w : Nat)
    (data : BitVec (8 * w)) (hal : v.toNat % w = 0) (hm : RV32_Arch_Model.within_mmio_writable a (v.zeroExtend 34) w = false)
    (hp : RV32_Arch_Model.within_phys_mem a.plat (v.zeroExtend 34) w = true) :
    RV32_Arch_Model.vmem_write a rs off w data .Write = (.Ok true, { a with mem := RV32_Arch_Model.writeBytes a.mem v.toNat w data }) := by
  have hz : (v.zeroExtend 34).toNat = v.toNat := by simp; omega
  simp [RV32_Arch_Model.vmem_write, RV32_Arch_Model.ext_data_get_addr, hv, RV32_Arch_Model.check_misaligned, RV32_Arch_Model.plat_enable_misaligned_access,
    RV32_Arch_Model.is_aligned_vaddr, hal, RV32_Arch_Model.vmem_write_addr, arch_translateAddr, RV32_Arch_Model.mem_write_value,
    RV32_Arch_Model.checked_mem_write, hm, hp, RV32_Arch_Model.write_ram, hz]

/-- The side conditions of a ClassI load or store of `w` bytes at `v`: a width this
configuration decodes, aligned, every byte in RAM, and not the CLINT or the HTIF window. -/
structure MemOK (a : RV32_Arch_Model.Machine) (v : BitVec 32) (w : Nat) : Prop where
  width : w = 1 ∨ w = 2 ∨ w = 4
  aligned : v.toNat % w = 0
  ram : ∀ k, k < w → inRAM a.plat (v.toNat + k)
  mmio_r : RV32_Arch_Model.within_mmio_readable a (v.zeroExtend 34) w = false
  mmio_w : RV32_Arch_Model.within_mmio_writable a (v.zeroExtend 34) w = false

theorem MemOK.phys (hm : MemOK a v w) : RV32_Arch_Model.within_phys_mem a.plat (v.zeroExtend 34) w = true := by
  have hz : (v.zeroExtend 34).toNat = v.toNat := by simp; omega
  apply phys_of_ram _ w (by rcases hm.width with rfl | rfl | rfl <;> omega)
  rw [hz]; exact hm.ram

theorem exec_LOAD (h : Rel a s) (imm : BitVec 12) (rs1 rd : BitVec 5) (u : Bool) (w : Nat)
    (hm : MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w) : ExecRel a s (.LOAD imm rs1 rd u w) := by
  rw [execRel_hand]
  have hs := h.vmem_read rs1 (imm.signExtend 32) _ rfl w hm.width hm.aligned hm.mmio_r hm.ram
  have ha := arch_vmem_read (a := a) rs1 (imm.signExtend 32) _ rfl w hm.aligned hm.mmio_r hm.phys
  have hw4 : w ≤ 4 := by rcases hm.width with rfl | rfl | rfl <;> omega
  refine ⟨setX s rd.toNat (RV32_Arch_Model.extend_value u (RV32_Arch_Model.readBytes a.mem w (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32).toNat)),
    ?_, ?_, Frame.wX s rd _⟩
  · sail_simp [Instr.toSail, execute, execute_LOAD, sign_extend, Sail.BitVec.signExtend, hs, wX_bits_eq,
      RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_LOAD, ha, resToSail, LeanRV32IMC.Functions.xlen_bytes, hw4]
    rfl
  · simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_LOAD, ha]
    exact h.wX rd _

theorem exec_STORE (h : Rel a s) (imm : BitVec 12) (rs2 rs1 : BitVec 5) (w : Nat)
    (hm : MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w) : ExecRel a s (.STORE imm rs2 rs1 w) := by
  rw [execRel_hand]
  have hs := fun d => h.vmem_write rs1 (imm.signExtend 32) _ rfl w hm.width hm.aligned hm.mmio_w hm.ram d
  have ha := fun d => arch_vmem_write (a := a) rs1 (imm.signExtend 32) _ rfl w d hm.aligned hm.mmio_w hm.phys
  have hw4 : w ≤ 4 := by rcases hm.width with rfl | rfl | rfl <;> omega
  refine ⟨sailWrite s (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32).toNat w (fun i =>
    (((RV32_Arch_Model.rX_bits a rs2).extractLsb (w * 8 - 1) 0).setWidth (8 * w)).extractLsb' (8 * i) 8),
    ?_, ?_, Frame.writeBytes h _ w _ hm.ram⟩
  · rcases hm.width with rfl | rfl | rfl <;>
    sail_simp [Instr.toSail, execute, execute_STORE, sign_extend, Sail.BitVec.signExtend, hs, h.rX_bits,
      RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_STORE, ha, resToSail, LeanRV32IMC.Functions.xlen_bytes, hw4] <;>
    rfl
  · simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_STORE, ha]
    exact h.writeBytes _ w _

end LIFTRV32Sail.Sail_Bridge
