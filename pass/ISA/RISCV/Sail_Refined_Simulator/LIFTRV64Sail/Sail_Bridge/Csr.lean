/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: Sail's CSRs, MRET and SRET under `Rel`

Route 1's RV32 bridge (`LIFTRV32Sail/Sail_Bridge/Csr.lean`) at RV64, with Supervisor and User modes. The RV64
`RV64_Arch_Model`'s CSR functions (`RV64_Arch_Model/Csr.lean`, `RV64_Arch_Model/Trap.lean`) mirror Sail's (`SysControl.lean`,
`ZicsrInsts.lean`, `SysRegs.lean`, `SysExceptions.lean`, `Types.lean` of `LeanRV64IMAC`). This module proves each
equal to Sail's under `Rel` (`Rel.lean`):
- **The extensions** (`Rel.cE_*`): Sail's `currentlyEnabled` under `Rel`, extension by extension: S and U as `misa`'s
  S and U bits, Svbare and Sv39 as S, C and Zca as `misa.C` (`RV64_Arch_Model`'s values); F, V, Zfinx, Smcntrpmf, Zkr,
  Sstc, Zicfilp, Sv32, Sv48, Sv57, Svnapot, Svpbmt, Svrsw60t59b, Zicbom and Zicboz off; Zicsr, Zicntr on; and
  `counter_enabled` (`mcounteren`, `scounteren`).
- **The access check** (`Rel.isCsrAccessible`, `Rel.checkCsr`), for every CSR number, privilege and write flag:
  Sail's `is_CSR_accessible` is a match on 60 literal numbers (`csrNamed64`, `Sys.lean`) and the PMP ranges. On the
  60 both models compute the same value; outside them both say `false`.
- **Reads** (`Rel.readCsr`): where `RV64_Arch_Model`'s check passes, the CSR is one of the 36 accessible here
  (`check_CSR_mem`, `csrAcc64`), and Sail reads it as `RV64_Arch_Model` does, the state unchanged (`sstatus`, `sie`, `sip`
  as views of `mstatus`, `mie`, `mip`: `lower_mstatus_eq`, `lower_mint_eq`).
- **Writes** (`Rel.writeCsr`): where `RV64_Arch_Model`'s write check passes, the CSR is one of the 28 writable here
  (`check_CSR_write_mem`, `csrWritable64`), and Sail's write (with its legalization) returns `Ok` in a state related
  to `RV64_Arch_Model`'s machine after the write. `Inv` holds after it: `legalize_mstatus` writes a nominal MPP and keeps
  SXL and UXL, `legalize_misa` keeps MXL, `legalize_tvec` keeps a direct or vectored mode, `legalize_satp` keeps Bare
  or Sv39, the pc and the profile are not written.
- **MRET and SRET** (`Rel.exception_handler_mret`, `Rel.exception_handler_sret`): Sail's `exception_handler` on
  `CTL_MRET` (MIE := MPIE, MPIE := 1, the privilege := MPP, MPP := the lowest supported privilege, MPRV := 0 when the
  new privilege is not Machine, `align_pc mepc`) and on `CTL_SRET` (SIE := SPIE, SPIE := 1, the privilege := SPP,
  SPP := 0, MPRV := 0, `align_pc sepc`) return `RV64_Arch_Model`'s pc in a state related to `RV64_Arch_Model`'s machine after
  it. Under `Inv` MPP is never the reserved 0b10 (where Sail stops with an internal error).

The CSR callbacks (`csr_id_read_callback`, `csr_id_write_callback`) look the CSR's name up and change nothing
(`Sys.lean`: `csr_id_read_callback_ok`, `csr_id_write_callback_ok` on the 60 named numbers; `csrAcc64` is among them,
`csrAcc64_named`).

Sail's monad is stepped by rewriting (`csr_rw`: a `bind` applied to a state is `bindR` of the first action's result,
proved once on an abstract action; register reads by `Rel.readReg`). No proof here unfolds `bind` or
`EStateM.bind`, and none has the kernel look a register up in Sail's map.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Sys
import LIFTRV64Sail.Sail_Bridge.Mem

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

variable {a : RV64_Arch_Model.Machine} {s : St}

/-! ## The extensions -/

