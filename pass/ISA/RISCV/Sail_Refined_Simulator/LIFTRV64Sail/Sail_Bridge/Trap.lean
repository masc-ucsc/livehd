/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: Sail's trap entry under `Rel`, with delegation to Supervisor mode

Route 1's RV32 bridge (`LIFTRV32Sail/Sail_Bridge/Trap.lean`, its trap path) at RV64, with S and U. The RV64 `RV64_Arch_Model`'s
trap functions (`RV64_Arch_Model/Trap.lean`) mirror Sail's (`SysControl.lean`, `SysExceptions.lean` of `LeanRV64IMAC`). Under
`Rel`:
- `exception_delegatee`: Supervisor when the cause's `medeleg` bit is set and S is enabled, never below the current
  privilege, as `RV64_Arch_Model`'s (`Rel.exception_delegatee`);
- `trap_handler` to Machine writes `mcause`, `mstatus` (MPIE := MIE, MIE := 0, MPP := the privilege), `mtval`, `mepc`
  and the privilege, and returns `mtvec`'s vector (`Rel.trap_handler_M`); to Supervisor (from User or Supervisor, S
  enabled: Sail asserts both) it writes `scause`, `mstatus` (SPIE := SIE, SIE := 0, SPP := the privilege), `stval`,
  `sepc` and the privilege, and returns `stvec`'s vector (`Rel.trap_handler_S`); the callbacks (`track_trap`) look the
  register names up and change nothing;
- `exception_handler` on a trap (`Rel.exception_handler_trap`), `handle_exception` (`Rel.handle_exception`) and
  `handle_interrupt` (`Rel.handle_interrupt_M`, `Rel.handle_interrupt_S`): Sail's state is related to
  `RV64_Arch_Model`'s machine after the trap, and `nextPC` is the trap vector.

On a reserved trap-vector mode `RV64_Arch_Model` jumps to 0, Sail stops with an internal error; `Rel` excludes it
(`Inv.mtvec`, `Inv.stvec`). After a trap `Inv` holds (MPP a nominal privilege, SXL and UXL untouched), and the trap
vector is even (`prepare_trap_vector_even`).

