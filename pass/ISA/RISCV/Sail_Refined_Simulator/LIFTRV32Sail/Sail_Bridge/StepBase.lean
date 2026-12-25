/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the parts of a step around `execute`

Sail's `try_step` reads the counters' inhibit bits (`should_inc_minstret`), checks for a pending
interrupt (`dispatchInterrupt`), fetches (`fetch`), decodes and executes; the driver ticks the
clock every two steps (`tick_clock`). Each of these, under `Rel`, is `RV32_Arch_Model`'s:
- `Rel.should_inc_minstret`, `Rel.should_inc_mcycle`;
- `Rel.dispatchInterrupt` (with `findPendingInterrupt_eq`);
- `Rel.fetch`: a 32-bit instruction fetched from RAM, outside the devices (`FetchOK`);
- `Rel.tick_clock`.
-/
import LIFTRV32Sail.Sail_Bridge.Exec

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

theorem Rel.should_inc_minstret (h : Rel a s) :
    LeanRV32IMC.Functions.should_inc_minstret (privToSail a.priv) s =
      EStateM.Result.ok (RV32_Arch_Model.should_inc_minstret a a.priv) s := by
  cases hp : a.priv <;>
  sail_simp [LeanRV32IMC.Functions.should_inc_minstret, h.readReg .mcountinhibit _ rfl, h.readReg .minstretcfg _ rfl,
    RV32_Arch_Model.should_inc_minstret, counter_priv_filter_bit, RV32_Arch_Model.counter_priv_filter_bit, privToSail, _get_Counterin_IR,
    RV32_Arch_Model._get_Counterin_IR, _get_CountSmcntrpmf_MINH, _get_CountSmcntrpmf_SINH, _get_CountSmcntrpmf_UINH,
    Sail.BitVec.extractLsb]

theorem Rel.should_inc_mcycle (h : Rel a s) :
    LeanRV32IMC.Functions.should_inc_mcycle (privToSail a.priv) s =
      EStateM.Result.ok (RV32_Arch_Model.should_inc_mcycle a a.priv) s := by
  cases hp : a.priv <;>
  sail_simp [LeanRV32IMC.Functions.should_inc_mcycle, h.readReg .mcountinhibit _ rfl, h.readReg .mcyclecfg _ rfl,
    RV32_Arch_Model.should_inc_mcycle, counter_priv_filter_bit, RV32_Arch_Model.counter_priv_filter_bit, privToSail, _get_Counterin_CY,
    RV32_Arch_Model._get_Counterin_CY, _get_CountSmcntrpmf_MINH, _get_CountSmcntrpmf_SINH, _get_CountSmcntrpmf_UINH,
    Sail.BitVec.extractLsb]

/-- Sail's interrupt type of `RV32_Arch_Model`'s. -/
def intrToSail : RV32_Arch_Model.InterruptType → InterruptType
  | .I_S_Software => .I_S_Software
  | .I_M_Software => .I_M_Software
  | .I_S_Timer => .I_S_Timer
  | .I_M_Timer => .I_M_Timer
  | .I_S_External => .I_S_External
  | .I_M_External => .I_M_External

