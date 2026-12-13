/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: Sail's CSRs and MRET under `Rel`

Route 1's RV32 bridge (`LIFTRVSail/Sail_Bridge/Csr.lean`) at RV64. The RV64 `Arch_Model`'s CSR functions
(`Arch_Model/Csr.lean`, `Arch_Model/Trap.lean`) mirror Sail's (`SysControl.lean`, `ZicsrInsts.lean`, `SysRegs.lean`,
`SysExceptions.lean` of `LeanRV64IMAC`). This module proves each equal to Sail's under `Rel` (`Rel.lean`):
- **The extensions** (`Rel.cE_*`): Sail's `currentlyEnabled` under `Rel`, extension by extension (S, U, F, V, Zfinx,
  Smcntrpmf, Zkr, Sstc, Zicfilp and the Sv modes off; Zicsr, Zicntr on; C and Zca as `misa.C` says), and
  `counter_enabled` (`mcounteren` and `scounteren` are 0).
- **The access check** (`Rel.isCsrAccessible`, `Rel.checkCsr`), for every CSR number, privilege and write flag:
  Sail's `is_CSR_accessible` is a match on 60 literal numbers (`csrNamed64`, `Sys.lean`) and the PMP ranges. On the
  60 both models compute the same value; outside them both say `false` (Sail's is then `pure false`,
  `sail_is_CSR_accessible_off`). The RV64 differences: `mstatush`, `menvcfgh`, `mseccfgh`, `medelegh` and the high
  halves of the counters exist only when `xlen` is 32, so both models say `false` for them.
- **Reads** (`Rel.readCsr`): where `Arch_Model`'s check passes, the CSR is one of the 21 accessible here
  (`check_CSR_mem`, `csrAcc64`), and Sail reads it as `Arch_Model` does, the state unchanged.
- **Writes** (`Rel.writeCsr`): where `Arch_Model`'s write check passes, the CSR is one of the 13 writable here
  (`check_CSR_write_mem`, `csrWritable64`), and Sail's write (with its legalization: `legalize_misa`, which reads
  `nextPC`; `legalize_mstatus`; `legalize_mie`; `legalize_mip`; `legalize_tvec`; `legalize_mcountinhibit`;
  `legalize_xepc`) returns `Ok` in a state related to `Arch_Model`'s machine after the write. `Inv` holds after it:
  `legalize_mstatus` makes MPP 0b11 and MPRV 0 (U and S are off), `legalize_tvec` keeps a direct or vectored mode, the
  pc and the privilege are not written.
- **MRET** (`Rel.exception_handler_mret`): Sail's `exception_handler … CTL_MRET` (MIE := MPIE, MPIE := 1, the
  privilege := MPP, MPP := Machine, MPRV := 0 when the new privilege is not Machine, the `mstatus` callback,
  `align_pc mepc`) returns `Arch_Model`'s pc in a state related to `Arch_Model`'s machine after MRET. Under `Inv` MPP
  is 0b11 (the privilege becomes Machine) or 0b00, its reset value (the privilege becomes User, and MPRV is written
  0); `Inv` holds after it.

The CSR callbacks (`csr_id_read_callback`, `csr_id_write_callback`) look the CSR's name up and change nothing
(`Sys.lean`: `csr_id_read_callback_ok`, `csr_id_write_callback_ok` on the 60 named numbers; `csrAcc64` is among them,
`csrAcc64_named`).

Sail's monad is stepped by rewriting (`csr_rw`: a `bind` applied to a state is `bindR` of the first action's result,
proved once on an abstract action; register reads by `Rel.readReg`). No proof here unfolds `bind` or
`EStateM.bind`, and none has the kernel look a register up in Sail's map.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Sys
import LIFTRV64Sail.Sail_Bridge.Rel

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

/-! ## Sail's monad, by rewriting -/

/-- What Sail's `bind` does with the first action's result. -/
def bindR {α β : Type} (r : EStateM.Result (Sail.Error exception) St α) (f : α → SailM β) :
    EStateM.Result (Sail.Error exception) St β :=
  match r with
  | .ok a s' => f a s'
  | .error e s' => .error e s'

/-- A `bind` applied to a state (proved once on an abstract action; the proofs below rewrite with it). -/
theorem bindR_apply {α β : Type} (x : SailM α) (f : α → SailM β) (s : St) : (x >>= f) s = bindR (x s) f := by
  rw [sail_bind_apply]; rfl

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

variable {a : Arch_Model.Machine} {s : St}

/-! ## The extensions -/

