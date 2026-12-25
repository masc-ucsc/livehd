/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: Sail's CSRs and MRET under `Rel` (milestone M4: CSR and system instructions)

`RV32_Arch_Model`'s CSR functions (`RV32_Arch_Model/Csr.lean`) mirror Sail's (`SysControl.lean`, `ZicsrInsts.lean`, `SysRegs.lean`,
`SysExceptions.lean`). This module proves each equal to Sail's under `Rel`:
- **The access check** (`Rel.checkCsr`), for every CSR number: Sail's `is_CSR_accessible` is a match on 60
  literal numbers and the PMP ranges. On the 60 both models compute the same value (the extensions S, U, F, V,
  Smcntrpmf, Zkr are off, Zicntr on; `counter_enabled` reads `mcounteren` = 0); outside them both say `false`
  (Sail's is then `pure false`, an equation of actions, by `split`; the PMP ranges ask `0 > _`).
- **Reads** (`Rel.readCsr`): where `RV32_Arch_Model`'s check passes, the CSR is one of the 27 accessible here
  (`check_CSR_mem`), and Sail reads it as `RV32_Arch_Model` does.
- **Writes** (`Rel.writeCsr`): where `RV32_Arch_Model`'s write check passes, the CSR is one of the 16 writable here, and
  Sail's write (with its legalization: `legalize_misa`, which reads `nextPC`; `legalize_mstatus`; `legalize_mie`;
  `legalize_mip`; `legalize_tvec`; `legalize_mcountinhibit`; `legalize_xepc`) leaves a state related to
  `RV32_Arch_Model`'s machine after the write, frame kept. `Inv` holds after it: `legalize_mstatus` makes MPP 0b11 and
  MPRV 0 (U and S are off), `legalize_tvec` keeps a direct or vectored mode, the pc is not written.
- **MRET** (`Rel.exception_handler_mret`): Sail's `exception_handler … CTL_MRET` (MIE := MPIE, MPIE := 1, the
  privilege := MPP, MPP := Machine, MPRV := 0 when not Machine, the `mstatus` callbacks, `align_pc mepc`)
  returns `RV32_Arch_Model`'s pc in a state related to `RV32_Arch_Model`'s machine after MRET. `Inv` holds after it: MPP was 0b00
  or 0b11 (`Inv.mpp`), so the privilege is User or Machine, never Sail's internal error on 0b10.

The CSR callbacks (`csr_id_read_callback`, `csr_id_write_callback`) look the CSR's name up (`pure`) and change
nothing.

Sail's monad is stepped by rewriting (`csr_rw`: a `bind` applied to a state is `bindR` of the first action's
result, proved once on an abstract action, as `Device.lean`'s `bind_apply`, which comes later in the import
order). No proof here unfolds `bind` or `EStateM.bind`.

Imported by `ISemSail.lean`: the simulation (`sailSim`) uses these lemmas. Built by lake only: it imports the
Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.StepBase

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

/-! ## Sail's monad, by rewriting -/

/-- What Sail's `bind` does with the first action's result (`Device.lean`'s `bindRes`, restated here: this
module comes before `Device.lean`). -/
def bindR {α β : Type} (r : EStateM.Result (Sail.Error exception) St α) (f : α → SailM β) :
    EStateM.Result (Sail.Error exception) St β :=
  match r with
  | .ok a s' => f a s'
  | .error e s' => .error e s'

/-- A `bind` applied to a state (proved once on an abstract action; the proofs below rewrite with it). -/
theorem bindR_apply {α β : Type} (x : SailM α) (f : α → SailM β) (s : St) : (x >>= f) s = bindR (x s) f := by
  show EStateM.bind x f s = _
  cases h : x s <;> simp only [EStateM.bind, h, bindR]

theorem bindR_ok {α β : Type} (a : α) (s : St) (f : α → SailM β) : bindR (.ok a s) f = f a s := rfl

theorem bindR_error {α β : Type} (e : Sail.Error exception) (s : St) (f : α → SailM β) :
    bindR (.error e s) f = .error e s := rfl

theorem bindR_ite {α β : Type} {c : Prop} {inst : Decidable c} (x y : EStateM.Result (Sail.Error exception) St α)
    (f : α → SailM β) : bindR (@ite _ c inst x y) f = @ite _ c inst (bindR x f) (bindR y f) := by
  cases inst <;> rfl

theorem csr_map_apply {α β : Type} (f : α → β) (x : SailM α) (s : St) :
    (f <$> x) s = bindR (x s) (fun a => pure (f a)) := by
  rw [← bindR_apply]
  exact congrFun (map_eq_pure_bind f x) s

theorem csr_ite_apply {ε σ α : Type} {c : Prop} {inst : Decidable c} (f g : EStateM ε σ α) (x : σ) :
    (@ite _ c inst f g) x = @ite _ c inst (f x) (g x) := by
  cases inst <;> rfl

theorem csr_pure_apply {α : Type} (a : α) (s : St) : (pure a : SailM α) s = .ok a s := rfl

