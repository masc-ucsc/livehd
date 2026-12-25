/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the trap path, and a step whose instruction traps (milestone M4: traps)

Until now every step the proofs took retired (`StepOK.retire`). This module proves Sail's handling of
a synchronous exception equal to `RV32_Arch_Model`'s once, and with it a step whose instruction traps.

**The trap path** (`RV32_Arch_Model/Trap.lean`; Sail's `SysControl.lean`, `SysExceptions.lean`). Under `Rel`:
- `exception_delegatee` gives Machine for every cause and privilege: `medeleg` is 0 and S is off
  (`Rel.exception_delegatee`, `arch_exception_delegatee`);
- `trap_handler` to Machine writes `mcause` (interrupt bit, cause), `mstatus` (MPIE := MIE, MIE := 0,
  MPP := the privilege), `mtval`, `mepc` and the privilege as `RV32_Arch_Model` does, and returns the trap vector
  (`prepare_trap_vector`, `tvec_addr_eq`); its callbacks (`track_trap`) look the five register names
  up and change nothing (`Rel.track_trap`). `Rel.trap_handler` states it for an interrupt too;
- `exception_handler` on a trap (`Rel.exception_handler_trap`, any privilege, cause and value: what
  ECALL's `Trap` result will use) and `handle_exception` (`Rel.handle_exception`: the trap of a fault
  at the pc, with its value in `mtval`): Sail's state is related to `RV32_Arch_Model`'s machine after the trap,
  `nextPC` the trap vector, frame kept.

The models differ in one place: on a reserved `mtvec` mode `RV32_Arch_Model` jumps to 0, Sail stops with an
internal error (`prepare_trap_vector`). `Rel` excludes it (`Inv.mtvec`: the mode is 0 or 1), and no
step stores a reserved mode (Sail's `legalize_tvec` keeps the old mode). Sail's other assertions on
the path (delegation to Supervisor, the User and virtual privileges in `trap_handler`) are unreachable:
the delegatee is always Machine. After a trap `Inv` still holds (Machine mode, MPP the old privilege's
0b00 or 0b11, MPRV and `mtvec` untouched), and the trap vector is even.

**A step whose instruction traps** (`StepTrap`: no pending interrupt, `FetchOK`, the execute lemma, and
`RV32_Arch_Model`'s `execute` returns a `Memory_Exception`): `RV32_Arch_Model.try_step` and Sail's `try_step` both run
`handle_exception`, then `tick_pc`, and do not count `minstret` (`arch_try_step_trap`,
`try_step_trap`); the machine after the step is `trapResult a`. It is a step `RV32_Arch_Model` and Sail agree on
(`StepTrap.agree`, `StepAgree`, `Step.lean`), so the run theorems take it.

Sail's monad is stepped by rewriting (`sail_rw`, `bind_apply`, `Device.lean`); its reads after its own
writes go through the register map (`readReg_apply`, `setReg_get_same`, `setReg_get_ne`). No proof
here unfolds `bind` or `EStateM.bind`.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.Device
import LIFTRV32Sail.Sail_Bridge.Step

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-! ## The trap vector -/

theorem bitvec2_cases (b : BitVec 2) : b = 0#2 ∨ b = 1#2 ∨ b = 2#2 ∨ b = 3#2 := by
  revert b; decide

/-- Sail's `tvec_addr` is `RV32_Arch_Model`'s, for every `mtvec` and cause. -/
theorem tvec_addr_eq (m c : BitVec 32) : LeanRV32IMC.Functions.tvec_addr m c = RV32_Arch_Model.tvec_addr m c := by
  unfold LeanRV32IMC.Functions.tvec_addr RV32_Arch_Model.tvec_addr
  simp only [_get_Mtvec_Base, _get_Mtvec_Mode, RV32_Arch_Model._get_Mtvec_Base, RV32_Arch_Model._get_Mtvec_Mode, _get_Mcause_IsInterrupt,
    RV32_Arch_Model._get_Mcause_IsInterrupt, _get_Mcause_Cause, RV32_Arch_Model._get_Mcause_Cause, Sail.BitVec.extractLsb, Sail.shiftl,
    zero_extend, Sail.BitVec.zeroExtend]
  rcases bitvec2_cases (m.extractLsb 1 0) with hb | hb | hb | hb <;> rw [hb] <;> rfl

/-! ## The delegatee: Machine -/

/-- `RV32_Arch_Model`'s delegatee is Machine: S is off. -/
theorem arch_exception_delegatee (e : RV32_Arch_Model.ExceptionType) (p : LIFTRV.Priv) :
    RV32_Arch_Model.exception_delegatee a e p = .machine := by
  cases p <;> rfl

/-- Sail's `exception_delegatee` under `Rel`: Machine, for every cause and privilege (`medeleg` is 0,
S is off), state unchanged. -/
theorem Rel.exception_delegatee (h : Rel a s) (e : RV32_Arch_Model.ExceptionType) (p : LIFTRV.Priv) :
    LeanRV32IMC.Functions.exception_delegatee (excToSail e) (privToSail p) s = .ok .Machine s := by
  sail_rw [LeanRV32IMC.Functions.exception_delegatee, h.readReg .medeleg _ rfl, h.cE_S, Bool.false_and]
  cases p <;> rfl

/-! ## The trap's callbacks

`track_trap` (Sail's `SysControl.lean`) looks the names of the registers a trap writes up in Sail's
CSR name map (`csr_name_map_backwards`, a string match): all five are there, so no assertion fails. -/

theorem csr_name_mstatus : csr_name_map_backwards "mstatus" s = .ok 0x300#12 s := rfl
theorem csr_name_mstatush : csr_name_map_backwards "mstatush" s = .ok 0x310#12 s := rfl
theorem csr_name_mcause : csr_name_map_backwards "mcause" s = .ok 0x342#12 s := rfl
theorem csr_name_mtval : csr_name_map_backwards "mtval" s = .ok 0x343#12 s := rfl
theorem csr_name_mepc : csr_name_map_backwards "mepc" s = .ok 0x341#12 s := rfl

/-! ## Bit fields through `updateSubrange` -/

/-- A field disjoint from the written one is unchanged. -/
theorem extractLsb_updateSubrange_disjoint {w : Nat} (x : BitVec w) (hi lo hi' lo' : Nat) (y : BitVec (hi - lo + 1))
    (hl : lo' ≤ hi') (hl2 : lo ≤ hi) (hd : hi' < lo ∨ hi < lo') :
    (RV32_Arch_Model.updateSubrange x hi lo y).extractLsb hi' lo' = x.extractLsb hi' lo' := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi2
  simp only [RV32_Arch_Model.updateSubrange, BitVec.getLsbD_extractLsb, BitVec.getLsbD_or, BitVec.getLsbD_and,
    BitVec.getLsbD_not, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth, BitVec.getLsbD_allOnes]
  by_cases h1 : lo' + i < w
  · rcases hd with hd | hd
    · have : lo' + i < lo := by omega
      simp [h1, this]
    · have h2 : y.getLsbD (lo' + i - lo) = false := BitVec.getLsbD_of_ge _ _ (by omega)
      have h3 : ¬ lo' + i < lo := by omega
      have h4 : ¬ lo' + i - lo < hi - lo + 1 := by omega
      simp [h1, h2, h3, h4]
  · have h2 : x.getLsbD (lo' + i) = false := BitVec.getLsbD_of_ge _ _ (by omega)
    simp [h1, h2]

/-- The written field holds the value written. -/
theorem extractLsb_updateSubrange_same {w : Nat} (x : BitVec w) (hi lo : Nat) (y : BitVec (hi - lo + 1)) (hw : hi < w)
    (hl : lo ≤ hi) : (RV32_Arch_Model.updateSubrange x hi lo y).extractLsb hi lo = y := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi2
  simp only [RV32_Arch_Model.updateSubrange, BitVec.getLsbD_extractLsb, BitVec.getLsbD_or, BitVec.getLsbD_and,
    BitVec.getLsbD_not, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth, BitVec.getLsbD_allOnes]
  have h1 : lo + i < w := by omega
  have h3 : ¬ lo + i < lo := by omega
  have h4 : lo + i - lo = i := by omega
  have h5 : i < w := by omega
  simp [h1, h3, h4, hi2, h5]

/-! ## `trap_handler` to Machine -/

theorem privLevel_to_bits_eq (p : LIFTRV.Priv) :
    LeanRV32IMC.Functions.privLevel_to_bits (privToSail p) = RV32_Arch_Model.privLevel_to_bits p := by
  cases p <;> rfl

theorem tval_eq (info : Option (BitVec 32)) : LeanRV32IMC.Functions.tval info = RV32_Arch_Model.tval info := by
  cases info <;> rfl

theorem get_Mstatus_MIE_eq (v : BitVec 64) : LeanRV32IMC.Functions._get_Mstatus_MIE v = RV32_Arch_Model._get_Mstatus_MIE v := rfl

/-- Under the invariants the trap vector exists: `mtvec`'s mode is direct or vectored, never reserved
(where Sail stops with an internal error and `RV32_Arch_Model` jumps to 0). -/
theorem tvec_addr_ne_none {t : BitVec 32} (hm : RV32_Arch_Model._get_Mtvec_Mode t = 0b00#2 ∨ RV32_Arch_Model._get_Mtvec_Mode t = 0b01#2)
    (c : BitVec 32) : RV32_Arch_Model.tvec_addr t c ≠ none := by
  unfold RV32_Arch_Model.tvec_addr
  rcases hm with hm | hm
  · have hd : RV32_Arch_Model.trapVectorMode_of_bits (RV32_Arch_Model._get_Mtvec_Mode t) = .TV_Direct := by rw [hm]; rfl
    simp only [hd]; simp
  · have hv : RV32_Arch_Model.trapVectorMode_of_bits (RV32_Arch_Model._get_Mtvec_Mode t) = .TV_Vector := by rw [hm]; rfl
    simp only [hv]; split <;> simp

/-- The trap vector is even: its low two bits are 0 (direct: the base; vectored: the base plus 4 times
the cause), and `RV32_Arch_Model`'s 0 for a reserved mode too. -/
theorem prepare_trap_vector_even (m : RV32_Arch_Model.Machine) (p : LIFTRV.Priv) (c : BitVec 32) :
    (RV32_Arch_Model.prepare_trap_vector m p c)[0] = false := by
  unfold RV32_Arch_Model.prepare_trap_vector RV32_Arch_Model.tvec_addr
  have hb' : ∀ y : BitVec 30, (y ++ 0b00#2)[0] = false := by intro y; rw [BitVec.getElem_append]; simp
  have hb : (RV32_Arch_Model._get_Mtvec_Base m.csr.mtvec ++ 0b00#2 : BitVec 32)[0] = false := hb' _
  split
  · next epc he =>
    split at he
    · cases he; exact hb
    · split at he
      · cases he
        exact add_bit0 _ _ hb (by simp [BitVec.getElem_shiftLeft])
      · cases he; exact hb
    · cases he
  · rfl

/-- **`trap_handler` to Machine, Sail = `RV32_Arch_Model`, under `Rel`.** Sail writes `mcause` (the interrupt bit,
then the cause), `mstatus` (MPIE := MIE, MIE := 0, MPP := the privilege), `mtval`, `mepc` and the
privilege, each as `RV32_Arch_Model` does; its callbacks change nothing; it returns `RV32_Arch_Model`'s trap vector. The state
is related to `RV32_Arch_Model`'s machine after the trap (the invariants kept: Machine mode, MPP 0b00 or 0b11, MPRV
and `mtvec` untouched), frame kept. For an exception (`intr` false) and for an interrupt. -/
theorem Rel.trap_handler (h : Rel a s) (intr : Bool) (c : BitVec 6) (pc : BitVec 32) (info : Option (BitVec 32)) :
    ∃ s', LeanRV32IMC.Functions.trap_handler .Machine intr c pc info none s =
        .ok (RV32_Arch_Model.trap_handler a .machine intr c pc info).1 s' ∧
      Rel (RV32_Arch_Model.trap_handler a .machine intr c pc info).2 s' ∧ Frame s s' := by
  have hinv := h.inv
  -- `RV32_Arch_Model`'s values, in the order Sail writes them
  generalize hmc1 : RV32_Arch_Model.updateSubrange a.csr.mcause 31 31 (RV32_Arch_Model.bool_to_bits intr) = mc1
  generalize hmc2 : RV32_Arch_Model.updateSubrange mc1 30 0 (c.zeroExtend 31) = mc2
  generalize hms1 : RV32_Arch_Model.updateSubrange a.csr.mstatus 7 7 (RV32_Arch_Model._get_Mstatus_MIE a.csr.mstatus) = ms1
  generalize hms2 : RV32_Arch_Model.updateSubrange ms1 3 3 0#1 = ms2
  generalize hms3 : RV32_Arch_Model.updateSubrange ms2 12 11 (RV32_Arch_Model.privLevel_to_bits a.priv) = ms3
  -- MPP and MPRV through the three `mstatus` writes: the invariants hold after each
  have mpp1 : RV32_Arch_Model._get_Mstatus_MPP ms1 = RV32_Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    rw [← hms1]; exact extractLsb_updateSubrange_disjoint _ 7 7 12 11 _ (by omega) (by omega) (by omega)
  have mpp2 : RV32_Arch_Model._get_Mstatus_MPP ms2 = RV32_Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    rw [← hms2, ← mpp1]; exact extractLsb_updateSubrange_disjoint _ 3 3 12 11 _ (by omega) (by omega) (by omega)
  have mpp3 : RV32_Arch_Model._get_Mstatus_MPP ms3 = RV32_Arch_Model.privLevel_to_bits a.priv := by
    rw [← hms3]; exact extractLsb_updateSubrange_same _ 12 11 _ (by omega) (by omega)
  have mprv1 : RV32_Arch_Model._get_Mstatus_MPRV ms1 = RV32_Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    rw [← hms1]; exact extractLsb_updateSubrange_disjoint _ 7 7 17 17 _ (by omega) (by omega) (by omega)
  have mprv2 : RV32_Arch_Model._get_Mstatus_MPRV ms2 = RV32_Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    rw [← hms2, ← mprv1]; exact extractLsb_updateSubrange_disjoint _ 3 3 17 17 _ (by omega) (by omega) (by omega)
  have mprv3 : RV32_Arch_Model._get_Mstatus_MPRV ms3 = RV32_Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    rw [← hms3, ← mprv2]; exact extractLsb_updateSubrange_disjoint _ 12 11 17 17 _ (by omega) (by omega) (by omega)
  have hmpp3 : RV32_Arch_Model._get_Mstatus_MPP ms3 = 0b00#2 ∨ RV32_Arch_Model._get_Mstatus_MPP ms3 = 0b11#2 := by
    rw [mpp3]; have := hinv.priv; cases hp : a.priv <;> simp_all [RV32_Arch_Model.privLevel_to_bits]
  -- `Rel` after each of Sail's eight writes
  have h1 := h.setReg .mcause mc1 (a' := { a with csr := { a.csr with mcause := mc1 } }) rfl (by expect_ne) rfl rfl
    (hinv.congr rfl rfl rfl hinv.pc0)
  have h2 := h1.setReg .mcause mc2 (a' := { a with csr := { a.csr with mcause := mc2 } }) rfl (by expect_ne) rfl rfl
    (hinv.congr rfl rfl rfl hinv.pc0)
  have h3 := h2.setReg .mstatus ms1 (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms1 } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, mpp1 ▸ hinv.mpp, mprv1 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h4 := h3.setReg .mstatus ms2 (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms2 } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, mpp2 ▸ hinv.mpp, mprv2 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h5 := h4.setReg .mstatus ms3 (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms3 } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, hmpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h6 := h5.setReg .mtval (RV32_Arch_Model.tval info)
    (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := RV32_Arch_Model.tval info } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, hmpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h7 := h6.setReg .mepc pc
    (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := RV32_Arch_Model.tval info, mepc := pc } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, hmpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h8 := h7.setReg .cur_privilege .Machine
    (a' := { a with
      csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := RV32_Arch_Model.tval info, mepc := pc },
      priv := .machine }) rfl
    (by expect_ne) rfl rfl ⟨by simp, hmpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have harch1 : (RV32_Arch_Model.trap_handler a .machine intr c pc info).2 =
      { a with
        csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := RV32_Arch_Model.tval info, mepc := pc },
        priv := .machine } := by
    subst hmc1 hmc2 hms1 hms2 hms3; rfl
  have harch2 : (RV32_Arch_Model.trap_handler a .machine intr c pc info).1 =
      RV32_Arch_Model.prepare_trap_vector (RV32_Arch_Model.trap_handler a .machine intr c pc info).2 .machine mc2 := by
    subst hmc1 hmc2 hms1 hms2 hms3; rfl
  rw [harch2, harch1]
  refine ⟨_, ?_, h8, ?_⟩
  · -- Sail's side, stepped by rewriting; its reads after its own writes through the register map
    have g1 := h.o .mcause _ rfl
    have g2 := h.o .mstatus _ rfl
    have g3 := h.o .cur_privilege _ rfl
    have g4 := h.o .mtval _ rfl
    have g5 := h.o .mepc _ rfl
    have g6 := h.o .mtvec _ rfl
    sail_rw [LeanRV32IMC.Functions.trap_handler, trap_callback, handle_trap_extension,
      LeanRV32IMC.Functions.hartSupports, readReg_apply, g1, g2, g3, g4, g5, g6, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, LeanRV32IMC.Functions.track_trap, long_csr_write_callback,
      csr_name_write_callback, csr_name_mstatus, csr_name_mstatush, csr_name_mcause, csr_name_mtval, csr_name_mepc,
      prepare_trap_vector, tvec_addr_eq, updateSubrange_eq, bool_to_bits_eq, Int.reduceSub, Int.reduceToNat,
      zero_extend, Sail.BitVec.zeroExtend, privLevel_to_bits_eq, tval_eq, get_Mstatus_MIE_eq, hmc1, hmc2, hms1, hms2,
      hms3]
    unfold RV32_Arch_Model.prepare_trap_vector
    rcases ht : RV32_Arch_Model.tvec_addr a.csr.mtvec mc2 with _ | epc
    · exact absurd ht (tvec_addr_ne_none hinv.mtvec mc2)
    · rfl
  · exact ((((((((Frame.setExpect s .mcause mc1 (by simp [expect])).trans
      (Frame.setExpect _ .mcause mc2 (by simp [expect]))).trans
      (Frame.setExpect _ .mstatus ms1 (by simp [expect]))).trans
      (Frame.setExpect _ .mstatus ms2 (by simp [expect]))).trans
      (Frame.setExpect _ .mstatus ms3 (by simp [expect]))).trans
      (Frame.setExpect _ .mtval _ (by simp [expect]))).trans
      (Frame.setExpect _ .mepc pc (by simp [expect]))).trans
      (Frame.setExpect _ .cur_privilege .Machine (by simp [expect])))

/-! ## `exception_handler` on a trap, `handle_exception` -/

theorem exceptionType_bits_eq (e : RV32_Arch_Model.ExceptionType) :
    LeanRV32IMC.Functions.exceptionType_bits_forwards (excToSail e) = RV32_Arch_Model.exceptionType_bits_forwards e := by
  cases e <;> rfl

/-- **Sail's `exception_handler` on a trap is `RV32_Arch_Model`'s, under `Rel`**, for every privilege `p` the trap
is taken from, every cause and value, every pc: Sail returns `RV32_Arch_Model`'s trap vector, in a state related
to `RV32_Arch_Model`'s machine after the trap (`mcause`, `mepc`, `mtval`, `mstatus`, the privilege), frame kept.
The delegatee is Machine (`medeleg` is 0, S is off). -/
theorem Rel.exception_handler_trap (h : Rel a s) (p : LIFTRV.Priv) (ex : RV32_Arch_Model.sync_exception) (pc : BitVec 32) :
    ∃ s', LeanRV32IMC.Functions.exception_handler (privToSail p) (ctlToSail (.CTL_TRAP ex)) pc s =
        .ok (RV32_Arch_Model.exception_handler a p (.CTL_TRAP ex) pc).1 s' ∧
      Rel (RV32_Arch_Model.exception_handler a p (.CTL_TRAP ex) pc).2 s' ∧ Frame s s' := by
  obtain ⟨s', e, hr, hf⟩ := h.trap_handler false (RV32_Arch_Model.exceptionType_bits_forwards ex.trap) pc ex.excinfo
  have harch : RV32_Arch_Model.exception_handler a p (.CTL_TRAP ex) pc =
      RV32_Arch_Model.trap_handler a .machine false (RV32_Arch_Model.exceptionType_bits_forwards ex.trap) pc ex.excinfo := by
    simp only [RV32_Arch_Model.exception_handler, arch_exception_delegatee]
  rw [harch]
  refine ⟨s', ?_, hr, hf⟩
  sail_rw [LeanRV32IMC.Functions.exception_handler, ctlToSail, h.exception_delegatee, exceptionType_bits_eq, e]

/-- The trap vector `handle_exception` jumps to is even. -/
theorem handle_exception_nextPC_even (m : RV32_Arch_Model.Machine) (v : BitVec 32) (e : RV32_Arch_Model.ExceptionType) :
    (RV32_Arch_Model.handle_exception m v e).nextPC[0] = false := by
  simp only [RV32_Arch_Model.handle_exception, RV32_Arch_Model.exception_handler, arch_exception_delegatee, RV32_Arch_Model.trap_handler,
    RV32_Arch_Model.set_next_pc]
  exact prepare_trap_vector_even _ _ _

/-- **Sail's `handle_exception` is `RV32_Arch_Model`'s, under `Rel`**: the trap of an exception `e` with value `v`
(`mtval`) at the pc, taken from the current privilege. Sail's state is related to `RV32_Arch_Model`'s machine after
the trap, with `nextPC` the trap vector; everything else unchanged (frame kept). -/
theorem Rel.handle_exception (h : Rel a s) (v : BitVec 32) (e : RV32_Arch_Model.ExceptionType) :
    ∃ s', LeanRV32IMC.Functions.handle_exception v (excToSail e) s = .ok () s' ∧
      Rel (RV32_Arch_Model.handle_exception a v e) s' ∧ Frame s s' := by
  obtain ⟨s1, e1, h1, hf1⟩ := h.exception_handler_trap a.priv { trap := e, excinfo := some v } a.pc
  refine ⟨_, ?_, h1.setNextPC _, hf1.trans (Frame.setModeled _ .nextPC _ (Or.inl rfl))⟩
  have hx : xtval_exception_value (excToSail e) v = some v := by cases e <;> rfl
  simp only [ctlToSail] at e1
  sail_rw [LeanRV32IMC.Functions.handle_exception, h.readReg .cur_privilege _ rfl, h.readReg .PC _ rfl, hx, e1,
    set_next_pc, sail_branch_announce]
  rfl

/-! ## A step whose instruction traps -/

/-- **A step whose instruction traps** (at execute): no pending interrupt, a 32-bit instruction fetched
from RAM (`FetchOK`), Sail's `execute` on the instruction is `RV32_Arch_Model`'s from every related state
(`ExecRel`, the execute lemma), and `RV32_Arch_Model`'s `execute` returns a trap with a value and a cause
(`Memory_Exception`: a misaligned or faulting load or store, a jump to a misaligned target). -/
structure StepTrap (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  trap : ∃ v e, (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Memory_Exception v e
  exec : ∀ s, Rel (preExec a) s → ExecRel (preExec a) s (instrAt a)

/-- **The machine after a step whose instruction traps**: the trap entered from the machine `execute`
leaves (`handle_exception`: `mcause`, `mepc`, `mtval`, `mstatus`, Machine mode, `nextPC` the trap
vector), then `tick_pc`; `minstret` is not counted (the instruction did not retire). -/
def trapResult (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  match RV32_Arch_Model.execute (preExec a) (instrAt a) with
  | (.Memory_Exception v e, m) => RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_exception m v e)
  | (_, m) => RV32_Arch_Model.tick_pc m

theorem trapResult_eq {v : BitVec 32} {e : RV32_Arch_Model.ExceptionType}
    (hret : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Memory_Exception v e) :
    trapResult a = RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_exception (RV32_Arch_Model.execute (preExec a) (instrAt a)).2 v e) := by
  unfold trapResult
  rcases hX : RV32_Arch_Model.execute (preExec a) (instrAt a) with ⟨r, m⟩
  rw [hX] at hret
  simp only at hret
  subst hret
  rfl

/-- Sail's `run_hart_active` on a step with no pending interrupt, a `FetchOK` fetch and the execute
lemma, whatever `execute` returns (`run_hart_active_of` without `retire`). -/
theorem run_hart_active_exec (h : Rel (withInc a) s) (hint : RV32_Arch_Model.dispatchInterrupt a a.priv = none)
    (hf : FetchOK a) (hx : ∀ s, Rel (preExec a) s → ExecRel (preExec a) s (instrAt a)) (n : Nat) :
    ∃ s', run_hart_active n s =
        EStateM.Result.ok (Step.Step_Execute (resToSail (RV32_Arch_Model.execute (preExec a) (instrAt a)).1,
          zero_extend (fetchWord a))) s' ∧
      Rel (RV32_Arch_Model.execute (preExec a) (instrAt a)).2 s' ∧ Frame s s' := by
  have hf' : FetchOK (withInc a) := hf.congr rfl rfl rfl rfl
  have hint' : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hint
  have hdec := ext_decode_eq h (fetchWord a) hf.low
  have h2 : Rel (preExec a) (s.setReg .nextPC (a.pc + 4#32)) := h.setNextPC _
  obtain ⟨s2, hx2, hr, hfr⟩ := hx _ h2
  have hfw : fetchWord (withInc a) = fetchWord a := rfl
  have hdi : RV32_Arch_Model.ext_decode (withInc a) (fetchWord a) = instrAt a := rfl
  have hpc : (withInc a).pc = a.pc := rfl
  refine ⟨s2, ?_, hr, (Frame.setModeled s .nextPC _ (Or.inl rfl)).trans hfr⟩
  have hd := h.dispatchInterrupt
  rw [hint'] at hd
  have hz : ((0#1 : BitVec 1) == 1#1) = false := by decide
  have h4 : BitVec.ofInt 32 4 = 4#32 := rfl
  sail_rw [run_hart_active, hz, h4, Bool.false_and, h.readReg .cur_privilege _ rfl, hd, h.fetch hf', ext_fetch_hook,
    sail_instr_announce, hdec, get_config_print_instr, is_landing_pad_expected, h.readReg .elp _ rfl,
    landing_pad_bits_backwards, h.readReg .PC _ rfl, Sail.BitVec.addInt, instrAt_withInc, hx2, hfw, hdi, hpc,
    Option.map_none]

/-- `RV32_Arch_Model`'s step on a step whose instruction traps: `handle_exception`, then `tick_pc`; no `minstret`. -/
theorem arch_try_step_trap (hs : StepTrap a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (trapResult a) := by
  have hint : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hf : RV32_Arch_Model.fetch (withInc a) = .F_Base (fetchWord a) :=
    arch_fetch (hs.fetch.congr rfl rfl rfl rfl) (by show a.pc[0] = false; simpa using hinv.pc0)
  obtain ⟨v, e, hret⟩ := hs.trap
  rw [trapResult_eq hret]
  rcases hX : RV32_Arch_Model.execute (preExec a) (instrAt a) with ⟨r, m⟩
  rw [hX] at hret
  simp only at hret
  subst hret
  unfold RV32_Arch_Model.try_step RV32_Arch_Model.run_hart_active
  simp only [withInc] at hint hf
  simp only [hint, hf]
  erw [hX]
  rfl

/-- **The step lemma for a step whose instruction traps.** Under `Rel`, Sail's `try_step` succeeds (not
waiting): its `execute` returns `RV32_Arch_Model`'s trap, its `handle_exception` enters it as `RV32_Arch_Model`'s does
(`Rel.handle_exception`), `tick_pc` moves the pc to the trap vector, and `minstret` is not counted. Its
state holds `trapResult a`, the frame kept. -/
theorem try_step_trap (h : Rel a s) (hs : StepTrap a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (trapResult a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  obtain ⟨s2, hrun, h2, hf2⟩ := run_hart_active_exec h1 hs.intr hs.fetch hs.exec n
  obtain ⟨v, e, hret⟩ := hs.trap
  rw [hret] at hrun
  obtain ⟨s3, hexc, h3, hf3⟩ := h2.handle_exception v e
  have h4 := h3.tickPC (handle_exception_nextPC_even _ v e)
  rw [trapResult_eq hret]
  refine ⟨_, ?_, h4, ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
    (hf3.trans (Frame.setModeled _ .PC _ (by simp)))⟩
  sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl, h.should_inc_minstret,
    h1.readReg .hart_state _ rfl, hrun, resToSail, bits_of_virtaddr, hexc, h3.readReg .hart_state _ rfl,
    LeanRV32IMC.Functions.tick_pc, h3.readReg .nextPC _ rfl, h4.readReg .PC _ rfl, pc_write_callback,
    h4.readReg .minstret_increment _ rfl, Bool.false_and, ext_post_step_hook]

/-- On a step whose instruction traps, the machine after the step is `trapResult`. -/
theorem stepNext_trap (hs : StepTrap a) (hinv : Inv a) : stepNext a = trapResult a := by
  simp only [stepNext, arch_try_step_trap hs hinv]

/-- **A step whose instruction traps is one the run theorems can take** (`StepAgree`). -/
theorem StepTrap.agree (hs : StepTrap a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_trap hs hinv]; exact arch_try_step_trap hs hinv
  sail := fun _ h n => by rw [stepNext_trap hs hinv]; exact try_step_trap h hs n

/-- A trap leaves HTIF alone: the machine after a trap step has `execute`'s HTIF. -/
theorem trapResult_htif {v : BitVec 32} {e : RV32_Arch_Model.ExceptionType}
    (hret : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Memory_Exception v e) :
    (trapResult a).htif = (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.htif := by
  rw [trapResult_eq hret]
  simp only [RV32_Arch_Model.tick_pc, RV32_Arch_Model.handle_exception, RV32_Arch_Model.exception_handler, arch_exception_delegatee,
    RV32_Arch_Model.trap_handler, RV32_Arch_Model.set_next_pc]

end LIFTRV32Sail.Sail_Bridge