Sail's monad is stepped by rewriting (`csr_rw`, `Csr.lean`); its reads after its own writes go through the
register map (`readReg_eq`, `setReg_get_same`, `setReg_get_ne`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Csr

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

variable {a : RV64_Arch_Model.Machine} {s : St}

/-! ## The trap vector -/

/-- Sail's `tvec_addr` is `RV64_Arch_Model`'s, for every `mtvec` and cause. -/
theorem tvec_addr_eq (m c : BitVec 64) : LeanRV64IMAC.Functions.tvec_addr m c = RV64_Arch_Model.tvec_addr m c := by
  unfold LeanRV64IMAC.Functions.tvec_addr RV64_Arch_Model.tvec_addr
  simp only [_get_Mtvec_Base, _get_Mtvec_Mode, RV64_Arch_Model._get_Mtvec_Base, RV64_Arch_Model._get_Mtvec_Mode,
    _get_Mcause_IsInterrupt, RV64_Arch_Model._get_Mcause_IsInterrupt, _get_Mcause_Cause, RV64_Arch_Model._get_Mcause_Cause,
    Sail.BitVec.extractLsb, Sail.shiftl, zero_extend, Sail.BitVec.zeroExtend]
  rcases bv2_cases (m.extractLsb 1 0) with hb | hb | hb | hb <;> rw [hb] <;> rfl

/-- Under the invariants the trap vector exists: `mtvec`'s mode is direct or vectored, never reserved (where Sail
stops with an internal error and `RV64_Arch_Model` jumps to 0). -/
theorem tvec_addr_ne_none {t : BitVec 64}
    (hm : RV64_Arch_Model._get_Mtvec_Mode t = 0b00#2 ∨ RV64_Arch_Model._get_Mtvec_Mode t = 0b01#2) (c : BitVec 64) :
    RV64_Arch_Model.tvec_addr t c ≠ none := by
  unfold RV64_Arch_Model.tvec_addr
  rcases hm with hm | hm
  · have hd : RV64_Arch_Model.trapVectorMode_of_bits (RV64_Arch_Model._get_Mtvec_Mode t) = .TV_Direct := by rw [hm]; rfl
    simp only [hd]; simp
  · have hv : RV64_Arch_Model.trapVectorMode_of_bits (RV64_Arch_Model._get_Mtvec_Mode t) = .TV_Vector := by rw [hm]; rfl
    simp only [hv]; split <;> simp

/-- Bit 0 of a sum of two even doublewords is 0. -/
theorem add_bit0_64 (x y : BitVec 64) (hx : x.getLsbD 0 = false) (hy : y.getLsbD 0 = false) :
    (x + y).getLsbD 0 = false := by
  have hx' : x.toNat % 2 = 0 := by
    rw [BitVec.getLsbD] at hx; simp [Nat.testBit] at hx; omega
  have hy' : y.toNat % 2 = 0 := by
    rw [BitVec.getLsbD] at hy; simp [Nat.testBit] at hy; omega
  rw [BitVec.getLsbD]; simp [Nat.testBit, BitVec.toNat_add]; omega

/-- A trap vector is even: its low two bits are 0 (direct: the base; vectored: the base plus 4 times the cause), and
`RV64_Arch_Model`'s 0 for a reserved mode too. -/
theorem tvec_even (tv c : BitVec 64) :
    (match RV64_Arch_Model.tvec_addr tv c with | some epc => epc | none => 0#64).getLsbD 0 = false := by
  unfold RV64_Arch_Model.tvec_addr
  have hb : (RV64_Arch_Model._get_Mtvec_Base tv ++ 0b00#2 : BitVec 64).getLsbD 0 = false := by
    rw [BitVec.getLsbD_append]; simp
  split
  · next epc he =>
    split at he
    · cases he; exact hb
    · split at he
      · cases he
        exact add_bit0_64 _ _ hb (by simp [BitVec.getLsbD_shiftLeft])
      · cases he; exact hb
    · cases he
  · rfl

/-- The trap vector is even, for `mtvec` and `stvec`. -/
theorem prepare_trap_vector_even (m : RV64_Arch_Model.Machine) (p : LIFTRV.Priv) (c : BitVec 64) :
    (RV64_Arch_Model.prepare_trap_vector m p c).getLsbD 0 = false := by
  unfold RV64_Arch_Model.prepare_trap_vector
  cases p
  · exact tvec_even 0#64 c
  · exact tvec_even m.csr.stvec c
  · exact tvec_even m.csr.mtvec c

theorem exceptionType_bits_eq (e : RV64_Arch_Model.ExceptionType) :
    LeanRV64IMAC.Functions.exceptionType_bits_forwards (excToSail e) = RV64_Arch_Model.exceptionType_bits_forwards e := by
  cases e <;> rfl

/-! ## The delegatee -/

/-- Sail's `exception_delegatee` under `Rel`: `RV64_Arch_Model`'s, for every cause and privilege (`medeleg`'s bit and S
enabled), the state unchanged. -/
theorem Rel.exception_delegatee (h : Rel a s) (e : RV64_Arch_Model.ExceptionType) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.exception_delegatee (excToSail e) (privToSail p) s =
      .ok (privToSail (RV64_Arch_Model.exception_delegatee a e p)) s := by
  have hbb : ∀ b : BitVec 1, bool_bit_backwards b = (b == 1#1) := by decide
  have hS := h.cE_S
  csr_rw [LeanRV64IMAC.Functions.exception_delegatee, h.readReg .medeleg _ rfl, hS, exceptionType_bits_eq,
    bit_to_bool, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast, Int.toNat_natCast, sail_access_eq, hbb, zopz0zI_u_eq,
    privLevel_to_bits_privToSail]
  unfold RV64_Arch_Model.exception_delegatee
  dsimp only
  cases hm : (RV64_Arch_Model.access a.csr.medeleg (RV64_Arch_Model.exceptionType_bits_forwards e).toNat == 1#1) <;>
    cases hc : RV64_Arch_Model.currentlyEnabled a .Ext_S <;> cases p <;> rfl

/-- `RV64_Arch_Model`'s delegatee is Machine or Supervisor, Supervisor only from User or Supervisor with S enabled. -/
theorem arch_delegatee_cases (a : RV64_Arch_Model.Machine) (e : RV64_Arch_Model.ExceptionType) (p : LIFTRV.Priv) :
    RV64_Arch_Model.exception_delegatee a e p = .machine ∨
      (RV64_Arch_Model.exception_delegatee a e p = .supervisor ∧ p ≠ .machine ∧
        RV64_Arch_Model.currentlyEnabled a .Ext_S = true) := by
  unfold RV64_Arch_Model.exception_delegatee
  dsimp only
  cases hm : (RV64_Arch_Model.access a.csr.medeleg (RV64_Arch_Model.exceptionType_bits_forwards e).toNat == 1#1) <;>
    cases hS : RV64_Arch_Model.currentlyEnabled a .Ext_S <;> cases p <;> decide

/-! ## The trap's callbacks

`track_trap` (Sail's `SysControl.lean`) looks the names of the registers a trap writes up in Sail's CSR name map
(`csr_name_map_backwards`, a string match): all are there (`mstatus`: `csr_name_mstatus`, `Csr.lean`), so no
assertion fails. -/

theorem csr_name_mcause : csr_name_map_backwards "mcause" s = .ok 0x342#12 s := rfl
theorem csr_name_mtval : csr_name_map_backwards "mtval" s = .ok 0x343#12 s := rfl
theorem csr_name_mepc : csr_name_map_backwards "mepc" s = .ok 0x341#12 s := rfl
theorem csr_name_scause : csr_name_map_backwards "scause" s = .ok 0x142#12 s := rfl
theorem csr_name_stval : csr_name_map_backwards "stval" s = .ok 0x143#12 s := rfl
theorem csr_name_sepc : csr_name_map_backwards "sepc" s = .ok 0x141#12 s := rfl

theorem tval_eq (info : Option (BitVec 64)) : LeanRV64IMAC.Functions.tval info = RV64_Arch_Model.tval info := by
  cases info <;> rfl

theorem get_Mstatus_MIE_eq (v : BitVec 64) :
    LeanRV64IMAC.Functions._get_Mstatus_MIE v = RV64_Arch_Model._get_Mstatus_MIE v := rfl

theorem get_Mstatus_SIE_eq (v : BitVec 64) :
    LeanRV64IMAC.Functions._get_Mstatus_SIE v = RV64_Arch_Model._get_Mstatus_SIE v := rfl

/-- The privilege's bits are never the reserved 0b10. -/
theorem privLevel_bits_nominal (p : LIFTRV.Priv) :
    RV64_Arch_Model.privLevel_to_bits p = 0b00#2 ∨ RV64_Arch_Model.privLevel_to_bits p = 0b01#2 ∨
      RV64_Arch_Model.privLevel_to_bits p = 0b11#2 := by
  cases p
  · exact Or.inl rfl
  · exact Or.inr (Or.inl rfl)
  · exact Or.inr (Or.inr rfl)

/-! ## `trap_handler` to Machine and to Supervisor -/

/-- **`trap_handler` to Machine, Sail = `RV64_Arch_Model`, under `Rel`.** Sail writes `mcause` (the interrupt bit, then the
cause), `mstatus` (MPIE := MIE, MIE := 0, MPP := the privilege), `mtval`, `mepc` and the privilege, each as
`RV64_Arch_Model` does; its callbacks change nothing; it returns `RV64_Arch_Model`'s trap vector. The state is related to
`RV64_Arch_Model`'s machine after the trap (`Inv` kept: MPP the privilege the trap was taken from, SXL and UXL untouched).
For an exception (`intr` false) and for an interrupt, from every privilege. -/
theorem Rel.trap_handler_M (h : Rel a s) (intr : Bool) (c : BitVec 6) (pc : BitVec 64) (info : Option (BitVec 64)) :
    ∃ s', LeanRV64IMAC.Functions.trap_handler .Machine intr c pc info none s =
        .ok (RV64_Arch_Model.trap_handler a .machine intr c pc info).1 s' ∧
      Rel (RV64_Arch_Model.trap_handler a .machine intr c pc info).2 s' := by
  have hinv := h.inv
  generalize hmc1 : RV64_Arch_Model.updateSubrange a.csr.mcause 63 63 (RV64_Arch_Model.bool_to_bits intr) = mc1
  generalize hmc2 : RV64_Arch_Model.updateSubrange mc1 62 0 (c.zeroExtend 63) = mc2
  generalize hms1 : RV64_Arch_Model.updateSubrange a.csr.mstatus 7 7 (RV64_Arch_Model._get_Mstatus_MIE a.csr.mstatus) = ms1
  generalize hms2 : RV64_Arch_Model.updateSubrange ms1 3 3 0#1 = ms2
  generalize hms3 : RV64_Arch_Model.updateSubrange ms2 12 11 (RV64_Arch_Model.privLevel_to_bits a.priv) = ms3
  have hI : Inv { a with
      csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := RV64_Arch_Model.tval info, mepc := pc },
      priv := .machine } :=
    ⟨by show RV64_Arch_Model._get_Mstatus_MPP ms3 = _ ∨ _; rw [← hms3, mpp_upd_same]; exact privLevel_bits_nominal _,
      by show RV64_Arch_Model._get_Mstatus_SXL ms3 = _
         rw [← hms3, sxl_upd _ 12 11 _ (by omega) (by omega), ← hms2, sxl_upd _ 3 3 _ (by omega) (by omega), ← hms1,
           sxl_upd _ 7 7 _ (by omega) (by omega)]; exact hinv.sxl,
      by show RV64_Arch_Model._get_Mstatus_UXL ms3 = _
         rw [← hms3, uxl_upd _ 12 11 _ (by omega) (by omega), ← hms2, uxl_upd _ 3 3 _ (by omega) (by omega), ← hms1,
           uxl_upd _ 7 7 _ (by omega) (by omega)]; exact hinv.uxl,
      hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof, hinv.pc0⟩
  have h1 := h.toF.setReg .mcause mc1 (a' := { a with csr := { a.csr with mcause := mc1 } }) rfl (by expect_ne) rfl rfl
  have h2 := h1.setReg .mcause mc2 (a' := { a with csr := { a.csr with mcause := mc2 } }) rfl (by expect_ne) rfl rfl
  have h3 := h2.setReg .mstatus ms1 (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms1 } }) rfl
    (by expect_ne) rfl rfl
  have h4 := h3.setReg .mstatus ms2 (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms2 } }) rfl
    (by expect_ne) rfl rfl
  have h5 := h4.setReg .mstatus ms3 (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms3 } }) rfl
    (by expect_ne) rfl rfl
  have h6 := h5.setReg .mtval (RV64_Arch_Model.tval info)
    (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := RV64_Arch_Model.tval info } }) rfl
    (by expect_ne) rfl rfl
  have h7 := h6.setReg .mepc pc
    (a' := { a with
      csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := RV64_Arch_Model.tval info, mepc := pc } }) rfl
    (by expect_ne) rfl rfl
  have h8 := h7.setReg .cur_privilege .Machine
    (a' := { a with
      csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := RV64_Arch_Model.tval info, mepc := pc },
      priv := .machine }) rfl (by expect_ne) rfl rfl
  have harch1 : (RV64_Arch_Model.trap_handler a .machine intr c pc info).2 =
      { a with
        csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := RV64_Arch_Model.tval info, mepc := pc },
        priv := .machine } := by
    subst hmc1 hmc2 hms1 hms2 hms3; rfl
  have harch2 : (RV64_Arch_Model.trap_handler a .machine intr c pc info).1 =
      RV64_Arch_Model.prepare_trap_vector (RV64_Arch_Model.trap_handler a .machine intr c pc info).2 .machine mc2 := by
    subst hmc1 hmc2 hms1 hms2 hms3; rfl
  rw [harch2, harch1]
  refine ⟨_, ?_, h8.toRel hI⟩
  have g1 := h.o .mcause _ rfl
  have g2 := h.o .mstatus _ rfl
  have g3 := h.o .cur_privilege _ rfl
  have g4 := h.o .mtval _ rfl
  have g5 := h.o .mepc _ rfl
  have g6 := h.o .mtvec _ rfl
  csr_rw [LeanRV64IMAC.Functions.trap_handler, trap_callback, handle_trap_extension, hartSupports, readReg_eq, g1,
    g2, g3, g4, g5, g6, setReg_get_same, setReg_get_ne, ne_eq, reduceCtorEq, not_false_eq_true,
    LeanRV64IMAC.Functions.track_trap, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus,
    csr_name_mcause, csr_name_mtval, csr_name_mepc, sail_extract_xlen, LeanRV64IMAC.Functions.xlen,
    prepare_trap_vector, tvec_addr_eq, updateSubrange_eq, sail_bool_to_bits_arch, Int.reduceSub, Int.reduceToNat,
    zero_extend, Sail.BitVec.zeroExtend, privLevel_to_bits_privToSail, tval_eq, get_Mstatus_MIE_eq, hmc1, hmc2,
    hms1, hms2, hms3]
  unfold RV64_Arch_Model.prepare_trap_vector
  dsimp only
  rcases ht : RV64_Arch_Model.tvec_addr a.csr.mtvec mc2 with _ | epc
  · exact absurd ht (tvec_addr_ne_none hinv.mtvec mc2)
  · rfl

