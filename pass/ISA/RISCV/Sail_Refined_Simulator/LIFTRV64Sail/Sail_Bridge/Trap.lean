/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: Sail's trap entry under `Rel`

Route 1's RV32 bridge (`LIFTRVSail/Sail_Bridge/Trap.lean`, its trap path) at RV64. The RV64 `Arch_Model`'s trap
functions (`Arch_Model/Trap.lean`) mirror Sail's (`SysControl.lean`, `SysExceptions.lean` of `LeanRV64IMAC`). Under
`Rel`:
- `exception_delegatee` gives Machine for every cause and privilege: `medeleg` is 0 and S is off
  (`Rel.exception_delegatee`, `arch_exception_delegatee`);
- `trap_handler` to Machine writes `mcause` (the interrupt bit 63, the cause), `mstatus` (MPIE := MIE, MIE := 0,
  MPP := the privilege), `mtval`, `mepc` and the privilege as `Arch_Model` does, and returns the trap vector
  (`prepare_trap_vector`, `tvec_addr_eq`); its callbacks (`track_trap`) look the register names up and change
  nothing; Zicfilp's `elp` save is skipped (`hartSupports Ext_Zicfilp` is false). `Rel.trap_handler` states it for an
  exception and for an interrupt;
- `exception_handler` on a trap (`Rel.exception_handler_trap`: any privilege, cause, value and pc),
  `handle_exception` (`Rel.handle_exception`: the trap of a fault at the pc, its value in `mtval`) and
  `handle_interrupt` (`Rel.handle_interrupt`: an interrupt taken to Machine): Sail's state is related to
  `Arch_Model`'s machine after the trap, and `nextPC` is the trap vector.

The models differ in one place: on a reserved `mtvec` mode `Arch_Model` jumps to 0, Sail stops with an internal
error (`prepare_trap_vector`). `Rel` excludes it (`Inv.mtvec`: the mode is 0 or 1), and no write stores a reserved
mode (`legalize_tvec` keeps the old one). Sail's other assertions on the path (delegation to Supervisor, the User
and virtual privileges in `trap_handler`) are unreachable: the delegatee is always Machine. After a trap `Inv`
holds (Machine mode, MPP the privilege the trap was taken from, Machine or User, MPRV and `mtvec` untouched), and the
trap vector is
even (`prepare_trap_vector_even`, `handle_exception_nextPC_even`, `handle_interrupt_nextPC_even`), so the step's
`tick_pc` keeps `Inv` (`Rel.tickPC`).

