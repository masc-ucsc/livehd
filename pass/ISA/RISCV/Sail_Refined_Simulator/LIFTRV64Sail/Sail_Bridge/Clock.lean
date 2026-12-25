/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the parts of a step around the instruction, and the clock

Route 1's RV32 bridge (`LIFTRV32Sail/Sail_Bridge/StepBase.lean`, without the fetch) at RV64. Sail's `try_step` reads
the counters' inhibit bits (`should_inc_minstret`), checks for a pending interrupt (`dispatchInterrupt`), then
fetches, decodes and executes; the driver ticks the clock every two steps (`tick_clock`, which ends with the CLINT's
`clint_dispatch`). Each of these, under `Rel`, is `RV64_Arch_Model`'s action, with `Rel` kept:
- `Rel.should_inc_minstret`, `Rel.should_inc_mcycle` (`mcyclecfg` and `minstretcfg` are 0), for every privilege;
- `Rel.getPendingSet`, `findPendingInterrupt_eq`, `Rel.dispatchInterrupt` for every privilege, where Sail's assertion
  holds (`IntrOK`: S enabled, or `mideleg` 0; a machine that clears `misa.S` with interrupts delegated is outside it):
  the interrupts pending for Machine (not delegated) and for Supervisor (delegated by `mideleg`), as the privilege's
  global enables allow; a delegated interrupt is taken only from User or Supervisor mode
  (`arch_dispatchInterrupt_super`);
- `Rel.clint_dispatch`, `Rel.clint_dispatch_rel`: `mip.MTI` follows `mtimecmp ≤ mtime` (Sstc is off), as
  `RV64_Arch_Model.clint_dispatch`;
- `Rel.tick_clock`: `mcycle` (unless inhibited) and `mtime` count, then `clint_dispatch`.

Sail's monad is stepped by rewriting (`csr_rw`, `Csr.lean`; register reads by `Rel.readReg`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Trap

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

variable {a : RV64_Arch_Model.Machine} {s : St}

/-! ## The counters' inhibit bits -/