/-- The unfolding for one `currentlyEnabled` call under `Rel`: Sail's recursive definition and its register reads
(`misa`, `mstatus`, the privilege, and the Zicfilp registers), by rewriting. -/
macro "ce_simp" h:term : tactic => `(tactic| (
  csr_rw [currentlyEnabled, get_xLPE, hartSupports, LeanRV64IMAC.Functions.xlen, LeanRV64IMAC.Functions.not,
    ($h).readReg .misa _ rfl, ($h).readReg .mstatus _ rfl, ($h).readReg .cur_privilege _ rfl,
    ($h).readReg .mseccfg _ rfl, ($h).readReg .menvcfg _ rfl, ($h).readReg .senvcfg _ rfl,
    RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.false_and, Bool.and_false, Bool.true_and,
    Bool.and_true, Bool.false_or, Bool.or_false, _get_Misa_C, RV64_Arch_Model._get_Misa_C, _get_Misa_M,
    RV64_Arch_Model._get_Misa_M, _get_Misa_A, RV64_Arch_Model._get_Misa_A, _get_Misa_S, RV64_Arch_Model._get_Misa_S, _get_Misa_U,
    RV64_Arch_Model._get_Misa_U, Sail.BitVec.extractLsb]
  try rfl))

theorem Rel.cE_Zicsr (h : Rel a s) : currentlyEnabled .Ext_Zicsr s = .ok true s := by ce_simp h
theorem Rel.cE_Zicntr (h : Rel a s) : currentlyEnabled .Ext_Zicntr s = .ok true s := by ce_simp h
theorem Rel.cE_Zifencei (h : Rel a s) : currentlyEnabled .Ext_Zifencei s = .ok true s := by ce_simp h
theorem Rel.cE_F (h : Rel a s) : currentlyEnabled .Ext_F s = .ok false s := by ce_simp h
theorem Rel.cE_V (h : Rel a s) : currentlyEnabled .Ext_V s = .ok false s := by ce_simp h
theorem Rel.cE_Zfinx (h : Rel a s) : currentlyEnabled .Ext_Zfinx s = .ok false s := by ce_simp h
theorem Rel.cE_Smcntrpmf (h : Rel a s) : currentlyEnabled .Ext_Smcntrpmf s = .ok false s := by ce_simp h
theorem Rel.cE_Zkr (h : Rel a s) : currentlyEnabled .Ext_Zkr s = .ok false s := by ce_simp h
theorem Rel.cE_Sstc (h : Rel a s) : currentlyEnabled .Ext_Sstc s = .ok false s := by ce_simp h
theorem Rel.cE_Sv32 (h : Rel a s) : currentlyEnabled .Ext_Sv32 s = .ok false s := by ce_simp h
theorem Rel.cE_Sv48 (h : Rel a s) : currentlyEnabled .Ext_Sv48 s = .ok false s := by ce_simp h
theorem Rel.cE_Sv57 (h : Rel a s) : currentlyEnabled .Ext_Sv57 s = .ok false s := by ce_simp h
theorem Rel.cE_Svnapot (h : Rel a s) : currentlyEnabled .Ext_Svnapot s = .ok false s := by ce_simp h
theorem Rel.cE_Svpbmt (h : Rel a s) : currentlyEnabled .Ext_Svpbmt s = .ok false s := by ce_simp h
theorem Rel.cE_Zicbom (h : Rel a s) : currentlyEnabled .Ext_Zicbom s = .ok false s := by ce_simp h
theorem Rel.cE_Zicboz (h : Rel a s) : currentlyEnabled .Ext_Zicboz s = .ok false s := by ce_simp h

/-- S is enabled when `misa.S` is set. -/
theorem Rel.cE_S (h : Rel a s) : currentlyEnabled .Ext_S s = .ok (RV64_Arch_Model.currentlyEnabled a .Ext_S) s := by
  ce_simp h

/-- U is enabled when `misa.U` is set. -/
theorem Rel.cE_U (h : Rel a s) : currentlyEnabled .Ext_U s = .ok (RV64_Arch_Model.currentlyEnabled a .Ext_U) s := by
  ce_simp h

theorem Rel.cE_Svbare (h : Rel a s) :
    currentlyEnabled .Ext_Svbare s = .ok (RV64_Arch_Model.currentlyEnabled a .Ext_Svbare) s := by ce_simp h

theorem Rel.cE_Sv39 (h : Rel a s) :
    currentlyEnabled .Ext_Sv39 s = .ok (RV64_Arch_Model.currentlyEnabled a .Ext_Sv39) s := by ce_simp h

theorem Rel.cE_Svrsw60t59b (h : Rel a s) : currentlyEnabled .Ext_Svrsw60t59b s = .ok false s := by ce_simp h

theorem Rel.cE_C (h : Rel a s) : currentlyEnabled .Ext_C s = .ok (RV64_Arch_Model.currentlyEnabled a .Ext_C) s := by
  ce_simp h

theorem Rel.cE_Zca (h : Rel a s) : currentlyEnabled .Ext_Zca s = .ok (RV64_Arch_Model.currentlyEnabled a .Ext_Zca) s := by
  ce_simp h

/-- Zicfilp is off: `currentlyEnabled` reads the privilege and `get_xLPE`'s register (Sail evaluates it although
`hartSupports Ext_Zicfilp` is false; in User mode it asks whether S is enabled first), and says false. The privilege
is never a virtual one (`privToSail`). -/
theorem Rel.cE_Zicfilp (h : Rel a s) : currentlyEnabled .Ext_Zicfilp s = .ok false s := by
  have hp := h.readReg .cur_privilege _ rfl
  have hS := h.cE_S
  cases hpa : a.priv <;> simp only [hpa, privToSail] at hp <;>
    cases hse : RV64_Arch_Model.currentlyEnabled a .Ext_S <;> rw [hse] at hS <;>
    csr_rw [currentlyEnabled, get_xLPE, hartSupports, hp, hS, h.readReg .misa _ rfl, h.readReg .mseccfg _ rfl,
      h.readReg .menvcfg _ rfl, h.readReg .senvcfg _ rfl, Bool.false_and, Bool.and_false, ite_self]

theorem Rel.virtual_memory_supported (h : Rel a s) :
    LeanRV64IMAC.Functions.virtual_memory_supported () s = .ok (RV64_Arch_Model.virtual_memory_supported a) s := by
  csr_rw [LeanRV64IMAC.Functions.virtual_memory_supported, h.cE_Sv32, h.cE_Sv39, h.cE_Sv48, h.cE_Sv57,
    Bool.false_or, Bool.or_false, RV64_Arch_Model.virtual_memory_supported]
  simp only [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.false_and, Bool.or_false, Bool.false_or]

/-- Sail's bit access is `RV64_Arch_Model`'s, for every index (out of range both give 0). -/
theorem sail_access_eq {w : Nat} (x : BitVec w) (i : Nat) : Sail.BitVec.access x i = RV64_Arch_Model.access x i := by
  unfold Sail.BitVec.access RV64_Arch_Model.access
  congr 1
  by_cases hi : i < w
  · simp [hi, BitVec.getLsbD_eq_getElem]
  · simp [hi, BitVec.getLsbD_of_ge x i (by omega)]

/-- Sail's `counter_enabled` under `Rel`: `mcounteren` and `scounteren` at the counter's bit, by privilege. -/
theorem Rel.counterEnabled (h : Rel a s) (i : Nat) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.counter_enabled i (privToSail p) s = .ok (RV64_Arch_Model.counter_enabled a i p) s := by
  cases p <;> csr_rw [LeanRV64IMAC.Functions.counter_enabled, feature_enabled_for_priv,
    h.readReg .mcounteren _ rfl, h.readReg .scounteren _ rfl, h.cE_S, privToSail, RV64_Arch_Model.counter_enabled,
    RV64_Arch_Model.feature_enabled_for_priv, LeanRV64IMAC.Functions.not, sail_access_eq] <;> rfl

/-! ## The access check, for every CSR number -/

/-- Outside the named numbers (`csrNamed64`, `Sys.lean`) `RV64_Arch_Model`'s check is `false`. -/
theorem arch_is_CSR_accessible_off (a : RV64_Arch_Model.Machine) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool)
    (hc : c ∉ csrNamed64) : RV64_Arch_Model.is_CSR_accessible a c p w = false := by
  unfold RV64_Arch_Model.is_CSR_accessible
  split
  case h_36 =>
    dsimp only
    simp only [RV64_Arch_Model.sys_pmp_count]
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

/-- **Sail's `is_CSR_accessible` is `RV64_Arch_Model`'s, under `Rel`, for every CSR number**, privilege and write flag.
Off the named numbers both are `false` (`sail_is_CSR_accessible_off`, `arch_is_CSR_accessible_off`); on them
Sail's reads under `Rel` give `RV64_Arch_Model`'s values (S and U as `misa` says; F, V, Zfinx, Smcntrpmf, Zkr off; Zicntr on;
`counter_enabled`; `xlen` is 64; `tselect` as the profile's `triggers` setting, Sail's under `Inv`). -/
theorem Rel.isCsrAccessible (h : Rel a s) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) :
    LeanRV64IMAC.Functions.is_CSR_accessible c (privToSail p) w s =
      .ok (RV64_Arch_Model.is_CSR_accessible a c p w) s := by
  by_cases hc : c ∈ csrNamed64
  case neg => rw [sail_is_CSR_accessible_off c _ w hc, arch_is_CSR_accessible_off a c p w hc]; rfl
  suffices H : ∀ m, m = LeanRV64IMAC.Functions.is_CSR_accessible c (privToSail p) w →
      m s = .ok (RV64_Arch_Model.is_CSR_accessible a c p w) s from H _ rfl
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
         first
           | rfl
           | (cases p <;> rfl))
  all_goals
    rename_i heq
    simp only [Prod.mk.injEq] at heq
    obtain ⟨rfl, -, -⟩ := heq
    subst hm
    csr_rw [h.cE_S, h.cE_U, h.cE_Zkr, h.cE_F, h.cE_V, h.cE_Zfinx, h.cE_Smcntrpmf, h.cE_Zicntr,
      LeanRV64IMAC.Functions.xlen, hartSupports]
    first
      | rfl
      | (simp [RV64_Arch_Model.is_CSR_accessible]; done)
      | (show _ = EStateM.Result.ok a.prof.triggers s
         rw [h.inv.prof])

/-- Sail's `privLevel_to_bits` of `RV64_Arch_Model`'s privilege is `RV64_Arch_Model`'s. -/
theorem privLevel_to_bits_privToSail (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.privLevel_to_bits (privToSail p) = RV64_Arch_Model.privLevel_to_bits p := by
  cases p <;> rfl

/-- **Sail's `check_CSR` is `RV64_Arch_Model`'s, under `Rel`**, for every CSR number, privilege and write flag: the
privilege suffices, a read-only CSR is not written, and the CSR is accessible (`Rel.isCsrAccessible`). -/
theorem Rel.checkCsr (h : Rel a s) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) :
    LeanRV64IMAC.Functions.check_CSR c (privToSail p) w s = .ok (RV64_Arch_Model.check_CSR a c p w) s := by
  csr_rw [LeanRV64IMAC.Functions.check_CSR, h.isCsrAccessible, check_CSR_priv, check_CSR_access, csrPriv,
    csrAccess, RV64_Arch_Model.check_CSR, RV64_Arch_Model.check_CSR_priv, RV64_Arch_Model.check_CSR_access, RV64_Arch_Model.csrPriv,
    RV64_Arch_Model.csrAccess, privLevel_to_bits_privToSail, zopz0zKzJ_u_eq, Sail.BitVec.extractLsb,
    LeanRV64IMAC.Functions.not]
  rfl

/-! ## The CSRs accessible here, and those writable -/

/-- The 36 CSRs `RV64_Arch_Model`'s check accepts (for some privilege and write flag): misa, mstatus, mie, mip, mcause,
mtval, mscratch, mcountinhibit, the five machine information CSRs, tselect, mtvec, mepc, the counters cycle, time,
instret (by `mcounteren` and `scounteren`), mcycle, minstret; medeleg, mideleg, mcounteren, menvcfg; and the
supervisor CSRs sstatus, sie, sip, stvec, sscratch, sepc, scause, stval, satp, scounteren, senvcfg. -/
def csrAcc64 : List (BitVec 12) :=
  [0x301#12, 0x300#12, 0x304#12, 0x344#12, 0x342#12, 0x343#12, 0x340#12, 0x320#12, 0xF11#12, 0xF12#12,
   0xF13#12, 0xF14#12, 0xF15#12, 0x7A0#12, 0x305#12, 0x341#12, 0xC00#12, 0xC01#12, 0xC02#12, 0xB00#12,
   0xB02#12, 0x302#12, 0x303#12, 0x306#12, 0x30A#12, 0x100#12, 0x104#12, 0x144#12, 0x105#12, 0x140#12,
   0x141#12, 0x142#12, 0x143#12, 0x180#12, 0x106#12, 0x10A#12]

/-- The 28 CSRs among them that may be written (bits 11..10 not `0b11`). -/
def csrWritable64 : List (BitVec 12) :=
  [0x301#12, 0x300#12, 0x304#12, 0x344#12, 0x342#12, 0x343#12, 0x340#12, 0x320#12, 0x7A0#12, 0x305#12,
   0x341#12, 0xB00#12, 0xB02#12, 0x302#12, 0x303#12, 0x306#12, 0x30A#12, 0x100#12, 0x104#12, 0x144#12,
   0x105#12, 0x140#12, 0x141#12, 0x142#12, 0x143#12, 0x180#12, 0x106#12, 0x10A#12]

/-- The accessible CSRs are among the numbers Sail's check names (so the callbacks of `Sys.lean` apply). -/
theorem csrAcc64_named {c : BitVec 12} (hc : c ∈ csrAcc64) : c ∈ csrNamed64 := by
  simp only [csrAcc64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals decide

theorem csrWritable64_acc {c : BitVec 12} (hc : c ∈ csrWritable64) : c ∈ csrAcc64 := by
  simp only [csrWritable64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals decide


/-- A CSR `RV64_Arch_Model`'s check accepts is one of `csrAcc64`. -/
theorem check_CSR_mem {c : BitVec 12} {p : LIFTRV.Priv} {w : Bool} (hc : RV64_Arch_Model.check_CSR a c p w = true) :
    c ∈ csrAcc64 := by
  by_cases hn : c ∈ csrNamed64
  case neg =>
    simp only [RV64_Arch_Model.check_CSR, arch_is_CSR_accessible_off a c p w hn, Bool.and_false] at hc
    exact absurd hc (by decide)
  simp only [csrNamed64, List.mem_cons, List.mem_nil_iff, or_false] at hn
  repeat' (rcases hn with rfl | hn)
  all_goals first
    | (decide; done)
    | (exfalso; revert hc; cases p <;> cases w <;> exact Bool.false_ne_true)

/-- A CSR `RV64_Arch_Model`'s check accepts for a write is one of `csrWritable64`. -/
theorem check_CSR_write_mem {c : BitVec 12} {p : LIFTRV.Priv} (hc : RV64_Arch_Model.check_CSR a c p true = true) :
    c ∈ csrWritable64 := by
  have hm := check_CSR_mem hc
  simp only [csrAcc64, List.mem_cons, List.mem_nil_iff, or_false] at hm
  repeat' (rcases hm with rfl | hm)
  all_goals first
    | (decide; done)
    | (exfalso; revert hc; cases p <;> exact Bool.false_ne_true)

/-! ## Reads -/

/-- Sail's `updateSubrange` is `RV64_Arch_Model`'s. -/
theorem updateSubrange_eq {w : Nat} (x : BitVec w) (hi lo : Nat) (y : BitVec (hi - lo + 1)) :
    Sail.BitVec.updateSubrange x hi lo y = RV64_Arch_Model.updateSubrange x hi lo y := by
  simp [Sail.BitVec.updateSubrange, Sail.BitVec.updateSubrange', RV64_Arch_Model.updateSubrange, BitVec.and_comm]

/-- Sail's `update t 0 0` (bit 0 cleared) is `RV64_Arch_Model`'s `updateSubrange t 0 0 0`. -/
theorem csr_update0_eq (t : BitVec 64) : Sail.BitVec.update t 0 0#1 = RV64_Arch_Model.updateSubrange t 0 0 0#1 := by
  simp [Sail.BitVec.update, Sail.BitVec.updateSubrange', RV64_Arch_Model.updateSubrange, BitVec.and_comm]

/-- The whole of a doubleword. -/
theorem extractLsb_63_0 (v : BitVec 64) : v.extractLsb 63 0 = v := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi; simp [BitVec.getLsbD_extractLsb]; omega

/-- The whole of a doubleword, as Sail spells bits `xlen - 1 .. 0`. -/
theorem sail_extract_xlen (v : BitVec 64) : BitVec.extractLsb (((64 : Nat) : Int) - 1).toNat 0 v = v :=
  extractLsb_63_0 v

/-- Sail's `lower_mstatus` (the `sstatus` view) is `RV64_Arch_Model`'s. -/
theorem lower_mstatus_eq (m : BitVec 64) : LeanRV64IMAC.Functions.lower_mstatus m = RV64_Arch_Model.lower_mstatus m := by
  simp only [LeanRV64IMAC.Functions.lower_mstatus, RV64_Arch_Model.lower_mstatus, Mk_Sstatus, zeros, _update_Sstatus_SIE,
    _update_Sstatus_SPIE, _update_Sstatus_SPP, _update_Sstatus_VS, _update_Sstatus_FS, _update_Sstatus_XS,
    _update_Sstatus_SUM, _update_Sstatus_MXR, _update_Sstatus_SPELP, _update_Sstatus_UXL, _update_Sstatus_SD,
    _get_Mstatus_SD, _get_Mstatus_UXL, _get_Mstatus_SPELP, _get_Mstatus_MXR, _get_Mstatus_SUM, _get_Mstatus_XS,
    _get_Mstatus_FS, _get_Mstatus_VS, _get_Mstatus_SPP, _get_Mstatus_SPIE, _get_Mstatus_SIE,
    RV64_Arch_Model._get_Mstatus_SD, RV64_Arch_Model._get_Mstatus_UXL, RV64_Arch_Model._get_Mstatus_SPELP,
    RV64_Arch_Model._get_Mstatus_MXR, RV64_Arch_Model._get_Mstatus_SUM, RV64_Arch_Model._get_Mstatus_XS, RV64_Arch_Model._get_Mstatus_FS,
    RV64_Arch_Model._get_Mstatus_VS, RV64_Arch_Model._get_Mstatus_SPP, RV64_Arch_Model._get_Mstatus_SPIE,
    RV64_Arch_Model._get_Mstatus_SIE, updateSubrange_eq, Sail.BitVec.extractLsb]
  rfl

/-- Sail's `lower_mip` (the `sip` view, by `mideleg`) is `RV64_Arch_Model`'s `lower_mint`. -/
theorem lower_mip_eq (m d : BitVec 64) : LeanRV64IMAC.Functions.lower_mip m d = RV64_Arch_Model.lower_mint m d := by
  simp only [LeanRV64IMAC.Functions.lower_mip, RV64_Arch_Model.lower_mint, Mk_Sinterrupts, zeros,
    _update_Sinterrupts_SSI, _update_Sinterrupts_STI, _update_Sinterrupts_SEI, _get_Minterrupts_SEI,
    _get_Minterrupts_STI, _get_Minterrupts_SSI, RV64_Arch_Model._get_Minterrupts_SEI, RV64_Arch_Model._get_Minterrupts_STI,
    RV64_Arch_Model._get_Minterrupts_SSI, updateSubrange_eq, Sail.BitVec.extractLsb]
  rfl

/-- Sail's `lower_mie` (the `sie` view, by `mideleg`) is `RV64_Arch_Model`'s `lower_mint`. -/
theorem lower_mie_eq (m d : BitVec 64) : LeanRV64IMAC.Functions.lower_mie m d = RV64_Arch_Model.lower_mint m d := by
  simp only [LeanRV64IMAC.Functions.lower_mie, RV64_Arch_Model.lower_mint, Mk_Sinterrupts, zeros,
    _update_Sinterrupts_SSI, _update_Sinterrupts_STI, _update_Sinterrupts_SEI, _get_Minterrupts_SEI,
    _get_Minterrupts_STI, _get_Minterrupts_SSI, RV64_Arch_Model._get_Minterrupts_SEI, RV64_Arch_Model._get_Minterrupts_STI,
    RV64_Arch_Model._get_Minterrupts_SSI, updateSubrange_eq, Sail.BitVec.extractLsb]
  rfl

/-- **Sail's `read_CSR` is `RV64_Arch_Model`'s, under `Rel`**, on the 36 accessible CSRs: a register `Rel` relates (or a
constant it fixes), the 32-bit ones widened, `~~~tselect`, `mtvec`, `stvec`, `mepc` and `sepc` through `align_pc`
(C on or off, `Rel.cE_Zca`), and the supervisor views `sstatus`, `sie`, `sip` (`lower_mstatus_eq`, `lower_mie_eq`,
`lower_mip_eq`). The state is unchanged. -/
theorem Rel.readCsr (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrAcc64) :
    LeanRV64IMAC.Functions.read_CSR c s = .ok (RV64_Arch_Model.read_CSR a c) s := by
  suffices H : ∀ m, m = LeanRV64IMAC.Functions.read_CSR c → m s = .ok (RV64_Arch_Model.read_CSR a c) s from H _ rfl
  intro m hm
  unfold LeanRV64IMAC.Functions.read_CSR at hm
  split at hm
  all_goals subst hm
  case h_36 =>
    -- the fallback: satp and the 5 counters after the PMP ranges
    simp only [csrAcc64, List.mem_cons, List.mem_nil_iff, or_false] at hc
    repeat' (rcases hc with rfl | hc)
    all_goals first
      | (exfalso; simp_all; done)
      | (csr_rw [Sail.BitVec.extractLsb, Nat.reduceSub, Nat.reduceAdd, BitVec.reduceExtractLsb,
          BitVec.reduceExtractLsb', BitVec.reduceBEq, Bool.false_and, Bool.and_false, LeanRV64IMAC.Functions.xlen,
          h.readReg .mcycle _ rfl, h.readReg .mtime _ rfl, h.readReg .minstret _ rfl, h.readReg .satp _ rfl,
          sail_extract_xlen]
         rfl)
  all_goals first
    | (exfalso; revert hc; decide)
    | (csr_rw [h.readReg .misa _ rfl, h.readReg .mstatus _ rfl, h.readReg .mie _ rfl,
        h.readReg .mip _ rfl, h.readReg .mcause _ rfl, h.readReg .mtval _ rfl, h.readReg .mscratch _ rfl,
        h.readReg .mcountinhibit _ rfl, h.readReg .mvendorid _ rfl, h.readReg .marchid _ rfl,
        h.readReg .mimpid _ rfl, h.readReg .mhartid _ rfl, h.readReg .mconfigptr _ rfl, h.readReg .tselect _ rfl,
        h.readReg .mtvec _ rfl, h.readReg .mepc _ rfl, h.readReg .medeleg _ rfl, h.readReg .mideleg _ rfl,
        h.readReg .mcounteren _ rfl, h.readReg .scounteren _ rfl, h.readReg .menvcfg _ rfl,
        h.readReg .senvcfg _ rfl, h.readReg .stvec _ rfl, h.readReg .sscratch _ rfl, h.readReg .sepc _ rfl,
        h.readReg .scause _ rfl, h.readReg .stval _ rfl, get_mtvec, get_stvec, get_xepc,
        LeanRV64IMAC.Functions.align_pc, h.cE_Zca, csr_update0_eq, updateSubrange_eq, Sail.BitVec.extractLsb,
        sail_extract_xlen, zero_extend, Sail.BitVec.zeroExtend, LeanRV64IMAC.Functions.xlen, BitVec.zeroExtend,
        BitVec.setWidth_eq, zeros, lower_mstatus_eq, lower_mip_eq, lower_mie_eq]
       first
        | rfl
        | decide
        | (simp only [RV64_Arch_Model.read_CSR, RV64_Arch_Model.get_xepc, RV64_Arch_Model.align_pc]; split <;> rfl))

/-! ## The legalizations -/

theorem bv2_cases (b : BitVec 2) : b = 0#2 ∨ b = 1#2 ∨ b = 2#2 ∨ b = 3#2 := by
  revert b; decide

theorem bv1_cases' (b : BitVec 1) : b = 0#1 ∨ b = 1#1 := by
  revert b; decide

/-- Sail's `bool_to_bits` is `RV64_Arch_Model`'s. -/
theorem sail_bool_to_bits_arch (b : Bool) : LeanRV64IMAC.Functions.bool_to_bits b = RV64_Arch_Model.bool_to_bits b := by
  cases b <;> rfl

theorem Rel.haveNominalPrivLevel (h : Rel a s) (b : BitVec 2) :
    LeanRV64IMAC.Functions.have_nominal_privLevel b s = .ok (RV64_Arch_Model.have_nominal_privLevel a b) s := by
  rcases bv2_cases b with rfl | rfl | rfl | rfl <;>
    csr_rw [LeanRV64IMAC.Functions.have_nominal_privLevel, h.cE_U, h.cE_S] <;> rfl

/-- The lowest supported privilege: User when U is enabled, else Machine. -/
theorem Rel.lowestSupportedPrivLevel (h : Rel a s) :
    LeanRV64IMAC.Functions.lowest_supported_privLevel () s =
      .ok (privToSail (RV64_Arch_Model.lowest_supported_privLevel a)) s := by
  csr_rw [LeanRV64IMAC.Functions.lowest_supported_privLevel, h.cE_U]
  simp only [RV64_Arch_Model.lowest_supported_privLevel]
  cases RV64_Arch_Model.currentlyEnabled a .Ext_U <;> rfl

theorem extStatus_of_bits_dirty (b : BitVec 2) : (extStatus_of_bits b == ExtStatus.Dirty) = (b == 0b11#2) := by
  revert b; decide

/-- Sail's `legalize_mstatus` is `RV64_Arch_Model`'s, under `Rel`: field by field, with the extensions' values (S, U and
virtual memory as `misa` says) and the privilege MPP may hold (`have_nominal_privLevel`, else the lowest supported
one). -/
theorem Rel.legalizeMstatus (h : Rel a s) (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mstatus o v s = .ok (RV64_Arch_Model.legalize_mstatus a o v) s := by
  have hv : RV64_Arch_Model.virtual_memory_supported a = RV64_Arch_Model.currentlyEnabled a .Ext_S := by
    simp [RV64_Arch_Model.virtual_memory_supported, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports]
  cases hS : RV64_Arch_Model.currentlyEnabled a .Ext_S <;> cases hU : RV64_Arch_Model.currentlyEnabled a .Ext_U <;>
    cases hn : RV64_Arch_Model.have_nominal_privLevel a (BitVec.extractLsb 12 11 v) <;>
  csr_rw [LeanRV64IMAC.Functions.legalize_mstatus, h.cE_S, h.cE_U, h.virtual_memory_supported, hv, hS, hU,
    h.haveNominalPrivLevel, hn, h.lowestSupportedPrivLevel, privLevel_to_bits_privToSail, Mk_Mstatus, hartSupports,
    extStatus_to_bits, extStatus_bits_forwards, extStatus_of_bits_dirty, sail_bool_to_bits_arch,
    _update_Mstatus_SIE, _update_Mstatus_MIE, _update_Mstatus_SPIE, _update_Mstatus_MPIE, _update_Mstatus_VS,
    _update_Mstatus_SPP, _update_Mstatus_MPP, _update_Mstatus_FS, _update_Mstatus_XS, _update_Mstatus_MPRV,
    _update_Mstatus_SUM, _update_Mstatus_MXR, _update_Mstatus_TVM, _update_Mstatus_TW, _update_Mstatus_TSR,
    _update_Mstatus_SPELP, _update_Mstatus_MPELP, _update_Mstatus_SD, updateSubrange_eq,
    _get_Mstatus_SIE, _get_Mstatus_MIE, _get_Mstatus_SPIE, _get_Mstatus_MPIE, _get_Mstatus_VS,
    _get_Mstatus_SPP, _get_Mstatus_MPP, _get_Mstatus_FS, _get_Mstatus_XS, _get_Mstatus_MPRV,
    _get_Mstatus_SUM, _get_Mstatus_MXR, _get_Mstatus_TVM, _get_Mstatus_TW, _get_Mstatus_TSR,
    _get_Mstatus_SPELP, _get_Mstatus_MPELP, Sail.BitVec.extractLsb] <;>
  simp only [RV64_Arch_Model.legalize_mstatus, RV64_Arch_Model.hartSupports, hv, hS, hU, hn,
      RV64_Arch_Model.lowest_supported_privLevel,
      RV64_Arch_Model._update_Mstatus_SIE, RV64_Arch_Model._update_Mstatus_MIE, RV64_Arch_Model._update_Mstatus_SPIE,
      RV64_Arch_Model._update_Mstatus_MPIE, RV64_Arch_Model._update_Mstatus_VS, RV64_Arch_Model._update_Mstatus_SPP,
      RV64_Arch_Model._update_Mstatus_MPP, RV64_Arch_Model._update_Mstatus_FS, RV64_Arch_Model._update_Mstatus_XS,
      RV64_Arch_Model._update_Mstatus_MPRV, RV64_Arch_Model._update_Mstatus_SUM, RV64_Arch_Model._update_Mstatus_MXR,
      RV64_Arch_Model._update_Mstatus_TVM, RV64_Arch_Model._update_Mstatus_TW, RV64_Arch_Model._update_Mstatus_TSR,
      RV64_Arch_Model._update_Mstatus_SPELP, RV64_Arch_Model._update_Mstatus_MPELP, RV64_Arch_Model._update_Mstatus_SD,
      RV64_Arch_Model._get_Mstatus_SIE, RV64_Arch_Model._get_Mstatus_MIE, RV64_Arch_Model._get_Mstatus_SPIE,
      RV64_Arch_Model._get_Mstatus_MPIE, RV64_Arch_Model._get_Mstatus_VS, RV64_Arch_Model._get_Mstatus_SPP,
      RV64_Arch_Model._get_Mstatus_MPP, RV64_Arch_Model._get_Mstatus_FS, RV64_Arch_Model._get_Mstatus_XS,
      RV64_Arch_Model._get_Mstatus_MPRV, RV64_Arch_Model._get_Mstatus_SUM, RV64_Arch_Model._get_Mstatus_MXR,
      RV64_Arch_Model._get_Mstatus_TVM, RV64_Arch_Model._get_Mstatus_TW, RV64_Arch_Model._get_Mstatus_TSR,
      RV64_Arch_Model._get_Mstatus_SPELP, RV64_Arch_Model._get_Mstatus_MPELP,
      RV64_Arch_Model.bool_to_bits, Bool.false_eq_true, ite_false, ite_true, Int.reduceSub, Int.reduceToNat] <;>
  rfl

theorem Rel.legalizeMisa (h : Rel a s) (m v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_misa m v s = .ok (RV64_Arch_Model.legalize_misa a m v) s := by
  have hw : a.prof.misaWritable = true := by rw [h.inv.prof]
  csr_rw [LeanRV64IMAC.Functions.legalize_misa, h.readReg .nextPC _ rfl, Mk_Misa, sys_enable_writable_misa,
    LeanRV64IMAC.Functions.ext_veto_disable_C, hartSupports, LeanRV64IMAC.Functions.base_E_enabled,
    sail_bool_to_bits_arch, LeanRV64IMAC.Functions.not, sail_access_eq,
    _update_Misa_A, _update_Misa_B, _update_Misa_C, _update_Misa_D, _update_Misa_E, _update_Misa_F, _update_Misa_H,
    _update_Misa_I, _update_Misa_M, _update_Misa_S, _update_Misa_U, _update_Misa_V, _get_Misa_A, _get_Misa_B,
    _get_Misa_C, _get_Misa_D, _get_Misa_E, _get_Misa_F, _get_Misa_H, _get_Misa_M, _get_Misa_S, _get_Misa_U,
    _get_Misa_V, updateSubrange_eq, Sail.BitVec.extractLsb]
  simp only [RV64_Arch_Model.legalize_misa, hw, RV64_Arch_Model.sys_enable_writable_misa, RV64_Arch_Model.ext_veto_disable_C,
    RV64_Arch_Model.hartSupports, RV64_Arch_Model._update_Misa_A, RV64_Arch_Model._update_Misa_B, RV64_Arch_Model._update_Misa_C,
    RV64_Arch_Model._update_Misa_D, RV64_Arch_Model._update_Misa_E, RV64_Arch_Model._update_Misa_F, RV64_Arch_Model._update_Misa_H,
    RV64_Arch_Model._update_Misa_I, RV64_Arch_Model._update_Misa_M, RV64_Arch_Model._update_Misa_S, RV64_Arch_Model._update_Misa_U,
    RV64_Arch_Model._update_Misa_V, RV64_Arch_Model._get_Misa_A, RV64_Arch_Model._get_Misa_C, RV64_Arch_Model._get_Misa_D,
    RV64_Arch_Model._get_Misa_F, RV64_Arch_Model._get_Misa_M, RV64_Arch_Model._get_Misa_S, RV64_Arch_Model._get_Misa_U,
    RV64_Arch_Model._get_Misa_V, RV64_Arch_Model.bool_to_bits, Bool.true_and]
  all_goals (split <;> rfl)

theorem Rel.legalizeMie (h : Rel a s) (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mie o v s = .ok (RV64_Arch_Model.legalize_mie a o v) s := by
  cases hS : RV64_Arch_Model.currentlyEnabled a .Ext_S <;>
  csr_rw [LeanRV64IMAC.Functions.legalize_mie, h.cE_S, hS, Mk_Minterrupts, _update_Minterrupts_SSI,
    _update_Minterrupts_STI, _update_Minterrupts_SEI, _update_Minterrupts_MSI, _update_Minterrupts_MTI,
    _update_Minterrupts_MEI, _get_Minterrupts_MEI, _get_Minterrupts_MTI, _get_Minterrupts_MSI, _get_Minterrupts_SEI,
    _get_Minterrupts_STI, _get_Minterrupts_SSI, updateSubrange_eq, Sail.BitVec.extractLsb] <;>
  simp only [RV64_Arch_Model.legalize_mie, hS, Bool.false_eq_true, ite_false, ite_true, RV64_Arch_Model._update_Minterrupts_SSI,
    RV64_Arch_Model._update_Minterrupts_STI, RV64_Arch_Model._update_Minterrupts_SEI, RV64_Arch_Model._update_Minterrupts_MSI,
    RV64_Arch_Model._update_Minterrupts_MTI, RV64_Arch_Model._update_Minterrupts_MEI, RV64_Arch_Model._get_Minterrupts_MEI,
    RV64_Arch_Model._get_Minterrupts_MTI, RV64_Arch_Model._get_Minterrupts_MSI, RV64_Arch_Model._get_Minterrupts_SEI,
    RV64_Arch_Model._get_Minterrupts_STI, RV64_Arch_Model._get_Minterrupts_SSI] <;>
  rfl

theorem Rel.legalizeMip (h : Rel a s) (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mip o v s = .ok (RV64_Arch_Model.legalize_mip a o v) s := by
  cases hS : RV64_Arch_Model.currentlyEnabled a .Ext_S <;>
  csr_rw [LeanRV64IMAC.Functions.legalize_mip, h.cE_S, hS, h.cE_Sstc, h.readReg .menvcfg _ rfl, Bool.false_and,
    Mk_Minterrupts, _update_Minterrupts_SSI, _update_Minterrupts_STI, _update_Minterrupts_SEI, _get_Minterrupts_SEI,
    _get_Minterrupts_STI, _get_Minterrupts_SSI, updateSubrange_eq, Sail.BitVec.extractLsb] <;>
  simp only [RV64_Arch_Model.legalize_mip, hS, Bool.false_eq_true, ite_false, ite_true, RV64_Arch_Model._update_Minterrupts_SSI,
    RV64_Arch_Model._update_Minterrupts_STI, RV64_Arch_Model._update_Minterrupts_SEI, RV64_Arch_Model._get_Minterrupts_SEI,
    RV64_Arch_Model._get_Minterrupts_STI, RV64_Arch_Model._get_Minterrupts_SSI] <;>
  rfl

theorem legalize_tvec_eq (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_tvec o v = RV64_Arch_Model.legalize_tvec o v := by
  unfold LeanRV64IMAC.Functions.legalize_tvec RV64_Arch_Model.legalize_tvec
  simp only [Mk_Mtvec, _get_Mtvec_Mode, _update_Mtvec_Mode, RV64_Arch_Model._get_Mtvec_Mode,
    RV64_Arch_Model._update_Mtvec_Mode, updateSubrange_eq, Sail.BitVec.extractLsb]
  rcases bv2_cases (BitVec.extractLsb 1 0 v) with hm | hm | hm | hm <;> rw [hm] <;> rfl

theorem legalize_mcountinhibit_eq (c : BitVec 32) (v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mcountinhibit c v = RV64_Arch_Model.legalize_mcountinhibit c v := by
  simp only [LeanRV64IMAC.Functions.legalize_mcountinhibit, RV64_Arch_Model.legalize_mcountinhibit, Mk_Counterin,
    Sail.BitVec.extractLsb]
  rfl

theorem legalize_xepc_eq (v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_xepc v = RV64_Arch_Model.legalize_xepc v := by
  simp only [LeanRV64IMAC.Functions.legalize_xepc, RV64_Arch_Model.legalize_xepc, hartSupports, RV64_Arch_Model.hartSupports,
    ite_true, csr_update0_eq]

theorem legalize_medeleg_eq (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_medeleg o v = RV64_Arch_Model.legalize_medeleg o v := by
  simp only [LeanRV64IMAC.Functions.legalize_medeleg, RV64_Arch_Model.legalize_medeleg, Mk_Medeleg,
    _update_Medeleg_MEnvCall, updateSubrange_eq]

theorem legalize_mideleg_eq (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mideleg o v = RV64_Arch_Model.legalize_mideleg o v := by
  simp only [LeanRV64IMAC.Functions.legalize_mideleg, RV64_Arch_Model.legalize_mideleg, Mk_Minterrupts,
    _update_Minterrupts_MSI, _update_Minterrupts_MTI, _update_Minterrupts_MEI, RV64_Arch_Model._update_Minterrupts_MSI,
    RV64_Arch_Model._update_Minterrupts_MTI, RV64_Arch_Model._update_Minterrupts_MEI, updateSubrange_eq]

theorem legalize_mcounteren_eq (c : BitVec 32) (v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_mcounteren c v = RV64_Arch_Model.legalize_counteren c v := by
  simp only [LeanRV64IMAC.Functions.legalize_mcounteren, RV64_Arch_Model.legalize_counteren, Mk_Counteren,
    Sail.BitVec.extractLsb, LeanRV64IMAC.Functions.sys_writable_hpm_counters, RV64_Arch_Model.sys_writable_hpm_counters]
  all_goals rfl

theorem legalize_scounteren_eq (c : BitVec 32) (v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_scounteren c v = RV64_Arch_Model.legalize_counteren c v := by
  simp only [LeanRV64IMAC.Functions.legalize_scounteren, RV64_Arch_Model.legalize_counteren, Mk_Counteren,
    Sail.BitVec.extractLsb, LeanRV64IMAC.Functions.sys_writable_hpm_counters, RV64_Arch_Model.sys_writable_hpm_counters]
  all_goals rfl

/-- Sail's `legalize_menvcfg` under `Rel`: FIOM writable, the fields of Zicfilp, Zicboz, Zicbom and Sstc 0. -/
theorem Rel.legalizeMenvcfg (h : Rel a s) (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_menvcfg o v s = .ok (RV64_Arch_Model.legalize_menvcfg a o v) s := by
  csr_rw [LeanRV64IMAC.Functions.legalize_menvcfg, h.cE_Zicboz, h.cE_Zicbom, h.cE_Sstc, Mk_MEnvcfg, hartSupports,
    LeanRV64IMAC.Functions.sys_enable_writable_fiom, _update_MEnvcfg_STCE, _update_MEnvcfg_CBIE,
    _update_MEnvcfg_CBCFE, _update_MEnvcfg_CBZE, _update_MEnvcfg_LPE, _update_MEnvcfg_FIOM, _get_MEnvcfg_FIOM,
    updateSubrange_eq, Sail.BitVec.extractLsb]
  simp only [RV64_Arch_Model.legalize_menvcfg, RV64_Arch_Model.sys_enable_writable_fiom, RV64_Arch_Model.hartSupports,
    RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model._get_Envcfg_FIOM, Bool.false_eq_true, ite_false, ite_true]
  all_goals rfl

/-- Sail's `legalize_senvcfg` under `Rel` (as `legalize_menvcfg`, without STCE). -/
theorem Rel.legalizeSenvcfg (h : Rel a s) (o v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_senvcfg o v s = .ok (RV64_Arch_Model.legalize_senvcfg a o v) s := by
  csr_rw [LeanRV64IMAC.Functions.legalize_senvcfg, h.cE_Zicboz, h.cE_Zicbom, Mk_SEnvcfg, hartSupports,
    LeanRV64IMAC.Functions.sys_enable_writable_fiom, _update_SEnvcfg_CBIE, _update_SEnvcfg_CBCFE,
    _update_SEnvcfg_CBZE, _update_SEnvcfg_LPE, _update_SEnvcfg_FIOM, _get_SEnvcfg_FIOM, updateSubrange_eq,
    Sail.BitVec.extractLsb]
  simp only [RV64_Arch_Model.legalize_senvcfg, RV64_Arch_Model.sys_enable_writable_fiom, RV64_Arch_Model.hartSupports,
    RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model._get_Envcfg_FIOM, Bool.false_eq_true, ite_false, ite_true]
  all_goals rfl

/-- Sail's `lift_sstatus` (mstatus with the fields of an sstatus value) is `RV64_Arch_Model`'s. -/
theorem lift_sstatus_eq (m v : BitVec 64) : LeanRV64IMAC.Functions.lift_sstatus m v = RV64_Arch_Model.lift_sstatus m v := by
  simp only [LeanRV64IMAC.Functions.lift_sstatus, RV64_Arch_Model.lift_sstatus, extStatus_of_bits_dirty,
    sail_bool_to_bits_arch, RV64_Arch_Model.extDirty, _update_Mstatus_SIE, _update_Mstatus_SPIE, _update_Mstatus_SPP,
    _update_Mstatus_VS, _update_Mstatus_FS, _update_Mstatus_XS, _update_Mstatus_SUM, _update_Mstatus_MXR,
    _update_Mstatus_SPELP, _update_Mstatus_UXL, _update_Mstatus_SD, _get_Sstatus_SIE, _get_Sstatus_SPIE,
    _get_Sstatus_SPP, _get_Sstatus_VS, _get_Sstatus_FS, _get_Sstatus_XS, _get_Sstatus_SUM, _get_Sstatus_MXR,
    _get_Sstatus_SPELP, _get_Sstatus_UXL, RV64_Arch_Model._update_Mstatus_SIE, RV64_Arch_Model._update_Mstatus_SPIE,
    RV64_Arch_Model._update_Mstatus_SPP, RV64_Arch_Model._update_Mstatus_VS, RV64_Arch_Model._update_Mstatus_FS,
    RV64_Arch_Model._update_Mstatus_XS, RV64_Arch_Model._update_Mstatus_SUM, RV64_Arch_Model._update_Mstatus_MXR,
    RV64_Arch_Model._update_Mstatus_SPELP, RV64_Arch_Model._update_Mstatus_UXL, RV64_Arch_Model._update_Mstatus_SD,
    RV64_Arch_Model._get_Sstatus_SIE, RV64_Arch_Model._get_Sstatus_SPIE, RV64_Arch_Model._get_Sstatus_SPP,
    RV64_Arch_Model._get_Sstatus_VS, RV64_Arch_Model._get_Sstatus_FS, RV64_Arch_Model._get_Sstatus_XS, RV64_Arch_Model._get_Sstatus_SUM,
    RV64_Arch_Model._get_Sstatus_MXR, RV64_Arch_Model._get_Sstatus_SPELP, RV64_Arch_Model._get_Sstatus_UXL, updateSubrange_eq,
    Sail.BitVec.extractLsb, Int.reduceSub, Int.reduceToNat]

theorem legalize_sie_eq (m d v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_sie m d v = RV64_Arch_Model.legalize_sie m d v := by
  simp only [LeanRV64IMAC.Functions.legalize_sie, LeanRV64IMAC.Functions.lift_sie, RV64_Arch_Model.legalize_sie,
    Mk_Sinterrupts, _update_Minterrupts_SSI, _update_Minterrupts_STI, _update_Minterrupts_SEI, _get_Minterrupts_SEI,
    _get_Minterrupts_STI, _get_Minterrupts_SSI, _get_Sinterrupts_SEI, _get_Sinterrupts_STI, _get_Sinterrupts_SSI,
    RV64_Arch_Model._update_Minterrupts_SSI, RV64_Arch_Model._update_Minterrupts_STI, RV64_Arch_Model._update_Minterrupts_SEI,
    RV64_Arch_Model._get_Minterrupts_SEI, RV64_Arch_Model._get_Minterrupts_STI, RV64_Arch_Model._get_Minterrupts_SSI,
    RV64_Arch_Model._get_Sinterrupts_SEI, RV64_Arch_Model._get_Sinterrupts_STI, RV64_Arch_Model._get_Sinterrupts_SSI,
    updateSubrange_eq, Sail.BitVec.extractLsb, beq_iff_eq]

theorem legalize_sip_eq (m d v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_sip m d v = RV64_Arch_Model.legalize_sip m d v := by
  simp only [LeanRV64IMAC.Functions.legalize_sip, LeanRV64IMAC.Functions.lift_sip, RV64_Arch_Model.legalize_sip,
    Mk_Sinterrupts, _update_Minterrupts_SSI, _get_Minterrupts_SSI, _get_Sinterrupts_SSI,
    RV64_Arch_Model._update_Minterrupts_SSI, RV64_Arch_Model._get_Minterrupts_SSI, RV64_Arch_Model._get_Sinterrupts_SSI,
    updateSubrange_eq, Sail.BitVec.extractLsb, beq_iff_eq]

/-- Sail's `legalize_satp` at RV64 under `Rel`: a supported, enabled mode is written whole, any other value keeps
the old `satp` (the Sv extensions as `misa.S` says). -/
theorem Rel.legalizeSatp (h : Rel a s) (prev v : BitVec 64) :
    LeanRV64IMAC.Functions.legalize_satp .RV64 prev v s = .ok (RV64_Arch_Model.legalize_satp a prev v) s := by
  have hm := satpMode_of_bits_eq (_get_Satp64_Mode v)
  unfold LeanRV64IMAC.Functions.legalize_satp RV64_Arch_Model.legalize_satp
  simp only [Mk_Satp64]
  rw [hm]
  have e : _get_Satp64_Mode v = RV64_Arch_Model._get_Satp64_Mode v := by
    simp [_get_Satp64_Mode, RV64_Arch_Model._get_Satp64_Mode, Sail.BitVec.extractLsb]
  rw [e]
  cases RV64_Arch_Model.satpMode_of_bits (RV64_Arch_Model._get_Satp64_Mode v) with
  | none => rfl
  | some md =>
    cases md <;> csr_rw [Option.map, modeToSail, h.cE_Svbare, h.cE_Sv39, h.cE_Sv48, h.cE_Sv57] <;>
      first | rfl | (split <;> rfl)

/-! ## `Inv` after a write -/

/-- A field disjoint from the written one is unchanged. -/
theorem extract_update_disjoint {w : Nat} (x : BitVec w) (hi lo hi' lo' : Nat) (y : BitVec (hi - lo + 1))
    (hl : lo' ≤ hi') (hl2 : lo ≤ hi) (hd : hi' < lo ∨ hi < lo') :
    (RV64_Arch_Model.updateSubrange x hi lo y).extractLsb hi' lo' = x.extractLsb hi' lo' := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi2
  simp only [RV64_Arch_Model.updateSubrange, BitVec.getLsbD_extractLsb, BitVec.getLsbD_or, BitVec.getLsbD_and,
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
    (hl : lo ≤ hi) : (RV64_Arch_Model.updateSubrange x hi lo y).extractLsb hi lo = y := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi2
  simp only [RV64_Arch_Model.updateSubrange, BitVec.getLsbD_extractLsb, BitVec.getLsbD_or, BitVec.getLsbD_and,
    BitVec.getLsbD_not, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_setWidth, BitVec.getLsbD_allOnes]
  have h1 : lo + i < w := by omega
  have h3 : ¬ lo + i < lo := by omega
  have h4 : lo + i - lo = i := by omega
  have h5 : i < w := by omega
  simp [h1, h3, h4, hi2, h5]

/-- After `legalize_mstatus`, MPP is a nominal privilege (the written one when the hart has it, else the lowest
supported one): never the reserved 0b10. -/
theorem legalize_mstatus_mpp (a : RV64_Arch_Model.Machine) (o v : BitVec 64) :
    RV64_Arch_Model._get_Mstatus_MPP (RV64_Arch_Model.legalize_mstatus a o v) = 0b00#2 ∨
      RV64_Arch_Model._get_Mstatus_MPP (RV64_Arch_Model.legalize_mstatus a o v) = 0b01#2 ∨
      RV64_Arch_Model._get_Mstatus_MPP (RV64_Arch_Model.legalize_mstatus a o v) = 0b11#2 := by
  simp only [RV64_Arch_Model.legalize_mstatus, RV64_Arch_Model._get_Mstatus_MPP, RV64_Arch_Model._update_Mstatus_SD,
    RV64_Arch_Model._update_Mstatus_SIE, RV64_Arch_Model._update_Mstatus_MIE, RV64_Arch_Model._update_Mstatus_SPIE,
    RV64_Arch_Model._update_Mstatus_MPIE, RV64_Arch_Model._update_Mstatus_VS, RV64_Arch_Model._update_Mstatus_SPP,
    RV64_Arch_Model._update_Mstatus_MPP]
  simp (disch := omega) only [extract_update_disjoint, extract_update_same]
  unfold RV64_Arch_Model.have_nominal_privLevel RV64_Arch_Model.lowest_supported_privLevel
  rcases bv2_cases (BitVec.extractLsb 12 11 v) with hm | hm | hm | hm <;> simp only [hm] <;>
    cases RV64_Arch_Model.currentlyEnabled a .Ext_U <;> cases RV64_Arch_Model.currentlyEnabled a .Ext_S <;> decide

/-- `legalize_mstatus` keeps `SXL` and `UXL` (no field it writes overlaps them). -/
theorem legalize_mstatus_sxl (a : RV64_Arch_Model.Machine) (o v : BitVec 64) :
    RV64_Arch_Model._get_Mstatus_SXL (RV64_Arch_Model.legalize_mstatus a o v) = RV64_Arch_Model._get_Mstatus_SXL o := by
  simp only [RV64_Arch_Model.legalize_mstatus, RV64_Arch_Model._get_Mstatus_SXL, RV64_Arch_Model._update_Mstatus_SD,
    RV64_Arch_Model._update_Mstatus_SIE, RV64_Arch_Model._update_Mstatus_MIE, RV64_Arch_Model._update_Mstatus_SPIE,
    RV64_Arch_Model._update_Mstatus_MPIE, RV64_Arch_Model._update_Mstatus_VS, RV64_Arch_Model._update_Mstatus_SPP,
    RV64_Arch_Model._update_Mstatus_MPP, RV64_Arch_Model._update_Mstatus_FS, RV64_Arch_Model._update_Mstatus_XS,
    RV64_Arch_Model._update_Mstatus_MPRV, RV64_Arch_Model._update_Mstatus_SUM, RV64_Arch_Model._update_Mstatus_MXR,
    RV64_Arch_Model._update_Mstatus_TVM, RV64_Arch_Model._update_Mstatus_TW, RV64_Arch_Model._update_Mstatus_TSR,
    RV64_Arch_Model._update_Mstatus_SPELP, RV64_Arch_Model._update_Mstatus_MPELP]
  simp (disch := omega) only [extract_update_disjoint]

theorem legalize_mstatus_uxl (a : RV64_Arch_Model.Machine) (o v : BitVec 64) :
    RV64_Arch_Model._get_Mstatus_UXL (RV64_Arch_Model.legalize_mstatus a o v) = RV64_Arch_Model._get_Mstatus_UXL o := by
  simp only [RV64_Arch_Model.legalize_mstatus, RV64_Arch_Model._get_Mstatus_UXL, RV64_Arch_Model._update_Mstatus_SD,
    RV64_Arch_Model._update_Mstatus_SIE, RV64_Arch_Model._update_Mstatus_MIE, RV64_Arch_Model._update_Mstatus_SPIE,
    RV64_Arch_Model._update_Mstatus_MPIE, RV64_Arch_Model._update_Mstatus_VS, RV64_Arch_Model._update_Mstatus_SPP,
    RV64_Arch_Model._update_Mstatus_MPP, RV64_Arch_Model._update_Mstatus_FS, RV64_Arch_Model._update_Mstatus_XS,
    RV64_Arch_Model._update_Mstatus_MPRV, RV64_Arch_Model._update_Mstatus_SUM, RV64_Arch_Model._update_Mstatus_MXR,
    RV64_Arch_Model._update_Mstatus_TVM, RV64_Arch_Model._update_Mstatus_TW, RV64_Arch_Model._update_Mstatus_TSR,
    RV64_Arch_Model._update_Mstatus_SPELP, RV64_Arch_Model._update_Mstatus_MPELP]
  simp (disch := omega) only [extract_update_disjoint]

/-- `legalize_misa` keeps `MXL` (it writes the extension bits only). -/
theorem legalize_misa_mxl (a : RV64_Arch_Model.Machine) (m v : BitVec 64) :
    (RV64_Arch_Model.legalize_misa a m v).extractLsb 63 62 = m.extractLsb 63 62 := by
  unfold RV64_Arch_Model.legalize_misa
  split
  · rfl
  · simp only [RV64_Arch_Model._update_Misa_A, RV64_Arch_Model._update_Misa_B, RV64_Arch_Model._update_Misa_C,
      RV64_Arch_Model._update_Misa_D, RV64_Arch_Model._update_Misa_E, RV64_Arch_Model._update_Misa_F, RV64_Arch_Model._update_Misa_H,
      RV64_Arch_Model._update_Misa_I, RV64_Arch_Model._update_Misa_M, RV64_Arch_Model._update_Misa_S, RV64_Arch_Model._update_Misa_U,
      RV64_Arch_Model._update_Misa_V]
    simp (disch := omega) only [extract_update_disjoint]

/-- `legalize_tvec` keeps a direct or vectored mode: a written reserved mode keeps the old one. -/
theorem legalize_tvec_mode {o : BitVec 64}
    (ho : RV64_Arch_Model._get_Mtvec_Mode o = 0b00#2 ∨ RV64_Arch_Model._get_Mtvec_Mode o = 0b01#2) (v : BitVec 64) :
    RV64_Arch_Model._get_Mtvec_Mode (RV64_Arch_Model.legalize_tvec o v) = 0b00#2 ∨
      RV64_Arch_Model._get_Mtvec_Mode (RV64_Arch_Model.legalize_tvec o v) = 0b01#2 := by
  unfold RV64_Arch_Model.legalize_tvec
  rcases bv2_cases (RV64_Arch_Model._get_Mtvec_Mode v) with hm | hm | hm | hm
  · rw [hm]; exact Or.inl hm
  · rw [hm]; exact Or.inr hm
  all_goals
    rw [hm]
    show RV64_Arch_Model._get_Mtvec_Mode (RV64_Arch_Model._update_Mtvec_Mode v (RV64_Arch_Model._get_Mtvec_Mode o)) = _ ∨
      RV64_Arch_Model._get_Mtvec_Mode (RV64_Arch_Model._update_Mtvec_Mode v (RV64_Arch_Model._get_Mtvec_Mode o)) = _
    simp only [RV64_Arch_Model._update_Mtvec_Mode, RV64_Arch_Model._get_Mtvec_Mode] at ho ⊢
    rw [extract_update_same _ 1 0 _ (by omega) (by omega)]
    exact ho

theorem satpMode_of_bits_cases (m : BitVec 4) :
    RV64_Arch_Model.satpMode_of_bits m = none ∨ (RV64_Arch_Model.satpMode_of_bits m = some .Bare ∧ m = 0x0#4) ∨
      (RV64_Arch_Model.satpMode_of_bits m = some .Sv39 ∧ m = 0x8#4) ∨
      (RV64_Arch_Model.satpMode_of_bits m = some .Sv48 ∧ m = 0x9#4) ∨
      (RV64_Arch_Model.satpMode_of_bits m = some .Sv57 ∧ m = 0xA#4) := by
  rcases bv4_cases m with rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl <;>
    decide

/-- `legalize_satp` keeps `satp`'s mode Bare or Sv39: it writes a value whole only when its mode is supported and
enabled (Bare and Sv39 here), else it keeps the old value. -/
theorem legalize_satp_mode (a : RV64_Arch_Model.Machine) {prev : BitVec 64}
    (hp : RV64_Arch_Model._get_Satp64_Mode prev = 0x0#4 ∨ RV64_Arch_Model._get_Satp64_Mode prev = 0x8#4) (v : BitVec 64) :
    RV64_Arch_Model._get_Satp64_Mode (RV64_Arch_Model.legalize_satp a prev v) = 0x0#4 ∨
      RV64_Arch_Model._get_Satp64_Mode (RV64_Arch_Model.legalize_satp a prev v) = 0x8#4 := by
  unfold RV64_Arch_Model.legalize_satp
  rcases satpMode_of_bits_cases (RV64_Arch_Model._get_Satp64_Mode v) with hb | ⟨hb, hm⟩ | ⟨hb, hm⟩ | ⟨hb, hm⟩ | ⟨hb, hm⟩ <;>
    rw [hb]
  · exact hp
  all_goals
    dsimp only
    split
    · first
        | exact Or.inl hm
        | exact Or.inr hm
        | (rename_i hc; exfalso; simp [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports] at hc)
    · exact hp

/-! ## Writes -/

/-- Sail's read of a register it has just written. -/
theorem readReg_setReg_same (s : St) (r : Register) (v : RegisterType r) :
    (PreSail.readReg r : SailM (RegisterType r)) (s.setReg r v) = .ok v (s.setReg r v) :=
  readReg_of_get (setReg_get_same s r v)

/-- Sail's read of a register other than the one it has just written. -/
theorem readReg_setReg_ne_of (s : St) {k r : Register} (v : RegisterType k) (hne : k ≠ r) {w : RegisterType r}
    (hw : s.regs.get? r = some w) :
    (PreSail.readReg r : SailM (RegisterType r)) (s.setReg k v) = .ok w (s.setReg k v) :=
  readReg_of_get (by rw [setReg_get_ne s v hne]; exact hw)

/-- All 64 bits of a doubleword replaced: the new doubleword. -/
theorem updateSubrange_63_0 (x v : BitVec 64) : RV64_Arch_Model.updateSubrange x 63 0 v = v := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp [RV64_Arch_Model.updateSubrange, BitVec.getLsbD_or, BitVec.getLsbD_and, BitVec.getLsbD_shiftLeft, hi]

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

set_option hygiene false in
/-- The invariants after a write to a CSR other than `mstatus`, `misa`, `mtvec`, `stvec` and `satp`. -/
macro "inv_same" : term => `(hinv.congr rfl rfl rfl rfl rfl rfl hinv.pc0)

