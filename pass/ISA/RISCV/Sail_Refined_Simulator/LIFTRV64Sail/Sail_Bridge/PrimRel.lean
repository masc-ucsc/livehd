/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: `SailPrim` holds of every Sail state related to an `Arch_Model` machine

`SailPrim s` (`Prim.lean`) is the hypothesis of every per-instruction theorem (`sail_read64.<NAME>`): equations of
Sail's primitive actions on the state `s` an instruction starts from. This module proves each field from `Rel a s`
(`Rel.lean`), so that the per-instruction theorems hold for every Sail state that holds an `Arch_Model` machine:
- the reads (a register, the pc, `nextPC`, the privilege, `mstatus`) are `Rel`'s values;
- the extensions the instruction bodies ask about (S, U, Zicfilp) are off; FIOM is inactive (`menvcfg` and `senvcfg`
  are 0);
- `jump_to` on an even target: the misalignment test on `misa.C`, then `nextPC` (route 1's RV32 `Rel.jump_to`);
- the data loads and stores (plain, LR's, SC's) on an access whose physical read or write does not fail in Sail's
  monad (`MemNT`, `WrNT`): the alignment test, Bare translation in Machine mode (`Rel.translateAddr`), then that one
  physical access
  (the misaligned split loop runs once), whatever device or memory takes it; LR's and SC's access flags change
  nothing on an aligned access;
- the AMO's address, translation and physical accesses on RAM outside the MMIO windows (`RamOK`): `Rel.mem_read`,
  `Rel.mem_write_value`.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Mem
import LIFTRV64Sail.Sail_Bridge.Csr

set_option linter.unusedSimpArgs false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFTRV64Sail.ISem (resValidCsr resAddrCsr)

variable {a : Arch_Model.Machine} {s : St}

/-! ## Reads -/

theorem Rel.prim_rX (h : Rel a s) (r : BitVec 5) :
    LeanRV64IMAC.Functions.rX_bits (regidx.Regidx r) s = .ok (LIFTRV64Sail.Sail_Bridge.sailRdReg s r) s := by
  rw [h.sailRdReg_eq]; exact h.rX_bits r

theorem Rel.prim_readPC (h : Rel a s) : (PreSail.readReg Register.PC : SailM (BitVec 64)) s = .ok (LIFTRV64Sail.Sail_Bridge.sailPc s) s := by
  rw [h.sailPc_eq]; exact h.readReg .PC _ rfl

theorem Rel.prim_archPc (h : Rel a s) : get_arch_pc () s = .ok (LIFTRV64Sail.Sail_Bridge.sailPc s) s := by
  rw [h.sailPc_eq]; exact h.readReg .PC _ rfl

theorem Rel.prim_nextPc (h : Rel a s) : get_next_pc () s = .ok (LIFTRV64Sail.Sail_Bridge.sailNpc s) s := by
  rw [h.sailNpc_eq]; exact h.readReg .nextPC _ rfl

theorem Rel.prim_priv (h : Rel a s) :
    (PreSail.readReg Register.cur_privilege : SailM Privilege) s = .ok (privToSail (LIFTRV64Sail.Sail_Bridge.sailPriv s)) s := by
  rw [h.sailPriv_eq]; exact h.readReg .cur_privilege _ rfl

/-- Sail's read of `mstatus` (`read_CSR 0x300`) is the register. -/
theorem Rel.read_CSR_mstatus (h : Rel a s) : read_CSR 0x300#12 s = .ok a.csr.mstatus s := by
  sail_simp64 [read_CSR, h.readReg .mstatus _ rfl, Sail.BitVec.extractLsb, LeanRV64IMAC.Functions.xlen, extractLsb_63_0]

/-- Sail's read of `misa` (`read_CSR 0x301`) is the register. -/
theorem Rel.read_CSR_misa (h : Rel a s) : read_CSR 0x301#12 s = .ok a.csr.misa s := by
  sail_simp64 [read_CSR, h.readReg .misa _ rfl]

theorem Rel.sailRdCsr_mstatus (h : Rel a s) : sailRdCsr s 0x300#12 = a.csr.mstatus := by
  simp only [sailRdCsr, resValidCsr, resAddrCsr]
  exact readOr_of_ok h.read_CSR_mstatus

theorem Rel.sailRdCsr_misa (h : Rel a s) : sailRdCsr s 0x301#12 = a.csr.misa := by
  simp only [sailRdCsr, resValidCsr, resAddrCsr]
  exact readOr_of_ok h.read_CSR_misa

/-! ## `jump_to` -/

theorem Rel.cE_Zca_misa (h : Rel a s) :
    currentlyEnabled .Ext_Zca s = .ok (a.csr.misa.getLsbD 2) s := by
  sail_simp64 [currentlyEnabled, hartSupports, h.readReg .misa _ rfl, LeanRV64IMAC.Functions.xlen]
  simp [_get_Misa_C, Sail.BitVec.extractLsb, BitVec.extractLsb, LIFT.ISem.extractLsb'_beq_one]

/-- Sail's `jump_to` on an even target under `Rel`: the misalignment test on `misa.C`, then `nextPC`. -/
theorem Rel.jump_to (h : Rel a s) (t : BitVec 64) (ht : t.getLsbD 0 = false) :
    LeanRV64IMAC.Functions.jump_to t s = if (t.getLsbD 1 && !a.csr.misa.getLsbD 2) = true then
        .ok (ExecutionResult.Memory_Exception (.Virtaddr t, .E_Fetch_Addr_Align ())) s
      else .ok (ExecutionResult.Retire_Success ()) (s.setReg .nextPC t) := by
  have ht' : t[0] = false := by simpa [BitVec.getLsbD_eq_getElem] using ht
  have hbb : ∀ b : BitVec 1, bool_bit_backwards b = (b == 1#1) := by decide
  simp only [LeanRV64IMAC.Functions.jump_to, ext_control_check_pc, Sail.SailME.run, PreSail.PreSailME.run,
    ExceptT.run]
  cases hb : t.getLsbD 1 <;> cases hc : a.csr.misa.getLsbD 2 <;>
  · have hb' := hb; have hc' := hc
    rw [BitVec.getLsbD_eq_getElem (by decide)] at hb' hc'
    sail_simp64 [h.cE_Zca_misa, LeanRV64IMAC.Functions.set_next_pc, RETIRE_SUCCESS, ht', hbb, LIFT.ISem.ofBool_beq_one,
      LIFT.ISem.getElem!_eq_getLsbD', hb, hc, hb', hc', EStateM.map, ExceptT.bindCont]

theorem Rel.prim_jump (h : Rel a s) (t : BitVec 64) (ht : t.getLsbD 0 = false) :
    LeanRV64IMAC.Functions.jump_to t s = if (t.getLsbD 1 && !(sailRdCsr s 0x301#12).getLsbD 2) = true then
        .ok (ExecutionResult.Memory_Exception (.Virtaddr t, .E_Fetch_Addr_Align ())) s
      else .ok (ExecutionResult.Retire_Success ()) (sailIface64.setPc s t) := by
  rw [h.sailRdCsr_misa]
  exact h.jump_to t ht

/-! ## The data accesses -/

/-- `simp` for Sail's virtual accesses under `Rel` (the alignment test, the loop once, Bare translation). -/
syntax "vmem_simp" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| vmem_simp [$args,*]) => `(tactic| sail_simp64 [vmem_read, vmem_write, vmem_write_addr,
      ext_data_get_addr, check_misaligned, LeanRV64IMAC.Functions.plat_enable_misaligned_access, is_aligned_vaddr_eq,
      split_misaligned, misaligned_order, untilFuelM, untilFuelM.go, bits_of_virtaddr,
      sys_misaligned_order_decreasing, Sail.BitVec.addInt, zeros, Sail.SailME.throw, PreSail.PreSailME.throw,
      MonadExceptOf.throw, throwThe, ExceptT.instMonad, ExceptT.mk, Sail.BitVec.updateSubrange,
      Sail.BitVec.updateSubrange', vreadS, vwriteS, vreadResS, vwriteResS, sailIface64, excToSail, excOfSail,
      match_reservation, mem_write_ea, write_kind_of_flags, write_ram_ea, load_reservation, $args,*])

theorem extractLsb_self1 (d : BitVec (8 * 1)) : Sail.BitVec.extractLsb d 7 0 = d := by
  apply BitVec.eq_of_toNat_eq
  have := d.isLt
  simp [Sail.BitVec.extractLsb, BitVec.extractLsb_toNat] at this ⊢
  omega

theorem extractLsb_self2 (d : BitVec (8 * 2)) : Sail.BitVec.extractLsb d 15 0 = d := by
  apply BitVec.eq_of_toNat_eq
  have := d.isLt
  simp [Sail.BitVec.extractLsb, BitVec.extractLsb_toNat] at this ⊢
  omega

theorem extractLsb_self4 (d : BitVec (8 * 4)) : Sail.BitVec.extractLsb d 31 0 = d := by
  apply BitVec.eq_of_toNat_eq
  have := d.isLt
  simp [Sail.BitVec.extractLsb, BitVec.extractLsb_toNat] at this ⊢
  omega

theorem extractLsb_self8 (d : BitVec (8 * 8)) : Sail.BitVec.extractLsb d 63 0 = d := by
  apply BitVec.eq_of_toNat_eq
  have := d.isLt
  simp [Sail.BitVec.extractLsb, BitVec.extractLsb_toNat] at this ⊢
  omega

set_option hygiene false in
macro "vw_case" n:num : tactic => `(tactic| (
    obtain ⟨r, s', hr, hr'⟩ := hm data
    by_cases hal : v % BitVec.ofNat 64 $n = 0#64
    · rcases hr' with rfl | rfl <;>
      vmem_simp [h.rX_bits, hv, h.translateAddr hpm, hal, hr, h.readReg .lift_reservation_valid _ rfl,
        h.readReg .lift_reservation _ rfl, extractLsb_self1, extractLsb_self2, extractLsb_self4, extractLsb_self8]
    · first
        | (exfalso; apply hal; apply BitVec.eq_of_toNat_eq; simp [Nat.mod_one]; done)
        | vmem_simp [h.rX_bits, hv, hal]))

theorem Rel.prim_vwrite (h : Rel a s) (hpm : a.priv = .machine) (rs : BitVec 5) (off : BitVec 64) (w : Nat) (hw : MemW w)
    (data : BitVec (8 * w)) (hm : WrNT s (sailRdReg s rs + off) w) :
    LeanRV64IMAC.Functions.vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      vwriteS s (sailRdReg s rs + off) w data := by
  rw [h.sailRdReg_eq] at hm ⊢
  generalize hv : Arch_Model.rX_bits a rs + off = v at hm ⊢
  rcases hw with rfl | rfl | rfl | rfl
  · vw_case 1
  · vw_case 2
  · vw_case 4
  · vw_case 8


/-- On an aligned address, LR's access flags (reserved, acquire) do not change Sail's physical read. -/
theorem mem_read_res (t : AccessType Unit) (p : BitVec 64) (w : Nat) (aq rl : Bool)
    (hal : is_aligned_paddr (.Physaddr p) w = true) (s : St) :
    mem_read t (.Physaddr p) w aq (aq && rl) true s = mem_read t (.Physaddr p) w false false false s := by
  cases aq <;> cases rl <;>
  simp only [mem_read, mem_read_priv, mem_read_priv_meta, hal, checked_mem_read, phys_mem_read, read_kind_of_flags,
    LeanRV64IMAC.Functions.read_ram, Sail.ConcurrencyInterfaceV1.sail_mem_read,
    PreSail.ConcurrencyInterfaceV1.sail_mem_read, Bool.and_false, Bool.and_true, Bool.true_and, Bool.or_true,
    Bool.true_or, Bool.not_true, Bool.false_and, Bool.or_false, Bool.false_or, ite_false, ite_true,
    Bool.false_eq_true, Bool.not_false, LeanRV64IMAC.Functions.not, pure_bind]

/-- On an aligned address, SC's access flags (conditional, release) do not change Sail's physical write. -/
theorem mem_write_value_con (p : BitVec 64) (w : Nat) (d : BitVec (8 * w)) (aq rl : Bool)
    (hal : is_aligned_paddr (.Physaddr p) w = true) (s : St) :
    mem_write_value (.Physaddr p) w d (aq && rl) rl true s = mem_write_value (.Physaddr p) w d false false false s := by
  cases aq <;> cases rl <;>
  simp only [mem_write_value, mem_write_value_meta, mem_write_value_priv_meta, hal, checked_mem_write,
    write_kind_of_flags, phys_mem_write, LeanRV64IMAC.Functions.write_ram, Sail.ConcurrencyInterfaceV1.sail_mem_write,
    PreSail.ConcurrencyInterfaceV1.sail_mem_write, Bool.and_false, Bool.and_true, Bool.true_and, Bool.or_true,
    Bool.true_or, Bool.not_true, Bool.false_and, Bool.or_false, Bool.false_or, ite_false, ite_true,
    Bool.false_eq_true, Bool.not_false, LeanRV64IMAC.Functions.not, pure_bind]


theorem aligned_paddr_of {v : BitVec 64} {w : Nat} (hw : MemW w) (hal : v % BitVec.ofNat 64 w = 0#64) :
    is_aligned_paddr (.Physaddr v) w = true := by
  have := (is_aligned_vaddr_eq v w (by rcases hw with rfl | rfl | rfl | rfl <;> decide))
  simp only [is_aligned_vaddr] at this
  simp only [is_aligned_paddr, this, hal, beq_self_eq_true]

set_option hygiene false in
macro "vr_case" n:num : tactic => `(tactic| (
    by_cases hal : v % BitVec.ofNat 64 $n = 0#64
    · cases r with
      | Ok x => vmem_simp [h.rX_bits, hv, h.translateAddr hpm, hal, hr]
      | Err e =>
        have := he e rfl
        subst this
        vmem_simp [h.rX_bits, hv, h.translateAddr hpm, hal, hr]
    · first
        | (exfalso; apply hal; apply BitVec.eq_of_toNat_eq; simp [Nat.mod_one]; done)
        | vmem_simp [h.rX_bits, hv, hal]))

theorem Rel.prim_vread (h : Rel a s) (hpm : a.priv = .machine) (rs : BitVec 5) (off : BitVec 64) (w : Nat) (hw : MemW w)
    (hm : MemNT s (sailRdReg s rs + off) w) :
    LeanRV64IMAC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      .ok (vreadS s (sailRdReg s rs + off) w) s := by
  obtain ⟨r, hr, he⟩ := hm
  rw [h.sailRdReg_eq] at hr ⊢
  generalize hv : Arch_Model.rX_bits a rs + off = v at hr ⊢
  rcases hw with rfl | rfl | rfl | rfl
  · vr_case 1
  · vr_case 2
  · vr_case 4
  · vr_case 8

set_option hygiene false in
macro "vrr_case" n:num : tactic => `(tactic| (
    by_cases hal : v % BitVec.ofNat 64 $n = 0#64
    · have hres := mem_read_res (AccessType.Read Data) v $n aq rl (aligned_paddr_of (by unfold MemW; decide) hal) s
      cases r with
      | Ok x => vmem_simp [h.rX_bits, hv, h.translateAddr hpm, hal, hres, hr, sailWrCsr, LIFTRV64Sail.ISem.resValidCsr,
          LIFTRV64Sail.ISem.resAddrCsr, bits_of_physaddr]
      | Err e =>
        have := he e rfl
        subst this
        vmem_simp [h.rX_bits, hv, h.translateAddr hpm, hal, hres, hr]
    · first
        | (exfalso; apply hal; apply BitVec.eq_of_toNat_eq; simp [Nat.mod_one]; done)
        | vmem_simp [h.rX_bits, hv, hal]))

theorem Rel.prim_vreadRes (h : Rel a s) (hpm : a.priv = .machine) (rs : BitVec 5) (w : Nat) (aq rl : Bool) (hw : MemW w)
    (hm : MemNT s (sailRdReg s rs) w) :
    LeanRV64IMAC.Functions.vmem_read (regidx.Regidx rs) 0#64 w (AccessType.Read Data) aq (aq && rl) true s = vreadResS s (sailRdReg s rs) w := by
  obtain ⟨r, hr, he⟩ := hm
  rw [h.sailRdReg_eq] at hr ⊢
  generalize hv : Arch_Model.rX_bits a rs = v at hr ⊢
  rcases hw with rfl | rfl | rfl | rfl
  · vrr_case 1
  · vrr_case 2
  · vrr_case 4
  · vrr_case 8


set_option hygiene false in
macro "vwr_case" n:num : tactic => `(tactic| (
    obtain ⟨r, s', hr, hr'⟩ := hm data
    by_cases hal : v % BitVec.ofNat 64 $n = 0#64
    · have hcon := mem_write_value_con v $n data aq rl
        (aligned_paddr_of (by unfold MemW; decide) hal) s
      have hea : ∀ aq rl : Bool, mem_write_ea (.Physaddr v) $n (aq && rl) rl true s = .ok (Sail.Result.Ok ()) s := by
        intro aq rl
        cases aq <;> cases rl <;> sail_simp64 [mem_write_ea, aligned_paddr_of (by unfold MemW; decide) hal,
          write_kind_of_flags, write_ram_ea]
      have halp := aligned_paddr_of (by unfold MemW; decide) hal (v := v) (w := $n)
      cases aq <;> cases rl <;> simp only [Bool.and_true, Bool.and_false, Bool.true_and, Bool.false_and] at hcon <;>
      cases hrv : a.res_valid <;> by_cases hra : a.res_addr = v <;> rcases hr' with rfl | rfl <;>
      vmem_simp [h.rX_bits, hv, h.translateAddr hpm, hal, halp, hcon, hea, hr, h.readReg .lift_reservation_valid _ rfl,
        h.readReg .lift_reservation _ rfl, hrv, hra, extractLsb_self1, extractLsb_self2, extractLsb_self4,
        extractLsb_self8, sailRdCsr, readOr, LIFTRV64Sail.ISem.resValidCsr, LIFTRV64Sail.ISem.resAddrCsr,
        bits_of_physaddr]
    · first
        | (exfalso; apply hal; apply BitVec.eq_of_toNat_eq; simp [Nat.mod_one]; done)
        | vmem_simp [h.rX_bits, hv, hal]))

theorem Rel.prim_vwriteRes (h : Rel a s) (hpm : a.priv = .machine) (rs : BitVec 5) (w : Nat) (data : BitVec (8 * w)) (aq rl : Bool) (hw : MemW w)
    (hm : WrNT s (sailRdReg s rs) w) :
    LeanRV64IMAC.Functions.vmem_write (regidx.Regidx rs) 0#64 w data (AccessType.Write Data) (aq && rl) rl true s =
      vwriteResS s (sailRdReg s rs) w data := by
  rw [h.sailRdReg_eq] at hm ⊢
  generalize hv : Arch_Model.rX_bits a rs = v at hm ⊢
  rcases hw with rfl | rfl | rfl | rfl
  · vwr_case 1
  · vwr_case 2
  · vwr_case 4
  · vwr_case 8

/-! ## The AMO's accesses -/

theorem RamOK.inRAM {s : St} {v : BitVec 64} {w : Nat} (hr : RamOK s v w) : ∀ k, k < w → inRAM (v.toNat + k) := by
  intro k hk
  obtain ⟨h1, h2, -⟩ := hr
  simp only [LIFTRV64Sail.Sail_Bridge.inRAM, Arch_Model.plat_ram_base, Arch_Model.plat_ram_size]
  omega

theorem RamOK.aligned {s : St} {v : BitVec 64} {w : Nat} (hw : MemW w) (hr : RamOK s v w) :
    v % BitVec.ofNat 64 w = 0#64 := by
  obtain ⟨-, -, h3, -⟩ := hr
  have hw' : w < 2 ^ 64 := by rcases hw with rfl | rfl | rfl | rfl <;> decide
  have := LIFT.ISem.toNat_mod_beq_zero v w hw'
  simp only [h3, beq_self_eq_true] at this
  exact (beq_iff_eq.mp this.symm)

theorem Rel.ramOK_mmio (h : Rel a s) {v : BitVec 64} {w : Nat} (hr : RamOK s v w) :
    Arch_Model.within_mmio_readable a v w = false ∧ Arch_Model.within_mmio_writable a v w = false := by
  obtain ⟨-, -, -, h4, h5⟩ := hr
  rw [h.within_mmio_readable] at h4
  rw [h.within_mmio_writable] at h5
  simp only [EStateM.Result.ok.injEq, and_true] at h4 h5
  exact ⟨h4, h5⟩

theorem RamOK.aligned_paddr {s : St} {v : BitVec 64} {w : Nat} (hr : RamOK s v w) :
    is_aligned_paddr (.Physaddr v) w = true := by
  obtain ⟨-, -, h3, -⟩ := hr
  simp [is_aligned_paddr, Sail.BitVec.toNatInt, tmod_nat, h3]

theorem Rel.prim_amoEa (h : Rel a s) (v : BitVec 64) (w : Nat) (aq rl : Bool) (hr : RamOK s v w) :
    mem_write_ea (.Physaddr v) w (aq && rl) rl true s = .ok (Sail.Result.Ok ()) s := by
  have hal := hr.aligned_paddr
  cases aq <;> cases rl <;> sail_simp64 [mem_write_ea, hal, write_kind_of_flags, write_ram_ea]

theorem Rel.prim_amoRead (h : Rel a s) (v : BitVec 64) (w : Nat) (aq rl : Bool) (hw : MemW w) (hr : RamOK s v w) :
    LeanRV64IMAC.Functions.mem_read (AccessType.ReadWrite (Data, Data)) (.Physaddr v) w aq (aq && rl) true s =
      amoReadS s v w := by
  have hal := aligned_paddr_of hw (hr.aligned hw)
  have hb := hr.inRAM
  have hm := (h.ramOK_mmio hr).1
  have hph := phys_of_ram v w (by rcases hw with rfl | rfl | rfl | rfl <;> decide) hb
  rw [mem_read_res _ _ _ aq rl hal, h.mem_read _ v w hm hph hb]
  simp only [amoReadS, sailIface64, h.mem_read _ v w hm hph hb]

theorem Rel.prim_amoWrite (h : Rel a s) (v : BitVec 64) (w : Nat) (data : BitVec (8 * w)) (aq rl : Bool) (hw : MemW w)
    (hr : RamOK s v w) :
    LeanRV64IMAC.Functions.mem_write_value (.Physaddr v) w data (aq && rl) rl true s = amoWriteS s v w data := by
  have hal := aligned_paddr_of hw (hr.aligned hw)
  have hm := (h.ramOK_mmio hr).2
  have hph := phys_of_ram v w (by rcases hw with rfl | rfl | rfl | rfl <;> decide) hr.inRAM
  rw [mem_write_value_con _ _ _ aq rl hal, h.mem_write_value v w data hm hph]
  simp only [amoWriteS, sailIface64, h.mem_write_value v w data hm hph]

theorem Rel.prim_amoAddr (h : Rel a s) (rs : BitVec 5) (w : Nat) :
    ext_data_get_addr (regidx.Regidx rs) 0#64 (AccessType.ReadWrite (Data, Data)) w s =
      .ok (Ext_DataAddr_Check.Ext_DataAddr_OK (.Virtaddr (sailRdReg s rs))) s := by
  rw [h.sailRdReg_eq]
  sail_simp64 [ext_data_get_addr, h.rX_bits]

theorem Rel.prim_amoTrans (h : Rel a s) (hpm : a.priv = .machine) (v : BitVec 64) :
    LeanRV64IMAC.Functions.translateAddr (.Virtaddr v) (AccessType.ReadWrite (Data, Data)) s =
      .ok (Sail.Result.Ok (.Physaddr v, ())) s :=
  h.translateAddr hpm v _

/-! ## `SailPrim` from `Rel` -/

/-- **`SailPrim` holds of every Sail state that holds an `Arch_Model` machine in Machine mode**: each per-instruction
theorem (`sail_read64.<NAME>`) holds for every such state, under its side condition `ReadSide` alone. In User mode
(reached only by an MRET while `mstatus.MPP` holds its reset value) Sail's translation stops with an internal error
(`Mem.lean`), so the loads and stores have no equation there. -/
theorem SailPrim.of_rel (h : Rel a s) (hpm : a.priv = .machine) : SailPrim s where
  rX := h.prim_rX
  readPC := h.prim_readPC
  archPc := h.prim_archPc
  nextPc := h.prim_nextPc
  priv := h.prim_priv
  mstatus := h.prim_mstatus
  cES := h.cE_S
  cEU := h.cE_U
  elp := h.update_elp_state
  fiom := h.is_fiom_active
  jump := h.prim_jump
  vread := fun rs off w hw hm => h.prim_vread hpm rs off w hw hm
  vwrite := fun rs off w data hw hm => h.prim_vwrite hpm rs off w hw data hm
  vreadRes := fun rs w aq rl hw hm => h.prim_vreadRes hpm rs w aq rl hw hm
  vwriteRes := fun rs w data aq rl hw hm => h.prim_vwriteRes hpm rs w data aq rl hw hm
  amoAddr := h.prim_amoAddr
  amoTrans := h.prim_amoTrans hpm
  amoEa := h.prim_amoEa
  amoRead := fun v w aq rl hw hr => h.prim_amoRead v w aq rl hw hr
  amoWrite := fun v w data aq rl hw hr => h.prim_amoWrite v w data aq rl hw hr
  check := h.prim_check
  rdCsr := h.prim_rdCsr
  wrCsr := h.prim_wrCsr
  mret := h.prim_mret

end LIFTRV64Sail.Sail_Bridge