theorem findPendingInterrupt_eq (ip : BitVec 32) :
    findPendingInterrupt ip = (RV32_Arch_Model.findPendingInterrupt ip).map intrToSail := by
  have e1 : (_get_Minterrupts_MEI (Mk_Minterrupts ip) == 1#1) = (RV32_Arch_Model._get_Minterrupts_MEI ip == 1#1) := rfl
  have e2 : (_get_Minterrupts_MSI (Mk_Minterrupts ip) == 1#1) = (RV32_Arch_Model._get_Minterrupts_MSI ip == 1#1) := rfl
  have e3 : (_get_Minterrupts_MTI (Mk_Minterrupts ip) == 1#1) = (RV32_Arch_Model._get_Minterrupts_MTI ip == 1#1) := rfl
  have e4 : (_get_Minterrupts_SEI (Mk_Minterrupts ip) == 1#1) = (RV32_Arch_Model._get_Minterrupts_SEI ip == 1#1) := rfl
  have e5 : (_get_Minterrupts_SSI (Mk_Minterrupts ip) == 1#1) = (RV32_Arch_Model._get_Minterrupts_SSI ip == 1#1) := rfl
  have e6 : (_get_Minterrupts_STI (Mk_Minterrupts ip) == 1#1) = (RV32_Arch_Model._get_Minterrupts_STI ip == 1#1) := rfl
  rw [findPendingInterrupt, RV32_Arch_Model.findPendingInterrupt]
  try simp only []
  rw [e1, e2, e3, e4, e5, e6]
  cases (RV32_Arch_Model._get_Minterrupts_MEI ip == 1#1) <;> cases (RV32_Arch_Model._get_Minterrupts_MSI ip == 1#1) <;>
    cases (RV32_Arch_Model._get_Minterrupts_MTI ip == 1#1) <;> cases (RV32_Arch_Model._get_Minterrupts_SEI ip == 1#1) <;>
    cases (RV32_Arch_Model._get_Minterrupts_SSI ip == 1#1) <;> cases (RV32_Arch_Model._get_Minterrupts_STI ip == 1#1) <;> rfl

theorem Rel.dispatchInterrupt (h : Rel a s) :
    LeanRV32IMC.Functions.dispatchInterrupt (privToSail a.priv) s =
      EStateM.Result.ok ((RV32_Arch_Model.dispatchInterrupt a a.priv).map (fun p => (intrToSail p.1, privToSail p.2))) s := by
  have hS := h.cE_S
  by_cases h1 : a.csr.mip &&& (a.csr.mie &&& 4294967295#32) = 0#32 <;>
  by_cases h2 : a.csr.mstatus.extractLsb 3 3 = 1#1 <;>
  cases hp : a.priv
  case supervisor => exact absurd hp h.inv.priv
  case supervisor => exact absurd hp h.inv.priv
  case supervisor => exact absurd hp h.inv.priv
  case supervisor => exact absurd hp h.inv.priv
  all_goals
    sail_simp [LeanRV32IMC.Functions.dispatchInterrupt, getPendingSet, hS, h.readReg .mideleg _ rfl,
      h.readReg .mip _ rfl, h.readReg .mie _ rfl, h.readReg .mstatus _ rfl, privToSail, zeros,
      RV32_Arch_Model.dispatchInterrupt, RV32_Arch_Model.getPendingSet, _get_Mstatus_MIE, RV32_Arch_Model._get_Mstatus_MIE, Sail.BitVec.extractLsb,
      findPendingInterrupt_eq, h1, h2]
  all_goals (cases RV32_Arch_Model.findPendingInterrupt _ <;> rfl)


/-- The 32-bit word at the pc: the half-word at pc + 2, then the one at pc. -/
def fetchWord (a : RV32_Arch_Model.Machine) : BitVec 32 :=
  RV32_Arch_Model.readBytes a.mem 2 (a.pc + 2#32).toNat ++ RV32_Arch_Model.readBytes a.mem 2 a.pc.toNat

/-- A fetch of a 32-bit instruction from RAM: the pc is not misaligned for this `misa` (bit 1 only
with C on), the four bytes are in RAM and not a device's, and the low half-word is not a
compressed instruction. -/
structure FetchOK (a : RV32_Arch_Model.Machine) : Prop where
  align : (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) = false
  ram : ∀ k, k < 4 → inRAM a.plat (a.pc.toNat + k)
  mmio_lo : RV32_Arch_Model.within_mmio_readable a (a.pc.zeroExtend 34) 2 = false
  mmio_hi : RV32_Arch_Model.within_mmio_readable a ((a.pc + 2#32).zeroExtend 34) 2 = false
  word : RV32_Arch_Model.isRVC (RV32_Arch_Model.readBytes a.mem 2 a.pc.toNat) = false

theorem FetchOK.pc2 (hf : FetchOK a) : (a.pc + 2#32).toNat = a.pc.toNat + 2 := by
  have := (hf.ram 3 (by omega)).lt
  rw [BitVec.toNat_add]; simp; omega

theorem arch_fetch (hf : FetchOK a) (h0 : a.pc[0] = false) : RV32_Arch_Model.fetch a = .F_Base (fetchWord a) := by
  have hz0 : (a.pc.zeroExtend 34).toNat = a.pc.toNat := by simp; omega
  have hz2 : ((a.pc + 2#32).zeroExtend 34).toNat = (a.pc + 2#32).toNat := by simp; omega
  have hp0 := phys_of_ram (a.pc.zeroExtend 34) 2 (by omega) (fun k hk => by rw [hz0]; exact hf.ram k (by omega))
  have hp2 := phys_of_ram ((a.pc + 2#32).zeroExtend 34) 2 (by omega)
    (fun k hk => by rw [hz2, hf.pc2]; have := hf.ram (k + 2) (by omega); rwa [show a.pc.toNat + (k + 2) = a.pc.toNat + 2 + k by omega] at this)
  have hc : (RV32_Arch_Model.access a.pc 0 != 0#1 || (RV32_Arch_Model.access a.pc 1 != 0#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca)) = false := by
    rw [hf.align, Bool.or_false]; simp [RV32_Arch_Model.access, h0]
  unfold RV32_Arch_Model.fetch
  rw [hc]
  simp only [arch_translateAddr, RV32_Arch_Model.mem_read, RV32_Arch_Model.checked_mem_read, hf.mmio_lo, hf.mmio_hi, hp0, hp2,
    RV32_Arch_Model.phys_mem_read, RV32_Arch_Model.read_ram, hz0, hz2, fetchWord, Bool.false_eq_true, ite_false, ite_true]
  rw [hf.word]; rfl

theorem Rel.fetch (h : Rel a s) (hf : FetchOK a) :
    LeanRV32IMC.Functions.fetch () s = EStateM.Result.ok (FetchResult.F_Base (fetchWord a)) s := by
  have h0 := h.inv.pc0
  have hz0 : (a.pc.zeroExtend 34).toNat = a.pc.toNat := by simp; omega
  have hz2 : ((a.pc + 2#32).zeroExtend 34).toNat = (a.pc + 2#32).toNat := by simp; omega
  have hp0 := phys_of_ram (a.pc.zeroExtend 34) 2 (by omega) (fun k hk => by rw [hz0]; exact hf.ram k (by omega))
  have hp2 := phys_of_ram ((a.pc + 2#32).zeroExtend 34) 2 (by omega)
    (fun k hk => by rw [hz2, hf.pc2]; have := hf.ram (k + 2) (by omega); rwa [show a.pc.toNat + (k + 2) = a.pc.toNat + 2 + k by omega] at this)
  have hr0 := h.mem_read (AccessType.InstructionFetch ()) (a.pc.zeroExtend 34) 2 hf.mmio_lo hp0
    (fun k hk => by rw [hz0]; exact hf.ram k (by omega))
  have hr2 := h.mem_read (AccessType.InstructionFetch ()) ((a.pc + 2#32).zeroExtend 34) 2 hf.mmio_hi hp2
    (fun k hk => by rw [hz2, hf.pc2]; have := hf.ram (k + 2) (by omega); rwa [show a.pc.toNat + (k + 2) = a.pc.toNat + 2 + k by omega] at this)
  rw [hz0] at hr0
  have hal := hf.align
  have hw := hf.word
  have hz := h.cE_Zca
  have h0' : a.pc[0] = false := by simpa using h0
  have hw' : Sail.BitVec.extractLsb (RV32_Arch_Model.readBytes a.mem 2 a.pc.toNat) 1 0 = 3#2 := by
    simp only [RV32_Arch_Model.isRVC, Bool.not_eq_false', beq_iff_eq] at hw; exact hw
  have hal' : (¬BitVec.ofBool a.pc[1] = 0#1 ∧ RV32_Arch_Model.currentlyEnabled a .Ext_Zca = false) = False := by
    simp only [RV32_Arch_Model.access, bne_iff_ne, ne_eq, Bool.and_eq_false_iff, Bool.not_eq_eq_eq_not, Bool.not_true] at hal
    simp only [eq_iff_iff, iff_false, not_and]
    intro h1; rcases hal with h2 | h2
    · simp at h2; exact absurd h2 h1
    · simpa using h2
  simp only [RV32_Arch_Model.isRVC] at hw
  sail_simp [LeanRV32IMC.Functions.fetch, get_config_rvfi, ext_fetch_check_pc, h.readReg .PC _ rfl, hz,
    h.translateAddr, hr0, hr2, isRVC, hw, Sail.BitVec.addInt, fetchWord, h0', hal', hw']
  have : (a.pc.toNat + 2) % 4294967296 % 17179869184 = (a.pc.toNat + 2) % 4294967296 := Nat.mod_eq_of_lt (by omega)
  rw [this]

theorem zopz0zIzJ_u_eq {n : Nat} (x y : BitVec n) : zopz0zIzJ_u x y = decide (x.toNat ≤ y.toNat) := by
  simp [zopz0zIzJ_u, Sail.BitVec.toNatInt]

theorem updateSubrange_eq {w : Nat} (x : BitVec w) (hi lo : Nat) (y : BitVec (hi - lo + 1)) :
    Sail.BitVec.updateSubrange x hi lo y = RV32_Arch_Model.updateSubrange x hi lo y := by
  simp [Sail.BitVec.updateSubrange, Sail.BitVec.updateSubrange', RV32_Arch_Model.updateSubrange, BitVec.and_comm]

/-- The `mip` `clint_dispatch` writes. -/
def clintMip (a : RV32_Arch_Model.Machine) : BitVec 32 :=
  RV32_Arch_Model.updateSubrange a.csr.mip 7 7 (RV32_Arch_Model.bool_to_bits (decide (a.csr.mtimecmp.toNat ≤ a.csr.mtime.toNat)))

theorem Rel.clint_dispatch (h : Rel a s) :
    LeanRV32IMC.Functions.clint_dispatch () s = EStateM.Result.ok () (s.setReg .mip (clintMip a)) := by
  have h' := h.setMip (clintMip a)
  simp only [clintMip] at h' ⊢
  sail_simp [LeanRV32IMC.Functions.clint_dispatch, h.readReg .mip _ rfl, h.readReg .mtimecmp _ rfl,
    h.readReg .mtime _ rfl, h'.readReg .menvcfg _ rfl, h'.cE_Sstc, zopz0zIzJ_u_eq, updateSubrange_eq,
    get_config_print_platform, RV32_Arch_Model.clint_dispatch, RV32_Arch_Model.Machine.setCsr]

theorem Rel.tick_clock (h : Rel a s) :
    ∃ s', LeanRV32IMC.Functions.tick_clock () s = EStateM.Result.ok () s' ∧ Rel (RV32_Arch_Model.tick_clock a) s' ∧ Frame s s' := by
  have hm := h.should_inc_mcycle
  have hp := h.readReg .cur_privilege _ rfl
  cases hc : RV32_Arch_Model.should_inc_mcycle a a.priv
  · -- no mcycle increment
    have h2 := h.setMtime (a.csr.mtime + 1#64)
    refine ⟨(s.setReg .mtime (a.csr.mtime + 1#64)).setReg .mip
      (clintMip (a.setCsr { a.csr with mtime := a.csr.mtime + 1#64 })), ?_, ?_, (Frame.setModeled s .mtime _ (by simp)).trans (Frame.setModeled _ .mip _ (by simp))⟩
    · rw [hc] at hm
      sail_simp [LeanRV32IMC.Functions.tick_clock, hp, hm, h.readReg .mtime _ rfl, Sail.BitVec.addInt,
        h2.clint_dispatch]
    · have := h2.setMip (clintMip (a.setCsr { a.csr with mtime := a.csr.mtime + 1#64 }))
      simp only [RV32_Arch_Model.tick_clock, hc]
      exact this
  · have h1 := h.setMcycle (a.csr.mcycle + 1#64)
    have h2 := h1.setMtime (a.csr.mtime + 1#64)
    refine ⟨((s.setReg .mcycle (a.csr.mcycle + 1#64)).setReg .mtime (a.csr.mtime + 1#64)).setReg .mip
      (clintMip ((a.setCsr { a.csr with mcycle := a.csr.mcycle + 1#64 }).setCsr
        { (a.setCsr { a.csr with mcycle := a.csr.mcycle + 1#64 }).csr with mtime := a.csr.mtime + 1#64 })),
      ?_, ?_, ((Frame.setModeled s .mcycle _ (by simp)).trans (Frame.setModeled _ .mtime _ (by simp))).trans
      (Frame.setModeled _ .mip _ (by simp))⟩
    · rw [hc] at hm
      sail_simp [LeanRV32IMC.Functions.tick_clock, hp, hm, h.readReg .mcycle _ rfl, h1.readReg .mtime a.csr.mtime rfl,
        Sail.BitVec.addInt, h2.clint_dispatch]
    · have := h2.setMip (clintMip ((a.setCsr { a.csr with mcycle := a.csr.mcycle + 1#64 }).setCsr
        { (a.setCsr { a.csr with mcycle := a.csr.mcycle + 1#64 }).csr with mtime := a.csr.mtime + 1#64 }))
      simp only [RV32_Arch_Model.tick_clock, hc]
      exact this

end LIFTRV32Sail.Sail_Bridge