set_option maxHeartbeats 2000000 in
/-- **Sail's `write_CSR` is `RV64_Arch_Model`'s, under `Rel`**, on the 28 writable CSRs: Sail writes the register
`RV64_Arch_Model` writes, with the same legalized value (`Rel.legalizeMisa`, `Rel.legalizeMstatus`, `Rel.legalizeMie`,
`Rel.legalizeMip`, `legalize_tvec_eq`, `legalize_mcountinhibit_eq`, `legalize_xepc_eq`, `legalize_medeleg_eq`,
`legalize_mideleg_eq`, the counter enables, `Rel.legalizeMenvcfg`, `Rel.legalizeSenvcfg`, `lift_sstatus_eq`,
`legalize_sie_eq`, `legalize_sip_eq`, `Rel.legalizeSatp`; a write to `minstret` also clears `minstret_increment`),
and returns `Ok`. The state is related to `RV64_Arch_Model`'s machine after the write (`Inv` kept:
`legalize_mstatus_mpp`, `legalize_mstatus_sxl`, `legalize_mstatus_uxl`, `legalize_misa_mxl`, `legalize_tvec_mode`,
`legalize_satp_mode`). -/
theorem Rel.writeCsr (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrWritable64) (v : BitVec 64) :
    ∃ fv s', LeanRV64IMAC.Functions.write_CSR c v s = .ok (.Ok fv) s' ∧ Rel (RV64_Arch_Model.write_CSR a c v).2 s' := by
  have hinv := h.inv
  simp only [csrWritable64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  rcases hc with rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl |
    rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl | rfl
  · -- misa
    refine ⟨RV64_Arch_Model.legalize_misa a a.csr.misa v, s.setReg .misa (RV64_Arch_Model.legalize_misa a a.csr.misa v), ?_,
      h.setReg .misa _ (a' := (RV64_Arch_Model.write_CSR a 0x301#12 v).2) rfl (by expect_ne) rfl rfl
        ⟨hinv.mpp, hinv.sxl, hinv.uxl, (legalize_misa_mxl a a.csr.misa v).trans hinv.mxl, hinv.mtvec, hinv.stvec,
          hinv.satp, hinv.prof, hinv.pc0⟩⟩
    csr_write_rw [h.readReg .misa _ rfl, h.legalizeMisa]
  · -- mstatus
    refine ⟨RV64_Arch_Model.legalize_mstatus a a.csr.mstatus v,
      s.setReg .mstatus (RV64_Arch_Model.legalize_mstatus a a.csr.mstatus v), ?_,
      h.setReg .mstatus _ (a' := (RV64_Arch_Model.write_CSR a 0x300#12 v).2) rfl (by expect_ne) rfl rfl
        ⟨legalize_mstatus_mpp _ _ _, (legalize_mstatus_sxl _ _ _).trans hinv.sxl,
          (legalize_mstatus_uxl _ _ _).trans hinv.uxl, hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof,
          hinv.pc0⟩⟩
    csr_write_rw [h.readReg .mstatus _ rfl, h.legalizeMstatus]
  · -- mie
    refine ⟨RV64_Arch_Model.legalize_mie a a.csr.mie v, s.setReg .mie (RV64_Arch_Model.legalize_mie a a.csr.mie v), ?_,
      h.setReg .mie _ (a' := (RV64_Arch_Model.write_CSR a 0x304#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .mie _ rfl, h.legalizeMie]
  · -- mip
    refine ⟨RV64_Arch_Model.legalize_mip a a.csr.mip v, s.setReg .mip (RV64_Arch_Model.legalize_mip a a.csr.mip v), ?_,
      h.setReg .mip _ (a' := (RV64_Arch_Model.write_CSR a 0x344#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .mip _ rfl, h.legalizeMip]
  · -- mcause
    refine ⟨v, s.setReg .mcause v, ?_,
      h.setReg .mcause _ (a' := (RV64_Arch_Model.write_CSR a 0x342#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw []
  · -- mtval
    refine ⟨v, s.setReg .mtval v, ?_,
      h.setReg .mtval _ (a' := (RV64_Arch_Model.write_CSR a 0x343#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw []
  · -- mscratch
    refine ⟨v, s.setReg .mscratch v, ?_,
      h.setReg .mscratch _ (a' := (RV64_Arch_Model.write_CSR a 0x340#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw []
  · -- mcountinhibit
    refine ⟨(RV64_Arch_Model.legalize_mcountinhibit a.csr.mcountinhibit v).zeroExtend 64,
      s.setReg .mcountinhibit (RV64_Arch_Model.legalize_mcountinhibit a.csr.mcountinhibit v), ?_,
      h.setReg .mcountinhibit _ (a' := (RV64_Arch_Model.write_CSR a 0x320#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .mcountinhibit _ rfl, legalize_mcountinhibit_eq, zero_extend, Sail.BitVec.zeroExtend]
  · -- tselect
    refine ⟨v, s.setReg .tselect v, ?_,
      h.setReg .tselect _ (a' := (RV64_Arch_Model.write_CSR a 0x7A0#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw []
  · -- mtvec
    refine ⟨RV64_Arch_Model.legalize_tvec a.csr.mtvec v, s.setReg .mtvec (RV64_Arch_Model.legalize_tvec a.csr.mtvec v), ?_,
      h.setReg .mtvec _ (a' := (RV64_Arch_Model.write_CSR a 0x305#12 v).2) rfl (by expect_ne) rfl rfl
        ⟨hinv.mpp, hinv.sxl, hinv.uxl, hinv.mxl, legalize_tvec_mode hinv.mtvec v, hinv.stvec, hinv.satp, hinv.prof,
          hinv.pc0⟩⟩
    csr_write_rw [set_mtvec, h.readReg .mtvec _ rfl, legalize_tvec_eq]
  · -- mepc
    refine ⟨RV64_Arch_Model.legalize_xepc v, s.setReg .mepc (RV64_Arch_Model.legalize_xepc v), ?_,
      h.setReg .mepc _ (a' := (RV64_Arch_Model.write_CSR a 0x341#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [set_xepc, legalize_xepc_eq]
  · -- mcycle
    refine ⟨v, s.setReg .mcycle (RV64_Arch_Model.updateSubrange a.csr.mcycle 63 0 v), ?_,
      h.setReg .mcycle _ (a' := (RV64_Arch_Model.write_CSR a 0xB00#12 v).2) (by rw [updateSubrange_63_0]; rfl)
        (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .mcycle _ rfl]
    try rfl
  · -- minstret; minstret_increment cleared
    have h1 := h.setReg .minstret (RV64_Arch_Model.updateSubrange a.csr.minstret 63 0 v)
      (a' := a.setCsr { a.csr with minstret := v }) (by rw [updateSubrange_63_0]; rfl) (by expect_ne) rfl rfl
      inv_same
    have h2 := h1.setReg .minstret_increment false (a' := (RV64_Arch_Model.write_CSR a 0xB02#12 v).2) rfl
      (by expect_ne) rfl rfl inv_same
    refine ⟨v, _, ?_, h2⟩
    csr_write_rw [h.readReg .minstret _ rfl]
    try rfl
  · -- medeleg
    refine ⟨RV64_Arch_Model.legalize_medeleg a.csr.medeleg v,
      s.setReg .medeleg (RV64_Arch_Model.legalize_medeleg a.csr.medeleg v), ?_,
      h.setReg .medeleg _ (a' := (RV64_Arch_Model.write_CSR a 0x302#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .medeleg _ rfl, legalize_medeleg_eq]
  · -- mideleg
    refine ⟨RV64_Arch_Model.legalize_mideleg a.csr.mideleg v,
      s.setReg .mideleg (RV64_Arch_Model.legalize_mideleg a.csr.mideleg v), ?_,
      h.setReg .mideleg _ (a' := (RV64_Arch_Model.write_CSR a 0x303#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .mideleg _ rfl, legalize_mideleg_eq]
  · -- mcounteren
    refine ⟨(RV64_Arch_Model.legalize_counteren a.csr.mcounteren v).zeroExtend 64,
      s.setReg .mcounteren (RV64_Arch_Model.legalize_counteren a.csr.mcounteren v), ?_,
      h.setReg .mcounteren _ (a' := (RV64_Arch_Model.write_CSR a 0x306#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .mcounteren _ rfl, legalize_mcounteren_eq, zero_extend, Sail.BitVec.zeroExtend]
  · -- menvcfg
    refine ⟨RV64_Arch_Model.legalize_menvcfg a a.csr.menvcfg v,
      s.setReg .menvcfg (RV64_Arch_Model.legalize_menvcfg a a.csr.menvcfg v), ?_,
      h.setReg .menvcfg _ (a' := (RV64_Arch_Model.write_CSR a 0x30A#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .menvcfg _ rfl, h.legalizeMenvcfg]
  · -- sstatus
    refine ⟨RV64_Arch_Model.lower_mstatus (RV64_Arch_Model.legalize_mstatus a a.csr.mstatus
        (RV64_Arch_Model.lift_sstatus a.csr.mstatus v)),
      s.setReg .mstatus (RV64_Arch_Model.legalize_mstatus a a.csr.mstatus (RV64_Arch_Model.lift_sstatus a.csr.mstatus v)), ?_,
      h.setReg .mstatus _ (a' := (RV64_Arch_Model.write_CSR a 0x100#12 v).2) rfl (by expect_ne) rfl rfl
        ⟨legalize_mstatus_mpp _ _ _, (legalize_mstatus_sxl _ _ _).trans hinv.sxl,
          (legalize_mstatus_uxl _ _ _).trans hinv.uxl, hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof,
          hinv.pc0⟩⟩
    csr_write_rw [h.readReg .mstatus _ rfl, legalize_sstatus, Mk_Sstatus, zero_extend, Sail.BitVec.zeroExtend,
      BitVec.zeroExtend, BitVec.setWidth_eq, lift_sstatus_eq, h.legalizeMstatus, lower_mstatus_eq]
  · -- sie
    refine ⟨RV64_Arch_Model.lower_mint (RV64_Arch_Model.legalize_sie a.csr.mie a.csr.mideleg v) a.csr.mideleg,
      s.setReg .mie (RV64_Arch_Model.legalize_sie a.csr.mie a.csr.mideleg v), ?_,
      h.setReg .mie _ (a' := (RV64_Arch_Model.write_CSR a 0x104#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .mie _ rfl, h.readReg .mideleg _ rfl, legalize_sie_eq, lower_mie_eq,
      readReg_setReg_ne_of s (RV64_Arch_Model.legalize_sie a.csr.mie a.csr.mideleg v) (k := .mie) (r := .mideleg)
        (by decide) (h.o .mideleg _ rfl)]
  · -- sip
    refine ⟨RV64_Arch_Model.lower_mint (RV64_Arch_Model.legalize_sip a.csr.mip a.csr.mideleg v) a.csr.mideleg,
      s.setReg .mip (RV64_Arch_Model.legalize_sip a.csr.mip a.csr.mideleg v), ?_,
      h.setReg .mip _ (a' := (RV64_Arch_Model.write_CSR a 0x144#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .mip _ rfl, h.readReg .mideleg _ rfl, legalize_sip_eq, lower_mip_eq,
      readReg_setReg_ne_of s (RV64_Arch_Model.legalize_sip a.csr.mip a.csr.mideleg v) (k := .mip) (r := .mideleg)
        (by decide) (h.o .mideleg _ rfl)]
  · -- stvec
    refine ⟨RV64_Arch_Model.legalize_tvec a.csr.stvec v, s.setReg .stvec (RV64_Arch_Model.legalize_tvec a.csr.stvec v), ?_,
      h.setReg .stvec _ (a' := (RV64_Arch_Model.write_CSR a 0x105#12 v).2) rfl (by expect_ne) rfl rfl
        ⟨hinv.mpp, hinv.sxl, hinv.uxl, hinv.mxl, hinv.mtvec, legalize_tvec_mode hinv.stvec v, hinv.satp, hinv.prof,
          hinv.pc0⟩⟩
    csr_write_rw [set_stvec, h.readReg .stvec _ rfl, legalize_tvec_eq]
  · -- sscratch
    refine ⟨v, s.setReg .sscratch v, ?_,
      h.setReg .sscratch _ (a' := (RV64_Arch_Model.write_CSR a 0x140#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw []
  · -- sepc
    refine ⟨RV64_Arch_Model.legalize_xepc v, s.setReg .sepc (RV64_Arch_Model.legalize_xepc v), ?_,
      h.setReg .sepc _ (a' := (RV64_Arch_Model.write_CSR a 0x141#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [set_xepc, legalize_xepc_eq]
  · -- scause
    refine ⟨v, s.setReg .scause v, ?_,
      h.setReg .scause _ (a' := (RV64_Arch_Model.write_CSR a 0x142#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw []
  · -- stval
    refine ⟨v, s.setReg .stval v, ?_,
      h.setReg .stval _ (a' := (RV64_Arch_Model.write_CSR a 0x143#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw []
  · -- satp
    refine ⟨RV64_Arch_Model.legalize_satp a a.csr.satp v, s.setReg .satp (RV64_Arch_Model.legalize_satp a a.csr.satp v), ?_,
      h.setReg .satp _ (a' := (RV64_Arch_Model.write_CSR a 0x180#12 v).2) rfl (by expect_ne) rfl rfl
        ⟨hinv.mpp, hinv.sxl, hinv.uxl, hinv.mxl, hinv.mtvec, hinv.stvec, legalize_satp_mode a hinv.satp v,
          hinv.prof, hinv.pc0⟩⟩
    csr_write_rw [h.readReg .satp _ rfl, h.readReg .cur_privilege _ rfl, h.architecture, h.legalizeSatp]
  · -- scounteren
    refine ⟨(RV64_Arch_Model.legalize_counteren a.csr.scounteren v).zeroExtend 64,
      s.setReg .scounteren (RV64_Arch_Model.legalize_counteren a.csr.scounteren v), ?_,
      h.setReg .scounteren _ (a' := (RV64_Arch_Model.write_CSR a 0x106#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .scounteren _ rfl, legalize_scounteren_eq, zero_extend, Sail.BitVec.zeroExtend]
  · -- senvcfg
    refine ⟨RV64_Arch_Model.legalize_senvcfg a a.csr.senvcfg v,
      s.setReg .senvcfg (RV64_Arch_Model.legalize_senvcfg a a.csr.senvcfg v), ?_,
      h.setReg .senvcfg _ (a' := (RV64_Arch_Model.write_CSR a 0x10A#12 v).2) rfl (by expect_ne) rfl rfl inv_same⟩
    csr_write_rw [h.readReg .senvcfg _ rfl, zero_extend, Sail.BitVec.zeroExtend, BitVec.zeroExtend,
      BitVec.setWidth_eq, h.legalizeSenvcfg]


/-! ## MRET and SRET -/

/-- MRET's and SRET's callback looks `mstatus` up in Sail's CSR name map (a string match): it is there. -/
theorem csr_name_mstatus : csr_name_map_backwards "mstatus" s = .ok 0x300#12 s := rfl

theorem RelF.cE_U (h : RelF a s) : currentlyEnabled .Ext_U s = .ok (RV64_Arch_Model.currentlyEnabled a .Ext_U) s := by
  ce_simp h

theorem RelF.cE_Zca (h : RelF a s) :
    currentlyEnabled .Ext_Zca s = .ok (RV64_Arch_Model.currentlyEnabled a .Ext_Zca) s := by
  ce_simp h

/-- A write to bits below 32 keeps `mstatus.SXL`. -/
theorem sxl_upd (x : BitVec 64) (hi lo : Nat) (y : BitVec (hi - lo + 1)) (hh : hi < 32) (hl : lo ≤ hi) :
    RV64_Arch_Model._get_Mstatus_SXL (RV64_Arch_Model.updateSubrange x hi lo y) = RV64_Arch_Model._get_Mstatus_SXL x :=
  extract_update_disjoint x hi lo 35 34 y (by omega) hl (Or.inr (by omega))

/-- A write to bits below 32 keeps `mstatus.UXL`. -/
theorem uxl_upd (x : BitVec 64) (hi lo : Nat) (y : BitVec (hi - lo + 1)) (hh : hi < 32) (hl : lo ≤ hi) :
    RV64_Arch_Model._get_Mstatus_UXL (RV64_Arch_Model.updateSubrange x hi lo y) = RV64_Arch_Model._get_Mstatus_UXL x :=
  extract_update_disjoint x hi lo 33 32 y (by omega) hl (Or.inr (by omega))

/-- A write to bits other than 12..11 keeps `mstatus.MPP`. -/
theorem mpp_upd (x : BitVec 64) (hi lo : Nat) (y : BitVec (hi - lo + 1)) (hd : hi < 11 ∨ 12 < lo) (hl : lo ≤ hi) :
    RV64_Arch_Model._get_Mstatus_MPP (RV64_Arch_Model.updateSubrange x hi lo y) = RV64_Arch_Model._get_Mstatus_MPP x :=
  extract_update_disjoint x hi lo 12 11 y (by omega) hl (by omega)

theorem mpp_upd_same (x : BitVec 64) (y : BitVec 2) :
    RV64_Arch_Model._get_Mstatus_MPP (RV64_Arch_Model.updateSubrange x 12 11 y) = y :=
  extract_update_same x 12 11 y (by omega) (by omega)

set_option maxHeartbeats 4000000 in
/-- **Sail's `exception_handler … CTL_MRET` is `RV64_Arch_Model`'s, under `Rel`** (for every privilege and pc argument,
which the MRET branch does not use): MIE := MPIE, MPIE := 1, the privilege := MPP (User, Supervisor or Machine:
never Sail's internal error on 0b10 under `Inv`), MPP := the lowest supported privilege (User when U is enabled, else
Machine), MPRV := 0 when the new privilege is not Machine; the `mstatus` callback changes nothing; the pc returned is
`align_pc mepc`. The state is related to `RV64_Arch_Model`'s machine after MRET (`Inv` kept: MPP nominal, SXL and UXL
untouched). -/
theorem Rel.exception_handler_mret (h : Rel a s) :
    ∃ s', (∀ (p : Privilege) (pc : BitVec 64),
        LeanRV64IMAC.Functions.exception_handler p (ctl_result.CTL_MRET ()) pc s =
          .ok (RV64_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).1 s') ∧
      Rel (RV64_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc).2 s' := by
  have hinv := h.inv
  generalize hms1 : RV64_Arch_Model.updateSubrange a.csr.mstatus 3 3 (a.csr.mstatus.extractLsb 7 7) = ms1
  generalize hms2 : RV64_Arch_Model.updateSubrange ms1 7 7 1#1 = ms2
  have mpp2 : RV64_Arch_Model._get_Mstatus_MPP ms2 = RV64_Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    rw [← hms2, mpp_upd _ 7 7 _ (by omega) (by omega), ← hms1, mpp_upd _ 3 3 _ (by omega) (by omega)]
  have sxl2 : RV64_Arch_Model._get_Mstatus_SXL ms2 = RV64_Arch_Model._get_Mstatus_SXL a.csr.mstatus := by
    rw [← hms2, sxl_upd _ 7 7 _ (by omega) (by omega), ← hms1, sxl_upd _ 3 3 _ (by omega) (by omega)]
  have uxl2 : RV64_Arch_Model._get_Mstatus_UXL ms2 = RV64_Arch_Model._get_Mstatus_UXL a.csr.mstatus := by
    rw [← hms2, uxl_upd _ 7 7 _ (by omega) (by omega), ← hms1, uxl_upd _ 3 3 _ (by omega) (by omega)]
  have g1 := h.o .mstatus _ rfl
  have g2 := h.o .mepc _ rfl
  have g3 := h.o .cur_privilege _ rfl
  have hF1 := h.toF.setReg .mstatus ms1 (a' := { a with csr := { a.csr with mstatus := ms1 } }) rfl (by expect_ne) rfl
    rfl
  have hF2 := hF1.setReg .mstatus ms2 (a' := { a with csr := { a.csr with mstatus := ms2 } }) rfl (by expect_ne) rfl
    rfl
  rcases hinv.mpp with hb | hb | hb <;> cases hU : RV64_Arch_Model.currentlyEnabled a .Ext_U
  · -- MPP 0b00#2 (the privilege becomes user), U off (MPP := machine)
    have hb' : ms2.extractLsb 12 11 = 0#2 := mpp2.trans hb
    generalize hms3 : RV64_Arch_Model.updateSubrange ms2 12 11 3#2 = ms3
    generalize hms4 : RV64_Arch_Model.updateSubrange ms3 17 17 0#1 = ms4
    have hF3 := hF2.setReg .cur_privilege Privilege.User
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .user }) rfl (by expect_ne) rfl rfl
    have hF4 := hF3.setReg .mstatus ms3
      (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .user }) rfl (by expect_ne) rfl rfl
    have hF5 := hF4.setReg .mstatus ms4
      (a' := { a with csr := { a.csr with mstatus := ms4 }, priv := .user }) rfl (by expect_ne) rfl rfl
    have hI : Inv { a with csr := { a.csr with mstatus := ms4 }, priv := .user } :=
      ⟨(Or.inr ∘ Or.inr) (by show RV64_Arch_Model._get_Mstatus_MPP ms4 = _; rw [← hms4, mpp_upd _ 17 17 _ (by omega) (by omega), ← hms3, mpp_upd_same]),
        (by show RV64_Arch_Model._get_Mstatus_SXL ms4 = _; rw [← hms4, sxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, sxl_upd _ 12 11 _ (by omega) (by omega), sxl2]; exact hinv.sxl),
        (by show RV64_Arch_Model._get_Mstatus_UXL ms4 = _; rw [← hms4, uxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, uxl_upd _ 12 11 _ (by omega) (by omega), uxl2]; exact hinv.uxl),
        hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof, hinv.pc0⟩
    have harch : RV64_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (RV64_Arch_Model.align_pc a a.csr.mepc, { a with csr := { a.csr with mstatus := ms4 }, priv := .user }) := by
      have hp : RV64_Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .user := by rw [hb']; rfl
      simp only [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and, Bool.and_true] at hU
      simp only [RV64_Arch_Model.exception_handler, RV64_Arch_Model.get_xepc, RV64_Arch_Model._get_Mstatus_MPIE,
        RV64_Arch_Model._get_Mstatus_MPP, hms1, hms2, hp, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports,
        Bool.true_and, Bool.and_true, hU, Bool.false_eq_true, ite_false, ite_true, RV64_Arch_Model.privLevel_to_bits, hms3,
        RV64_Arch_Model.align_pc, bne, reduceCtorEq, decide_false, decide_true, Bool.not_false, Bool.not_true, beq_iff_eq,
        beq_self_eq_true, hms4]
      all_goals rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, hF5.toRel hI⟩
    have hU3 : currentlyEnabled .Ext_U ((((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.User)) =
        .ok false (((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.User) := by
      rw [hF3.cE_U]; exact congrArg (EStateM.Result.ok · _) hU
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE, Sail.BitVec.extractLsb, hms1, hms2,
      _get_Mstatus_MPP, hb', privLevel_bits_forwards, hU3, LeanRV64IMAC.Functions.privLevel_to_bits,
      LeanRV64IMAC.Functions.privLevel_bits_backwards, hms3, privToSail, bne, priv_beq, privNat, Nat.reduceBEq,
      Bool.not_true, Bool.not_false, hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus,
      sail_extract_xlen, LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc,
      LeanRV64IMAC.Functions.align_pc, hF5.cE_Zca, csr_update0_eq, zeros, hms4]
    simp only [RV64_Arch_Model.align_pc, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (RV64_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl
  · -- MPP 0b00#2 (the privilege becomes user), U on (MPP := user)
    have hb' : ms2.extractLsb 12 11 = 0#2 := mpp2.trans hb
    generalize hms3 : RV64_Arch_Model.updateSubrange ms2 12 11 0#2 = ms3
    generalize hms4 : RV64_Arch_Model.updateSubrange ms3 17 17 0#1 = ms4
    have hF3 := hF2.setReg .cur_privilege Privilege.User
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .user }) rfl (by expect_ne) rfl rfl
    have hF4 := hF3.setReg .mstatus ms3
      (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .user }) rfl (by expect_ne) rfl rfl
    have hF5 := hF4.setReg .mstatus ms4
      (a' := { a with csr := { a.csr with mstatus := ms4 }, priv := .user }) rfl (by expect_ne) rfl rfl
    have hI : Inv { a with csr := { a.csr with mstatus := ms4 }, priv := .user } :=
      ⟨Or.inl (by show RV64_Arch_Model._get_Mstatus_MPP ms4 = _; rw [← hms4, mpp_upd _ 17 17 _ (by omega) (by omega), ← hms3, mpp_upd_same]),
        (by show RV64_Arch_Model._get_Mstatus_SXL ms4 = _; rw [← hms4, sxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, sxl_upd _ 12 11 _ (by omega) (by omega), sxl2]; exact hinv.sxl),
        (by show RV64_Arch_Model._get_Mstatus_UXL ms4 = _; rw [← hms4, uxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, uxl_upd _ 12 11 _ (by omega) (by omega), uxl2]; exact hinv.uxl),
        hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof, hinv.pc0⟩
    have harch : RV64_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (RV64_Arch_Model.align_pc a a.csr.mepc, { a with csr := { a.csr with mstatus := ms4 }, priv := .user }) := by
      have hp : RV64_Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .user := by rw [hb']; rfl
      simp only [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and, Bool.and_true] at hU
      simp only [RV64_Arch_Model.exception_handler, RV64_Arch_Model.get_xepc, RV64_Arch_Model._get_Mstatus_MPIE,
        RV64_Arch_Model._get_Mstatus_MPP, hms1, hms2, hp, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports,
        Bool.true_and, Bool.and_true, hU, Bool.false_eq_true, ite_false, ite_true, RV64_Arch_Model.privLevel_to_bits, hms3,
        RV64_Arch_Model.align_pc, bne, reduceCtorEq, decide_false, decide_true, Bool.not_false, Bool.not_true, beq_iff_eq,
        beq_self_eq_true, hms4]
      all_goals rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, hF5.toRel hI⟩
    have hU3 : currentlyEnabled .Ext_U ((((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.User)) =
        .ok true (((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.User) := by
      rw [hF3.cE_U]; exact congrArg (EStateM.Result.ok · _) hU
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE, Sail.BitVec.extractLsb, hms1, hms2,
      _get_Mstatus_MPP, hb', privLevel_bits_forwards, hU3, LeanRV64IMAC.Functions.privLevel_to_bits,
      LeanRV64IMAC.Functions.privLevel_bits_backwards, hms3, privToSail, bne, priv_beq, privNat, Nat.reduceBEq,
      Bool.not_true, Bool.not_false, hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus,
      sail_extract_xlen, LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc,
      LeanRV64IMAC.Functions.align_pc, hF5.cE_Zca, csr_update0_eq, zeros, hms4]
    simp only [RV64_Arch_Model.align_pc, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (RV64_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl
  · -- MPP 0b01#2 (the privilege becomes supervisor), U off (MPP := machine)
    have hb' : ms2.extractLsb 12 11 = 1#2 := mpp2.trans hb
    generalize hms3 : RV64_Arch_Model.updateSubrange ms2 12 11 3#2 = ms3
    generalize hms4 : RV64_Arch_Model.updateSubrange ms3 17 17 0#1 = ms4
    have hF3 := hF2.setReg .cur_privilege Privilege.Supervisor
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .supervisor }) rfl (by expect_ne) rfl rfl
    have hF4 := hF3.setReg .mstatus ms3
      (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .supervisor }) rfl (by expect_ne) rfl rfl
    have hF5 := hF4.setReg .mstatus ms4
      (a' := { a with csr := { a.csr with mstatus := ms4 }, priv := .supervisor }) rfl (by expect_ne) rfl rfl
    have hI : Inv { a with csr := { a.csr with mstatus := ms4 }, priv := .supervisor } :=
      ⟨(Or.inr ∘ Or.inr) (by show RV64_Arch_Model._get_Mstatus_MPP ms4 = _; rw [← hms4, mpp_upd _ 17 17 _ (by omega) (by omega), ← hms3, mpp_upd_same]),
        (by show RV64_Arch_Model._get_Mstatus_SXL ms4 = _; rw [← hms4, sxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, sxl_upd _ 12 11 _ (by omega) (by omega), sxl2]; exact hinv.sxl),
        (by show RV64_Arch_Model._get_Mstatus_UXL ms4 = _; rw [← hms4, uxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, uxl_upd _ 12 11 _ (by omega) (by omega), uxl2]; exact hinv.uxl),
        hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof, hinv.pc0⟩
    have harch : RV64_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (RV64_Arch_Model.align_pc a a.csr.mepc, { a with csr := { a.csr with mstatus := ms4 }, priv := .supervisor }) := by
      have hp : RV64_Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .supervisor := by rw [hb']; rfl
      simp only [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and, Bool.and_true] at hU
      simp only [RV64_Arch_Model.exception_handler, RV64_Arch_Model.get_xepc, RV64_Arch_Model._get_Mstatus_MPIE,
        RV64_Arch_Model._get_Mstatus_MPP, hms1, hms2, hp, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports,
        Bool.true_and, Bool.and_true, hU, Bool.false_eq_true, ite_false, ite_true, RV64_Arch_Model.privLevel_to_bits, hms3,
        RV64_Arch_Model.align_pc, bne, reduceCtorEq, decide_false, decide_true, Bool.not_false, Bool.not_true, beq_iff_eq,
        beq_self_eq_true, hms4]
      all_goals rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, hF5.toRel hI⟩
    have hU3 : currentlyEnabled .Ext_U ((((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.Supervisor)) =
        .ok false (((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.Supervisor) := by
      rw [hF3.cE_U]; exact congrArg (EStateM.Result.ok · _) hU
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE, Sail.BitVec.extractLsb, hms1, hms2,
      _get_Mstatus_MPP, hb', privLevel_bits_forwards, hU3, LeanRV64IMAC.Functions.privLevel_to_bits,
      LeanRV64IMAC.Functions.privLevel_bits_backwards, hms3, privToSail, bne, priv_beq, privNat, Nat.reduceBEq,
      Bool.not_true, Bool.not_false, hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus,
      sail_extract_xlen, LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc,
      LeanRV64IMAC.Functions.align_pc, hF5.cE_Zca, csr_update0_eq, zeros, hms4]
    simp only [RV64_Arch_Model.align_pc, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (RV64_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl
  · -- MPP 0b01#2 (the privilege becomes supervisor), U on (MPP := user)
    have hb' : ms2.extractLsb 12 11 = 1#2 := mpp2.trans hb
    generalize hms3 : RV64_Arch_Model.updateSubrange ms2 12 11 0#2 = ms3
    generalize hms4 : RV64_Arch_Model.updateSubrange ms3 17 17 0#1 = ms4
    have hF3 := hF2.setReg .cur_privilege Privilege.Supervisor
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .supervisor }) rfl (by expect_ne) rfl rfl
    have hF4 := hF3.setReg .mstatus ms3
      (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .supervisor }) rfl (by expect_ne) rfl rfl
    have hF5 := hF4.setReg .mstatus ms4
      (a' := { a with csr := { a.csr with mstatus := ms4 }, priv := .supervisor }) rfl (by expect_ne) rfl rfl
    have hI : Inv { a with csr := { a.csr with mstatus := ms4 }, priv := .supervisor } :=
      ⟨Or.inl (by show RV64_Arch_Model._get_Mstatus_MPP ms4 = _; rw [← hms4, mpp_upd _ 17 17 _ (by omega) (by omega), ← hms3, mpp_upd_same]),
        (by show RV64_Arch_Model._get_Mstatus_SXL ms4 = _; rw [← hms4, sxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, sxl_upd _ 12 11 _ (by omega) (by omega), sxl2]; exact hinv.sxl),
        (by show RV64_Arch_Model._get_Mstatus_UXL ms4 = _; rw [← hms4, uxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, uxl_upd _ 12 11 _ (by omega) (by omega), uxl2]; exact hinv.uxl),
        hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof, hinv.pc0⟩
    have harch : RV64_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (RV64_Arch_Model.align_pc a a.csr.mepc, { a with csr := { a.csr with mstatus := ms4 }, priv := .supervisor }) := by
      have hp : RV64_Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .supervisor := by rw [hb']; rfl
      simp only [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and, Bool.and_true] at hU
      simp only [RV64_Arch_Model.exception_handler, RV64_Arch_Model.get_xepc, RV64_Arch_Model._get_Mstatus_MPIE,
        RV64_Arch_Model._get_Mstatus_MPP, hms1, hms2, hp, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports,
        Bool.true_and, Bool.and_true, hU, Bool.false_eq_true, ite_false, ite_true, RV64_Arch_Model.privLevel_to_bits, hms3,
        RV64_Arch_Model.align_pc, bne, reduceCtorEq, decide_false, decide_true, Bool.not_false, Bool.not_true, beq_iff_eq,
        beq_self_eq_true, hms4]
      all_goals rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, hF5.toRel hI⟩
    have hU3 : currentlyEnabled .Ext_U ((((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.Supervisor)) =
        .ok true (((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.Supervisor) := by
      rw [hF3.cE_U]; exact congrArg (EStateM.Result.ok · _) hU
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE, Sail.BitVec.extractLsb, hms1, hms2,
      _get_Mstatus_MPP, hb', privLevel_bits_forwards, hU3, LeanRV64IMAC.Functions.privLevel_to_bits,
      LeanRV64IMAC.Functions.privLevel_bits_backwards, hms3, privToSail, bne, priv_beq, privNat, Nat.reduceBEq,
      Bool.not_true, Bool.not_false, hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus,
      sail_extract_xlen, LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc,
      LeanRV64IMAC.Functions.align_pc, hF5.cE_Zca, csr_update0_eq, zeros, hms4]
    simp only [RV64_Arch_Model.align_pc, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (RV64_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl
  · -- MPP 0b11#2 (the privilege becomes machine), U off (MPP := machine)
    have hb' : ms2.extractLsb 12 11 = 3#2 := mpp2.trans hb
    generalize hms3 : RV64_Arch_Model.updateSubrange ms2 12 11 3#2 = ms3
    have hF3 := hF2.setReg .cur_privilege Privilege.Machine
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .machine }) rfl (by expect_ne) rfl rfl
    have hF4 := hF3.setReg .mstatus ms3
      (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .machine }) rfl (by expect_ne) rfl rfl
    have hI : Inv { a with csr := { a.csr with mstatus := ms3 }, priv := .machine } :=
      ⟨(Or.inr ∘ Or.inr) (by show RV64_Arch_Model._get_Mstatus_MPP ms3 = _; rw [← hms3, mpp_upd_same]),
        (by show RV64_Arch_Model._get_Mstatus_SXL ms3 = _; rw [← hms3, sxl_upd _ 12 11 _ (by omega) (by omega), sxl2]; exact hinv.sxl),
        (by show RV64_Arch_Model._get_Mstatus_UXL ms3 = _; rw [← hms3, uxl_upd _ 12 11 _ (by omega) (by omega), uxl2]; exact hinv.uxl),
        hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof, hinv.pc0⟩
    have harch : RV64_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (RV64_Arch_Model.align_pc a a.csr.mepc, { a with csr := { a.csr with mstatus := ms3 }, priv := .machine }) := by
      have hp : RV64_Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .machine := by rw [hb']; rfl
      simp only [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and, Bool.and_true] at hU
      simp only [RV64_Arch_Model.exception_handler, RV64_Arch_Model.get_xepc, RV64_Arch_Model._get_Mstatus_MPIE,
        RV64_Arch_Model._get_Mstatus_MPP, hms1, hms2, hp, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports,
        Bool.true_and, Bool.and_true, hU, Bool.false_eq_true, ite_false, ite_true, RV64_Arch_Model.privLevel_to_bits, hms3,
        RV64_Arch_Model.align_pc, bne, reduceCtorEq, decide_false, decide_true, Bool.not_false, Bool.not_true, beq_iff_eq,
        beq_self_eq_true]
      all_goals rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, hF4.toRel hI⟩
    have hU3 : currentlyEnabled .Ext_U ((((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.Machine)) =
        .ok false (((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.Machine) := by
      rw [hF3.cE_U]; exact congrArg (EStateM.Result.ok · _) hU
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE, Sail.BitVec.extractLsb, hms1, hms2,
      _get_Mstatus_MPP, hb', privLevel_bits_forwards, hU3, LeanRV64IMAC.Functions.privLevel_to_bits,
      LeanRV64IMAC.Functions.privLevel_bits_backwards, hms3, privToSail, bne, priv_beq, privNat, Nat.reduceBEq,
      Bool.not_true, Bool.not_false, hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus,
      sail_extract_xlen, LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc,
      LeanRV64IMAC.Functions.align_pc, hF4.cE_Zca, csr_update0_eq, zeros]
    simp only [RV64_Arch_Model.align_pc, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (RV64_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl
  · -- MPP 0b11#2 (the privilege becomes machine), U on (MPP := user)
    have hb' : ms2.extractLsb 12 11 = 3#2 := mpp2.trans hb
    generalize hms3 : RV64_Arch_Model.updateSubrange ms2 12 11 0#2 = ms3
    have hF3 := hF2.setReg .cur_privilege Privilege.Machine
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .machine }) rfl (by expect_ne) rfl rfl
    have hF4 := hF3.setReg .mstatus ms3
      (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .machine }) rfl (by expect_ne) rfl rfl
    have hI : Inv { a with csr := { a.csr with mstatus := ms3 }, priv := .machine } :=
      ⟨Or.inl (by show RV64_Arch_Model._get_Mstatus_MPP ms3 = _; rw [← hms3, mpp_upd_same]),
        (by show RV64_Arch_Model._get_Mstatus_SXL ms3 = _; rw [← hms3, sxl_upd _ 12 11 _ (by omega) (by omega), sxl2]; exact hinv.sxl),
        (by show RV64_Arch_Model._get_Mstatus_UXL ms3 = _; rw [← hms3, uxl_upd _ 12 11 _ (by omega) (by omega), uxl2]; exact hinv.uxl),
        hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp, hinv.prof, hinv.pc0⟩
    have harch : RV64_Arch_Model.exception_handler a a.priv .CTL_MRET a.pc =
        (RV64_Arch_Model.align_pc a a.csr.mepc, { a with csr := { a.csr with mstatus := ms3 }, priv := .machine }) := by
      have hp : RV64_Arch_Model.privLevel_of_bits (ms2.extractLsb 12 11) = .machine := by rw [hb']; rfl
      simp only [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and, Bool.and_true] at hU
      simp only [RV64_Arch_Model.exception_handler, RV64_Arch_Model.get_xepc, RV64_Arch_Model._get_Mstatus_MPIE,
        RV64_Arch_Model._get_Mstatus_MPP, hms1, hms2, hp, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports,
        Bool.true_and, Bool.and_true, hU, Bool.false_eq_true, ite_false, ite_true, RV64_Arch_Model.privLevel_to_bits, hms3,
        RV64_Arch_Model.align_pc, bne, reduceCtorEq, decide_false, decide_true, Bool.not_false, Bool.not_true, beq_iff_eq,
        beq_self_eq_true]
      all_goals rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, hF4.toRel hI⟩
    have hU3 : currentlyEnabled .Ext_U ((((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.Machine)) =
        .ok true (((s.setReg .mstatus ms1).setReg .mstatus ms2).setReg .cur_privilege Privilege.Machine) := by
      rw [hF3.cE_U]; exact congrArg (EStateM.Result.ok · _) hU
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_MPIE, Sail.BitVec.extractLsb, hms1, hms2,
      _get_Mstatus_MPP, hb', privLevel_bits_forwards, hU3, LeanRV64IMAC.Functions.privLevel_to_bits,
      LeanRV64IMAC.Functions.privLevel_bits_backwards, hms3, privToSail, bne, priv_beq, privNat, Nat.reduceBEq,
      Bool.not_true, Bool.not_false, hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus,
      sail_extract_xlen, LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc,
      LeanRV64IMAC.Functions.align_pc, hF4.cE_Zca, csr_update0_eq, zeros]
    simp only [RV64_Arch_Model.align_pc, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (RV64_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl

set_option maxHeartbeats 4000000 in
/-- **Sail's `exception_handler … CTL_SRET` is `RV64_Arch_Model`'s, under `Rel`** (for every privilege and pc argument,
which the SRET branch does not use): SIE := SPIE, SPIE := 1, the privilege := SPP (Supervisor or User), SPP := 0,
MPRV := 0 (the new privilege is never Machine); the `mstatus` callback changes nothing; the pc returned is
`align_pc sepc`. The state is related to `RV64_Arch_Model`'s machine after SRET (`Inv` kept: MPP, SXL and UXL untouched). -/
theorem Rel.exception_handler_sret (h : Rel a s) :
    ∃ s', (∀ (p : Privilege) (pc : BitVec 64),
        LeanRV64IMAC.Functions.exception_handler p (ctl_result.CTL_SRET ()) pc s =
          .ok (RV64_Arch_Model.exception_handler a a.priv .CTL_SRET a.pc).1 s') ∧
      Rel (RV64_Arch_Model.exception_handler a a.priv .CTL_SRET a.pc).2 s' := by
  have hinv := h.inv
  generalize hms1 : RV64_Arch_Model.updateSubrange a.csr.mstatus 1 1 (a.csr.mstatus.extractLsb 5 5) = ms1
  generalize hms2 : RV64_Arch_Model.updateSubrange ms1 5 5 1#1 = ms2
  generalize hms3 : RV64_Arch_Model.updateSubrange ms2 8 8 0#1 = ms3
  generalize hms4 : RV64_Arch_Model.updateSubrange ms3 17 17 0#1 = ms4
  have spp2 : ms2.extractLsb 8 8 = a.csr.mstatus.extractLsb 8 8 := by
    rw [← hms2, extract_update_disjoint _ 5 5 8 8 _ (by omega) (by omega) (by omega), ← hms1,
      extract_update_disjoint _ 1 1 8 8 _ (by omega) (by omega) (by omega)]
  have mpp4 : RV64_Arch_Model._get_Mstatus_MPP ms4 = RV64_Arch_Model._get_Mstatus_MPP a.csr.mstatus := by
    rw [← hms4, mpp_upd _ 17 17 _ (by omega) (by omega), ← hms3, mpp_upd _ 8 8 _ (by omega) (by omega), ← hms2,
      mpp_upd _ 5 5 _ (by omega) (by omega), ← hms1, mpp_upd _ 1 1 _ (by omega) (by omega)]
  have sxl4 : RV64_Arch_Model._get_Mstatus_SXL ms4 = RV64_Arch_Model._get_Mstatus_SXL a.csr.mstatus := by
    rw [← hms4, sxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, sxl_upd _ 8 8 _ (by omega) (by omega), ← hms2,
      sxl_upd _ 5 5 _ (by omega) (by omega), ← hms1, sxl_upd _ 1 1 _ (by omega) (by omega)]
  have uxl4 : RV64_Arch_Model._get_Mstatus_UXL ms4 = RV64_Arch_Model._get_Mstatus_UXL a.csr.mstatus := by
    rw [← hms4, uxl_upd _ 17 17 _ (by omega) (by omega), ← hms3, uxl_upd _ 8 8 _ (by omega) (by omega), ← hms2,
      uxl_upd _ 5 5 _ (by omega) (by omega), ← hms1, uxl_upd _ 1 1 _ (by omega) (by omega)]
  have g1 := h.o .mstatus _ rfl
  have g2 := h.o .sepc _ rfl
  have g3 := h.o .cur_privilege _ rfl
  have hF1 := h.toF.setReg .mstatus ms1 (a' := { a with csr := { a.csr with mstatus := ms1 } }) rfl (by expect_ne) rfl
    rfl
  have hF2 := hF1.setReg .mstatus ms2 (a' := { a with csr := { a.csr with mstatus := ms2 } }) rfl (by expect_ne) rfl
    rfl
  rcases bv1_cases' (a.csr.mstatus.extractLsb 8 8) with hb | hb
  all_goals
    have hb' := spp2.trans hb
  · -- SPP 0: the privilege becomes User
    have hF3 := hF2.setReg .cur_privilege Privilege.User
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .user }) rfl (by expect_ne) rfl rfl
    have hF4 := hF3.setReg .mstatus ms3
      (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .user }) rfl (by expect_ne) rfl rfl
    have hF5 := hF4.setReg .mstatus ms4
      (a' := { a with csr := { a.csr with mstatus := ms4 }, priv := .user }) rfl (by expect_ne) rfl rfl
    have hI : Inv { a with csr := { a.csr with mstatus := ms4 }, priv := .user } :=
      ⟨mpp4 ▸ hinv.mpp, sxl4.trans hinv.sxl, uxl4.trans hinv.uxl, hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp,
        hinv.prof, hinv.pc0⟩
    have harch : RV64_Arch_Model.exception_handler a a.priv .CTL_SRET a.pc =
        (RV64_Arch_Model.align_pc a a.csr.sepc, { a with csr := { a.csr with mstatus := ms4 }, priv := .user }) := by
      simp only [RV64_Arch_Model.exception_handler, RV64_Arch_Model.get_xepc, RV64_Arch_Model._get_Mstatus_SPIE,
        RV64_Arch_Model._get_Mstatus_SPP, RV64_Arch_Model._update_Mstatus_SIE, RV64_Arch_Model._update_Mstatus_SPIE,
        RV64_Arch_Model._update_Mstatus_SPP, RV64_Arch_Model._update_Mstatus_MPRV, hms1, hms2, hb', hms3, hms4,
        RV64_Arch_Model.align_pc, bne, reduceCtorEq, decide_false, Bool.not_false, beq_iff_eq, ite_true, ite_false,
        Bool.false_eq_true, BitVec.reduceBEq]
      all_goals rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, hF5.toRel hI⟩
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_SPIE, _get_Mstatus_SPP, Sail.BitVec.extractLsb,
      hms1, hms2, hb', hms3, hms4, privToSail, bne, priv_beq, privNat, Nat.reduceBEq, Bool.not_true, Bool.not_false,
      hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus, sail_extract_xlen,
      LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc, LeanRV64IMAC.Functions.align_pc, hF5.cE_Zca,
      csr_update0_eq, zeros, BitVec.reduceBEq]
    simp only [RV64_Arch_Model.align_pc, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (RV64_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl
  · -- SPP 1: the privilege becomes Supervisor
    have hF3 := hF2.setReg .cur_privilege Privilege.Supervisor
      (a' := { a with csr := { a.csr with mstatus := ms2 }, priv := .supervisor }) rfl (by expect_ne) rfl rfl
    have hF4 := hF3.setReg .mstatus ms3
      (a' := { a with csr := { a.csr with mstatus := ms3 }, priv := .supervisor }) rfl (by expect_ne) rfl rfl
    have hF5 := hF4.setReg .mstatus ms4
      (a' := { a with csr := { a.csr with mstatus := ms4 }, priv := .supervisor }) rfl (by expect_ne) rfl rfl
    have hI : Inv { a with csr := { a.csr with mstatus := ms4 }, priv := .supervisor } :=
      ⟨mpp4 ▸ hinv.mpp, sxl4.trans hinv.sxl, uxl4.trans hinv.uxl, hinv.mxl, hinv.mtvec, hinv.stvec, hinv.satp,
        hinv.prof, hinv.pc0⟩
    have harch : RV64_Arch_Model.exception_handler a a.priv .CTL_SRET a.pc =
        (RV64_Arch_Model.align_pc a a.csr.sepc, { a with csr := { a.csr with mstatus := ms4 }, priv := .supervisor }) := by
      simp only [RV64_Arch_Model.exception_handler, RV64_Arch_Model.get_xepc, RV64_Arch_Model._get_Mstatus_SPIE,
        RV64_Arch_Model._get_Mstatus_SPP, RV64_Arch_Model._update_Mstatus_SIE, RV64_Arch_Model._update_Mstatus_SPIE,
        RV64_Arch_Model._update_Mstatus_SPP, RV64_Arch_Model._update_Mstatus_MPRV, hms1, hms2, hb', hms3, hms4,
        RV64_Arch_Model.align_pc, bne, reduceCtorEq, decide_false, Bool.not_false, beq_iff_eq, ite_true, ite_false,
        Bool.false_eq_true, beq_self_eq_true, BitVec.reduceBEq]
      all_goals rfl
    rw [harch]
    refine ⟨_, fun p pc => ?_, hF5.toRel hI⟩
    csr_rw [LeanRV64IMAC.Functions.exception_handler, readReg_eq, g1, g2, g3, setReg_get_same, setReg_get_ne, ne_eq,
      reduceCtorEq, not_false_eq_true, updateSubrange_eq, _get_Mstatus_SPIE, _get_Mstatus_SPP, Sail.BitVec.extractLsb,
      hms1, hms2, hb', hms3, hms4, privToSail, bne, priv_beq, privNat, Nat.reduceBEq, Bool.not_true, Bool.not_false,
      hartSupports, long_csr_write_callback, csr_name_write_callback, csr_name_mstatus, sail_extract_xlen,
      LeanRV64IMAC.Functions.xlen, prepare_xret_target, get_xepc, LeanRV64IMAC.Functions.align_pc, hF5.cE_Zca,
      csr_update0_eq, zeros, beq_self_eq_true, BitVec.reduceBEq]
    simp only [RV64_Arch_Model.align_pc, RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, Bool.true_and,
      Bool.not_true, Bool.or_false]
    cases (RV64_Arch_Model._get_Misa_C a.csr.misa == 1#1) <;> rfl

/-! ## The Zicfilp and FIOM reads of an instruction -/

/-- Sail's `update_elp_state` under `Rel`: Zicfilp is off, so nothing changes. -/
theorem Rel.update_elp_state (h : Rel a s) (r : regidx) : update_elp_state r s = .ok () s := by
  csr_rw [LeanRV64IMAC.Functions.update_elp_state, h.cE_Zicfilp]

/-- A one-bit field as the bit. -/
theorem extract_bit_eq {w : Nat} (x : BitVec w) (i : Nat) (hi : i < w) :
    x.extractLsb i i = if x.getLsbD i then 1#1 else 0#1 := by
  cases hb : x.getLsbD i <;>
  · apply BitVec.eq_of_getLsbD_eq
    intro j hj
    have : j = 0 := by omega
    subst this
    simp [BitVec.getLsbD_extractLsb, hb]

/-- Sail's `is_fiom_active` under `Rel`: never in Machine mode, `menvcfg.FIOM` in Supervisor mode, `menvcfg.FIOM` or
`senvcfg.FIOM` in User mode (the privilege is never virtual). -/
theorem Rel.is_fiom_active (h : Rel a s) :
    is_fiom_active () s = .ok ((a.priv == .supervisor && a.csr.menvcfg.getLsbD 0) ||
      (a.priv == .user && (a.csr.menvcfg.getLsbD 0 || a.csr.senvcfg.getLsbD 0))) s := by
  have hp := h.readReg .cur_privilege _ rfl
  have e1 := extract_bit_eq a.csr.menvcfg 0 (by omega)
  have e2 := extract_bit_eq a.csr.senvcfg 0 (by omega)
  cases hpa : a.priv <;> simp only [hpa, privToSail] at hp <;>
    csr_rw [LeanRV64IMAC.Functions.is_fiom_active, hp, h.readReg .menvcfg _ rfl, h.readReg .senvcfg _ rfl,
      _get_MEnvcfg_FIOM, _get_SEnvcfg_FIOM, Sail.BitVec.extractLsb, e1, e2] <;>
    cases a.csr.menvcfg.getLsbD 0 <;> cases a.csr.senvcfg.getLsbD 0 <;> rfl

/-! ## The CSR file through `sailIface64` (the fields of `SailPrim`) -/

/-- The accessible CSRs are not the effect numbers of the interfaces (0x8C0-0x8C6). -/
theorem csrAcc64_not_eff {c : BitVec 12} (hc : c ∈ csrAcc64) :
    (c == LIFTRV64Sail.ISem.resValidCsr) = false ∧ (c == LIFTRV64Sail.ISem.resAddrCsr) = false ∧
      (c == LIFTRV64Sail.ISem.xlatRCsr || c == LIFTRV64Sail.ISem.xlatRWCsr || c == LIFTRV64Sail.ISem.resChkCsr ||
        c == LIFTRV64Sail.ISem.sretCsr || c == LIFTRV64Sail.ISem.sfenceCsr) = false ∧
      (c == LIFTRV64Sail.ISem.xlatRCsr) = false ∧ (c == LIFTRV64Sail.ISem.xlatRWCsr) = false ∧
      (c == LIFTRV64Sail.ISem.resChkCsr) = false ∧ (c == LIFTRV64Sail.ISem.sretCsr) = false ∧
      (c == LIFTRV64Sail.ISem.sfenceCsr) = false := by
  simp only [csrAcc64, List.mem_cons, List.mem_nil_iff, or_false] at hc
  repeat' (rcases hc with rfl | hc)
  all_goals decide

/-- Under `Rel`, `sailIface64`'s CSR read of an accessible CSR is `RV64_Arch_Model`'s. -/
theorem Rel.rdCsrIface (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrAcc64) :
    Sail_Bridge.sailRdCsr s c = RV64_Arch_Model.read_CSR a c := by
  obtain ⟨hv, ha, hx, -⟩ := csrAcc64_not_eff hc
  simp only [LIFTRV64Sail.Sail_Bridge.sailRdCsr, hv, ha, hx, Bool.false_eq_true, ite_false]
  exact readOr_of_ok (h.readCsr hc)

/-- Under `Rel`, `sailIface64`'s CSR check is `RV64_Arch_Model`'s. -/
theorem Rel.checkIface (h : Rel a s) (c : BitVec 12) (p : LIFTRV.Priv) (w : Bool) :
    Sail_Bridge.sailCheck s c p w = RV64_Arch_Model.check_CSR a c p w :=
  readOr_of_ok (h.checkCsr c p w)

/-- Under `Rel`, `sailIface64`'s CSR write of a writable CSR is Sail's `write_CSR` (`Ok`), in a state related to
`RV64_Arch_Model`'s machine after the write. -/
theorem Rel.wrCsrIface (h : Rel a s) {c : BitVec 12} (hc : c ∈ csrWritable64) (v : BitVec 64) :
    (∃ fv, LeanRV64IMAC.Functions.write_CSR c v s = .ok (.Ok fv) (Sail_Bridge.sailWrCsr s c v)) ∧
      Rel (RV64_Arch_Model.write_CSR a c v).2 (Sail_Bridge.sailWrCsr s c v) := by
  obtain ⟨fv, s', e, hr⟩ := h.writeCsr hc v
  obtain ⟨hv, ha, -, h1, h2, h3, h4, h5⟩ := csrAcc64_not_eff (csrWritable64_acc hc)
  have hs : Sail_Bridge.sailWrCsr s c v = s' := by
    simp only [LIFTRV64Sail.Sail_Bridge.sailWrCsr, hv, ha, h1, h2, h3, h4, h5, Bool.false_eq_true, ite_false,
      stateOf, e]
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

/-- `SailPrim.sret` under `Rel`: Sail's SRET handler, for any privilege argument, returns `sepc`'s read (through
`align_pc`, as Sail's `read_CSR 0x141`) in the state of `sretCsr`'s write. -/
theorem Rel.prim_sret (h : Rel a s) (p : Privilege) :
    LeanRV64IMAC.Functions.exception_handler p (ctl_result.CTL_SRET ()) (Sail_Bridge.sailPc s) s =
      .ok (Sail_Bridge.sailRdCsr s 0x141#12) (sailIface64.wrCsr s LIFTRV64Sail.ISem.sretCsr 0#64) := by
  obtain ⟨s', e, -⟩ := h.exception_handler_sret
  have hst : sailIface64.wrCsr s LIFTRV64Sail.ISem.sretCsr 0#64 = s' := by
    show Sail_Bridge.sailWrCsr s LIFTRV64Sail.ISem.sretCsr 0#64 = s'
    simp only [LIFTRV64Sail.Sail_Bridge.sailWrCsr, LIFTRV64Sail.ISem.sretCsr, LIFTRV64Sail.ISem.resValidCsr,
      LIFTRV64Sail.ISem.resAddrCsr, LIFTRV64Sail.ISem.xlatRCsr, LIFTRV64Sail.ISem.xlatRWCsr,
      LIFTRV64Sail.ISem.resChkCsr, BitVec.reduceBEq, Bool.false_eq_true, ite_false, ite_true, stateOf, e]
  rw [hst, e, h.rdCsrIface (by decide)]
  all_goals congr 1

end LIFTRV64Sail.Sail_Bridge