/-- `simp only` with the rewriting lemmas for Sail's monad. Extra lemmas go in the brackets. -/
syntax "csr_rw" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| csr_rw [$args,*]) => `(tactic| simp only [bindR_apply, bindR_ok, bindR_error, bindR_ite,
      csr_map_apply, csr_pure_apply, Sail.readReg, Sail.writeReg, writeReg_eq, ↓csr_ite_apply,
      get_config_print_platform, Bool.false_eq_true, ite_false, ite_true, ↓reduceIte, $args,*])

/-- An action equal to `pure b` applied to any state. -/
theorem apply_of_eq_pure {α : Type} {m : SailM α} {b : α} (h : m = pure b) (s : St) : m s = .ok b s := by
  rw [h]; rfl

variable {a : RV32_Arch_Model.Machine} {s : St}

/-! ## The extensions the access check asks about -/

theorem Rel.cE_F (h : Rel a s) : currentlyEnabled .Ext_F s = .ok false s := by ce_simp h
theorem Rel.cE_V (h : Rel a s) : currentlyEnabled .Ext_V s = .ok false s := by ce_simp h
theorem Rel.cE_Zfinx (h : Rel a s) : currentlyEnabled .Ext_Zfinx s = .ok false s := by ce_simp h
theorem Rel.cE_Smcntrpmf (h : Rel a s) : currentlyEnabled .Ext_Smcntrpmf s = .ok false s := by ce_simp h
theorem Rel.cE_Zkr (h : Rel a s) : currentlyEnabled .Ext_Zkr s = .ok false s := by ce_simp h
theorem Rel.cE_Zicntr (h : Rel a s) : currentlyEnabled .Ext_Zicntr s = .ok true s := by ce_simp h

/-- Sail's `counter_enabled` under `Rel`: `mcounteren` and `scounteren` are 0, S is off. -/
theorem Rel.counterEnabled (h : Rel a s) (i : Nat) (p : LIFTRV.Priv) :
    LeanRV32IMC.Functions.counter_enabled i (privToSail p) s = .ok (RV32_Arch_Model.counter_enabled a i p) s := by
  cases p <;> csr_rw [LeanRV32IMC.Functions.counter_enabled, feature_enabled_for_priv, h.readReg .mcounteren _ rfl,
    h.readReg .scounteren _ rfl, h.cE_S, privToSail, RV32_Arch_Model.counter_enabled, RV32_Arch_Model.feature_enabled_for_priv,
    RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, LeanRV32IMC.Functions.not] <;> rfl

/-! ## The access check, for every CSR number -/

/-- The CSR numbers `is_CSR_accessible` names (both models): its 35 first cases and the 25 after the PMP
ranges. Every other number is not accessible. -/
def csrNamed : List (BitVec 12) :=
  [0x301#12, 0x300#12, 0x310#12, 0x747#12, 0x757#12, 0x30A#12, 0x31A#12, 0x10A#12, 0x304#12, 0x344#12, 0x302#12, 0x312#12, 0x303#12, 0x342#12, 0x343#12,
   0x340#12, 0x106#12, 0x306#12, 0x320#12, 0xF11#12, 0xF12#12, 0xF13#12, 0xF14#12, 0xF15#12, 0x100#12, 0x144#12, 0x104#12, 0x140#12, 0x142#12, 0x143#12,
   0x7A0#12, 0x105#12, 0x141#12, 0x305#12, 0x341#12,
   0x001#12, 0x002#12, 0x003#12, 0x008#12, 0x009#12, 0x00A#12, 0x00F#12, 0xC20#12, 0xC21#12, 0xC22#12, 0x321#12, 0x721#12, 0x322#12, 0x722#12, 0x180#12,
   0xC00#12, 0xC01#12, 0xC02#12, 0xC80#12, 0xC81#12, 0xC82#12, 0xB00#12, 0xB02#12, 0xB80#12, 0xB82#12]


/-- Outside the named numbers Sail's check is `pure false`, whatever the state: its literal cases do not
apply, the PMP ranges ask for more than `sys_pmp_count` = 0 entries, and the last case is `false`. -/
theorem sail_is_CSR_accessible_off (c : BitVec 12) (p : Privilege) (w : Bool) (hc : c ∉ csrNamed) :
    LeanRV32IMC.Functions.is_CSR_accessible c p w = pure false := by
  unfold LeanRV32IMC.Functions.is_CSR_accessible
  dsimp only
  split
  case h_36 =>
    rename_i heq
    simp only [Prod.mk.injEq] at heq
    obtain ⟨rfl, -, -⟩ := heq
    simp only [sys_pmp_count, LeanRV32IMC.Functions.xlen]
    split
    · congr 1
    split
    · congr 1
    split
    · congr 1
    split
    · congr 1
    split
    · congr 1
    split
    case h_26 => rfl
    all_goals
      rename_i heq
      simp only [Prod.mk.injEq] at heq
      obtain ⟨rfl, -, -⟩ := heq
      exact absurd (by decide) hc
  all_goals
    rename_i heq
    simp only [Prod.mk.injEq] at heq
    obtain ⟨rfl, -, -⟩ := heq
    exact absurd (by decide) hc

/-- Outside the named numbers `RV32_Arch_Model`'s check is `false`. -/
theorem arch_is_CSR_accessible_off (a : RV32_Arch_Model.Machine) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool)
    (hc : c ∉ csrNamed) : RV32_Arch_Model.is_CSR_accessible a c p w = false := by
  unfold RV32_Arch_Model.is_CSR_accessible
  split
  case h_36 =>
    dsimp only
    simp only [RV32_Arch_Model.sys_pmp_count]
    split
    · simp
    split
    · simp
    split
    · simp
    split
    · simp
    split
    · simp
    split
    case h_26 => rfl
    all_goals exact absurd (by decide) hc
  all_goals exact absurd (by decide) hc

/-- **Sail's `is_CSR_accessible` is `RV32_Arch_Model`'s, under `Rel`, for every CSR number**, privilege and write flag.
Off the named numbers both are `false` (`sail_is_CSR_accessible_off`, `arch_is_CSR_accessible_off`); on them
Sail's reads under `Rel` give `RV32_Arch_Model`'s values (S, U, F, V, Smcntrpmf, Zkr off, Zicntr on, `counter_enabled`). -/
theorem Rel.isCsrAccessible (h : Rel a s) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) :
    LeanRV32IMC.Functions.is_CSR_accessible c (privToSail p) w s = .ok (RV32_Arch_Model.is_CSR_accessible a c p w) s := by
  by_cases hc : c ∈ csrNamed
  case neg => rw [sail_is_CSR_accessible_off c _ w hc, arch_is_CSR_accessible_off a c p w hc]; rfl
  suffices H : ∀ m, m = LeanRV32IMC.Functions.is_CSR_accessible c (privToSail p) w →
      m s = .ok (RV32_Arch_Model.is_CSR_accessible a c p w) s from H _ rfl
  intro m hm
  unfold LeanRV32IMC.Functions.is_CSR_accessible at hm
  dsimp only at hm
  split at hm
  case h_36 =>
    -- the fallback: one of the 25 numbers after the PMP ranges
    rename_i heq
    simp only [Prod.mk.injEq] at heq
    obtain ⟨rfl, rfl, rfl⟩ := heq
    subst hm
    simp only [csrNamed, List.mem_cons, List.mem_nil_iff, or_false] at hc
    repeat' (rcases hc with rfl | hc)
    all_goals first
      | (exfalso; simp_all; done)
      | (csr_rw [Sail.BitVec.extractLsb, Nat.reduceSub, Nat.reduceAdd, BitVec.reduceExtractLsb, BitVec.reduceExtractLsb',
          BitVec.reduceBEq, sys_pmp_count, LeanRV32IMC.Functions.xlen, h.cE_S, h.cE_U, h.cE_Zkr,
          h.cE_F, h.cE_V, h.cE_Zfinx, h.cE_Smcntrpmf, h.cE_Zicntr, h.counterEnabled, h.readReg .mstatus _ rfl,
          hartSupports, LeanRV32IMC.Functions.not]
         rfl)
  all_goals
    rename_i heq
    simp only [Prod.mk.injEq] at heq
    obtain ⟨rfl, -, -⟩ := heq
    subst hm
    csr_rw [h.cE_S, h.cE_U, h.cE_Zkr, h.cE_F, h.cE_V, h.cE_Zfinx, h.cE_Smcntrpmf, h.cE_Zicntr,
      LeanRV32IMC.Functions.xlen, hartSupports]
    rfl

/-- Sail's `privLevel_to_bits` of `RV32_Arch_Model`'s privilege is `RV32_Arch_Model`'s. -/
theorem privLevel_to_bits_privToSail (p : LIFTRV.Priv) :
    LeanRV32IMC.Functions.privLevel_to_bits (privToSail p) = RV32_Arch_Model.privLevel_to_bits p := by
  cases p <;> rfl

/-- **Sail's `check_CSR` is `RV32_Arch_Model`'s, under `Rel`**, for every CSR number, privilege and write flag: the
privilege suffices, a read-only CSR is not written, and the CSR is accessible (`Rel.isCsrAccessible`). -/
theorem Rel.checkCsr (h : Rel a s) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) :
    LeanRV32IMC.Functions.check_CSR c (privToSail p) w s = .ok (RV32_Arch_Model.check_CSR a c p w) s := by
  csr_rw [LeanRV32IMC.Functions.check_CSR, h.isCsrAccessible, check_CSR_priv, check_CSR_access, csrPriv,
    csrAccess, RV32_Arch_Model.check_CSR, RV32_Arch_Model.check_CSR_priv, RV32_Arch_Model.check_CSR_access, RV32_Arch_Model.csrPriv, RV32_Arch_Model.csrAccess,
    privLevel_to_bits_privToSail, zopz0zKzJ_u_eq, Sail.BitVec.extractLsb, LeanRV32IMC.Functions.not]
  rfl

/-! ## The CSRs accessible here, and those writable -/

/-- The 27 CSRs `RV32_Arch_Model`'s check accepts (for some privilege and write flag): misa, mstatus, mstatush, mie, mip,
mcause, mtval, mscratch, mcountinhibit, the five machine information CSRs, tselect, mtvec, mepc, the counters
(cycle, time, instret and their high halves; mcycle, minstret and theirs). -/
def csrAcc : List (BitVec 12) :=
  [0x301#12, 0x300#12, 0x310#12, 0x304#12, 0x344#12, 0x342#12, 0x343#12, 0x340#12, 0x320#12, 0xF11#12,
   0xF12#12, 0xF13#12, 0xF14#12, 0xF15#12, 0x7A0#12, 0x305#12, 0x341#12, 0xC00#12, 0xC01#12, 0xC02#12,
   0xC80#12, 0xC81#12, 0xC82#12, 0xB00#12, 0xB02#12, 0xB80#12, 0xB82#12]

/-- The 16 CSRs among them that may be written (bits 11..10 not `0b11`). -/
def csrWritable : List (BitVec 12) :=
  [0x301#12, 0x300#12, 0x310#12, 0x304#12, 0x344#12, 0x342#12, 0x343#12, 0x340#12, 0x320#12, 0x7A0#12,
   0x305#12, 0x341#12, 0xB00#12, 0xB02#12, 0xB80#12, 0xB82#12]

/-- A CSR `RV32_Arch_Model`'s check accepts is one of `csrAcc`. -/
theorem check_CSR_mem {c : BitVec 12} {p : LIFTRV.Priv} {w : Bool} (hc : RV32_Arch_Model.check_CSR a c p w = true) :
    c ∈ csrAcc := by
  by_cases hn : c ∈ csrNamed
  case neg =>
    simp only [RV32_Arch_Model.check_CSR, arch_is_CSR_accessible_off a c p w hn, Bool.and_false] at hc
    exact absurd hc (by decide)
  simp only [csrNamed, List.mem_cons, List.mem_nil_iff, or_false] at hn
  repeat' (rcases hn with rfl | hn)
  all_goals first
    | (decide; done)
    | (exfalso; revert hc; cases p <;> cases w <;> exact Bool.false_ne_true)

/-- A CSR `RV32_Arch_Model`'s check accepts for a write is one of `csrWritable`. -/
theorem check_CSR_write_mem {c : BitVec 12} {p : LIFTRV.Priv} (hc : RV32_Arch_Model.check_CSR a c p true = true) :
    c ∈ csrWritable := by
  have hm := check_CSR_mem hc
  simp only [csrAcc, List.mem_cons, List.mem_nil_iff, or_false] at hm
  repeat' (rcases hm with rfl | hm)
  all_goals first
    | (decide; done)
    | (exfalso; revert hc; cases p <;> exact Bool.false_ne_true)

/-! ## Reads, and the CSR callbacks -/

/-- **Sail's `read_CSR` is `RV32_Arch_Model`'s, under `Rel`**, on the 27 accessible CSRs: a register `Rel` relates (or a
constant it fixes), a half of `mstatus` or of a 64-bit counter, `~~~tselect`, `mtvec`, and `mepc` through
`align_pc` (C on or off, `Rel.cE_Zca`). State unchanged. -/
theorem Rel.readCsr (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrAcc) :
    LeanRV32IMC.Functions.read_CSR c s = .ok (RV32_Arch_Model.read_CSR a c) s := by
  suffices H : ∀ m, m = LeanRV32IMC.Functions.read_CSR c → m s = .ok (RV32_Arch_Model.read_CSR a c) s from H _ rfl
  intro m hm
  unfold LeanRV32IMC.Functions.read_CSR at hm
  split at hm
  all_goals subst hm
  case h_36 =>
    -- the fallback: one of the 10 counters after the PMP ranges
    simp only [csrAcc, List.mem_cons, List.mem_nil_iff, or_false] at hc
    repeat' (rcases hc with rfl | hc)
    all_goals first
      | (exfalso; simp_all; done)
      | (csr_rw [Sail.BitVec.extractLsb, Nat.reduceSub, Nat.reduceAdd, BitVec.reduceExtractLsb,
          BitVec.reduceExtractLsb', BitVec.reduceBEq, Bool.false_and, Bool.and_false, LeanRV32IMC.Functions.xlen,
          h.readReg .mcycle _ rfl, h.readReg .mtime _ rfl, h.readReg .minstret _ rfl, Int.reduceSub, Int.reduceToNat]
         rfl)
  all_goals first
    | (exfalso; revert hc; decide)
    | (csr_rw [h.readReg .misa _ rfl, h.readReg .mstatus _ rfl, h.readReg .mie _ rfl,
        h.readReg .mip _ rfl, h.readReg .mcause _ rfl, h.readReg .mtval _ rfl, h.readReg .mscratch _ rfl,
        h.readReg .mcountinhibit _ rfl, h.readReg .mvendorid _ rfl, h.readReg .marchid _ rfl, h.readReg .mimpid _ rfl,
        h.readReg .mhartid _ rfl, h.readReg .mconfigptr _ rfl, h.readReg .tselect _ rfl, h.readReg .mtvec _ rfl,
        h.readReg .mepc _ rfl, get_mtvec, get_xepc, LeanRV32IMC.Functions.align_pc, h.cE_Zca, update0_eq,
        updateSubrange_eq, Sail.BitVec.extractLsb, Int.reduceSub, Int.reduceToNat, zero_extend,
        Sail.BitVec.zeroExtend, LeanRV32IMC.Functions.xlen, BitVec.zeroExtend, BitVec.setWidth_eq, zeros]
       first
        | rfl
        | (simp only [RV32_Arch_Model.read_CSR, RV32_Arch_Model.get_xepc, RV32_Arch_Model.align_pc]; split <;> rfl))

/-- Sail's callback after a CSR read looks the CSR's name up and changes nothing (the 27 accessible CSRs). -/
theorem csr_id_read_callback_ok {c : BitVec 12} (hc : c ∈ csrAcc) (v : BitVec 32) (s : St) :
    csr_id_read_callback c v s = .ok () s := by
  simp only [csrAcc, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals rfl

/-- Sail's callback after a CSR write looks the CSR's name up and changes nothing. -/
theorem csr_id_write_callback_ok {c : BitVec 12} (hc : c ∈ csrAcc) (v : BitVec 32) (s : St) :
    csr_id_write_callback c v s = .ok () s := by
  simp only [csrAcc, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals rfl

/-! ## The legalizations -/

theorem bv2_cases (b : BitVec 2) : b = 0#2 ∨ b = 1#2 ∨ b = 2#2 ∨ b = 3#2 := by
  revert b; decide

theorem Rel.haveNominalPrivLevel (h : Rel a s) (b : BitVec 2) :
    LeanRV32IMC.Functions.have_nominal_privLevel b s = .ok (RV32_Arch_Model.have_nominal_privLevel a b) s := by
  rcases bv2_cases b with rfl | rfl | rfl | rfl <;>
    csr_rw [LeanRV32IMC.Functions.have_nominal_privLevel, h.cE_U, h.cE_S] <;> rfl

theorem Rel.lowestSupportedPrivLevel (h : Rel a s) :
    LeanRV32IMC.Functions.lowest_supported_privLevel () s = .ok .Machine s := by
  csr_rw [LeanRV32IMC.Functions.lowest_supported_privLevel, h.cE_U]

theorem extStatus_of_bits_dirty (b : BitVec 2) : (extStatus_of_bits b == ExtStatus.Dirty) = (b == 0b11#2) := by
  revert b; decide

/-- Sail's `legalize_mstatus` is `RV32_Arch_Model`'s, under `Rel`: field by field, with the extensions' values (S, U off;
no virtual memory) and the privilege MPP may hold (`have_nominal_privLevel`). -/
theorem Rel.legalizeMstatus (h : Rel a s) (o v : BitVec 64) :
    LeanRV32IMC.Functions.legalize_mstatus o v s = .ok (RV32_Arch_Model.legalize_mstatus a o v) s := by
  csr_rw [LeanRV32IMC.Functions.legalize_mstatus, h.cE_S, h.cE_U, h.virtual_memory_supported,
    h.haveNominalPrivLevel, h.lowestSupportedPrivLevel, Mk_Mstatus, hartSupports, extStatus_to_bits,
    extStatus_bits_forwards, extStatus_of_bits_dirty, bool_to_bits_eq,
    _update_Mstatus_SIE, _update_Mstatus_MIE, _update_Mstatus_SPIE, _update_Mstatus_MPIE, _update_Mstatus_VS,
    _update_Mstatus_SPP, _update_Mstatus_MPP, _update_Mstatus_FS, _update_Mstatus_XS, _update_Mstatus_MPRV,
    _update_Mstatus_SUM, _update_Mstatus_MXR, _update_Mstatus_TVM, _update_Mstatus_TW, _update_Mstatus_TSR,
    _update_Mstatus_SPELP, _update_Mstatus_MPELP, _update_Mstatus_SD, updateSubrange_eq,
    _get_Mstatus_SIE, _get_Mstatus_MIE, _get_Mstatus_SPIE, _get_Mstatus_MPIE, _get_Mstatus_VS,
    _get_Mstatus_SPP, _get_Mstatus_MPP, _get_Mstatus_FS, _get_Mstatus_XS, _get_Mstatus_MPRV,
    _get_Mstatus_SUM, _get_Mstatus_MXR, _get_Mstatus_TVM, _get_Mstatus_TW, _get_Mstatus_TSR,
    _get_Mstatus_SPELP, _get_Mstatus_MPELP, privLevel_to_bits_privToSail, Sail.BitVec.extractLsb]
  by_cases hn : RV32_Arch_Model.have_nominal_privLevel a (BitVec.extractLsb 12 11 v) = true <;>
    simp only [hn, ite_true, ite_false, Bool.false_eq_true, Int.reduceSub, Int.reduceToNat, RV32_Arch_Model.legalize_mstatus,
      RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, RV32_Arch_Model.virtual_memory_supported, RV32_Arch_Model.lowest_supported_privLevel,
      Bool.false_and, Bool.and_false, RV32_Arch_Model._update_Mstatus_SIE, RV32_Arch_Model._update_Mstatus_MIE, RV32_Arch_Model._update_Mstatus_SPIE,
      RV32_Arch_Model._update_Mstatus_MPIE, RV32_Arch_Model._update_Mstatus_VS, RV32_Arch_Model._update_Mstatus_SPP, RV32_Arch_Model._update_Mstatus_MPP,
      RV32_Arch_Model._update_Mstatus_FS, RV32_Arch_Model._update_Mstatus_XS, RV32_Arch_Model._update_Mstatus_MPRV, RV32_Arch_Model._update_Mstatus_SUM,
      RV32_Arch_Model._update_Mstatus_MXR, RV32_Arch_Model._update_Mstatus_TVM, RV32_Arch_Model._update_Mstatus_TW, RV32_Arch_Model._update_Mstatus_TSR,
      RV32_Arch_Model._update_Mstatus_SPELP, RV32_Arch_Model._update_Mstatus_MPELP, RV32_Arch_Model._update_Mstatus_SD, RV32_Arch_Model._get_Mstatus_MPIE,
      RV32_Arch_Model._get_Mstatus_MIE, RV32_Arch_Model._get_Mstatus_MPP, RV32_Arch_Model._get_Mstatus_FS, RV32_Arch_Model._get_Mstatus_XS, RV32_Arch_Model._get_Mstatus_VS,
      LeanRV32IMC.Functions.privLevel_to_bits, LeanRV32IMC.Functions.privLevel_bits_backwards, RV32_Arch_Model.privLevel_to_bits]

theorem Rel.legalizeMisa (h : Rel a s) (m v : BitVec 32) :
    LeanRV32IMC.Functions.legalize_misa m v s = .ok (RV32_Arch_Model.legalize_misa a m v) s := by
  csr_rw [LeanRV32IMC.Functions.legalize_misa, h.readReg .nextPC _ rfl, Mk_Misa, sys_enable_writable_misa,
    ext_veto_disable_C, hartSupports, LeanRV32IMC.Functions.base_E_enabled, bool_to_bits_eq, LeanRV32IMC.Functions.not,
    _update_Misa_A, _update_Misa_B, _update_Misa_C, _update_Misa_D, _update_Misa_E, _update_Misa_F, _update_Misa_H,
    _update_Misa_I, _update_Misa_M, _update_Misa_S, _update_Misa_U, _update_Misa_V, _get_Misa_A, _get_Misa_B,
    _get_Misa_C, _get_Misa_D, _get_Misa_E, _get_Misa_F, _get_Misa_H, _get_Misa_M, _get_Misa_S, _get_Misa_U,
    _get_Misa_V, updateSubrange_eq, Sail.BitVec.extractLsb, Sail.BitVec.access]
  simp only [RV32_Arch_Model.legalize_misa, RV32_Arch_Model.sys_enable_writable_misa, RV32_Arch_Model.ext_veto_disable_C, RV32_Arch_Model.hartSupports,
    RV32_Arch_Model._update_Misa_A, RV32_Arch_Model._update_Misa_B, RV32_Arch_Model._update_Misa_C, RV32_Arch_Model._update_Misa_D, RV32_Arch_Model._update_Misa_E,
    RV32_Arch_Model._update_Misa_F, RV32_Arch_Model._update_Misa_H, RV32_Arch_Model._update_Misa_I, RV32_Arch_Model._update_Misa_M, RV32_Arch_Model._update_Misa_S,
    RV32_Arch_Model._update_Misa_U, RV32_Arch_Model._update_Misa_V, RV32_Arch_Model._get_Misa_C, RV32_Arch_Model._get_Misa_D, RV32_Arch_Model._get_Misa_F, RV32_Arch_Model._get_Misa_M,
    RV32_Arch_Model._get_Misa_S, RV32_Arch_Model._get_Misa_U, RV32_Arch_Model._get_Misa_V, RV32_Arch_Model.access, RV32_Arch_Model.bool_to_bits]
  split <;> rfl

theorem Rel.legalizeMie (h : Rel a s) (o v : BitVec 32) :
    LeanRV32IMC.Functions.legalize_mie o v s = .ok (RV32_Arch_Model.legalize_mie a o v) s := by
  csr_rw [LeanRV32IMC.Functions.legalize_mie, h.cE_S, Mk_Minterrupts, _update_Minterrupts_SSI, _update_Minterrupts_STI,
    _update_Minterrupts_SEI, _update_Minterrupts_MSI, _update_Minterrupts_MTI, _update_Minterrupts_MEI,
    _get_Minterrupts_MEI, _get_Minterrupts_MTI, _get_Minterrupts_MSI, updateSubrange_eq, Sail.BitVec.extractLsb]
  simp only [RV32_Arch_Model.legalize_mie, RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, Bool.false_and, Bool.false_eq_true,
    ite_false, RV32_Arch_Model._update_Minterrupts_SSI, RV32_Arch_Model._update_Minterrupts_STI, RV32_Arch_Model._update_Minterrupts_SEI,
    RV32_Arch_Model._update_Minterrupts_MSI, RV32_Arch_Model._update_Minterrupts_MTI, RV32_Arch_Model._update_Minterrupts_MEI,
    RV32_Arch_Model._get_Minterrupts_MEI, RV32_Arch_Model._get_Minterrupts_MTI, RV32_Arch_Model._get_Minterrupts_MSI]

theorem Rel.legalizeMip (h : Rel a s) (o v : BitVec 32) :
    LeanRV32IMC.Functions.legalize_mip o v s = .ok (RV32_Arch_Model.legalize_mip a o v) s := by
  csr_rw [LeanRV32IMC.Functions.legalize_mip, h.cE_S, Mk_Minterrupts, _update_Minterrupts_SSI, _update_Minterrupts_STI,
    _update_Minterrupts_SEI, updateSubrange_eq, Sail.BitVec.extractLsb]
  simp only [RV32_Arch_Model.legalize_mip, RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, Bool.false_and, Bool.false_eq_true,
    ite_false, RV32_Arch_Model._update_Minterrupts_SSI, RV32_Arch_Model._update_Minterrupts_STI, RV32_Arch_Model._update_Minterrupts_SEI]

theorem legalize_tvec_eq (o v : BitVec 32) : LeanRV32IMC.Functions.legalize_tvec o v = RV32_Arch_Model.legalize_tvec o v := by
  unfold LeanRV32IMC.Functions.legalize_tvec RV32_Arch_Model.legalize_tvec
  simp only [Mk_Mtvec, _get_Mtvec_Mode, _update_Mtvec_Mode, RV32_Arch_Model._get_Mtvec_Mode, RV32_Arch_Model._update_Mtvec_Mode,
    updateSubrange_eq, Sail.BitVec.extractLsb]
  rcases bv2_cases (BitVec.extractLsb 1 0 v) with hm | hm | hm | hm <;> rw [hm] <;> rfl

theorem extractLsb_31_0 (v : BitVec 32) : v.extractLsb 31 0 = v := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi; simp [BitVec.getLsbD_extractLsb]; omega

theorem legalize_mcountinhibit_eq (c v : BitVec 32) :
    LeanRV32IMC.Functions.legalize_mcountinhibit c v = RV32_Arch_Model.legalize_mcountinhibit c v := by
  simp only [LeanRV32IMC.Functions.legalize_mcountinhibit, RV32_Arch_Model.legalize_mcountinhibit, Mk_Counterin,
    Sail.BitVec.extractLsb, extractLsb_31_0]
  rfl

theorem legalize_xepc_eq (v : BitVec 32) : LeanRV32IMC.Functions.legalize_xepc v = RV32_Arch_Model.legalize_xepc v := by
  simp only [LeanRV32IMC.Functions.legalize_xepc, RV32_Arch_Model.legalize_xepc, hartSupports, RV32_Arch_Model.hartSupports, ite_true,
    update0_eq]

/-! ## `Inv` after a write: MPP, MPRV, the trap vector's mode -/

/-- A field disjoint from the written one is unchanged (slice 2's `extractLsb_updateSubrange_disjoint`, in
`Trap.lean`, restated: this module comes first). -/
theorem extract_update_disjoint {w : Nat} (x : BitVec w) (hi lo hi' lo' : Nat) (y : BitVec (hi - lo + 1))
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

/-- The written field holds the value written (slice 2's `extractLsb_updateSubrange_same`, restated). -/
theorem extract_update_same {w : Nat} (x : BitVec w) (hi lo : Nat) (y : BitVec (hi - lo + 1)) (hw : hi < w)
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

/-- After `legalize_mstatus`, MPP is Machine (0b11): U and S are off, so no other privilege is nominal. -/
theorem legalize_mstatus_mpp (a : RV32_Arch_Model.Machine) (o v : BitVec 64) :
    RV32_Arch_Model._get_Mstatus_MPP (RV32_Arch_Model.legalize_mstatus a o v) = 0b11#2 := by
  simp only [RV32_Arch_Model.legalize_mstatus, RV32_Arch_Model._get_Mstatus_MPP, RV32_Arch_Model._update_Mstatus_SD, RV32_Arch_Model._update_Mstatus_SIE,
    RV32_Arch_Model._update_Mstatus_MIE, RV32_Arch_Model._update_Mstatus_SPIE, RV32_Arch_Model._update_Mstatus_MPIE, RV32_Arch_Model._update_Mstatus_VS,
    RV32_Arch_Model._update_Mstatus_SPP, RV32_Arch_Model._update_Mstatus_MPP]
  simp (disch := omega) only [extract_update_disjoint, extract_update_same]
  simp only [RV32_Arch_Model.have_nominal_privLevel, RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, Bool.false_and,
    RV32_Arch_Model.lowest_supported_privLevel, RV32_Arch_Model.privLevel_to_bits, Bool.false_eq_true, ite_false]
  rcases bv2_cases (BitVec.extractLsb 12 11 v) with hm | hm | hm | hm <;> simp only [hm] <;> rfl

/-- After `legalize_mstatus`, MPRV is 0: U is off. -/
theorem legalize_mstatus_mprv (a : RV32_Arch_Model.Machine) (o v : BitVec 64) :
    RV32_Arch_Model._get_Mstatus_MPRV (RV32_Arch_Model.legalize_mstatus a o v) = 0#1 := by
  simp only [RV32_Arch_Model.legalize_mstatus, RV32_Arch_Model._get_Mstatus_MPRV, RV32_Arch_Model._update_Mstatus_SD, RV32_Arch_Model._update_Mstatus_SIE,
    RV32_Arch_Model._update_Mstatus_MIE, RV32_Arch_Model._update_Mstatus_SPIE, RV32_Arch_Model._update_Mstatus_MPIE, RV32_Arch_Model._update_Mstatus_VS,
    RV32_Arch_Model._update_Mstatus_SPP, RV32_Arch_Model._update_Mstatus_MPP, RV32_Arch_Model._update_Mstatus_FS, RV32_Arch_Model._update_Mstatus_XS,
    RV32_Arch_Model._update_Mstatus_MPRV]
  simp (disch := omega) only [extract_update_disjoint, extract_update_same]
  simp [RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports]

/-- `legalize_tvec` keeps a direct or vectored mode: a written reserved mode keeps the old one. -/
theorem legalize_tvec_mode {o : BitVec 32} (ho : RV32_Arch_Model._get_Mtvec_Mode o = 0b00#2 ∨ RV32_Arch_Model._get_Mtvec_Mode o = 0b01#2)
    (v : BitVec 32) :
    RV32_Arch_Model._get_Mtvec_Mode (RV32_Arch_Model.legalize_tvec o v) = 0b00#2 ∨ RV32_Arch_Model._get_Mtvec_Mode (RV32_Arch_Model.legalize_tvec o v) = 0b01#2 := by
  unfold RV32_Arch_Model.legalize_tvec
  rcases bv2_cases (RV32_Arch_Model._get_Mtvec_Mode v) with hm | hm | hm | hm
  · rw [hm]; exact Or.inl hm
  · rw [hm]; exact Or.inr hm
  all_goals
    rw [hm]
    show RV32_Arch_Model._get_Mtvec_Mode (RV32_Arch_Model._update_Mtvec_Mode v (RV32_Arch_Model._get_Mtvec_Mode o)) = _ ∨
      RV32_Arch_Model._get_Mtvec_Mode (RV32_Arch_Model._update_Mtvec_Mode v (RV32_Arch_Model._get_Mtvec_Mode o)) = _
    simp only [RV32_Arch_Model._update_Mtvec_Mode, RV32_Arch_Model._get_Mtvec_Mode] at ho ⊢
    rw [extract_update_same _ 1 0 _ (by omega) (by omega)]
    exact ho

/-! ## Writes -/

/-- Sail's read of a register it has just written. -/
theorem readReg_setReg_same (s : St) (r : Register) (v : RegisterType r) :
    (PreSail.readReg r : SailM (RegisterType r)) (s.setReg r v) = .ok v (s.setReg r v) :=
  readReg_of_get (setReg_get_same s r v)

/-- One register `RV32_Arch_Model` relates written: `Rel` with the new machine (which differs from `a` only there and keeps
`Inv`), and the frame. -/
theorem Rel.write1 (h : Rel a s) (k : Register) (x : RegisterType k) (a' : RV32_Arch_Model.Machine)
    (hk : expect a' k = some x) (hr : ∀ r, r ≠ k → expect a' r = expect a r) (hx : a'.x = a.x)
    (hmem : a'.mem = a.mem) (hinv : Inv a') (hkp : k ≠ .plat_ram_base ∧ k ≠ .plat_ram_size := by decide) :
    Rel a' (s.setReg k x) ∧ Frame s (s.setReg k x) :=
  ⟨h.setReg k x hk hr hx hmem hinv hkp, Frame.setReg s k x (Or.inr ⟨a', by rw [hk]; simp⟩) hkp⟩

/-- The rewriting of Sail's `write_CSR` on a literal number: its match (the cases after the PMP ranges too) and
the reads before the write. -/
syntax "csr_write_rw" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| csr_write_rw [$args,*]) => `(tactic| csr_rw [LeanRV32IMC.Functions.write_CSR, Prod.mk.injEq,
      BitVec.reduceEq, false_and, and_false, imp_false, not_false_eq_true, Sail.BitVec.extractLsb, Nat.reduceSub,
      Nat.reduceAdd, BitVec.reduceExtractLsb, BitVec.reduceExtractLsb', BitVec.reduceBEq, Bool.false_and,
      Bool.and_false, LeanRV32IMC.Functions.xlen, Nat.reduceBEq, Int.reduceOfNat, Int.reduceNatCast, Int.reduceNatCast',
      Int.reduceSub, Int.reduceToNat, readReg_setReg_same, updateSubrange_eq, $args,*])