/-- The unfolding for one `currentlyEnabled` call under `Rel`: Sail's recursive definition and its register reads
(`misa`, `mstatus`, the privilege, and the Zicfilp registers), by rewriting. -/
macro "ce_simp" h:term : tactic => `(tactic| (
  csr_rw [currentlyEnabled, get_xLPE, hartSupports, LeanRV64IMAC.Functions.xlen, LeanRV64IMAC.Functions.not,
    ($h).readReg .misa _ rfl, ($h).readReg .mstatus _ rfl, ($h).readReg .cur_privilege _ rfl,
    ($h).readReg .mseccfg _ rfl, ($h).readReg .menvcfg _ rfl, ($h).readReg .senvcfg _ rfl,
    Arch_Model.currentlyEnabled, Arch_Model.hartSupports, Bool.false_and, Bool.and_false, Bool.true_and,
    Bool.and_true, Bool.false_or, Bool.or_false, _get_Misa_C, Arch_Model._get_Misa_C, _get_Misa_M,
    Arch_Model._get_Misa_M, _get_Misa_A, Arch_Model._get_Misa_A, Sail.BitVec.extractLsb]
  try rfl))

theorem Rel.cE_Zicsr (h : Rel a s) : currentlyEnabled .Ext_Zicsr s = .ok true s := by ce_simp h
theorem Rel.cE_Zicntr (h : Rel a s) : currentlyEnabled .Ext_Zicntr s = .ok true s := by ce_simp h
theorem Rel.cE_Zifencei (h : Rel a s) : currentlyEnabled .Ext_Zifencei s = .ok true s := by ce_simp h
theorem Rel.cE_S (h : Rel a s) : currentlyEnabled .Ext_S s = .ok false s := by ce_simp h
theorem Rel.cE_U (h : Rel a s) : currentlyEnabled .Ext_U s = .ok false s := by ce_simp h
theorem Rel.cE_F (h : Rel a s) : currentlyEnabled .Ext_F s = .ok false s := by ce_simp h
theorem Rel.cE_V (h : Rel a s) : currentlyEnabled .Ext_V s = .ok false s := by ce_simp h
theorem Rel.cE_Zfinx (h : Rel a s) : currentlyEnabled .Ext_Zfinx s = .ok false s := by ce_simp h
theorem Rel.cE_Smcntrpmf (h : Rel a s) : currentlyEnabled .Ext_Smcntrpmf s = .ok false s := by ce_simp h
theorem Rel.cE_Zkr (h : Rel a s) : currentlyEnabled .Ext_Zkr s = .ok false s := by ce_simp h
theorem Rel.cE_Sstc (h : Rel a s) : currentlyEnabled .Ext_Sstc s = .ok false s := by ce_simp h
theorem Rel.cE_Sv32 (h : Rel a s) : currentlyEnabled .Ext_Sv32 s = .ok false s := by ce_simp h
theorem Rel.cE_Sv39 (h : Rel a s) : currentlyEnabled .Ext_Sv39 s = .ok false s := by ce_simp h
theorem Rel.cE_Sv48 (h : Rel a s) : currentlyEnabled .Ext_Sv48 s = .ok false s := by ce_simp h
theorem Rel.cE_Sv57 (h : Rel a s) : currentlyEnabled .Ext_Sv57 s = .ok false s := by ce_simp h

theorem Rel.cE_C (h : Rel a s) : currentlyEnabled .Ext_C s = .ok (Arch_Model.currentlyEnabled a .Ext_C) s := by
  ce_simp h

theorem Rel.cE_Zca (h : Rel a s) : currentlyEnabled .Ext_Zca s = .ok (Arch_Model.currentlyEnabled a .Ext_Zca) s := by
  ce_simp h

/-- Zicfilp is off: `currentlyEnabled` reads the privilege and `get_xLPE`'s register (Sail evaluates it although
`hartSupports Ext_Zicfilp` is false), and says false. The privilege is never a virtual one (`privToSail`). -/
theorem Rel.cE_Zicfilp (h : Rel a s) : currentlyEnabled .Ext_Zicfilp s = .ok false s := by
  have hp := h.readReg .cur_privilege _ rfl
  have hS := h.cE_S
  cases hpa : a.priv <;> simp only [hpa, privToSail] at hp <;>
    csr_rw [currentlyEnabled, get_xLPE, hartSupports, hp, hS, h.readReg .misa _ rfl, h.readReg .mseccfg _ rfl,
      h.readReg .menvcfg _ rfl, h.readReg .senvcfg _ rfl, Bool.false_and, Bool.and_false]

theorem Rel.virtual_memory_supported (h : Rel a s) :
    LeanRV64IMAC.Functions.virtual_memory_supported () s = .ok false s := by
  csr_rw [LeanRV64IMAC.Functions.virtual_memory_supported, h.cE_Sv32, h.cE_Sv39, h.cE_Sv48, h.cE_Sv57,
    Bool.false_or]

/-- Sail's bit access is `Arch_Model`'s, for every index (out of range both give 0). -/
theorem sail_access_eq {w : Nat} (x : BitVec w) (i : Nat) : Sail.BitVec.access x i = Arch_Model.access x i := by
  unfold Sail.BitVec.access Arch_Model.access
  congr 1
  by_cases hi : i < w
  · simp [hi, BitVec.getLsbD_eq_getElem]
  · simp [hi, BitVec.getLsbD_of_ge x i (by omega)]

/-- Sail's `counter_enabled` under `Rel`: `mcounteren` and `scounteren` are 0, S is off. -/
theorem Rel.counterEnabled (h : Rel a s) (i : Nat) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.counter_enabled i (privToSail p) s = .ok (Arch_Model.counter_enabled a i p) s := by
  cases p <;> csr_rw [LeanRV64IMAC.Functions.counter_enabled, feature_enabled_for_priv,
    h.readReg .mcounteren _ rfl, h.readReg .scounteren _ rfl, h.cE_S, privToSail, Arch_Model.counter_enabled,
    Arch_Model.feature_enabled_for_priv, Arch_Model.currentlyEnabled, Arch_Model.hartSupports,
    LeanRV64IMAC.Functions.not, sail_access_eq] <;> rfl

/-! ## The access check, for every CSR number -/

/-- Outside the named numbers (`csrNamed64`, `Sys.lean`) `Arch_Model`'s check is `false`. -/
theorem arch_is_CSR_accessible_off (a : Arch_Model.Machine) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool)
    (hc : c ∉ csrNamed64) : Arch_Model.is_CSR_accessible a c p w = false := by
  unfold Arch_Model.is_CSR_accessible
  split
  case h_36 =>
    dsimp only
    simp only [Arch_Model.sys_pmp_count]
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

/-- **Sail's `is_CSR_accessible` is `Arch_Model`'s, under `Rel`, for every CSR number**, privilege and write flag.
Off the named numbers both are `false` (`sail_is_CSR_accessible_off`, `arch_is_CSR_accessible_off`); on them
Sail's reads under `Rel` give `Arch_Model`'s values (S, U, F, V, Zfinx, Smcntrpmf, Zkr off, Zicntr on,
`counter_enabled`; `xlen` is 64). -/
theorem Rel.isCsrAccessible (h : Rel a s) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) :
    LeanRV64IMAC.Functions.is_CSR_accessible c (privToSail p) w s =
      .ok (Arch_Model.is_CSR_accessible a c p w) s := by
  by_cases hc : c ∈ csrNamed64
  case neg => rw [sail_is_CSR_accessible_off c _ w hc, arch_is_CSR_accessible_off a c p w hc]; rfl
  suffices H : ∀ m, m = LeanRV64IMAC.Functions.is_CSR_accessible c (privToSail p) w →
      m s = .ok (Arch_Model.is_CSR_accessible a c p w) s from H _ rfl
  intro m hm
  unfold LeanRV64IMAC.Functions.is_CSR_accessible at hm
  dsimp only at hm
  split at hm
  case h_36 =>
    -- the fallback: one of the 25 numbers after the PMP ranges
    rename_i heq
    simp only [Prod.mk.injEq] at heq
    obtain ⟨rfl, rfl, rfl⟩ := heq
    subst hm
    simp only [csrNamed64, List.mem_cons, List.mem_nil_iff, or_false] at hc
    repeat' (rcases hc with rfl | hc)
    all_goals first
      | (exfalso; simp_all; done)
      | (csr_rw [Sail.BitVec.extractLsb, Nat.reduceSub, Nat.reduceAdd, BitVec.reduceExtractLsb,
          BitVec.reduceExtractLsb', BitVec.reduceBEq, sys_pmp_count, LeanRV64IMAC.Functions.xlen, h.cE_S, h.cE_U,
          h.cE_Zkr, h.cE_F, h.cE_V, h.cE_Zfinx, h.cE_Smcntrpmf, h.cE_Zicntr, h.counterEnabled,
          h.readReg .mstatus _ rfl, hartSupports, LeanRV64IMAC.Functions.not]
         rfl)
  all_goals
    rename_i heq
    simp only [Prod.mk.injEq] at heq
    obtain ⟨rfl, -, -⟩ := heq
    subst hm
    csr_rw [h.cE_S, h.cE_U, h.cE_Zkr, h.cE_F, h.cE_V, h.cE_Zfinx, h.cE_Smcntrpmf, h.cE_Zicntr,
      LeanRV64IMAC.Functions.xlen, hartSupports]
    rfl

/-- Sail's `privLevel_to_bits` of `Arch_Model`'s privilege is `Arch_Model`'s. -/
theorem privLevel_to_bits_privToSail (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.privLevel_to_bits (privToSail p) = Arch_Model.privLevel_to_bits p := by
  cases p <;> rfl

/-- **Sail's `check_CSR` is `Arch_Model`'s, under `Rel`**, for every CSR number, privilege and write flag: the
privilege suffices, a read-only CSR is not written, and the CSR is accessible (`Rel.isCsrAccessible`). -/
theorem Rel.checkCsr (h : Rel a s) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) :
    LeanRV64IMAC.Functions.check_CSR c (privToSail p) w s = .ok (Arch_Model.check_CSR a c p w) s := by
  csr_rw [LeanRV64IMAC.Functions.check_CSR, h.isCsrAccessible, check_CSR_priv, check_CSR_access, csrPriv,
    csrAccess, Arch_Model.check_CSR, Arch_Model.check_CSR_priv, Arch_Model.check_CSR_access, Arch_Model.csrPriv,
    Arch_Model.csrAccess, privLevel_to_bits_privToSail, zopz0zKzJ_u_eq, Sail.BitVec.extractLsb,
    LeanRV64IMAC.Functions.not]
  rfl

/-! ## The CSRs accessible here, and those writable -/

/-- The 21 CSRs `Arch_Model`'s check accepts (for some privilege and write flag): misa, mstatus, mie, mip, mcause,
mtval, mscratch, mcountinhibit, the five machine information CSRs, tselect, mtvec, mepc, the counters cycle, time,
instret (Machine mode only: `mcounteren` is 0), mcycle and minstret. -/
def csrAcc64 : List (BitVec 12) :=
  [0x301#12, 0x300#12, 0x304#12, 0x344#12, 0x342#12, 0x343#12, 0x340#12, 0x320#12, 0xF11#12, 0xF12#12,
   0xF13#12, 0xF14#12, 0xF15#12, 0x7A0#12, 0x305#12, 0x341#12, 0xC00#12, 0xC01#12, 0xC02#12, 0xB00#12,
   0xB02#12]

/-- The 13 CSRs among them that may be written (bits 11..10 not `0b11`). -/
def csrWritable64 : List (BitVec 12) :=
  [0x301#12, 0x300#12, 0x304#12, 0x344#12, 0x342#12, 0x343#12, 0x340#12, 0x320#12, 0x7A0#12, 0x305#12,
   0x341#12, 0xB00#12, 0xB02#12]

/-- The accessible CSRs are among the numbers Sail's check names (so the callbacks of `Sys.lean` apply). -/
theorem csrAcc64_named {c : BitVec 12} (hc : c ∈ csrAcc64) : c ∈ csrNamed64 := by
  simp only [csrAcc64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals decide

theorem csrWritable64_acc {c : BitVec 12} (hc : c ∈ csrWritable64) : c ∈ csrAcc64 := by
  simp only [csrWritable64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals decide

/-- A CSR `Arch_Model`'s check accepts is one of `csrAcc64`. -/
theorem check_CSR_mem {c : BitVec 12} {p : LIFTRV.Priv} {w : Bool} (hc : Arch_Model.check_CSR a c p w = true) :
    c ∈ csrAcc64 := by
  by_cases hn : c ∈ csrNamed64
  case neg =>
    simp only [Arch_Model.check_CSR, arch_is_CSR_accessible_off a c p w hn, Bool.and_false] at hc
    exact absurd hc (by decide)
  simp only [csrNamed64, List.mem_cons, List.mem_nil_iff, or_false] at hn
  repeat' (rcases hn with rfl | hn)
  all_goals first
    | (decide; done)
    | (exfalso; revert hc; cases p <;> cases w <;> exact Bool.false_ne_true)

/-- A CSR `Arch_Model`'s check accepts for a write is one of `csrWritable64`. -/
theorem check_CSR_write_mem {c : BitVec 12} {p : LIFTRV.Priv} (hc : Arch_Model.check_CSR a c p true = true) :
    c ∈ csrWritable64 := by
  have hm := check_CSR_mem hc
  simp only [csrAcc64, List.mem_cons, List.mem_nil_iff, or_false] at hm
  repeat' (rcases hm with rfl | hm)
  all_goals first
    | (decide; done)
    | (exfalso; revert hc; cases p <;> exact Bool.false_ne_true)

/-! ## Reads -/

/-- Sail's `updateSubrange` is `Arch_Model`'s. -/
theorem updateSubrange_eq {w : Nat} (x : BitVec w) (hi lo : Nat) (y : BitVec (hi - lo + 1)) :
    Sail.BitVec.updateSubrange x hi lo y = Arch_Model.updateSubrange x hi lo y := by
  simp [Sail.BitVec.updateSubrange, Sail.BitVec.updateSubrange', Arch_Model.updateSubrange, BitVec.and_comm]

/-- Sail's `update t 0 0` (bit 0 cleared) is `Arch_Model`'s `updateSubrange t 0 0 0`. -/
theorem csr_update0_eq (t : BitVec 64) : Sail.BitVec.update t 0 0#1 = Arch_Model.updateSubrange t 0 0 0#1 := by
  simp [Sail.BitVec.update, Sail.BitVec.updateSubrange', Arch_Model.updateSubrange, BitVec.and_comm]

/-- The whole of a doubleword. -/
theorem extractLsb_63_0 (v : BitVec 64) : v.extractLsb 63 0 = v := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi; simp [BitVec.getLsbD_extractLsb]; omega

/-- The whole of a doubleword, as Sail spells bits `xlen - 1 .. 0`. -/
theorem sail_extract_xlen (v : BitVec 64) : BitVec.extractLsb (((64 : Nat) : Int) - 1).toNat 0 v = v :=
  extractLsb_63_0 v

/-- **Sail's `read_CSR` is `Arch_Model`'s, under `Rel`**, on the 21 accessible CSRs: a register `Rel` relates (or a
constant it fixes), `mcountinhibit` and `mvendorid` widened, `~~~tselect`, `mtvec`, and `mepc` through `align_pc`
(C on or off, `Rel.cE_Zca`). The state is unchanged. -/
theorem Rel.readCsr (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrAcc64) :
    LeanRV64IMAC.Functions.read_CSR c s = .ok (Arch_Model.read_CSR a c) s := by
  suffices H : ∀ m, m = LeanRV64IMAC.Functions.read_CSR c → m s = .ok (Arch_Model.read_CSR a c) s from H _ rfl
  intro m hm
  unfold LeanRV64IMAC.Functions.read_CSR at hm
  split at hm
  all_goals subst hm
  case h_36 =>
    -- the fallback: one of the 5 counters after the PMP ranges
    simp only [csrAcc64, List.mem_cons, List.mem_nil_iff, or_false] at hc
    repeat' (rcases hc with rfl | hc)
    all_goals first
      | (exfalso; simp_all; done)
      | (csr_rw [Sail.BitVec.extractLsb, Nat.reduceSub, Nat.reduceAdd, BitVec.reduceExtractLsb,
          BitVec.reduceExtractLsb', BitVec.reduceBEq, Bool.false_and, Bool.and_false, LeanRV64IMAC.Functions.xlen,
          h.readReg .mcycle _ rfl, h.readReg .mtime _ rfl, h.readReg .minstret _ rfl, sail_extract_xlen]
         rfl)
  all_goals first
    | (exfalso; revert hc; decide)
    | (csr_rw [h.readReg .misa _ rfl, h.readReg .mstatus _ rfl, h.readReg .mie _ rfl,
        h.readReg .mip _ rfl, h.readReg .mcause _ rfl, h.readReg .mtval _ rfl, h.readReg .mscratch _ rfl,
        h.readReg .mcountinhibit _ rfl, h.readReg .mvendorid _ rfl, h.readReg .marchid _ rfl,
        h.readReg .mimpid _ rfl, h.readReg .mhartid _ rfl, h.readReg .mconfigptr _ rfl, h.readReg .tselect _ rfl,
        h.readReg .mtvec _ rfl, h.readReg .mepc _ rfl, get_mtvec, get_xepc, LeanRV64IMAC.Functions.align_pc,
        h.cE_Zca, csr_update0_eq, updateSubrange_eq, Sail.BitVec.extractLsb, sail_extract_xlen, zero_extend,
        Sail.BitVec.zeroExtend, LeanRV64IMAC.Functions.xlen, BitVec.zeroExtend, BitVec.setWidth_eq, zeros]
       first
        | rfl
        | decide
        | (simp only [Arch_Model.read_CSR, Arch_Model.get_xepc, Arch_Model.align_pc]; split <;> rfl))

/-! ## The legalizations -/

theorem bv2_cases (b : BitVec 2) : b = 0#2 ∨ b = 1#2 ∨ b = 2#2 ∨ b = 3#2 := by
  revert b; decide

/-- Sail's `bool_to_bits` is `Arch_Model`'s. -/
theorem sail_bool_to_bits_arch (b : Bool) : LeanRV64IMAC.Functions.bool_to_bits b = Arch_Model.bool_to_bits b := by
  cases b <;> rfl

theorem Rel.haveNominalPrivLevel (h : Rel a s) (b : BitVec 2) :
    LeanRV64IMAC.Functions.have_nominal_privLevel b s = .ok (Arch_Model.have_nominal_privLevel a b) s := by
  rcases bv2_cases b with rfl | rfl | rfl | rfl <;>
    csr_rw [LeanRV64IMAC.Functions.have_nominal_privLevel, h.cE_U, h.cE_S] <;> rfl

theorem Rel.lowestSupportedPrivLevel (h : Rel a s) :
    LeanRV64IMAC.Functions.lowest_supported_privLevel () s = .ok .Machine s := by
  csr_rw [LeanRV64IMAC.Functions.lowest_supported_privLevel, h.cE_U]

theorem extStatus_of_bits_dirty (b : BitVec 2) : (extStatus_of_bits b == ExtStatus.Dirty) = (b == 0b11#2) := by
  revert b; decide

/-- Sail's `legalize_mstatus` is `Arch_Model`'s, under `Rel`: field by field, with the extensions' values (S, U off;
no virtual memory) and the privilege MPP may hold (`have_nominal_privLevel`). -/
theorem Rel.legalizeMstatus (h : Rel a s) (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mstatus o v s = .ok (Arch_Model.legalize_mstatus a o v) s := by
  csr_rw [LeanRV64IMAC.Functions.legalize_mstatus, h.cE_S, h.cE_U, h.virtual_memory_supported,
    h.haveNominalPrivLevel, h.lowestSupportedPrivLevel, Mk_Mstatus, hartSupports, extStatus_to_bits,
    extStatus_bits_forwards, extStatus_of_bits_dirty, sail_bool_to_bits_arch,
    _update_Mstatus_SIE, _update_Mstatus_MIE, _update_Mstatus_SPIE, _update_Mstatus_MPIE, _update_Mstatus_VS,
    _update_Mstatus_SPP, _update_Mstatus_MPP, _update_Mstatus_FS, _update_Mstatus_XS, _update_Mstatus_MPRV,
    _update_Mstatus_SUM, _update_Mstatus_MXR, _update_Mstatus_TVM, _update_Mstatus_TW, _update_Mstatus_TSR,
    _update_Mstatus_SPELP, _update_Mstatus_MPELP, _update_Mstatus_SD, updateSubrange_eq,
    _get_Mstatus_SIE, _get_Mstatus_MIE, _get_Mstatus_SPIE, _get_Mstatus_MPIE, _get_Mstatus_VS,
    _get_Mstatus_SPP, _get_Mstatus_MPP, _get_Mstatus_FS, _get_Mstatus_XS, _get_Mstatus_MPRV,
    _get_Mstatus_SUM, _get_Mstatus_MXR, _get_Mstatus_TVM, _get_Mstatus_TW, _get_Mstatus_TSR,
    _get_Mstatus_SPELP, _get_Mstatus_MPELP, privLevel_to_bits_privToSail, Sail.BitVec.extractLsb]
  by_cases hn : Arch_Model.have_nominal_privLevel a (BitVec.extractLsb 12 11 v) = true <;>
    simp only [hn, ite_true, ite_false, Bool.false_eq_true, Int.reduceSub, Int.reduceToNat,
      Arch_Model.legalize_mstatus, Arch_Model.currentlyEnabled, Arch_Model.hartSupports,
      Arch_Model.virtual_memory_supported, Arch_Model.lowest_supported_privLevel, Bool.false_and, Bool.and_false,
      Arch_Model._update_Mstatus_SIE, Arch_Model._update_Mstatus_MIE, Arch_Model._update_Mstatus_SPIE,
      Arch_Model._update_Mstatus_MPIE, Arch_Model._update_Mstatus_VS, Arch_Model._update_Mstatus_SPP,
      Arch_Model._update_Mstatus_MPP, Arch_Model._update_Mstatus_FS, Arch_Model._update_Mstatus_XS,
      Arch_Model._update_Mstatus_MPRV, Arch_Model._update_Mstatus_SUM, Arch_Model._update_Mstatus_MXR,
      Arch_Model._update_Mstatus_TVM, Arch_Model._update_Mstatus_TW, Arch_Model._update_Mstatus_TSR,
      Arch_Model._update_Mstatus_SPELP, Arch_Model._update_Mstatus_MPELP, Arch_Model._update_Mstatus_SD,
      Arch_Model._get_Mstatus_MPIE, Arch_Model._get_Mstatus_MIE, Arch_Model._get_Mstatus_MPP,
      Arch_Model._get_Mstatus_FS, Arch_Model._get_Mstatus_XS, Arch_Model._get_Mstatus_VS,
      LeanRV64IMAC.Functions.privLevel_to_bits, LeanRV64IMAC.Functions.privLevel_bits_backwards,
      Arch_Model.privLevel_to_bits]

theorem Rel.legalizeMisa (h : Rel a s) (m v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_misa m v s = .ok (Arch_Model.legalize_misa a m v) s := by
  csr_rw [LeanRV64IMAC.Functions.legalize_misa, h.readReg .nextPC _ rfl, Mk_Misa, sys_enable_writable_misa,
    LeanRV64IMAC.Functions.ext_veto_disable_C, hartSupports, LeanRV64IMAC.Functions.base_E_enabled,
    sail_bool_to_bits_arch, LeanRV64IMAC.Functions.not, sail_access_eq,
    _update_Misa_A, _update_Misa_B, _update_Misa_C, _update_Misa_D, _update_Misa_E, _update_Misa_F, _update_Misa_H,
    _update_Misa_I, _update_Misa_M, _update_Misa_S, _update_Misa_U, _update_Misa_V, _get_Misa_A, _get_Misa_B,
    _get_Misa_C, _get_Misa_D, _get_Misa_E, _get_Misa_F, _get_Misa_H, _get_Misa_M, _get_Misa_S, _get_Misa_U,
    _get_Misa_V, updateSubrange_eq, Sail.BitVec.extractLsb]
  simp only [Arch_Model.legalize_misa, Arch_Model.sys_enable_writable_misa, Arch_Model.ext_veto_disable_C,
    Arch_Model.hartSupports, Arch_Model._update_Misa_A, Arch_Model._update_Misa_B, Arch_Model._update_Misa_C,
    Arch_Model._update_Misa_D, Arch_Model._update_Misa_E, Arch_Model._update_Misa_F, Arch_Model._update_Misa_H,
    Arch_Model._update_Misa_I, Arch_Model._update_Misa_M, Arch_Model._update_Misa_S, Arch_Model._update_Misa_U,
    Arch_Model._update_Misa_V, Arch_Model._get_Misa_A, Arch_Model._get_Misa_C, Arch_Model._get_Misa_D,
    Arch_Model._get_Misa_F, Arch_Model._get_Misa_M, Arch_Model._get_Misa_S, Arch_Model._get_Misa_U,
    Arch_Model._get_Misa_V, Arch_Model.bool_to_bits]
  split <;> rfl

theorem Rel.legalizeMie (h : Rel a s) (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mie o v s = .ok (Arch_Model.legalize_mie a o v) s := by
  csr_rw [LeanRV64IMAC.Functions.legalize_mie, h.cE_S, Mk_Minterrupts, _update_Minterrupts_SSI,
    _update_Minterrupts_STI, _update_Minterrupts_SEI, _update_Minterrupts_MSI, _update_Minterrupts_MTI,
    _update_Minterrupts_MEI, _get_Minterrupts_MEI, _get_Minterrupts_MTI, _get_Minterrupts_MSI, updateSubrange_eq,
    Sail.BitVec.extractLsb]
  simp only [Arch_Model.legalize_mie, Arch_Model.currentlyEnabled, Arch_Model.hartSupports, Bool.false_and,
    Bool.false_eq_true, ite_false, Arch_Model._update_Minterrupts_SSI, Arch_Model._update_Minterrupts_STI,
    Arch_Model._update_Minterrupts_SEI, Arch_Model._update_Minterrupts_MSI, Arch_Model._update_Minterrupts_MTI,
    Arch_Model._update_Minterrupts_MEI, Arch_Model._get_Minterrupts_MEI, Arch_Model._get_Minterrupts_MTI,
    Arch_Model._get_Minterrupts_MSI]

theorem Rel.legalizeMip (h : Rel a s) (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mip o v s = .ok (Arch_Model.legalize_mip a o v) s := by
  csr_rw [LeanRV64IMAC.Functions.legalize_mip, h.cE_S, Mk_Minterrupts, _update_Minterrupts_SSI,
    _update_Minterrupts_STI, _update_Minterrupts_SEI, updateSubrange_eq, Sail.BitVec.extractLsb]
  simp only [Arch_Model.legalize_mip, Arch_Model.currentlyEnabled, Arch_Model.hartSupports, Bool.false_and,
    Bool.false_eq_true, ite_false, Arch_Model._update_Minterrupts_SSI, Arch_Model._update_Minterrupts_STI,
    Arch_Model._update_Minterrupts_SEI]

theorem legalize_tvec_eq (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_tvec o v = Arch_Model.legalize_tvec o v := by
  unfold LeanRV64IMAC.Functions.legalize_tvec Arch_Model.legalize_tvec
  simp only [Mk_Mtvec, _get_Mtvec_Mode, _update_Mtvec_Mode, Arch_Model._get_Mtvec_Mode,
    Arch_Model._update_Mtvec_Mode, updateSubrange_eq, Sail.BitVec.extractLsb]
  rcases bv2_cases (BitVec.extractLsb 1 0 v) with hm | hm | hm | hm <;> rw [hm] <;> rfl

theorem legalize_mcountinhibit_eq (c : BitVec 32) (v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mcountinhibit c v = Arch_Model.legalize_mcountinhibit c v := by
  simp only [LeanRV64IMAC.Functions.legalize_mcountinhibit, Arch_Model.legalize_mcountinhibit, Mk_Counterin,
    Sail.BitVec.extractLsb]
  rfl

theorem legalize_xepc_eq (v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_xepc v = Arch_Model.legalize_xepc v := by
  simp only [LeanRV64IMAC.Functions.legalize_xepc, Arch_Model.legalize_xepc, hartSupports, Arch_Model.hartSupports,
    ite_true, csr_update0_eq]

/-! ## `Inv` after a write: MPP, MPRV, the trap vector's mode -/

/-- A field disjoint from the written one is unchanged. -/
theorem extract_update_disjoint {w : Nat} (x : BitVec w) (hi lo hi' lo' : Nat) (y : BitVec (hi - lo + 1))
    (hl : lo' ≤ hi') (hl2 : lo ≤ hi) (hd : hi' < lo ∨ hi < lo') :
    (Arch_Model.updateSubrange x hi lo y).extractLsb hi' lo' = x.extractLsb hi' lo' := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi2
  simp only [Arch_Model.updateSubrange, BitVec.getLsbD_extractLsb, BitVec.getLsbD_or, BitVec.getLsbD_and,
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
theorem extract_update_same {w : Nat} (x : BitVec w) (hi lo : Nat) (y : BitVec (hi - lo + 1)) (hw : hi < w)
    (hl : lo ≤ hi) : (Arch_Model.updateSubrange x hi lo y).extractLsb hi lo = y := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi2
  simp only [Arch_Model.updateSubrange, BitVec.getLsbD_extractLsb, BitVec.getLsbD_or, BitVec.getLsbD_and,
    BitVec.getLsbD_not, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth, BitVec.getLsbD_allOnes]
  have h1 : lo + i < w := by omega
  have h3 : ¬ lo + i < lo := by omega
  have h4 : lo + i - lo = i := by omega
  have h5 : i < w := by omega
  simp [h1, h3, h4, hi2, h5]

/-- After `legalize_mstatus`, MPP is Machine (0b11): U and S are off, so no other privilege is nominal. -/
theorem legalize_mstatus_mpp (a : Arch_Model.Machine) (o v : BitVec 64) :
    Arch_Model._get_Mstatus_MPP (Arch_Model.legalize_mstatus a o v) = 0b11#2 := by
  simp only [Arch_Model.legalize_mstatus, Arch_Model._get_Mstatus_MPP, Arch_Model._update_Mstatus_SD,
    Arch_Model._update_Mstatus_SIE, Arch_Model._update_Mstatus_MIE, Arch_Model._update_Mstatus_SPIE,
    Arch_Model._update_Mstatus_MPIE, Arch_Model._update_Mstatus_VS, Arch_Model._update_Mstatus_SPP,
    Arch_Model._update_Mstatus_MPP]
  simp (disch := omega) only [extract_update_disjoint, extract_update_same]
  simp only [Arch_Model.have_nominal_privLevel, Arch_Model.currentlyEnabled, Arch_Model.hartSupports,
    Bool.false_and, Arch_Model.lowest_supported_privLevel, Arch_Model.privLevel_to_bits, Bool.false_eq_true,
    ite_false]
  rcases bv2_cases (BitVec.extractLsb 12 11 v) with hm | hm | hm | hm <;> simp only [hm] <;> rfl

/-- After `legalize_mstatus`, MPRV is 0: U is off. -/
theorem legalize_mstatus_mprv (a : Arch_Model.Machine) (o v : BitVec 64) :
    Arch_Model._get_Mstatus_MPRV (Arch_Model.legalize_mstatus a o v) = 0#1 := by
  simp only [Arch_Model.legalize_mstatus, Arch_Model._get_Mstatus_MPRV, Arch_Model._update_Mstatus_SD,
    Arch_Model._update_Mstatus_SIE, Arch_Model._update_Mstatus_MIE, Arch_Model._update_Mstatus_SPIE,
    Arch_Model._update_Mstatus_MPIE, Arch_Model._update_Mstatus_VS, Arch_Model._update_Mstatus_SPP,
    Arch_Model._update_Mstatus_MPP, Arch_Model._update_Mstatus_FS, Arch_Model._update_Mstatus_XS,
    Arch_Model._update_Mstatus_MPRV]
  simp (disch := omega) only [extract_update_disjoint, extract_update_same]
  simp [Arch_Model.currentlyEnabled, Arch_Model.hartSupports]

/-- `legalize_tvec` keeps a direct or vectored mode: a written reserved mode keeps the old one. -/
theorem legalize_tvec_mode {o : BitVec 64}
    (ho : Arch_Model._get_Mtvec_Mode o = 0b00#2 ∨ Arch_Model._get_Mtvec_Mode o = 0b01#2) (v : BitVec 64) :
    Arch_Model._get_Mtvec_Mode (Arch_Model.legalize_tvec o v) = 0b00#2 ∨
      Arch_Model._get_Mtvec_Mode (Arch_Model.legalize_tvec o v) = 0b01#2 := by
  unfold Arch_Model.legalize_tvec
  rcases bv2_cases (Arch_Model._get_Mtvec_Mode v) with hm | hm | hm | hm
  · rw [hm]; exact Or.inl hm
  · rw [hm]; exact Or.inr hm
  all_goals
    rw [hm]
    show Arch_Model._get_Mtvec_Mode (Arch_Model._update_Mtvec_Mode v (Arch_Model._get_Mtvec_Mode o)) = _ ∨
      Arch_Model._get_Mtvec_Mode (Arch_Model._update_Mtvec_Mode v (Arch_Model._get_Mtvec_Mode o)) = _
    simp only [Arch_Model._update_Mtvec_Mode, Arch_Model._get_Mtvec_Mode] at ho ⊢
    rw [extract_update_same _ 1 0 _ (by omega) (by omega)]
    exact ho

/-! ## Writes -/

/-- Sail's read of a register it has just written. -/
theorem readReg_setReg_same (s : St) (r : Register) (v : RegisterType r) :
    (PreSail.readReg r : SailM (RegisterType r)) (s.setReg r v) = .ok v (s.setReg r v) :=
  readReg_of_get (setReg_get_same s r v)

/-- All 64 bits of a doubleword replaced: the new doubleword. -/
theorem updateSubrange_63_0 (x v : BitVec 64) : Arch_Model.updateSubrange x 63 0 v = v := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp [Arch_Model.updateSubrange, BitVec.getLsbD_or, BitVec.getLsbD_and, BitVec.getLsbD_shiftLeft, hi]

/-- The rewriting of Sail's `write_CSR` on a literal number: its match (the cases after the PMP ranges too) and
the reads before the write. -/
syntax "csr_write_rw" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| csr_write_rw [$args,*]) => `(tactic| csr_rw [LeanRV64IMAC.Functions.write_CSR, Prod.mk.injEq,
      BitVec.reduceEq, false_and, and_false, imp_false, not_false_eq_true, Sail.BitVec.extractLsb, Nat.reduceSub,
      Nat.reduceAdd, BitVec.reduceExtractLsb, BitVec.reduceExtractLsb', BitVec.reduceBEq, Bool.false_and,
      Bool.and_false, LeanRV64IMAC.Functions.xlen, Nat.reduceBEq, Int.reduceOfNat, Int.reduceNatCast,
      Int.reduceSub, Int.reduceToNat, readReg_setReg_same, updateSubrange_eq,
      sail_extract_xlen, $args,*])