Sail's monad is stepped by rewriting (`csr_rw`, `Csr.lean`); its reads after its own writes go through the
register map (`readReg_eq`, `setReg_get_same`, `setReg_get_ne`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Csr

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

variable {a : Arch_Model.Machine} {s : St}

/-! ## The trap vector -/

/-- Sail's `tvec_addr` is `Arch_Model`'s, for every `mtvec` and cause. -/
theorem tvec_addr_eq (m c : BitVec 64) : LeanRV64IMAC.Functions.tvec_addr m c = Arch_Model.tvec_addr m c := by
  unfold LeanRV64IMAC.Functions.tvec_addr Arch_Model.tvec_addr
  simp only [_get_Mtvec_Base, _get_Mtvec_Mode, Arch_Model._get_Mtvec_Base, Arch_Model._get_Mtvec_Mode,
    _get_Mcause_IsInterrupt, Arch_Model._get_Mcause_IsInterrupt, _get_Mcause_Cause, Arch_Model._get_Mcause_Cause,
    Sail.BitVec.extractLsb, Sail.shiftl, zero_extend, Sail.BitVec.zeroExtend]
  rcases bv2_cases (m.extractLsb 1 0) with hb | hb | hb | hb <;> rw [hb] <;> rfl

/-- Under the invariants the trap vector exists: `mtvec`'s mode is direct or vectored, never reserved (where Sail
stops with an internal error and `Arch_Model` jumps to 0). -/
theorem tvec_addr_ne_none {t : BitVec 64}
    (hm : Arch_Model._get_Mtvec_Mode t = 0b00#2 ∨ Arch_Model._get_Mtvec_Mode t = 0b01#2) (c : BitVec 64) :
    Arch_Model.tvec_addr t c ≠ none := by
  unfold Arch_Model.tvec_addr
  rcases hm with hm | hm
  · have hd : Arch_Model.trapVectorMode_of_bits (Arch_Model._get_Mtvec_Mode t) = .TV_Direct := by rw [hm]; rfl
    simp only [hd]; simp
  · have hv : Arch_Model.trapVectorMode_of_bits (Arch_Model._get_Mtvec_Mode t) = .TV_Vector := by rw [hm]; rfl
    simp only [hv]; split <;> simp

/-- Bit 0 of a sum of two even doublewords is 0. -/
theorem add_bit0_64 (x y : BitVec 64) (hx : x.getLsbD 0 = false) (hy : y.getLsbD 0 = false) :
    (x + y).getLsbD 0 = false := by
  have hx' : x.toNat % 2 = 0 := by
    rw [BitVec.getLsbD] at hx; simp [Nat.testBit] at hx; omega
  have hy' : y.toNat % 2 = 0 := by
    rw [BitVec.getLsbD] at hy; simp [Nat.testBit] at hy; omega
  rw [BitVec.getLsbD]; simp [Nat.testBit, BitVec.toNat_add]; omega

/-- The trap vector is even: its low two bits are 0 (direct: the base; vectored: the base plus 4 times the
cause), and `Arch_Model`'s 0 for a reserved mode too. -/
theorem prepare_trap_vector_even (m : Arch_Model.Machine) (p : LIFTRV.Priv) (c : BitVec 64) :
    (Arch_Model.prepare_trap_vector m p c).getLsbD 0 = false := by
  unfold Arch_Model.prepare_trap_vector Arch_Model.tvec_addr
  have hb : (Arch_Model._get_Mtvec_Base m.csr.mtvec ++ 0b00#2 : BitVec 64).getLsbD 0 = false := by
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

/-! ## The delegatee: Machine -/

/-- `Arch_Model`'s delegatee is Machine: S is off. -/
theorem arch_exception_delegatee (e : Arch_Model.ExceptionType) (p : LIFTRV.Priv) :
    Arch_Model.exception_delegatee a e p = .machine := by
  cases p <;> rfl

/-- Sail's `exception_delegatee` under `Rel`: Machine, for every cause and privilege (`medeleg` is 0, S is off),
the state unchanged. -/
theorem Rel.exception_delegatee (h : Rel a s) (e : Arch_Model.ExceptionType) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.exception_delegatee (excToSail e) (privToSail p) s = .ok .Machine s := by
  csr_rw [LeanRV64IMAC.Functions.exception_delegatee, h.readReg .medeleg _ rfl, h.cE_S, Bool.false_and]
  cases p <;> rfl

/-! ## The trap's callbacks

`track_trap` (Sail's `SysControl.lean`) looks the names of the registers a trap writes up in Sail's CSR name map
(`csr_name_map_backwards`, a string match): all four are there (`mstatus`: `csr_name_mstatus`, `Csr.lean`), so no
assertion fails. -/

theorem csr_name_mcause : csr_name_map_backwards "mcause" s = .ok 0x342#12 s := rfl
theorem csr_name_mtval : csr_name_map_backwards "mtval" s = .ok 0x343#12 s := rfl
theorem csr_name_mepc : csr_name_map_backwards "mepc" s = .ok 0x341#12 s := rfl

/-! ## `trap_handler` to Machine -/

theorem tval_eq (info : Option (BitVec 64)) : LeanRV64IMAC.Functions.tval info = Arch_Model.tval info := by
  cases info <;> rfl

theorem get_Mstatus_MIE_eq (v : BitVec 64) :
    LeanRV64IMAC.Functions._get_Mstatus_MIE v = Arch_Model._get_Mstatus_MIE v := rfl

/-- **`trap_handler` to Machine, Sail = `Arch_Model`, under `Rel`.** Sail writes `mcause` (the interrupt bit, then the
cause), `mstatus` (MPIE := MIE, MIE := 0, MPP := the privilege), `mtval`, `mepc` and the privilege, each as
`Arch_Model` does; its callbacks change nothing; it returns `Arch_Model`'s trap vector. The state is related to
`Arch_Model`'s machine after the trap (the invariants kept: Machine mode, MPP 0b00 or 0b11, MPRV and `mtvec`
untouched). For
an exception (`intr` false) and for an interrupt. -/
theorem Rel.trap_handler (h : Rel a s) (intr : Bool) (c : BitVec 6) (pc : BitVec 64) (info : Option (BitVec 64)) :
    ∃ s', LeanRV64IMAC.Functions.trap_handler .Machine intr c pc info none s =
        .ok (Arch_Model.trap_handler a .machine intr c pc info).1 s' ∧
      Rel (Arch_Model.trap_handler a .machine intr c pc info).2 s' := by
  have hinv := h.inv
  -- `Arch_Model`'s values, in the order Sail writes them
  generalize hmc1 : Arch_Model.updateSubrange a.csr.mcause 63 63 (Arch_Model.bool_to_bits intr) = mc1
  generalize hmc2 : Arch_Model.updateSubrange mc1 62 0 (c.zeroExtend 63) = mc2
  generalize hms1 : Arch_Model.updateSubrange a.csr.mstatus 7 7 (Arch_Model._get_Mstatus_MIE a.csr.mstatus) = ms1
  generalize hms2 : Arch_Model.updateSubrange ms1 3 3 0#1 = ms2
  generalize hms3 : Arch_Model.updateSubrange ms2 12 11 (Arch_Model.privLevel_to_bits a.priv) = ms3
  -- MPP and MPRV through the three `mstatus` writes: the invariants hold after each
  have mpp1 : Arch_Model._get_Mstatus_MPP ms1 = Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    rw [← hms1]; exact extract_update_disjoint _ 7 7 12 11 _ (by omega) (by omega) (by omega)
  have mpp2 : Arch_Model._get_Mstatus_MPP ms2 = Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    rw [← hms2, ← mpp1]; exact extract_update_disjoint _ 3 3 12 11 _ (by omega) (by omega) (by omega)
  have mpp3 : Arch_Model._get_Mstatus_MPP ms3 = Arch_Model.privLevel_to_bits a.priv := by
    rw [← hms3]; exact extract_update_same _ 12 11 _ (by omega) (by omega)
  have mprv1 : Arch_Model._get_Mstatus_MPRV ms1 = Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    rw [← hms1]; exact extract_update_disjoint _ 7 7 17 17 _ (by omega) (by omega) (by omega)
  have mprv2 : Arch_Model._get_Mstatus_MPRV ms2 = Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    rw [← hms2, ← mprv1]; exact extract_update_disjoint _ 3 3 17 17 _ (by omega) (by omega) (by omega)
  have mprv3 : Arch_Model._get_Mstatus_MPRV ms3 = Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    rw [← hms3, ← mprv2]; exact extract_update_disjoint _ 12 11 17 17 _ (by omega) (by omega) (by omega)
  have hmpp3 : Arch_Model._get_Mstatus_MPP ms3 = 0b00#2 ∨ Arch_Model._get_Mstatus_MPP ms3 = 0b11#2 := by
    rw [mpp3]
    cases hp : a.priv
    · exact Or.inl rfl
    · exact absurd hp hinv.priv
    · exact Or.inr rfl
  -- `Rel` after each of Sail's eight writes
  have h1 := h.setReg .mcause mc1 (a' := { a with csr := { a.csr with mcause := mc1 } }) rfl (by expect_ne) rfl rfl
    (hinv.congr rfl rfl rfl hinv.pc0)
  have h2 := h1.setReg .mcause mc2 (a' := { a with csr := { a.csr with mcause := mc2 } }) rfl (by expect_ne) rfl
    rfl (hinv.congr rfl rfl rfl hinv.pc0)
  have h3 := h2.setReg .mstatus ms1 (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms1 } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, mpp1 ▸ hinv.mpp, mprv1 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h4 := h3.setReg .mstatus ms2 (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms2 } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, mpp2 ▸ hinv.mpp, mprv2 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h5 := h4.setReg .mstatus ms3 (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms3 } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, hmpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h6 := h5.setReg .mtval (Arch_Model.tval info)
    (a' := { a with csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := Arch_Model.tval info } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, hmpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h7 := h6.setReg .mepc pc
    (a' := { a with
      csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := Arch_Model.tval info, mepc := pc } }) rfl
    (by expect_ne) rfl rfl ⟨hinv.priv, hmpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h8 := h7.setReg .cur_privilege .Machine
    (a' := { a with
      csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := Arch_Model.tval info, mepc := pc },
      priv := .machine }) rfl
    (by expect_ne) rfl rfl ⟨machine_ne_supervisor, hmpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have harch1 : (Arch_Model.trap_handler a .machine intr c pc info).2 =
      { a with
        csr := { a.csr with mcause := mc2, mstatus := ms3, mtval := Arch_Model.tval info, mepc := pc },
        priv := .machine } := by
    subst hmc1 hmc2 hms1 hms2 hms3; rfl
  have harch2 : (Arch_Model.trap_handler a .machine intr c pc info).1 =
      Arch_Model.prepare_trap_vector (Arch_Model.trap_handler a .machine intr c pc info).2 .machine mc2 := by
    subst hmc1 hmc2 hms1 hms2 hms3; rfl
  rw [harch2, harch1]
  refine ⟨_, ?_, h8⟩
  -- Sail's side, stepped by rewriting; its reads after its own writes through the register map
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
  unfold Arch_Model.prepare_trap_vector
  rcases ht : Arch_Model.tvec_addr a.csr.mtvec mc2 with _ | epc
  · exact absurd ht (tvec_addr_ne_none hinv.mtvec mc2)
  · rfl

/-! ## `exception_handler` on a trap, `handle_exception` -/

theorem exceptionType_bits_eq (e : Arch_Model.ExceptionType) :
    LeanRV64IMAC.Functions.exceptionType_bits_forwards (excToSail e) = Arch_Model.exceptionType_bits_forwards e := by
  cases e <;> rfl

/-- **Sail's `exception_handler` on a trap is `Arch_Model`'s, under `Rel`**, for every privilege `p` the trap is
taken from, every cause and value, every pc: Sail returns `Arch_Model`'s trap vector, in a state related to
`Arch_Model`'s machine after the trap (`mcause`, `mepc`, `mtval`, `mstatus`, the privilege). The delegatee is
Machine (`medeleg` is 0, S is off). -/
theorem Rel.exception_handler_trap (h : Rel a s) (p : LIFTRV.Priv) (ex : Arch_Model.sync_exception)
    (pc : BitVec 64) :
    ∃ s', LeanRV64IMAC.Functions.exception_handler (privToSail p) (ctlToSail (.CTL_TRAP ex)) pc s =
        .ok (Arch_Model.exception_handler a p (.CTL_TRAP ex) pc).1 s' ∧
      Rel (Arch_Model.exception_handler a p (.CTL_TRAP ex) pc).2 s' := by
  obtain ⟨s', e, hr⟩ := h.trap_handler false (Arch_Model.exceptionType_bits_forwards ex.trap) pc ex.excinfo
  have harch : Arch_Model.exception_handler a p (.CTL_TRAP ex) pc =
      Arch_Model.trap_handler a .machine false (Arch_Model.exceptionType_bits_forwards ex.trap) pc ex.excinfo := by
    simp only [Arch_Model.exception_handler, arch_exception_delegatee]
  rw [harch]
  refine ⟨s', ?_, hr⟩
  csr_rw [LeanRV64IMAC.Functions.exception_handler, ctlToSail, h.exception_delegatee, exceptionType_bits_eq, e]

/-- Sail's `set_next_pc` writes `nextPC`. -/
theorem set_next_pc_setReg (v : BitVec 64) (s : St) :
    LeanRV64IMAC.Functions.set_next_pc v s = .ok () (s.setReg .nextPC v) :=
  set_next_pc_i s v

/-- The trap vector `handle_exception` jumps to is even. -/
theorem handle_exception_nextPC_even (m : Arch_Model.Machine) (v : BitVec 64) (e : Arch_Model.ExceptionType) :
    (Arch_Model.handle_exception m v e).nextPC.getLsbD 0 = false := by
  simp only [Arch_Model.handle_exception, Arch_Model.exception_handler, arch_exception_delegatee,
    Arch_Model.trap_handler, Arch_Model.set_next_pc]
  exact prepare_trap_vector_even _ _ _

/-- **Sail's `handle_exception` is `Arch_Model`'s, under `Rel`**: the trap of an exception `e` with value `v`
(`mtval`) at the pc, taken from the current privilege. Sail's state is related to `Arch_Model`'s machine after the
trap, with `nextPC` the trap vector. -/
theorem Rel.handle_exception (h : Rel a s) (v : BitVec 64) (e : Arch_Model.ExceptionType) :
    ∃ s', LeanRV64IMAC.Functions.handle_exception v (excToSail e) s = .ok () s' ∧
      Rel (Arch_Model.handle_exception a v e) s' := by
  obtain ⟨s1, e1, h1⟩ := h.exception_handler_trap a.priv { trap := e, excinfo := some v } a.pc
  refine ⟨_, ?_, h1.setNextPC _⟩
  have hx : xtval_exception_value (excToSail e) v = some v := by cases e <;> rfl
  simp only [ctlToSail] at e1
  csr_rw [LeanRV64IMAC.Functions.handle_exception, h.readReg .cur_privilege _ rfl, h.readReg .PC _ rfl, hx, e1,
    set_next_pc_setReg]
  rfl

/-! ## `handle_interrupt` -/

/-- Sail's interrupt type of `Arch_Model`'s. -/
def intrToSail : Arch_Model.InterruptType → InterruptType
  | .I_S_Software => .I_S_Software
  | .I_M_Software => .I_M_Software
  | .I_S_Timer => .I_S_Timer
  | .I_M_Timer => .I_M_Timer
  | .I_S_External => .I_S_External
  | .I_M_External => .I_M_External

theorem interruptType_bits_eq (i : Arch_Model.InterruptType) :
    LeanRV64IMAC.Functions.interruptType_bits_forwards (intrToSail i) = Arch_Model.interruptType_bits_forwards i := by
  cases i <;> rfl

/-- The trap vector `handle_interrupt` to Machine jumps to is even. -/
theorem handle_interrupt_nextPC_even (m : Arch_Model.Machine) (i : Arch_Model.InterruptType) :
    (Arch_Model.handle_interrupt m i .machine).nextPC.getLsbD 0 = false := by
  simp only [Arch_Model.handle_interrupt, Arch_Model.trap_handler, Arch_Model.set_next_pc]
  exact prepare_trap_vector_even _ _ _

/-- **Sail's `handle_interrupt` to Machine is `Arch_Model`'s, under `Rel`**: the trap of interrupt `i` at the pc
(`mcause` with the interrupt bit, no `mtval` value). Sail's state is related to `Arch_Model`'s machine after the
trap, with `nextPC` the trap vector. Every interrupt is taken to Machine here (`mideleg` is 0:
`arch_dispatchInterrupt_machine`, `Clock.lean`). -/
theorem Rel.handle_interrupt (h : Rel a s) (i : Arch_Model.InterruptType) :
    ∃ s', LeanRV64IMAC.Functions.handle_interrupt (intrToSail i) .Machine s = .ok () s' ∧
      Rel (Arch_Model.handle_interrupt a i .machine) s' := by
  obtain ⟨s1, e1, h1⟩ := h.trap_handler true (Arch_Model.interruptType_bits_forwards i) a.pc none
  refine ⟨_, ?_, h1.setNextPC _⟩
  csr_rw [LeanRV64IMAC.Functions.handle_interrupt, h.readReg .PC _ rfl, interruptType_bits_eq, e1,
    set_next_pc_setReg]
  rfl

end LIFTRV64Sail.Sail_Bridge