/-- **Sail's `write_CSR` is `RV32_Arch_Model`'s, under `Rel`**, on the 16 writable CSRs: Sail writes the register `RV32_Arch_Model`
writes, with the same legalized value (`Rel.legalizeMisa`, `Rel.legalizeMstatus`, `Rel.legalizeMie`,
`Rel.legalizeMip`, `legalize_tvec_eq`, `legalize_mcountinhibit_eq`, `legalize_xepc_eq`; a write to `minstret`
also clears `minstret_increment`), and returns `Ok`. The state is related to `RV32_Arch_Model`'s machine after the write
(`Inv` kept: `legalize_mstatus_mpp`, `legalize_mstatus_mprv`, `legalize_tvec_mode`), frame kept. -/
theorem Rel.writeCsr (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrWritable) (v : BitVec 32) :
    ∃ fv s', LeanRV32IMC.Functions.write_CSR c v s = .ok (.Ok fv) s' ∧
      Rel (RV32_Arch_Model.write_CSR a c v).2 s' ∧ Frame s s' := by
  have hinv := h.inv
  simp only [csrWritable, List.mem_cons, List.mem_nil_iff, or_false] at hc
  rcases hc with rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl
  · -- misa
    refine ⟨RV32_Arch_Model.legalize_misa a a.csr.misa v, s.setReg .misa (RV32_Arch_Model.legalize_misa a a.csr.misa v), ?_,
      h.write1 .misa _ (RV32_Arch_Model.write_CSR a 0x301#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .misa _ rfl, h.legalizeMisa]
  · -- mstatus, its low half
    have hm : RV32_Arch_Model.legalize_mstatus a a.csr.mstatus (a.csr.mstatus.extractLsb 63 32 ++ v) =
        (RV32_Arch_Model.write_CSR a 0x300#12 v).2.csr.mstatus := rfl
    refine ⟨(RV32_Arch_Model.legalize_mstatus a a.csr.mstatus (a.csr.mstatus.extractLsb 63 32 ++ v)).extractLsb 31 0,
      s.setReg .mstatus (RV32_Arch_Model.legalize_mstatus a a.csr.mstatus (a.csr.mstatus.extractLsb 63 32 ++ v)), ?_,
      h.write1 .mstatus _ (RV32_Arch_Model.write_CSR a 0x300#12 v).2 rfl (by expect_ne) rfl rfl
        ⟨hinv.priv, Or.inr (hm ▸ legalize_mstatus_mpp _ _ _), hm ▸ legalize_mstatus_mprv _ _ _, hinv.mtvec,
          hinv.pc0⟩⟩
    csr_write_rw [h.readReg .mstatus _ rfl, h.legalizeMstatus]
  · -- mstatush, the high half
    have hm : RV32_Arch_Model.legalize_mstatus a a.csr.mstatus (v ++ a.csr.mstatus.extractLsb 31 0) =
        (RV32_Arch_Model.write_CSR a 0x310#12 v).2.csr.mstatus := rfl
    refine ⟨(RV32_Arch_Model.legalize_mstatus a a.csr.mstatus (v ++ a.csr.mstatus.extractLsb 31 0)).extractLsb 63 32,
      s.setReg .mstatus (RV32_Arch_Model.legalize_mstatus a a.csr.mstatus (v ++ a.csr.mstatus.extractLsb 31 0)), ?_,
      h.write1 .mstatus _ (RV32_Arch_Model.write_CSR a 0x310#12 v).2 rfl (by expect_ne) rfl rfl
        ⟨hinv.priv, Or.inr (hm ▸ legalize_mstatus_mpp _ _ _), hm ▸ legalize_mstatus_mprv _ _ _, hinv.mtvec,
          hinv.pc0⟩⟩
    csr_write_rw [h.readReg .mstatus _ rfl, h.legalizeMstatus]
  · -- mie
    refine ⟨RV32_Arch_Model.legalize_mie a a.csr.mie v, s.setReg .mie (RV32_Arch_Model.legalize_mie a a.csr.mie v), ?_,
      h.write1 .mie _ (RV32_Arch_Model.write_CSR a 0x304#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .mie _ rfl, h.legalizeMie]
  · -- mip
    refine ⟨RV32_Arch_Model.legalize_mip a a.csr.mip v, s.setReg .mip (RV32_Arch_Model.legalize_mip a a.csr.mip v), ?_,
      h.write1 .mip _ (RV32_Arch_Model.write_CSR a 0x344#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .mip _ rfl, h.legalizeMip]
  · -- mcause
    refine ⟨v, s.setReg .mcause v, ?_,
      h.write1 .mcause _ (RV32_Arch_Model.write_CSR a 0x342#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw []
  · -- mtval
    refine ⟨v, s.setReg .mtval v, ?_,
      h.write1 .mtval _ (RV32_Arch_Model.write_CSR a 0x343#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw []
  · -- mscratch
    refine ⟨v, s.setReg .mscratch v, ?_,
      h.write1 .mscratch _ (RV32_Arch_Model.write_CSR a 0x340#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw []
  · -- mcountinhibit
    refine ⟨RV32_Arch_Model.legalize_mcountinhibit a.csr.mcountinhibit v,
      s.setReg .mcountinhibit (RV32_Arch_Model.legalize_mcountinhibit a.csr.mcountinhibit v), ?_,
      h.write1 .mcountinhibit _ (RV32_Arch_Model.write_CSR a 0x320#12 v).2 rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .mcountinhibit _ rfl, legalize_mcountinhibit_eq, zero_extend, Sail.BitVec.zeroExtend,
      BitVec.zeroExtend, BitVec.setWidth_eq]
  · -- tselect
    refine ⟨v, s.setReg .tselect v, ?_,
      h.write1 .tselect _ (RV32_Arch_Model.write_CSR a 0x7A0#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw []
  · -- mtvec
    refine ⟨RV32_Arch_Model.legalize_tvec a.csr.mtvec v, s.setReg .mtvec (RV32_Arch_Model.legalize_tvec a.csr.mtvec v), ?_,
      h.write1 .mtvec _ (RV32_Arch_Model.write_CSR a 0x305#12 v).2 rfl (by expect_ne) rfl rfl
        ⟨hinv.priv, hinv.mpp, hinv.mprv, legalize_tvec_mode hinv.mtvec v, hinv.pc0⟩⟩
    csr_write_rw [set_mtvec, h.readReg .mtvec _ rfl, legalize_tvec_eq]
  · -- mepc
    refine ⟨RV32_Arch_Model.legalize_xepc v, s.setReg .mepc (RV32_Arch_Model.legalize_xepc v), ?_,
      h.write1 .mepc _ (RV32_Arch_Model.write_CSR a 0x341#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [set_xepc, legalize_xepc_eq]
  · -- mcycle, low half
    refine ⟨v, s.setReg .mcycle (RV32_Arch_Model.updateSubrange a.csr.mcycle 31 0 v), ?_,
      h.write1 .mcycle _ (RV32_Arch_Model.write_CSR a 0xB00#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .mcycle _ rfl]
  · -- minstret, low half; minstret_increment cleared
    obtain ⟨h1, f1⟩ := h.write1 .minstret (RV32_Arch_Model.updateSubrange a.csr.minstret 31 0 v)
      (a.setCsr { a.csr with minstret := RV32_Arch_Model.updateSubrange a.csr.minstret 31 0 v }) rfl (by expect_ne) rfl rfl
      (hinv.congr rfl rfl rfl hinv.pc0)
    obtain ⟨h2, f2⟩ := h1.write1 .minstret_increment false (RV32_Arch_Model.write_CSR a 0xB02#12 v).2 rfl (by expect_ne) rfl rfl
      (hinv.congr rfl rfl rfl hinv.pc0)
    refine ⟨v, _, ?_, h2, f1.trans f2⟩
    csr_write_rw [h.readReg .minstret _ rfl]
  · -- mcycle, high half
    refine ⟨v, s.setReg .mcycle (RV32_Arch_Model.updateSubrange a.csr.mcycle 63 32 v), ?_,
      h.write1 .mcycle _ (RV32_Arch_Model.write_CSR a 0xB80#12 v).2 rfl (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .mcycle _ rfl]
  · -- minstret, high half; minstret_increment cleared
    obtain ⟨h1, f1⟩ := h.write1 .minstret (RV32_Arch_Model.updateSubrange a.csr.minstret 63 32 v)
      (a.setCsr { a.csr with minstret := RV32_Arch_Model.updateSubrange a.csr.minstret 63 32 v }) rfl (by expect_ne) rfl rfl
      (hinv.congr rfl rfl rfl hinv.pc0)
    obtain ⟨h2, f2⟩ := h1.write1 .minstret_increment false (RV32_Arch_Model.write_CSR a 0xB82#12 v).2 rfl (by expect_ne) rfl rfl
      (hinv.congr rfl rfl rfl hinv.pc0)
    refine ⟨v, _, ?_, h2, f1.trans f2⟩
    csr_write_rw [h.readReg .minstret _ rfl]

/-! ## MRET -/

theorem csr_get_apply (s : St) : (get : SailM St) s = .ok s s := rfl

/-- `readReg r` reads the map (`Device.lean`'s `readReg_apply`, restated). -/
theorem csr_readReg_apply (r : Register) (s : St) :
    (PreSail.readReg r : SailM (RegisterType r)) s =
      match s.regs.get? r with
      | some v => .ok v s
      | none => .error Sail.Error.Unreachable s := by
  simp only [PreSail.readReg, bindR_apply, csr_get_apply, bindR_ok]
  cases s.regs.get? r <;> rfl

/-- MRET's callbacks look `mstatus` and `mstatush` up in Sail's CSR name map (a string match): both are there
(as slice 2's `csr_name_mstatus`, restated). -/
theorem csr_name_mstatus' : csr_name_map_backwards "mstatus" s = .ok 0x300#12 s := rfl
theorem csr_name_mstatush' : csr_name_map_backwards "mstatush" s = .ok 0x310#12 s := rfl

/-- **Sail's `exception_handler … CTL_MRET` is `RV32_Arch_Model`'s, under `Rel`** (for every privilege and pc argument,
which the MRET branch does not use): MIE := MPIE, MPIE := 1, the privilege := MPP (User or Machine: MPP is 0b00
or 0b11 by `Inv`, never Sail's internal error), MPP := Machine (U is off), MPRV := 0 when not Machine; the
`mstatus` callbacks change nothing; the pc returned is `align_pc mepc`. The state is related to `RV32_Arch_Model`'s machine
after MRET (`Inv` kept: the privilege User or Machine, MPP 0b11, MPRV 0), frame kept. -/
theorem Rel.exception_handler_mret (h : Rel a s) :
    ∃ s', (∀ (p : Privilege) (pc : BitVec 32), LeanRV32IMC.Functions.exception_handler p (ctl_result.CTL_MRET ()) pc s =
        .ok (RV32_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).1 s') ∧
      Rel (RV32_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).2 s' ∧ Frame s s' := by
  have hinv := h.inv
  -- `RV32_Arch_Model`'s values, in the order Sail writes them
  generalize hms1 : RV32_Arch_Model.updateSubrange a.csr.mstatus 3 3 (a.csr.mstatus.extractLsb 7 7) = ms1
  generalize hms2 : RV32_Arch_Model.updateSubrange ms1 7 7 1#1 = ms2
  generalize hms3 : RV32_Arch_Model.updateSubrange ms2 12 11 3#2 = ms3
  have mpp1 : RV32_Arch_Model._get_Mstatus_MPP ms1 = RV32_Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    show ms1.extractLsb 12 11 = a.csr.mstatus.extractLsb 12 11
    rw [← hms1, extract_update_disjoint _ 3 3 12 11 _ (by omega) (by omega) (by omega)]
  have mpp2 : RV32_Arch_Model._get_Mstatus_MPP ms2 = RV32_Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    show ms2.extractLsb 12 11 = a.csr.mstatus.extractLsb 12 11
    rw [← hms2, extract_update_disjoint _ 7 7 12 11 _ (by omega) (by omega) (by omega)]
    exact mpp1
  have mprv1 : RV32_Arch_Model._get_Mstatus_MPRV ms1 = RV32_Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    show ms1.extractLsb 17 17 = a.csr.mstatus.extractLsb 17 17
    rw [← hms1, extract_update_disjoint _ 3 3 17 17 _ (by omega) (by omega) (by omega)]
  have mprv2 : RV32_Arch_Model._get_Mstatus_MPRV ms2 = RV32_Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    show ms2.extractLsb 17 17 = a.csr.mstatus.extractLsb 17 17
    rw [← hms2, extract_update_disjoint _ 7 7 17 17 _ (by omega) (by omega) (by omega)]
    exact mprv1
  have mprv3 : RV32_Arch_Model._get_Mstatus_MPRV ms3 = RV32_Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    show ms3.extractLsb 17 17 = a.csr.mstatus.extractLsb 17 17
    rw [← hms3, extract_update_disjoint _ 12 11 17 17 _ (by omega) (by omega) (by omega)]
    exact mprv2
  have mpp3 : RV32_Arch_Model._get_Mstatus_MPP ms3 = 0b11#2 := by
    show ms3.extractLsb 12 11 = _
    rw [← hms3, extract_update_same _ 12 11 _ (by omega) (by omega)]
  -- Sail's register reads before its writes
  have g1 := h.o .mstatus _ rfl
  have g2 := h.o .mepc _ rfl
  have g3 := h.o .cur_privilege _ rfl
  -- `Rel` after the first two writes (`mstatus` twice)
  have h1 := h.setReg .mstatus ms1 (a' := { a with csr := { a.csr with mstatus := ms1 } }) rfl (by expect_ne) rfl rfl
    ⟨hinv.priv, mpp1 ▸ hinv.mpp, mprv1 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h2 := h1.setReg .mstatus ms2 (a' := { a with csr := { a.csr with mstatus := ms2 } }) rfl (by expect_ne) rfl rfl
    ⟨hinv.priv, mpp2 ▸ hinv.mpp, mprv2 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have f2 := (Frame.setReg s .mstatus ms1 (Or.inr ⟨a, by simp [expect]⟩)).trans
    (Frame.setReg _ .mstatus ms2 (Or.inr ⟨a, by simp [expect]⟩))
  rcases hinv.mpp with hm | hm
  · -- MPP was User: the privilege becomes User, MPP Machine, MPRV cleared
    have hb : ms2.extractLsb 12 11 = 0#2 := mpp2.trans hm
    have h3 := h2.setReg .cur_privilege Privilege.User
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .user }) rfl (by expect_ne) rfl rfl
      ⟨by simp, mpp2 ▸ hinv.mpp, mprv2 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
    have h4 := h3.setReg .mstatus ms3 (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .user }) rfl
      (by expect_ne) rfl rfl ⟨by simp, Or.inr mpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
    have mprv4 : RV32_Arch_Model._get_Mstatus_MPRV (RV32_Arch_Model.updateSubrange ms3 17 17 0#1) = 0#1 := by
      show (RV32_Arch_Model.updateSubrange ms3 17 17 0#1).extractLsb 17 17 = _
      rw [extract_update_same _ 17 17 _ (by omega) (by omega)]
    have mpp4 : RV32_Arch_Model._get_Mstatus_MPP (RV32_Arch_Model.updateSubrange ms3 17 17 0#1) = 0b11#2 := by
      show (RV32_Arch_Model.updateSubrange ms3 17 17 0#1).extractLsb 12 11 = _
      rw [extract_update_disjoint _ 17 17 12 11 _ (by omega) (by omega) (by omega)]; exact mpp3
    have h5 := h4.setReg .mstatus (RV32_Arch_Model.updateSubrange ms3 17 17 0#1)
      (a' := { a with csr := { a.csr with mstatus := RV32_Arch_Model.updateSubrange ms3 17 17 0#1 }, priv := .user }) rfl
      (by expect_ne) rfl rfl ⟨by simp, Or.inr mpp4, mprv4, hinv.mtvec, hinv.pc0⟩
    have harch : RV32_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (RV32_Arch_Model.align_pc a a.csr.mepc,
          { a with csr := { a.csr with mstatus := RV32_Arch_Model.updateSubrange ms3 17 17 0#1 }, priv := .user }) := by
      have : RV32_Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .user := by rw [hb]; rfl
      simp only [RV32_Arch_Model.exception_handler, RV32_Arch_Model.get_xepc, RV32_Arch_Model._get_Mstatus_MPIE, RV32_Arch_Model._get_Mstatus_MPP, hms1, hms2,
        this, RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, Bool.false_and, Bool.false_eq_true, ite_false,
        RV32_Arch_Model.privLevel_to_bits, hms3, RV32_Arch_Model.align_pc]
      rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, h5, f2.trans ((((Frame.setReg _ .cur_privilege _ (Or.inr ⟨a, by simp [expect]⟩)).trans
      (Frame.setReg _ .mstatus ms3 (Or.inr ⟨a, by simp [expect]⟩))).trans
      (Frame.setReg _ .mstatus _ (Or.inr ⟨a, by simp [expect]⟩))))⟩
    csr_rw [LeanRV32IMC.Functions.exception_handler, csr_readReg_apply, g1, g2, g3, setReg_get_same,
      setReg_get_ne, ne_eq, reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE,
      Sail.BitVec.extractLsb, hms1, hms2, _get_Mstatus_MPP, hb, privLevel_bits_forwards, h3.cE_U,
      LeanRV32IMC.Functions.privLevel_to_bits, LeanRV32IMC.Functions.privLevel_bits_backwards, hms3, privToSail,
      bne, priv_beq, privNat, Nat.reduceBEq, Bool.not_false, hartSupports, long_csr_write_callback,
      csr_name_write_callback, csr_name_mstatus', csr_name_mstatush', prepare_xret_target, get_xepc,
      LeanRV32IMC.Functions.align_pc, h5.cE_Zca, update0_eq, zeros]
    simp only [RV32_Arch_Model.align_pc, RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, Bool.true_and, Bool.not_true, Bool.or_false]
    cases (RV32_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl
  · -- MPP was Machine: the privilege stays Machine, MPP Machine, MPRV unchanged (0)
    have hb : ms2.extractLsb 12 11 = 3#2 := mpp2.trans hm
    have h3 := h2.setReg .cur_privilege Privilege.Machine
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .machine }) rfl (by expect_ne) rfl rfl
      ⟨by simp, mpp2 ▸ hinv.mpp, mprv2 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
    have h4 := h3.setReg .mstatus ms3 (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .machine }) rfl
      (by expect_ne) rfl rfl ⟨by simp, Or.inr mpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
    have harch : RV32_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (RV32_Arch_Model.align_pc a a.csr.mepc, { a with csr := { a.csr with mstatus := ms3 }, priv := .machine }) := by
      have : RV32_Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .machine := by rw [hb]; rfl
      simp only [RV32_Arch_Model.exception_handler, RV32_Arch_Model.get_xepc, RV32_Arch_Model._get_Mstatus_MPIE, RV32_Arch_Model._get_Mstatus_MPP, hms1, hms2,
        this, RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, Bool.false_and, Bool.false_eq_true, ite_false,
        RV32_Arch_Model.privLevel_to_bits, hms3, RV32_Arch_Model.align_pc, bne_self_eq_false, Bool.false_eq_true]
      rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, h4, f2.trans ((Frame.setReg _ .cur_privilege _ (Or.inr ⟨a, by simp [expect]⟩)).trans
      (Frame.setReg _ .mstatus ms3 (Or.inr ⟨a, by simp [expect]⟩)))⟩
    csr_rw [LeanRV32IMC.Functions.exception_handler, csr_readReg_apply, g1, g2, g3, setReg_get_same,
      setReg_get_ne, ne_eq, reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE,
      Sail.BitVec.extractLsb, hms1, hms2, _get_Mstatus_MPP, hb, privLevel_bits_forwards, h3.cE_U,
      LeanRV32IMC.Functions.privLevel_to_bits, LeanRV32IMC.Functions.privLevel_bits_backwards, hms3, privToSail,
      bne, priv_beq, privNat, Nat.reduceBEq, Bool.not_true, hartSupports, long_csr_write_callback,
      csr_name_write_callback, csr_name_mstatus', csr_name_mstatush', prepare_xret_target, get_xepc,
      LeanRV32IMC.Functions.align_pc, h4.cE_Zca, update0_eq, zeros]
    simp only [RV32_Arch_Model.align_pc, RV32_Arch_Model.currentlyEnabled, RV32_Arch_Model.hartSupports, Bool.true_and, Bool.not_true, Bool.or_false]
    cases (RV32_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl

end LIFTRV32Sail.Sail_Bridge