/-- Sail's `counter_priv_filter_bit` of the 0 that `mcyclecfg` and `minstretcfg` hold is `RV64_Arch_Model`'s. -/
theorem counter_priv_filter_bit_zero (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.counter_priv_filter_bit 0#64 (privToSail p) = RV64_Arch_Model.counter_priv_filter_bit 0#64 p := by
  cases p <;> rfl

theorem Rel.should_inc_minstret (h : Rel a s) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.should_inc_minstret (privToSail p) s = .ok (RV64_Arch_Model.should_inc_minstret a p) s := by
  csr_rw [LeanRV64IMAC.Functions.should_inc_minstret, h.readReg .mcountinhibit _ rfl, h.readReg .minstretcfg _ rfl,
    counter_priv_filter_bit_zero]
  rfl

theorem Rel.should_inc_mcycle (h : Rel a s) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.should_inc_mcycle (privToSail p) s = .ok (RV64_Arch_Model.should_inc_mcycle a p) s := by
  csr_rw [LeanRV64IMAC.Functions.should_inc_mcycle, h.readReg .mcountinhibit _ rfl, h.readReg .mcyclecfg _ rfl,
    counter_priv_filter_bit_zero]
  rfl

/-! ## Pending interrupts -/

theorem findPendingInterrupt_eq (ip : BitVec 64) :
    findPendingInterrupt ip = (RV64_Arch_Model.findPendingInterrupt ip).map intrToSail := by
  have e1 : (_get_Minterrupts_MEI (Mk_Minterrupts ip) == 1#1) = (RV64_Arch_Model._get_Minterrupts_MEI ip == 1#1) := rfl
  have e2 : (_get_Minterrupts_MSI (Mk_Minterrupts ip) == 1#1) = (RV64_Arch_Model._get_Minterrupts_MSI ip == 1#1) := rfl
  have e3 : (_get_Minterrupts_MTI (Mk_Minterrupts ip) == 1#1) = (RV64_Arch_Model._get_Minterrupts_MTI ip == 1#1) := rfl
  have e4 : (_get_Minterrupts_SEI (Mk_Minterrupts ip) == 1#1) = (RV64_Arch_Model._get_Minterrupts_SEI ip == 1#1) := rfl
  have e5 : (_get_Minterrupts_SSI (Mk_Minterrupts ip) == 1#1) = (RV64_Arch_Model._get_Minterrupts_SSI ip == 1#1) := rfl
  have e6 : (_get_Minterrupts_STI (Mk_Minterrupts ip) == 1#1) = (RV64_Arch_Model._get_Minterrupts_STI ip == 1#1) := rfl
  rw [findPendingInterrupt, RV64_Arch_Model.findPendingInterrupt]
  try simp only []
  rw [e1, e2, e3, e4, e5, e6]
  cases (RV64_Arch_Model._get_Minterrupts_MEI ip == 1#1) <;> cases (RV64_Arch_Model._get_Minterrupts_MSI ip == 1#1) <;>
    cases (RV64_Arch_Model._get_Minterrupts_MTI ip == 1#1) <;> cases (RV64_Arch_Model._get_Minterrupts_SEI ip == 1#1) <;>
    cases (RV64_Arch_Model._get_Minterrupts_SSI ip == 1#1) <;> cases (RV64_Arch_Model._get_Minterrupts_STI ip == 1#1) <;> rfl

/-- Where Sail's `getPendingSet` asserts nothing false: S enabled, or no interrupt delegated. -/
def IntrOK (a : RV64_Arch_Model.Machine) : Prop :=
  RV64_Arch_Model.currentlyEnabled a .Ext_S = true ∨ a.csr.mideleg = 0#64

/-- `RV64_Arch_Model` delegates an interrupt to Supervisor only from User or Supervisor mode. -/
theorem arch_dispatchInterrupt_super {p : LIFTRV.Priv} {i : RV64_Arch_Model.InterruptType}
    (hd : RV64_Arch_Model.dispatchInterrupt a p = some (i, .supervisor)) : p ≠ .machine := by
  intro hp
  subst hp
  unfold RV64_Arch_Model.dispatchInterrupt RV64_Arch_Model.getPendingSet at hd
  simp only [beq_self_eq_true, Bool.true_and, reduceCtorEq, Bool.or_false, Bool.false_and, Bool.false_or,
    Bool.false_eq_true, ite_false, beq_iff_eq] at hd
  split at hd
  · exact absurd hd (by simp)
  · rename_i ip q' he
    split at he
    · simp only [Option.some.injEq, Prod.mk.injEq] at he
      obtain ⟨-, rfl⟩ := he
      split at hd
      · exact absurd hd (by simp)
      · simp at hd
    · exact absurd he (by simp)

/-! Rewriting under Sail's `if`s: a lemma proved by `rfl` rewrites a condition without its `Decidable` instance,
which leaves the `if` ill-typed for the next rewrite; the three lemmas below are proved by rewriting, so `simp`
moves the instance along. -/

theorem sail_zeros_64 : (zeros : BitVec 64) = 0#64 := by rw [zeros]; rfl

theorem sail_get_MIE (v : BitVec 64) : _get_Mstatus_MIE v = RV64_Arch_Model._get_Mstatus_MIE v := by
  rw [_get_Mstatus_MIE, RV64_Arch_Model._get_Mstatus_MIE]; rfl

theorem sail_get_SIE (v : BitVec 64) : _get_Mstatus_SIE v = RV64_Arch_Model._get_Mstatus_SIE v := by
  rw [_get_Mstatus_SIE, RV64_Arch_Model._get_Mstatus_SIE]; rfl

/-- Sail's `getPendingSet` is `RV64_Arch_Model`'s, under `Rel`, for every privilege, where its assertion holds
(`IntrOK`): the pending sets (by `mideleg`) and the enables are `RV64_Arch_Model`'s. -/
theorem Rel.getPendingSet (h : Rel a s) (hi : IntrOK a) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.getPendingSet (privToSail p) s =
      .ok ((RV64_Arch_Model.getPendingSet a p).map (fun q => (q.1, privToSail q.2))) s := by
  have hm : ∀ x : Bool, ((privToSail p == Privilege.Machine && x) ||
      (privToSail p == Privilege.Supervisor || privToSail p == Privilege.User)) =
      ((p == .machine && x) || (p == .supervisor || p == .user)) := by
    intro x; cases p <;> rfl
  have hs : ∀ y : Bool, ((privToSail p == Privilege.Supervisor && y) || privToSail p == Privilege.User) =
      ((p == .supervisor && y) || p == .user) := by
    intro y; cases p <;> rfl
  have ha : (RV64_Arch_Model.currentlyEnabled a .Ext_S || (a.csr.mideleg == 0#64)) = true := by
    rcases hi with hi | hi
    · simp [hi]
    · simp [hi]
  csr_rw [LeanRV64IMAC.Functions.getPendingSet, h.cE_S, h.readReg .mideleg _ rfl, h.readReg .mip _ rfl,
    h.readReg .mie _ rfl, h.readReg .mstatus _ rfl, ha, sail_zeros_64, assert_true]
  simp only [hm, hs, sail_get_MIE, sail_get_SIE]
  unfold RV64_Arch_Model.getPendingSet
  split
  · rename_i h1; (try simp only [h1, ↓reduceIte]) <;> rfl
  · rename_i h1
    simp only [h1]
    split
    · rename_i h2; (try simp only [h2, ↓reduceIte]) <;> rfl
    · rename_i h2; (try simp only [h2, ↓reduceIte]) <;> rfl

/-- **Sail's `dispatchInterrupt` is `RV64_Arch_Model`'s, under `Rel`**, for every privilege where Sail's assertion holds
(`IntrOK`): the pending set
(`Rel.getPendingSet`) and the interrupt found in it (`findPendingInterrupt_eq`) are the same. -/
theorem Rel.dispatchInterrupt (h : Rel a s) (hi : IntrOK a) (p : LIFTRV.Priv) :
    LeanRV64IMAC.Functions.dispatchInterrupt (privToSail p) s =
      .ok ((RV64_Arch_Model.dispatchInterrupt a p).map (fun q => (intrToSail q.1, privToSail q.2))) s := by
  csr_rw [LeanRV64IMAC.Functions.dispatchInterrupt, h.getPendingSet hi p, findPendingInterrupt_eq]
  unfold RV64_Arch_Model.dispatchInterrupt
  cases hg : RV64_Arch_Model.getPendingSet a p with
  | none => rfl
  | some q =>
    obtain ⟨ip, q⟩ := q
    cases hf : RV64_Arch_Model.findPendingInterrupt ip <;> simp only [Option.map_some, hf] <;> rfl

/-! ## The CLINT and the clock -/

theorem zopz0zIzJ_u_eq {n : Nat} (x y : BitVec n) : zopz0zIzJ_u x y = decide (x.toNat ≤ y.toNat) := by
  simp [zopz0zIzJ_u, Sail.BitVec.toNatInt]

/-- The `mip` `clint_dispatch` writes: `mip.MTI` := `mtimecmp ≤ mtime`. -/
def clintMip (a : RV64_Arch_Model.Machine) : BitVec 64 :=
  RV64_Arch_Model.updateSubrange a.csr.mip 7 7
    (RV64_Arch_Model.bool_to_bits (decide (a.csr.mtimecmp.toNat ≤ a.csr.mtime.toNat)))

theorem arch_clint_dispatch (a : RV64_Arch_Model.Machine) :
    RV64_Arch_Model.clint_dispatch a = a.setCsr { a.csr with mip := clintMip a } := rfl

/-- **Sail's `clint_dispatch` under `Rel`**: one `mip` write, `clintMip` (Sstc is off, so `mip.STI` is left
alone); the state is related to `RV64_Arch_Model.clint_dispatch`'s machine (`Rel.clint_dispatch_rel`). -/
theorem Rel.clint_dispatch (h : Rel a s) :
    LeanRV64IMAC.Functions.clint_dispatch () s = .ok () (s.setReg .mip (clintMip a)) := by
  have h' := h.setMip (clintMip a)
  simp only [clintMip] at h' ⊢
  csr_rw [LeanRV64IMAC.Functions.clint_dispatch, h.readReg .mip _ rfl, h.readReg .mtimecmp _ rfl,
    h.readReg .mtime _ rfl, h'.readReg .menvcfg _ rfl, h'.cE_Sstc, zopz0zIzJ_u_eq, updateSubrange_eq,
    sail_bool_to_bits_arch, Bool.false_and]

theorem Rel.clint_dispatch_rel (h : Rel a s) : Rel (RV64_Arch_Model.clint_dispatch a) (s.setReg .mip (clintMip a)) := by
  rw [arch_clint_dispatch]; exact h.setMip _

/-- **Sail's `tick_clock` is `RV64_Arch_Model`'s, under `Rel`**: `mcycle` counts unless inhibited
(`Rel.should_inc_mcycle`), `mtime` counts, then `clint_dispatch` (`Rel.clint_dispatch`). The state is related to
`RV64_Arch_Model.tick_clock`'s machine. -/
theorem Rel.tick_clock (h : Rel a s) :
    ∃ s', LeanRV64IMAC.Functions.tick_clock () s = .ok () s' ∧ Rel (RV64_Arch_Model.tick_clock a) s' := by
  have hm := h.should_inc_mcycle a.priv
  have hp := h.readReg .cur_privilege _ rfl
  cases hc : RV64_Arch_Model.should_inc_mcycle a a.priv
  · -- no mcycle increment
    have h2 := h.setMtime (a.csr.mtime + 1#64)
    refine ⟨(s.setReg .mtime (a.csr.mtime + 1#64)).setReg .mip
      (clintMip (a.setCsr { a.csr with mtime := a.csr.mtime + 1#64 })), ?_, ?_⟩
    · rw [hc] at hm
      csr_rw [LeanRV64IMAC.Functions.tick_clock, hp, hm, h.readReg .mtime _ rfl, Sail.BitVec.addInt,
        BitVec.reduceOfInt, h2.clint_dispatch]
    · have := h2.clint_dispatch_rel
      simp only [RV64_Arch_Model.tick_clock, hc]
      exact this
  · have h1 := h.setMcycle (a.csr.mcycle + 1#64)
    have h2 := h1.setMtime (a.csr.mtime + 1#64)
    refine ⟨((s.setReg .mcycle (a.csr.mcycle + 1#64)).setReg .mtime (a.csr.mtime + 1#64)).setReg .mip
      (clintMip ((a.setCsr { a.csr with mcycle := a.csr.mcycle + 1#64 }).setCsr
        { (a.setCsr { a.csr with mcycle := a.csr.mcycle + 1#64 }).csr with mtime := a.csr.mtime + 1#64 })),
      ?_, ?_⟩
    · rw [hc] at hm
      csr_rw [LeanRV64IMAC.Functions.tick_clock, hp, hm, h.readReg .mcycle _ rfl,
        h1.readReg .mtime a.csr.mtime rfl, Sail.BitVec.addInt, BitVec.reduceOfInt, h2.clint_dispatch]
    · have := h2.clint_dispatch_rel
      simp only [RV64_Arch_Model.tick_clock, hc]
      exact this

end LIFTRV64Sail.Sail_Bridge