/-- **Sail's `write_CSR` is `Arch_Model`'s, under `Rel`**, on the 13 writable CSRs: Sail writes the register
`Arch_Model` writes, with the same legalized value (`Rel.legalizeMisa`, `Rel.legalizeMstatus`, `Rel.legalizeMie`,
`Rel.legalizeMip`, `legalize_tvec_eq`, `legalize_mcountinhibit_eq`, `legalize_xepc_eq`; a write to `minstret` also
clears `minstret_increment`), and returns `Ok`. The state is related to `Arch_Model`'s machine after the write
(`Inv` kept: `legalize_mstatus_mpp`, `legalize_mstatus_mprv`, `legalize_tvec_mode`). -/
theorem Rel.writeCsr (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrWritable64) (v : BitVec 64) :
    ∃ fv s', LeanRV64IMAC.Functions.write_CSR c v s = .ok (.Ok fv) s' ∧ Rel (Arch_Model.write_CSR a c v).2 s' := by
  have hinv := h.inv
  simp only [csrWritable64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  rcases hc with rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl
  · -- misa
    refine ⟨Arch_Model.legalize_misa a a.csr.misa v, s.setReg .misa (Arch_Model.legalize_misa a a.csr.misa v), ?_,
      h.setReg .misa _ (a' := (Arch_Model.write_CSR a 0x301#12 v).2) rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .misa _ rfl, h.legalizeMisa]
  · -- mstatus
    have hm : Arch_Model.legalize_mstatus a a.csr.mstatus v = (Arch_Model.write_CSR a 0x300#12 v).2.csr.mstatus :=
      rfl
    refine ⟨Arch_Model.legalize_mstatus a a.csr.mstatus v,
      s.setReg .mstatus (Arch_Model.legalize_mstatus a a.csr.mstatus v), ?_,
      h.setReg .mstatus _ (a' := (Arch_Model.write_CSR a 0x300#12 v).2) rfl (by expect_ne) rfl rfl
        ⟨hinv.priv, Or.inr (hm ▸ legalize_mstatus_mpp _ _ _), hm ▸ legalize_mstatus_mprv _ _ _, hinv.mtvec, hinv.pc0⟩⟩
    csr_write_rw [h.readReg .mstatus _ rfl, h.legalizeMstatus]
  · -- mie
    refine ⟨Arch_Model.legalize_mie a a.csr.mie v, s.setReg .mie (Arch_Model.legalize_mie a a.csr.mie v), ?_,
      h.setReg .mie _ (a' := (Arch_Model.write_CSR a 0x304#12 v).2) rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .mie _ rfl, h.legalizeMie]
  · -- mip
    refine ⟨Arch_Model.legalize_mip a a.csr.mip v, s.setReg .mip (Arch_Model.legalize_mip a a.csr.mip v), ?_,
      h.setReg .mip _ (a' := (Arch_Model.write_CSR a 0x344#12 v).2) rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .mip _ rfl, h.legalizeMip]
  · -- mcause
    refine ⟨v, s.setReg .mcause v, ?_,
      h.setReg .mcause _ (a' := (Arch_Model.write_CSR a 0x342#12 v).2) rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw []
  · -- mtval
    refine ⟨v, s.setReg .mtval v, ?_,
      h.setReg .mtval _ (a' := (Arch_Model.write_CSR a 0x343#12 v).2) rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw []
  · -- mscratch
    refine ⟨v, s.setReg .mscratch v, ?_,
      h.setReg .mscratch _ (a' := (Arch_Model.write_CSR a 0x340#12 v).2) rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw []
  · -- mcountinhibit
    refine ⟨(Arch_Model.legalize_mcountinhibit a.csr.mcountinhibit v).zeroExtend 64,
      s.setReg .mcountinhibit (Arch_Model.legalize_mcountinhibit a.csr.mcountinhibit v), ?_,
      h.setReg .mcountinhibit _ (a' := (Arch_Model.write_CSR a 0x320#12 v).2) rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .mcountinhibit _ rfl, legalize_mcountinhibit_eq, zero_extend, Sail.BitVec.zeroExtend]
  · -- tselect
    refine ⟨v, s.setReg .tselect v, ?_,
      h.setReg .tselect _ (a' := (Arch_Model.write_CSR a 0x7A0#12 v).2) rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw []
  · -- mtvec
    refine ⟨Arch_Model.legalize_tvec a.csr.mtvec v, s.setReg .mtvec (Arch_Model.legalize_tvec a.csr.mtvec v), ?_,
      h.setReg .mtvec _ (a' := (Arch_Model.write_CSR a 0x305#12 v).2) rfl (by expect_ne) rfl rfl
        ⟨hinv.priv, hinv.mpp, hinv.mprv, legalize_tvec_mode hinv.mtvec v, hinv.pc0⟩⟩
    csr_write_rw [set_mtvec, h.readReg .mtvec _ rfl, legalize_tvec_eq]
  · -- mepc
    refine ⟨Arch_Model.legalize_xepc v, s.setReg .mepc (Arch_Model.legalize_xepc v), ?_,
      h.setReg .mepc _ (a' := (Arch_Model.write_CSR a 0x341#12 v).2) rfl (by expect_ne) rfl rfl
        (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [set_xepc, legalize_xepc_eq]
  · -- mcycle
    refine ⟨v, s.setReg .mcycle (Arch_Model.updateSubrange a.csr.mcycle 63 0 v), ?_,
      h.setReg .mcycle _ (a' := (Arch_Model.write_CSR a 0xB00#12 v).2) (by rw [updateSubrange_63_0]; rfl)
        (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)⟩
    csr_write_rw [h.readReg .mcycle _ rfl]
    try rfl
  · -- minstret; minstret_increment cleared
    have h1 := h.setReg .minstret (Arch_Model.updateSubrange a.csr.minstret 63 0 v)
      (a' := a.setCsr { a.csr with minstret := v }) (by rw [updateSubrange_63_0]; rfl) (by expect_ne) rfl rfl
      (hinv.congr rfl rfl rfl hinv.pc0)
    have h2 := h1.setReg .minstret_increment false (a' := (Arch_Model.write_CSR a 0xB02#12 v).2) rfl
      (by expect_ne) rfl rfl (hinv.congr rfl rfl rfl hinv.pc0)
    refine ⟨v, _, ?_, h2⟩
    csr_write_rw [h.readReg .minstret _ rfl]
    try rfl

/-! ## MRET -/

/-- MRET's callback looks `mstatus` up in Sail's CSR name map (a string match): it is there. -/
theorem csr_name_mstatus : csr_name_map_backwards "mstatus" s = .ok 0x300#12 s := rfl

/-- **Sail's `exception_handler … CTL_MRET` is `Arch_Model`'s, under `Rel`** (for every privilege and pc argument,
which the MRET branch does not use): MIE := MPIE, MPIE := 1, the privilege := MPP, which is Machine (MPP 0b11) or User
(MPP 0b00, its reset value) under `Inv` (never Sail's internal error on 0b10), MPP := Machine (U is off), MPRV := 0
when the new privilege is User; the `mstatus` callback changes nothing; the pc returned is `align_pc mepc`. The state
is related to `Arch_Model`'s machine after MRET (`Inv` kept: MPP 0b11, MPRV 0). -/
theorem Rel.exception_handler_mret (h : Rel a s) :
    ∃ s', (∀ (p : Privilege) (pc : BitVec 64),
        LeanRV64IMAC.Functions.exception_handler p (ctl_result.CTL_MRET ()) pc s =
          .ok (Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).1 s') ∧
      Rel (Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).2 s' := by
  have hinv := h.inv
  -- `Arch_Model`'s values, in the order Sail writes them
  generalize hms1 : Arch_Model.updateSubrange a.csr.mstatus 3 3 (a.csr.mstatus.extractLsb 7 7) = ms1
  generalize hms2 : Arch_Model.updateSubrange ms1 7 7 1#1 = ms2
  generalize hms3 : Arch_Model.updateSubrange ms2 12 11 3#2 = ms3
  have mpp1 : Arch_Model._get_Mstatus_MPP ms1 = Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    show ms1.extractLsb 12 11 = a.csr.mstatus.extractLsb 12 11
    rw [← hms1, extract_update_disjoint _ 3 3 12 11 _ (by omega) (by omega) (by omega)]
  have mpp2 : Arch_Model._get_Mstatus_MPP ms2 = Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    show ms2.extractLsb 12 11 = a.csr.mstatus.extractLsb 12 11
    rw [← hms2, extract_update_disjoint _ 7 7 12 11 _ (by omega) (by omega) (by omega)]
    exact mpp1
  have mprv1 : Arch_Model._get_Mstatus_MPRV ms1 = Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    show ms1.extractLsb 17 17 = a.csr.mstatus.extractLsb 17 17
    rw [← hms1, extract_update_disjoint _ 3 3 17 17 _ (by omega) (by omega) (by omega)]
  have mprv2 : Arch_Model._get_Mstatus_MPRV ms2 = Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    show ms2.extractLsb 17 17 = a.csr.mstatus.extractLsb 17 17
    rw [← hms2, extract_update_disjoint _ 7 7 17 17 _ (by omega) (by omega) (by omega)]
    exact mprv1
  have mprv3 : Arch_Model._get_Mstatus_MPRV ms3 = Arch_Model._get_Mstatus_MPRV a.csr.mstatus := by
    show ms3.extractLsb 17 17 = a.csr.mstatus.extractLsb 17 17
    rw [← hms3, extract_update_disjoint _ 12 11 17 17 _ (by omega) (by omega) (by omega)]
    exact mprv2
  have mpp3 : Arch_Model._get_Mstatus_MPP ms3 = 0b11#2 := by
    show ms3.extractLsb 12 11 = _
    rw [← hms3, extract_update_same _ 12 11 _ (by omega) (by omega)]
  -- Sail's register reads before its writes
  have g1 := h.o .mstatus _ rfl
  have g2 := h.o .mepc _ rfl
  have g3 := h.o .cur_privilege _ rfl
  -- `Rel` after Sail's first two writes (`mstatus` twice)
  have h1 := h.setReg .mstatus ms1 (a' := { a with csr := { a.csr with mstatus := ms1 } }) rfl (by expect_ne) rfl rfl
    ⟨hinv.priv, mpp1 ▸ hinv.mpp, mprv1 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  have h2 := h1.setReg .mstatus ms2 (a' := { a with csr := { a.csr with mstatus := ms2 } }) rfl (by expect_ne) rfl
    rfl ⟨hinv.priv, mpp2 ▸ hinv.mpp, mprv2 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
  rcases hinv.mpp with hb0 | hb3
  · -- MPP 0b00 (its reset value): the privilege becomes User, then MPP := Machine and MPRV := 0
    have hb : ms2.extractLsb 12 11 = 0#2 := mpp2.trans hb0
    generalize hms4 : Arch_Model.updateSubrange ms3 17 17 0#1 = ms4
    have mpp4 : Arch_Model._get_Mstatus_MPP ms4 = 0b11#2 := by
      show ms4.extractLsb 12 11 = _
      rw [← hms4, extract_update_disjoint _ 17 17 12 11 _ (by omega) (by omega) (by omega)]
      exact mpp3
    have mprv4 : Arch_Model._get_Mstatus_MPRV ms4 = 0#1 := by
      show ms4.extractLsb 17 17 = _
      rw [← hms4, extract_update_same _ 17 17 _ (by omega) (by omega)]
    have h3 := h2.setReg .cur_privilege Privilege.User
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .user }) rfl (by expect_ne) rfl rfl
      ⟨user_ne_supervisor, mpp2 ▸ hinv.mpp, mprv2 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
    have h4 := h3.setReg .mstatus ms3 (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .user }) rfl
      (by expect_ne) rfl rfl ⟨user_ne_supervisor, Or.inr mpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
    have h5 := h4.setReg .mstatus ms4 (a' := { a with csr := { a.csr with mstatus := ms4 }, priv := .user }) rfl
      (by expect_ne) rfl rfl ⟨user_ne_supervisor, Or.inr mpp4, mprv4, hinv.mtvec, hinv.pc0⟩
    have harch : Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (Arch_Model.align_pc a a.csr.mepc, { a with csr := { a.csr with mstatus := ms4 }, priv := .user }) := by
      have : Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .user := by rw [hb]; rfl
      simp only [Arch_Model.exception_handler, Arch_Model.get_xepc, Arch_Model._get_Mstatus_MPIE,
        Arch_Model._get_Mstatus_MPP, hms1, hms2, this, Arch_Model.currentlyEnabled, Arch_Model.hartSupports,
        Bool.false_and, Bool.false_eq_true, ite_false, Arch_Model.privLevel_to_bits, hms3, Arch_Model.align_pc]
      simp only [bne, reduceCtorEq, decide_false, Bool.not_false, ite_true, hms4, beq_iff_eq]
      rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, h5⟩
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE, Sail.BitVec.extractLsb, hms1, hms2,
      _get_Mstatus_MPP, hb, privLevel_bits_forwards, h3.cE_U, LeanRV64IMAC.Functions.privLevel_to_bits,
      LeanRV64IMAC.Functions.privLevel_bits_backwards, hms3, hms4, privToSail, bne, priv_beq, privNat, Nat.reduceBEq,
      Bool.not_true, Bool.not_false, hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus,
      sail_extract_xlen, LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc,
      LeanRV64IMAC.Functions.align_pc, h5.cE_Zca, csr_update0_eq, zeros]
    simp only [Arch_Model.align_pc, Arch_Model.currentlyEnabled, Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl
  · -- MPP 0b11: the privilege stays Machine, MPP := Machine, MPRV untouched
    have hb : ms2.extractLsb 12 11 = 3#2 := mpp2.trans hb3
    have h3 := h2.setReg .cur_privilege Privilege.Machine
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .machine }) rfl (by expect_ne) rfl rfl
      ⟨machine_ne_supervisor, mpp2 ▸ hinv.mpp, mprv2 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
    have h4 := h3.setReg .mstatus ms3 (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .machine }) rfl
      (by expect_ne) rfl rfl ⟨machine_ne_supervisor, Or.inr mpp3, mprv3 ▸ hinv.mprv, hinv.mtvec, hinv.pc0⟩
    have harch : Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (Arch_Model.align_pc a a.csr.mepc, { a with csr := { a.csr with mstatus := ms3 }, priv := .machine }) := by
      have : Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .machine := by rw [hb]; rfl
      simp only [Arch_Model.exception_handler, Arch_Model.get_xepc, Arch_Model._get_Mstatus_MPIE,
        Arch_Model._get_Mstatus_MPP, hms1, hms2, this, Arch_Model.currentlyEnabled, Arch_Model.hartSupports,
        Bool.false_and, Bool.false_eq_true, ite_false, Arch_Model.privLevel_to_bits, hms3, Arch_Model.align_pc,
        bne_self_eq_false]
      rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, h4⟩
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE, Sail.BitVec.extractLsb, hms1, hms2,
      _get_Mstatus_MPP, hb, privLevel_bits_forwards, h3.cE_U, LeanRV64IMAC.Functions.privLevel_to_bits,
      LeanRV64IMAC.Functions.privLevel_bits_backwards, hms3, privToSail, bne, priv_beq, privNat, Nat.reduceBEq,
      Bool.not_true, hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus,
      sail_extract_xlen, LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc,
      LeanRV64IMAC.Functions.align_pc, h4.cE_Zca, csr_update0_eq, zeros]
    simp only [Arch_Model.align_pc, Arch_Model.currentlyEnabled, Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl

/-! ## The Zicfilp and FIOM reads of an instruction -/

/-- Sail's `update_elp_state` under `Rel`: Zicfilp is off, so nothing changes. -/
theorem Rel.update_elp_state (h : Rel a s) (r : regidx) : update_elp_state r s = .ok () s := by
  csr_rw [LeanRV64IMAC.Functions.update_elp_state, h.cE_Zicfilp]

/-- Sail's `is_fiom_active` under `Rel`: false (`menvcfg` and `senvcfg` are 0; the privilege is never virtual). -/
theorem Rel.is_fiom_active (h : Rel a s) : is_fiom_active () s = .ok false s := by
  have hp := h.readReg .cur_privilege _ rfl
  cases hpa : a.priv <;> simp only [hpa, privToSail] at hp <;>
    csr_rw [LeanRV64IMAC.Functions.is_fiom_active, hp, h.readReg .menvcfg _ rfl, h.readReg .senvcfg _ rfl] <;>
    rfl

/-! ## The CSR file through `sailIface64` (the fields of `SailPrim`) -/

/-- The accessible CSRs are not the reservation's two numbers. -/
theorem csrAcc64_not_res {c : BitVec 12} (hc : c ∈ csrAcc64) :
    (c == LIFTRV64Sail.ISem.resValidCsr) = false ∧ (c == LIFTRV64Sail.ISem.resAddrCsr) = false := by
  simp only [csrAcc64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals decide

/-- Under `Rel`, `sailIface64`'s CSR read of an accessible CSR is `Arch_Model`'s. -/
theorem Rel.rdCsrIface (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrAcc64) :
    Sail_Bridge.sailRdCsr s c = Arch_Model.read_CSR a c := by
  obtain ⟨hv, ha⟩ := csrAcc64_not_res hc
  simp only [LIFTRV64Sail.Sail_Bridge.sailRdCsr, hv, ha, Bool.false_eq_true, ite_false]
  exact readOr_of_ok (h.readCsr hc)

/-- Under `Rel`, `sailIface64`'s CSR check is `Arch_Model`'s. -/
theorem Rel.checkIface (h : Rel a s) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) :
    Sail_Bridge.sailCheck s c p w = Arch_Model.check_CSR a c p w :=
  readOr_of_ok (h.checkCsr c p w)

/-- Under `Rel`, `sailIface64`'s CSR write of a writable CSR is Sail's `write_CSR` (`Ok`), in a state related to
`Arch_Model`'s machine after the write. -/
theorem Rel.wrCsrIface (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrWritable64) (v : BitVec 64) :
    (∃ fv, LeanRV64IMAC.Functions.write_CSR c v s = .ok (.Ok fv) (Sail_Bridge.sailWrCsr s c v)) ∧
      Rel (Arch_Model.write_CSR a c v).2 (Sail_Bridge.sailWrCsr s c v) := by
  obtain ⟨fv, s', e, hr⟩ := h.writeCsr hc v
  obtain ⟨hv, ha⟩ := csrAcc64_not_res (csrWritable64_acc hc)
  have hs : Sail_Bridge.sailWrCsr s c v = s' := by
    simp only [LIFTRV64Sail.Sail_Bridge.sailWrCsr, hv, ha, Bool.false_eq_true, ite_false, stateOf, e]
  rw [hs]
  exact ⟨⟨fv, e⟩, hr⟩

/-- `SailPrim.check` under `Rel`. -/
theorem Rel.prim_check (h : Rel a s) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) :
    LeanRV64IMAC.Functions.check_CSR c (privToSail p) w s = .ok (Sail_Bridge.sailCheck s c p w) s := by
  rw [h.checkIface]; exact h.checkCsr c p w

/-- `SailPrim.rdCsr` under `Rel`: a CSR Sail's check accepts is accessible here, and Sail reads it unchanged. -/
theorem Rel.prim_rdCsr (h : Rel a s) (c : BitVec 12) (w : Bool)
    (hc : Sail_Bridge.sailCheck s c (Sail_Bridge.sailPriv s) w = true) :
    LeanRV64IMAC.Functions.read_CSR c s = .ok (Sail_Bridge.sailRdCsr s c) s := by
  rw [h.checkIface, h.sailPriv_eq] at hc
  have hm := check_CSR_mem hc
  rw [h.rdCsrIface hm]
  exact h.readCsr hm

/-- `SailPrim.wrCsr` under `Rel`: a CSR Sail's check accepts for a write is writable here. -/
theorem Rel.prim_wrCsr (h : Rel a s) (c : BitVec 12) (v : BitVec 64)
    (hc : Sail_Bridge.sailCheck s c (Sail_Bridge.sailPriv s) true = true) :
    ∃ fv, LeanRV64IMAC.Functions.write_CSR c v s = .ok (.Ok fv) (Sail_Bridge.sailWrCsr s c v) := by
  rw [h.checkIface, h.sailPriv_eq] at hc
  exact (h.wrCsrIface (check_CSR_write_mem hc) v).1

/-- `SailPrim.mstatus` under `Rel`. -/
theorem Rel.prim_mstatus (h : Rel a s) :
    (PreSail.readReg Register.mstatus : SailM (BitVec 64)) s = .ok (Sail_Bridge.sailRdCsr s 0x300#12) s := by
  rw [h.rdCsrIface (by decide)]
  exact h.readReg .mstatus _ rfl

/-- `SailPrim.mret` under `Rel`: Sail's MRET handler does not fail. -/
theorem Rel.prim_mret (h : Rel a s) :
    ∃ v s', LeanRV64IMAC.Functions.exception_handler .Machine (ctl_result.CTL_MRET ()) (Sail_Bridge.sailPc s) s =
      .ok v s' := by
  obtain ⟨s', e, -⟩ := h.exception_handler_mret
  exact ⟨_, s', e _ _⟩

end LIFTRV64Sail.Sail_Bridge
