/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: `SailPrim` holds of every Sail state related to an `RV64_Arch_Model` machine

`SailPrim s` (`Prim.lean`) is the hypothesis of every per-instruction theorem (`sail_read64.<NAME>`): equations of
Sail's primitive actions on the state `s` an instruction starts from. This module proves each field from `Rel a s`
(`Rel.lean`), so that the per-instruction theorems hold for every Sail state that holds an `RV64_Arch_Model` machine, in
every privilege and translation mode:
- the reads (a register, the pc, `nextPC`, the privilege, `mstatus`) are `Rel`'s values;
- S and U enabled as `misa`'s S and U bits; Zicfilp off; FIOM as the privilege and `menvcfg`, `senvcfg` say;
- `jump_to` on an even target: the misalignment test on `misa.C`, then `nextPC` (route 1's RV32 `Rel.jump_to`);
- the data loads and stores (plain, LR's, SC's): the alignment test, then Sail's own translation (`translateAddr`,
  on both sides of the equation: translation is structural here) and the one physical access at its result (the
  misaligned split loop runs once), on an access whose translation is `XlatOK` and whose physical access is `MemNT`
  or `WrNT` on the translation's fill; LR's and SC's access flags change nothing on an aligned access; SC checks the
  reservation, which the fill (a write of Sail's TLB register) does not change;
- the AMO's address, translation and physical accesses (`AmoOK`): `Rel.mem_read`, `Rel.mem_write_value` on the fill,
  which `Rel` relates to `RV64_Arch_Model`'s machine with the TLB Sail holds (`Rel.setTlb`);
- the CSR check, read and legalized write, MRET's and SRET's handlers (`Csr.lean`); SFENCE.VMA's flush (`Tlb.lean`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Tlb

set_option linter.unusedSimpArgs false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions
open LIFTRV64Sail.ISem (resValidCsr resAddrCsr xlatRCsr xlatRWCsr resChkCsr sretCsr sfenceCsr)

variable {a : RV64_Arch_Model.Machine} {s : St}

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

/-- S is enabled as `misa.S` says (`SailPrim.cES`). -/
theorem Rel.prim_cES (h : Rel a s) :
    currentlyEnabled .Ext_S s = .ok ((LIFTRV64Sail.Sail_Bridge.sailRdCsr s 0x301#12).getLsbD 18) s := by
  rw [h.cE_S, h.sailRdCsr_misa]
  simp only [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, RV64_Arch_Model._get_Misa_S, Bool.true_and,
    Bool.and_true, extract_bit_eq a.csr.misa 18 (by omega)]
  cases a.csr.misa.getLsbD 18 <;> rfl

/-- U is enabled as `misa.U` says (`SailPrim.cEU`). -/
theorem Rel.prim_cEU (h : Rel a s) :
    currentlyEnabled .Ext_U s = .ok ((LIFTRV64Sail.Sail_Bridge.sailRdCsr s 0x301#12).getLsbD 20) s := by
  rw [h.cE_U, h.sailRdCsr_misa]
  simp only [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, RV64_Arch_Model._get_Misa_U, Bool.true_and,
    Bool.and_true, extract_bit_eq a.csr.misa 20 (by omega)]
  cases a.csr.misa.getLsbD 20 <;> rfl

/-- FIOM as the privilege and the envcfg CSRs say (`SailPrim.fiom`). -/
theorem Rel.prim_fiom (h : Rel a s) : LeanRV64IMAC.Functions.is_fiom_active () s = .ok (sailFiom s) s := by
  rw [h.is_fiom_active]
  simp only [sailFiom, h.sailPriv_eq, h.rdCsrIface (c := 0x30A#12) (by decide),
    h.rdCsrIface (c := 0x10A#12) (by decide), RV64_Arch_Model.read_CSR]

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

/-- `simp` for Sail's virtual accesses (the alignment test, the loop once), and for `sailIface64`'s accesses and
effect numbers. The fault renamings (`excToSail`, `excOfSail`) are not unfolded: a translation's fault goes through
`XlatOK`'s round trip. -/
syntax "vmem_simp" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| vmem_simp [$args,*]) => `(tactic| sail_simp64 [vmem_read, vmem_write, vmem_write_addr,
      ext_data_get_addr, check_misaligned, LeanRV64IMAC.Functions.plat_enable_misaligned_access, is_aligned_vaddr_eq,
      split_misaligned, misaligned_order, untilFuelM, untilFuelM.go, bits_of_virtaddr,
      sys_misaligned_order_decreasing, Sail.BitVec.addInt, zeros, Sail.SailME.throw, PreSail.PreSailME.throw,
      MonadExceptOf.throw, throwThe, ExceptT.instMonad, ExceptT.mk, Sail.BitVec.updateSubrange,
      Sail.BitVec.updateSubrange', vreadS, vwriteS, vreadResS, vwriteResS, sailIface64, sailWrCsr, sailRdMem,
      sailWrMem, sailXlat, sailRdCsr, readOr, resValidCsr, resAddrCsr, xlatRCsr, xlatRWCsr, resChkCsr, sretCsr,
      sfenceCsr, BitVec.reduceBEq, match_reservation, mem_write_ea, write_kind_of_flags, write_ram_ea,
      load_reservation, $args,*])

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

/-- A translation that keeps the page offset keeps the alignment of an access of 1, 2, 4 or 8 bytes. -/
theorem aligned_of_offset {va pa : BitVec 64} {w : Nat} (hw : MemW w) (hal : va % BitVec.ofNat 64 w = 0#64)
    (hp : pa.toNat % 4096 = va.toNat % 4096) : pa % BitVec.ofNat 64 w = 0#64 := by
  have hw' : w < 2 ^ 64 := by rcases hw with rfl | rfl | rfl | rfl <;> decide
  have hd : w ∣ 4096 := by rcases hw with rfl | rfl | rfl | rfl <;> decide
  have h1 : va.toNat % w = 0 := by
    have := congrArg BitVec.toNat hal
    simpa [BitVec.toNat_umod, Nat.mod_eq_of_lt hw'] using this
  apply BitVec.eq_of_toNat_eq
  simp only [BitVec.toNat_umod, BitVec.toNat_ofNat, Nat.mod_eq_of_lt hw', BitVec.toNat_zero]
  rw [← Nat.mod_mod_of_dvd pa.toNat hd, hp, Nat.mod_mod_of_dvd va.toNat hd, h1]

set_option hygiene false in
/-- A plain load of `$n` bytes: the alignment test, then (aligned) the translation's result (`htr`, again on the fill
`hag`) and the physical read (`MemNT` on the fill). -/
macro "vr_case" n:num : tactic => `(tactic| (
    by_cases hal : v % BitVec.ofNat 64 $n = 0#64
    · obtain ⟨⟨⟨r, t, htr⟩, hagain, herr, -⟩, hpa⟩ := hx
      have hfill : sailFill s v (AccessType.Read Data) = s.setReg .tlb t := by simp only [sailFill, stateOf, htr]
      rw [← hfill] at htr
      have hag := hagain r htr
      rcases r with ⟨⟨pa⟩, _⟩ | ⟨e, _⟩
      · obtain ⟨r', hr', he⟩ := hpa pa (by simp only [sailXlat, htr])
        cases r' with
        | Ok x => vmem_simp [h.rX_bits, hv, htr, hag, hal, hr', excToSail, excOfSail]
        | Err e =>
          have := he e rfl
          subst this
          vmem_simp [h.rX_bits, hv, htr, hag, hal, hr', excToSail, excOfSail]
      · have he := herr e (by simp only [sailXlat, htr])
        vmem_simp [h.rX_bits, hv, htr, hag, hal, he]
    · first
        | (exfalso; apply hal; apply BitVec.eq_of_toNat_eq; simp [Nat.mod_one]; done)
        | vmem_simp [h.rX_bits, hv, hal]))

theorem Rel.prim_vread (h : Rel a s) (rs : BitVec 5) (off : BitVec 64) (w : Nat) (hw : MemW w)
    (hx : XlatNT s (sailRdReg s rs + off) w) :
    LeanRV64IMAC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      vreadS s (sailRdReg s rs + off) w := by
  rw [h.sailRdReg_eq] at hx ⊢
  generalize hv : RV64_Arch_Model.rX_bits a rs + off = v at hx ⊢
  rcases hw with rfl | rfl | rfl | rfl
  · vr_case 1
  · vr_case 2
  · vr_case 4
  · vr_case 8

set_option hygiene false in
/-- A plain store of `$n` bytes: the alignment test, then (aligned) the translation's result and its fill, and the
physical write on the fill (`WrNT`). -/
macro "vw_case" n:num : tactic => `(tactic| (
    by_cases hal : v % BitVec.ofNat 64 $n = 0#64
    · obtain ⟨⟨⟨r, t, htr⟩, -, herr, -⟩, hpa⟩ := hx
      have hfill : sailFill s v (AccessType.Write Data) = s.setReg .tlb t := by simp only [sailFill, stateOf, htr]
      rw [← hfill] at htr
      have hrv : (PreSail.readReg Register.lift_reservation_valid : SailM Bool) (sailFill s v (AccessType.Write Data)) =
          .ok a.res_valid (sailFill s v (AccessType.Write Data)) := by
        rw [hfill]; exact readReg_of_get (by rw [setReg_get_ne _ _ (by decide)]; exact h.o .lift_reservation_valid _ rfl)
      have hra : (PreSail.readReg Register.lift_reservation : SailM (BitVec 64)) (sailFill s v (AccessType.Write Data)) =
          .ok a.res_addr (sailFill s v (AccessType.Write Data)) := by
        rw [hfill]; exact readReg_of_get (by rw [setReg_get_ne _ _ (by decide)]; exact h.o .lift_reservation _ rfl)
      rcases r with ⟨⟨pa⟩, _⟩ | ⟨e, _⟩
      · obtain ⟨r', s', hr', hr''⟩ := hpa pa (by simp only [sailXlat, htr]) data
        rcases hr'' with rfl | rfl <;>
          vmem_simp [h.rX_bits, hv, htr, hal, hr', hrv, hra, excToSail, excOfSail, extractLsb_self1,
            extractLsb_self2, extractLsb_self4, extractLsb_self8]
      · have he := herr e (by simp only [sailXlat, htr])
        vmem_simp [h.rX_bits, hv, htr, hal, he]
    · first
        | (exfalso; apply hal; apply BitVec.eq_of_toNat_eq; simp [Nat.mod_one]; done)
        | vmem_simp [h.rX_bits, hv, hal]))

theorem Rel.prim_vwrite (h : Rel a s) (rs : BitVec 5) (off : BitVec 64) (w : Nat) (hw : MemW w)
    (data : BitVec (8 * w)) (hx : XlatWNT s (sailRdReg s rs + off) w) :
    LeanRV64IMAC.Functions.vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      vwriteS s (sailRdReg s rs + off) w data := by
  rw [h.sailRdReg_eq] at hx ⊢
  generalize hv : RV64_Arch_Model.rX_bits a rs + off = v at hx ⊢
  rcases hw with rfl | rfl | rfl | rfl
  · vw_case 1
  · vw_case 2
  · vw_case 4
  · vw_case 8

set_option hygiene false in
/-- LR's load of `$n` bytes: as a plain load, the physical read with LR's flags (aligned: the translation keeps the
page offset), then the reservation at the translated address. -/
macro "vrr_case" n:num : tactic => `(tactic| (
    by_cases hal : v % BitVec.ofNat 64 $n = 0#64
    · obtain ⟨⟨⟨r, t, htr⟩, hagain, herr, hoff⟩, hpa⟩ := hx
      have hfill : sailFill s v (AccessType.Read Data) = s.setReg .tlb t := by simp only [sailFill, stateOf, htr]
      rw [← hfill] at htr
      have hag := hagain r htr
      rcases r with ⟨⟨pa⟩, _⟩ | ⟨e, _⟩
      · have hxs : sailXlat s v (AccessType.Read Data) = .Ok pa := by simp only [sailXlat, htr]
        have hpal := aligned_of_offset (w := $n) (by unfold MemW; decide) hal (hoff pa hxs)
        have hres := mem_read_res (AccessType.Read Data) pa $n aq rl (aligned_paddr_of (by unfold MemW; decide) hpal)
          (sailFill s v (AccessType.Read Data))
        obtain ⟨r', hr', he⟩ := hpa pa hxs
        cases r' with
        | Ok x => vmem_simp [h.rX_bits, hv, htr, hag, hal, hres, hr', excToSail, excOfSail, bits_of_physaddr]
        | Err e =>
          have := he e rfl
          subst this
          vmem_simp [h.rX_bits, hv, htr, hag, hal, hres, hr', excToSail, excOfSail]
      · have he := herr e (by simp only [sailXlat, htr])
        vmem_simp [h.rX_bits, hv, htr, hag, hal, he]
    · first
        | (exfalso; apply hal; apply BitVec.eq_of_toNat_eq; simp [Nat.mod_one]; done)
        | vmem_simp [h.rX_bits, hv, hal]))

theorem Rel.prim_vreadRes (h : Rel a s) (rs : BitVec 5) (w : Nat) (aq rl : Bool) (hw : MemW w)
    (hx : XlatNT s (sailRdReg s rs) w) :
    LeanRV64IMAC.Functions.vmem_read (regidx.Regidx rs) 0#64 w (AccessType.Read Data) aq (aq && rl) true s =
      vreadResS s (sailRdReg s rs) w := by
  rw [h.sailRdReg_eq] at hx ⊢
  generalize hv : RV64_Arch_Model.rX_bits a rs = v at hx ⊢
  rcases hw with rfl | rfl | rfl | rfl
  · vrr_case 1
  · vrr_case 2
  · vrr_case 4
  · vrr_case 8

set_option hygiene false in
/-- SC's store of `$n` bytes: the alignment test; the translation (its fault, or its fill); the reservation checked
against the translated address on the fill (which keeps the reservation registers), the valid bit restored; then the
write with SC's flags (aligned: the translation keeps the page offset), or none. -/
macro "vwr_case" n:num : tactic => `(tactic| (
    by_cases hal : v % BitVec.ofNat 64 $n = 0#64
    · obtain ⟨⟨⟨r, t, htr⟩, hagain, herr, hoff⟩, hpa⟩ := hx
      have hfill : sailFill s v (AccessType.Write Data) = s.setReg .tlb t := by simp only [sailFill, stateOf, htr]
      rw [← hfill] at htr
      have hag := hagain r htr
      have hrv : (PreSail.readReg Register.lift_reservation_valid : SailM Bool) (sailFill s v (AccessType.Write Data)) =
          .ok a.res_valid (sailFill s v (AccessType.Write Data)) := by
        rw [hfill]; exact readReg_of_get (by rw [setReg_get_ne _ _ (by decide)]; exact h.o .lift_reservation_valid _ rfl)
      have hra : (PreSail.readReg Register.lift_reservation : SailM (BitVec 64)) (sailFill s v (AccessType.Write Data)) =
          .ok a.res_addr (sailFill s v (AccessType.Write Data)) := by
        rw [hfill]; exact readReg_of_get (by rw [setReg_get_ne _ _ (by decide)]; exact h.o .lift_reservation _ rfl)
      have hself : ∀ b, a.res_valid = b →
          (sailFill s v (AccessType.Write Data)).setReg .lift_reservation_valid b = sailFill s v (AccessType.Write Data) := by
        intro b hb; subst hb; rw [hfill]
        exact St.setReg_self _ _ _ (by rw [setReg_get_ne _ _ (by decide)]; exact h.o .lift_reservation_valid _ rfl)
      rcases r with ⟨⟨pa⟩, _⟩ | ⟨e, _⟩
      · have hxs : sailXlat s v (AccessType.Write Data) = .Ok pa := by simp only [sailXlat, htr]
        have hpal := aligned_of_offset (w := $n) (by unfold MemW; decide) hal (hoff pa hxs)
        have halp := aligned_paddr_of (w := $n) (by unfold MemW; decide) hpal
        obtain ⟨r', s', hr', hr''⟩ := hpa pa hxs data
        have hcon := mem_write_value_con pa $n data aq rl halp (sailFill s v (AccessType.Write Data))
        have hea : ∀ aq rl : Bool, mem_write_ea (.Physaddr pa) $n (aq && rl) rl true (sailFill s v (AccessType.Write Data)) =
            .ok (Sail.Result.Ok ()) (sailFill s v (AccessType.Write Data)) := by
          intro aq rl
          cases aq <;> cases rl <;> sail_simp64 [mem_write_ea, halp, write_kind_of_flags, write_ram_ea]
        cases aq <;> cases rl <;> simp only [Bool.and_true, Bool.and_false, Bool.true_and, Bool.false_and] at hcon <;>
        cases hrv' : a.res_valid <;> by_cases hrav : a.res_addr = pa <;> rcases hr'' with rfl | rfl <;>
        vmem_simp [h.rX_bits, hv, htr, hag, hal, halp, hcon, hea, hr', hrv, hra, hrv', hrav, hself _ hrv',
          St.setReg_setReg, h.readReg .lift_reservation_valid _ rfl, h.readReg .lift_reservation _ rfl,
          readReg_of_get (setReg_get_same _ _ _), extractLsb_self1, extractLsb_self2, extractLsb_self4,
          extractLsb_self8, excToSail, excOfSail, bits_of_physaddr]
      · have he := herr e (by simp only [sailXlat, htr])
        vmem_simp [h.rX_bits, hv, htr, hal, he]
    · first
        | (exfalso; apply hal; apply BitVec.eq_of_toNat_eq; simp [Nat.mod_one]; done)
        | vmem_simp [h.rX_bits, hv, hal]))

theorem Rel.prim_vwriteRes (h : Rel a s) (rs : BitVec 5) (w : Nat) (data : BitVec (8 * w)) (aq rl : Bool)
    (hw : MemW w) (hx : XlatWNT s (sailRdReg s rs) w) :
    LeanRV64IMAC.Functions.vmem_write (regidx.Regidx rs) 0#64 w data (AccessType.Write Data) (aq && rl) rl true s =
      vwriteResS s (sailRdReg s rs) w data := by
  rw [h.sailRdReg_eq] at hx ⊢
  generalize hv : RV64_Arch_Model.rX_bits a rs = v at hx ⊢
  rcases hw with rfl | rfl | rfl | rfl
  · vwr_case 1
  · vwr_case 2
  · vwr_case 4
  · vwr_case 8

/-! ## The AMO's accesses -/

theorem RamOK.inRAM {s : St} {v : BitVec 64} {w : Nat} (hr : RamOK s v w) : ∀ k, k < w → inRAM (v.toNat + k) := by
  intro k hk
  obtain ⟨h1, h2, -⟩ := hr
  simp only [LIFTRV64Sail.Sail_Bridge.inRAM, RV64_Arch_Model.plat_ram_base, RV64_Arch_Model.plat_ram_size]
  omega

theorem RamOK.aligned {s : St} {v : BitVec 64} {w : Nat} (hw : MemW w) (hr : RamOK s v w) :
    v % BitVec.ofNat 64 w = 0#64 := by
  obtain ⟨-, -, h3, -⟩ := hr
  have hw' : w < 2 ^ 64 := by rcases hw with rfl | rfl | rfl | rfl <;> decide
  have := LIFT.ISem.toNat_mod_beq_zero v w hw'
  simp only [h3, beq_self_eq_true] at this
  exact (beq_iff_eq.mp this.symm)

theorem Rel.ramOK_mmio (h : Rel a s) {v : BitVec 64} {w : Nat} (hr : RamOK s v w) :
    RV64_Arch_Model.within_mmio_readable a v w = false ∧ RV64_Arch_Model.within_mmio_writable a v w = false := by
  obtain ⟨-, -, -, h4, h5⟩ := hr
  rw [h.within_mmio_readable] at h4
  rw [h.within_mmio_writable] at h5
  simp only [EStateM.Result.ok.injEq, and_true] at h4 h5
  exact ⟨h4, h5⟩

theorem RamOK.aligned_paddr {s : St} {v : BitVec 64} {w : Nat} (hr : RamOK s v w) :
    is_aligned_paddr (.Physaddr v) w = true := by
  obtain ⟨-, -, h3, -⟩ := hr
  simp [is_aligned_paddr, Sail.BitVec.toNatInt, tmod_nat, h3]

/-- `sailIface64`'s write at `xlatRWCsr`: the AMO's translation's fill. -/
theorem wrCsr_xlatRW (s : St) (va : BitVec 64) :
    sailIface64.wrCsr s xlatRWCsr va = sailFill s va (AccessType.ReadWrite (Data, Data)) := by
  show sailWrCsr s xlatRWCsr va = _
  simp only [sailWrCsr, resValidCsr, resAddrCsr, xlatRCsr, xlatRWCsr, BitVec.reduceBEq, Bool.false_eq_true,
    ite_false, ite_true]

theorem Rel.prim_amoAddr (h : Rel a s) (rs : BitVec 5) (w : Nat) :
    ext_data_get_addr (regidx.Regidx rs) 0#64 (AccessType.ReadWrite (Data, Data)) w s =
      .ok (Ext_DataAddr_Check.Ext_DataAddr_OK (.Virtaddr (sailRdReg s rs))) s := by
  rw [h.sailRdReg_eq]
  sail_simp64 [ext_data_get_addr, h.rX_bits]

theorem Rel.prim_rXrw (h : Rel a s) (r : BitVec 5) (va : BitVec 64) (hx : AmoXlat s va) :
    LeanRV64IMAC.Functions.rX_bits (regidx.Regidx r) (sailIface64.wrCsr s xlatRWCsr va) =
      .ok (sailRdReg s r) (sailIface64.wrCsr s xlatRWCsr va) := by
  obtain ⟨⟨rr, t, htr⟩, -⟩ := hx
  have hfill : sailFill s va (AccessType.ReadWrite (Data, Data)) = s.setReg .tlb t := by
    simp only [sailFill, stateOf, htr]
  rw [wrCsr_xlatRW, hfill, h.sailRdReg_eq, (h.setTlb t).rX_bits]
  rfl

theorem amo_pa {s : St} {va pa : BitVec 64}
    (hpa : translateAddr (.Virtaddr va) (AccessType.ReadWrite (Data, Data)) s =
      .ok (.Ok (.Physaddr pa, ())) (sailFill s va (AccessType.ReadWrite (Data, Data)))) : amoPA s va = pa := by
  simp only [amoPA, sailXlat, hpa]

theorem prim_amoTrans (va : BitVec 64) (hx : AmoXlat s va) :
    translateAddr (.Virtaddr va) (AccessType.ReadWrite (Data, Data)) s =
      .ok (Sail.Result.Ok (.Physaddr (amoPA s va), ())) (sailIface64.wrCsr s xlatRWCsr va) := by
  obtain ⟨-, pa, hpa, -, -⟩ := hx
  rw [wrCsr_xlatRW, amo_pa hpa]
  exact hpa

theorem prim_amoEa (va : BitVec 64) (w : Nat) (aq rl : Bool) (_ : AmoXlat s va)
    (hr : RamOK (sailFill s va (AccessType.ReadWrite (Data, Data))) (amoPA s va) w) :
    mem_write_ea (.Physaddr (amoPA s va)) w (aq && rl) rl true (sailIface64.wrCsr s xlatRWCsr va) =
      .ok (Sail.Result.Ok ()) (sailIface64.wrCsr s xlatRWCsr va) := by
  have hal := hr.aligned_paddr
  cases aq <;> cases rl <;> sail_simp64 [mem_write_ea, hal, write_kind_of_flags, write_ram_ea]

theorem Rel.prim_amoRead (h : Rel a s) (va : BitVec 64) (w : Nat) (aq rl : Bool) (hw : MemW w) (hx : AmoXlat s va)
    (hr : RamOK (sailFill s va (AccessType.ReadWrite (Data, Data))) (amoPA s va) w) :
    LeanRV64IMAC.Functions.mem_read (AccessType.ReadWrite (Data, Data)) (.Physaddr (amoPA s va)) w aq (aq && rl) true
        (sailIface64.wrCsr s xlatRWCsr va) = amoReadS (sailIface64.wrCsr s xlatRWCsr va) va w := by
  obtain ⟨⟨rr, t, htr⟩, pa, hpa, hrd, -⟩ := hx
  have hfill : sailFill s va (AccessType.ReadWrite (Data, Data)) = s.setReg .tlb t := by
    simp only [sailFill, stateOf, htr]
  have hap := amo_pa hpa
  rw [hap] at hr
  rw [wrCsr_xlatRW, hap]
  have h' : Rel { a with tlb := tlbOfSail t } (sailFill s va (AccessType.ReadWrite (Data, Data))) := by
    rw [hfill]; exact h.setTlb t
  have hal := aligned_paddr_of hw (hr.aligned hw)
  have hb := hr.inRAM
  have hm := (h'.ramOK_mmio hr).1
  have hph := phys_of_ram pa w (by rcases hw with rfl | rfl | rfl | rfl <;> decide) hb
  rw [mem_read_res _ _ _ aq rl hal, h'.mem_read _ pa w hm hph hb]
  simp only [amoReadS, sailIface64, sailRdMem, sailXlat, hrd, h'.mem_read _ pa w hm hph hb]

theorem Rel.prim_amoWrite (h : Rel a s) (va : BitVec 64) (w : Nat) (data : BitVec (8 * w)) (aq rl : Bool)
    (hw : MemW w) (hx : AmoXlat s va)
    (hr : RamOK (sailFill s va (AccessType.ReadWrite (Data, Data))) (amoPA s va) w) :
    LeanRV64IMAC.Functions.mem_write_value (.Physaddr (amoPA s va)) w data (aq && rl) rl true
        (sailIface64.wrCsr s xlatRWCsr va) = amoWriteS (sailIface64.wrCsr s xlatRWCsr va) va w data := by
  obtain ⟨⟨rr, t, htr⟩, pa, hpa, -, hwr⟩ := hx
  have hfill : sailFill s va (AccessType.ReadWrite (Data, Data)) = s.setReg .tlb t := by
    simp only [sailFill, stateOf, htr]
  have hap := amo_pa hpa
  rw [hap] at hr
  rw [wrCsr_xlatRW, hap]
  have h' : Rel { a with tlb := tlbOfSail t } (sailFill s va (AccessType.ReadWrite (Data, Data))) := by
    rw [hfill]; exact h.setTlb t
  have hal := aligned_paddr_of hw (hr.aligned hw)
  have hm := (h'.ramOK_mmio hr).2
  have hph := phys_of_ram pa w (by rcases hw with rfl | rfl | rfl | rfl <;> decide) hr.inRAM
  have hw0 : (w == 0) = false := by rcases hw with rfl | rfl | rfl | rfl <;> rfl
  rw [mem_write_value_con _ _ _ aq rl hal, h'.mem_write_value pa w data hm hph]
  simp only [amoWriteS, sailIface64, sailWrMem, hwr, hw0, Bool.false_eq_true, ite_false,
    h'.mem_write_value pa w data hm hph]

/-! ## `SailPrim` from `Rel` -/

/-- **`SailPrim` holds of every Sail state that holds an `RV64_Arch_Model` machine**, in every privilege and translation
mode: each per-instruction theorem (`sail_read64.<NAME>`) holds for every such state, under its side condition
`ReadSide` alone. -/
theorem SailPrim.of_rel (h : Rel a s) : SailPrim s where
  rX := h.prim_rX
  readPC := h.prim_readPC
  archPc := h.prim_archPc
  nextPc := h.prim_nextPc
  priv := h.prim_priv
  mstatus := h.prim_mstatus
  cES := h.prim_cES
  cEU := h.prim_cEU
  elp := h.update_elp_state
  fiom := h.prim_fiom
  jump := h.prim_jump
  vread := fun rs off w hw hx => h.prim_vread rs off w hw hx
  vwrite := fun rs off w data hw hx => h.prim_vwrite rs off w hw data hx
  vreadRes := fun rs w aq rl hw hx => h.prim_vreadRes rs w aq rl hw hx
  vwriteRes := fun rs w data aq rl hw hx => h.prim_vwriteRes rs w data aq rl hw hx
  amoAddr := h.prim_amoAddr
  rXrw := fun r va hx => h.prim_rXrw r va hx
  amoTrans := fun va hx => prim_amoTrans va hx
  amoEa := fun va w aq rl hx hr => prim_amoEa va w aq rl hx hr
  amoRead := fun va w aq rl hw hx hr => h.prim_amoRead va w aq rl hw hx hr
  amoWrite := fun va w data aq rl hw hx hr => h.prim_amoWrite va w data aq rl hw hx hr
  check := h.prim_check
  rdCsr := h.prim_rdCsr
  wrCsr := h.prim_wrCsr
  mret := h.prim_mret
  sret := h.prim_sret
  flush := h.prim_flush

end LIFTRV64Sail.Sail_Bridge