/-- **`trap_handler` to Supervisor, Sail = `RV64_Arch_Model`, under `Rel`**, from User or Supervisor mode with S enabled
(Sail asserts both: `exception_delegatee` and `dispatchInterrupt` delegate only then). Sail writes `scause`, `mstatus`
(SPIE := SIE, SIE := 0, SPP := the privilege), `stval`, `sepc` and the privilege; it returns `stvec`'s vector. The
state is related to `RV64_Arch_Model`'s machine after the trap (`Inv` kept: MPP, SXL and UXL untouched). -/
theorem Rel.trap_handler_S (h : Rel a s) (hp : a.priv ≠ .machine) (hS : RV64_Arch_Model.currentlyEnabled a .Ext_S = true)
    (intr : Bool) (c : BitVec 6) (pc : BitVec 64) (info : Option (BitVec 64)) :
    ∃ s', LeanRV64IMAC.Functions.trap_handler .Supervisor intr c pc info none s =
        .ok (RV64_Arch_Model.trap_handler a .supervisor intr c pc info).1 s' ∧
      Rel (RV64_Arch_Model.trap_handler a .supervisor intr c pc info).2 s' := by
  have hinv := h.inv
  have hS' := h.cE_S
  rw [hS] at hS'
  generalize hspp : (if a.priv == .supervisor then 1#1 else 0#1 : BitVec 1) = spp
  generalize hsc1 : RV64_Arch_Model.updateSubrange a.csr.scause 63 63 (RV64_Arch_Model.bool_to_bits intr) = sc1
  generalize hsc2 : RV64_Arch_Model.updateSubrange sc1 62 0 (c.zeroExtend 63) = sc2
  generalize hms1 : RV64_Arch_Model.updateSubrange a.csr.mstatus 5 5 (RV64_Arch_Model._get_Mstatus_SIE a.csr.mstatus) = ms1
  generalize hms2 : RV64_Arch_Model.updateSubrange ms1 1 1 0#1 = ms2
  generalize hms3 : RV64_Arch_Model.updateSubrange ms2 8 8 spp = ms3
  have hI : Inv { a with
      csr := { a.csr with scause := sc2, mstatus := ms3, stval := RV64_Arch_Model.tval info, sepc := pc },
      priv := .supervisor } :=
    ⟨by show RV64_Arch_Model._get_Mstatus_MPP ms3 = _ ∨ _
        rw [← hms3, mpp_upd _ 8 8 _ (by omega) (by omega), ← hms2, mpp_upd _ 1 1 _ (by omega) (by omega), ← hms1,
          mpp_upd _ 5 5 _ (by omega) (by omega)]; exact hinv.mpp,
      by show RV64_Arch_Model._get_Mstatus_SXL ms3 = _
         rw [← hms3, sxl_upd _ 8 8 _ (by omega) (by omega), ← hms2, sxl_upd _ 1 1 _ (by omega) (by omega), ← hms1,
           sxl_upd _ 5 5 _ (by omega) (by omega)]; exact hinv.sxl,
      by show RV64_Arch_Model._get_Mstatus_UXL ms3 = _
         rw [← hms3, uxl_upd _ 8 8 _ (by omega) (by omega), ← hms2, uxl_upd _ 1 1 _ (by omega) (by omega), ← hms1,
           uxl_upd _ 5 5 _ (by omega) (by omega)]; exact hinv.uxl,
      hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof, hinv.pc0⟩
  have h1 := h.toF.setReg .scause sc1 (a' := { a with csr := { a.csr with scause := sc1 } }) rfl (by expect_ne) rfl rfl
  have h2 := h1.setReg .scause sc2 (a' := { a with csr := { a.csr with scause := sc2 } }) rfl (by expect_ne) rfl rfl
  have h3 := h2.setReg .mstatus ms1 (a' := { a with csr := { a.csr with scause := sc2, mstatus := ms1 } }) rfl
    (by expect_ne) rfl rfl
  have h4 := h3.setReg .mstatus ms2 (a' := { a with csr := { a.csr with scause := sc2, mstatus := ms2 } }) rfl
    (by expect_ne) rfl rfl
  have h5 := h4.setReg .mstatus ms3 (a' := { a with csr := { a.csr with scause := sc2, mstatus := ms3 } }) rfl
    (by expect_ne) rfl rfl
  have h6 := h5.setReg .stval (RV64_Arch_Model.tval info)
    (a' := { a with csr := { a.csr with scause := sc2, mstatus := ms3, stval := RV64_Arch_Model.tval info } }) rfl
    (by expect_ne) rfl rfl
  have h7 := h6.setReg .sepc pc
    (a' := { a with
      csr := { a.csr with scause := sc2, mstatus := ms3, stval := RV64_Arch_Model.tval info, sepc := pc } }) rfl
    (by expect_ne) rfl rfl
  have h8 := h7.setReg .cur_privilege .Supervisor
    (a' := { a with
      csr := { a.csr with scause := sc2, mstatus := ms3, stval := RV64_Arch_Model.tval info, sepc := pc },
      priv := .supervisor }) rfl (by expect_ne) rfl rfl
  have harch1 : (RV64_Arch_Model.trap_handler a .supervisor intr c pc info).2 =
      { a with
        csr := { a.csr with scause := sc2, mstatus := ms3, stval := RV64_Arch_Model.tval info, sepc := pc },
        priv := .supervisor } := by
    subst hspp hsc1 hsc2 hms1 hms2 hms3; rfl
  have harch2 : (RV64_Arch_Model.trap_handler a .supervisor intr c pc info).1 =
      RV64_Arch_Model.prepare_trap_vector (RV64_Arch_Model.trap_handler a .supervisor intr c pc info).2 .supervisor sc2 := by
    subst hspp hsc1 hsc2 hms1 hms2 hms3; rfl
  rw [harch2, harch1]
  refine ⟨_, ?_, h8.toRel hI⟩
  have g1 := h.o .scause _ rfl
  have g2 := h.o .mstatus _ rfl
  have g3 := h.o .cur_privilege _ rfl
  have g4 := h.o .stval _ rfl
  have g5 := h.o .sepc _ rfl
  have g6 := h.o .stvec _ rfl
  have hpv : a.priv = .user ∨ a.priv = .supervisor := by
    cases hq : a.priv
    · exact Or.inl rfl
    · exact Or.inr rfl
    · exact absurd hq hp
  rcases hpv with hpa | hpa <;>
  · have g3' := g3
    rw [hpa] at g3'
    simp only [privToSail] at g3'
    have hs' := hspp
    rw [hpa] at hs'
    simp only [show (LIFTRV.Priv.user == LIFTRV.Priv.supervisor) = false from rfl,
      show (LIFTRV.Priv.supervisor == LIFTRV.Priv.supervisor) = true from rfl, ite_true, ite_false,
      Bool.false_eq_true] at hs'
    subst hs'
    csr_rw [LeanRV64IMAC.Functions.trap_handler, trap_callback, handle_trap_extension, hartSupports, hS',
      assert_true, readReg_eq, g1, g2, g3', g4, g5, g6, setReg_get_same, setReg_get_ne, ne_eq, reduceCtorEq,
      not_false_eq_true, LeanRV64IMAC.Functions.track_trap, long_csr_write_callback, csr_name_write_callback,
      csr_name_mstatus, csr_name_scause, csr_name_stval, csr_name_sepc, sail_extract_xlen,
      LeanRV64IMAC.Functions.xlen, prepare_trap_vector, tvec_addr_eq, updateSubrange_eq, sail_bool_to_bits_arch,
      Int.reduceSub, Int.reduceToNat, zero_extend, Sail.BitVec.zeroExtend, tval_eq, get_Mstatus_SIE_eq, hsc1, hsc2,
      hms1, hms2, hms3]
    unfold RV64_Arch_Model.prepare_trap_vector
    dsimp only
    rcases ht : RV64_Arch_Model.tvec_addr a.csr.stvec sc2 with _ | epc
    · exact absurd ht (tvec_addr_ne_none hinv.stvec sc2)
    · rfl

/-! ## `exception_handler` on a trap, `handle_exception` -/

/-- **Sail's `exception_handler` on a trap is `RV64_Arch_Model`'s, under `Rel`**, for the privilege the machine is in,
every cause and value, every pc: the delegatee (`Rel.exception_delegatee`), then the trap to Machine or to Supervisor;
Sail returns `RV64_Arch_Model`'s trap vector, in a state related to `RV64_Arch_Model`'s machine after the trap. -/
theorem Rel.exception_handler_trap (h : Rel a s) (ex : RV64_Arch_Model.sync_exception) (pc : BitVec 64) :
    ∃ s', LeanRV64IMAC.Functions.exception_handler (privToSail a.priv) (ctlToSail (.CTL_TRAP ex)) pc s =
        .ok (RV64_Arch_Model.exception_handler a a.priv (.CTL_TRAP ex) pc).1 s' ∧
      Rel (RV64_Arch_Model.exception_handler a a.priv (.CTL_TRAP ex) pc).2 s' := by
  rcases arch_delegatee_cases a ex.trap a.priv with hd | ⟨hd, hp, hS⟩
  · obtain ⟨s', e, hr⟩ := h.trap_handler_M false (RV64_Arch_Model.exceptionType_bits_forwards ex.trap) pc ex.excinfo
    have harch : RV64_Arch_Model.exception_handler a a.priv (.CTL_TRAP ex) pc =
        RV64_Arch_Model.trap_handler a .machine false (RV64_Arch_Model.exceptionType_bits_forwards ex.trap) pc ex.excinfo := by
      simp only [RV64_Arch_Model.exception_handler, hd]
    rw [harch]
    refine ⟨s', ?_, hr⟩
    csr_rw [LeanRV64IMAC.Functions.exception_handler, ctlToSail, h.exception_delegatee, hd, privToSail_machine,
      privToSail_supervisor, exceptionType_bits_eq, e]
  · obtain ⟨s', e, hr⟩ := h.trap_handler_S hp hS false (RV64_Arch_Model.exceptionType_bits_forwards ex.trap) pc ex.excinfo
    have harch : RV64_Arch_Model.exception_handler a a.priv (.CTL_TRAP ex) pc =
        RV64_Arch_Model.trap_handler a .supervisor false (RV64_Arch_Model.exceptionType_bits_forwards ex.trap) pc
          ex.excinfo := by
      simp only [RV64_Arch_Model.exception_handler, hd]
    rw [harch]
    refine ⟨s', ?_, hr⟩
    csr_rw [LeanRV64IMAC.Functions.exception_handler, ctlToSail, h.exception_delegatee, hd, privToSail_machine,
      privToSail_supervisor, exceptionType_bits_eq, e]

/-- Sail's `set_next_pc` writes `nextPC`. -/
theorem set_next_pc_setReg (v : BitVec 64) (s : St) :
    LeanRV64IMAC.Functions.set_next_pc v s = .ok () (s.setReg .nextPC v) :=
  set_next_pc_i s v

/-- The trap vector `handle_exception` jumps to is even. -/
theorem handle_exception_nextPC_even (m : RV64_Arch_Model.Machine) (v : BitVec 64) (e : RV64_Arch_Model.ExceptionType) :
    (RV64_Arch_Model.handle_exception m v e).nextPC.getLsbD 0 = false := by
  simp only [RV64_Arch_Model.handle_exception, RV64_Arch_Model.exception_handler, RV64_Arch_Model.set_next_pc]
  unfold RV64_Arch_Model.trap_handler
  split <;> first | exact prepare_trap_vector_even _ _ _ | simp

/-- **Sail's `handle_exception` is `RV64_Arch_Model`'s, under `Rel`**: the trap of an exception `e` with value `v` at the
pc, taken from the current privilege to Machine or (delegated) Supervisor. Sail's state is related to `RV64_Arch_Model`'s
machine after the trap, with `nextPC` the trap vector. -/
theorem Rel.handle_exception (h : Rel a s) (v : BitVec 64) (e : RV64_Arch_Model.ExceptionType) :
    ∃ s', LeanRV64IMAC.Functions.handle_exception v (excToSail e) s = .ok () s' ∧
      Rel (RV64_Arch_Model.handle_exception a v e) s' := by
  obtain ⟨s1, e1, h1⟩ := h.exception_handler_trap { trap := e, excinfo := some v } a.pc
  refine ⟨_, ?_, h1.setNextPC _⟩
  have hx : xtval_exception_value (excToSail e) v = some v := by cases e <;> rfl
  simp only [ctlToSail] at e1
  csr_rw [LeanRV64IMAC.Functions.handle_exception, h.readReg .cur_privilege _ rfl, h.readReg .PC _ rfl, hx, e1,
    set_next_pc_setReg]
  rfl

/-! ## `handle_interrupt` -/

/-- Sail's interrupt type of `RV64_Arch_Model`'s. -/
def intrToSail : RV64_Arch_Model.InterruptType → InterruptType
  | .I_S_Software => .I_S_Software
  | .I_M_Software => .I_M_Software
  | .I_S_Timer => .I_S_Timer
  | .I_M_Timer => .I_M_Timer
  | .I_S_External => .I_S_External
  | .I_M_External => .I_M_External

theorem interruptType_bits_eq (i : RV64_Arch_Model.InterruptType) :
    LeanRV64IMAC.Functions.interruptType_bits_forwards (intrToSail i) = RV64_Arch_Model.interruptType_bits_forwards i := by
  cases i <;> rfl

/-- The trap vector `handle_interrupt` jumps to is even. -/
theorem handle_interrupt_nextPC_even (m : RV64_Arch_Model.Machine) (i : RV64_Arch_Model.InterruptType) (p : LIFTRV.Priv) :
    (RV64_Arch_Model.handle_interrupt m i p).nextPC.getLsbD 0 = false := by
  simp only [RV64_Arch_Model.handle_interrupt, RV64_Arch_Model.set_next_pc]
  unfold RV64_Arch_Model.trap_handler
  split <;> first | exact prepare_trap_vector_even _ _ _ | simp

/-- **Sail's `handle_interrupt` to Machine is `RV64_Arch_Model`'s, under `Rel`**: the trap of interrupt `i` at the pc
(the cause with the interrupt bit, no value). Sail's state is related to `RV64_Arch_Model`'s machine after the trap, with
`nextPC` the trap vector. -/
theorem Rel.handle_interrupt_M (h : Rel a s) (i : RV64_Arch_Model.InterruptType) :
    ∃ s', LeanRV64IMAC.Functions.handle_interrupt (intrToSail i) .Machine s = .ok () s' ∧
      Rel (RV64_Arch_Model.handle_interrupt a i .machine) s' := by
  obtain ⟨s1, e1, h1⟩ := h.trap_handler_M true (RV64_Arch_Model.interruptType_bits_forwards i) a.pc none
  refine ⟨_, ?_, h1.setNextPC _⟩
  csr_rw [LeanRV64IMAC.Functions.handle_interrupt, h.readReg .PC _ rfl, interruptType_bits_eq, e1,
    set_next_pc_setReg]
  rfl

/-- **Sail's `handle_interrupt` to Supervisor is `RV64_Arch_Model`'s, under `Rel`**, from User or Supervisor mode with S
enabled (as `dispatchInterrupt` delegates). -/
theorem Rel.handle_interrupt_S (h : Rel a s) (hp : a.priv ≠ .machine)
    (hS : RV64_Arch_Model.currentlyEnabled a .Ext_S = true) (i : RV64_Arch_Model.InterruptType) :
    ∃ s', LeanRV64IMAC.Functions.handle_interrupt (intrToSail i) .Supervisor s = .ok () s' ∧
      Rel (RV64_Arch_Model.handle_interrupt a i .supervisor) s' := by
  obtain ⟨s1, e1, h1⟩ := h.trap_handler_S hp hS true (RV64_Arch_Model.interruptType_bits_forwards i) a.pc none
  refine ⟨_, ?_, h1.setNextPC _⟩
  csr_rw [LeanRV64IMAC.Functions.handle_interrupt, h.readReg .PC _ rfl, interruptType_bits_eq, e1,
    set_next_pc_setReg]
  rfl

end LIFTRV64Sail.Sail_Bridge
