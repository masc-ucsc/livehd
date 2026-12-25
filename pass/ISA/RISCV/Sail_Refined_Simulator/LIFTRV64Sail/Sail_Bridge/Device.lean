/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: HTIF, the device that ends a program

Route 1's RV32 `LIFTRV32Sail/Sail_Bridge/Device.lean` at RV64, for HTIF's window (a program ends with stores to
`tohost`; riscv-tests write its low and high words with two 4-byte stores). For a 4-byte access in HTIF's window
outside the CLINT (`HtifOK`):
- **reads** (`Rel.htif_load`, `Rel.mem_read_htif`): Sail's `mem_read` gives `RV64_Arch_Model.mmio_read`'s result (the low
  or high word of `tohost`, or the load access fault) and leaves the state alone;
- **writes** (`Rel.htif_store`, `Rel.mem_write_value_htif`): Sail's `mem_write_value` gives `RV64_Arch_Model.mmio_write`'s
  result, in a state related to `RV64_Arch_Model`'s machine after it: the low and high halves of `tohost`, and the command
  a complete write runs (device 0 with payload bit 0: `done` and `exit_code`; device 1, the console: `reset_htif`;
  any other: nothing). HTIF's five registers are the only ones written (`Rel.setHtif`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Mem
import LIFTRV64Sail.Sail_Bridge.Csr

set_option linter.unusedSimpArgs false

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

/-! ## Sail's monad and its early returns, by rewriting -/

/-- `ExceptT.run` of an `if` (Sail's early returns, `SailME`). -/
theorem dev_ite_run {ε : Type} {m : Type → Type} {α : Type} {c : Prop} {inst : Decidable c} (x y : ExceptT ε m α) :
    (@ite _ c inst x y).run = @ite _ c inst x.run y.run := by
  cases inst <;> rfl

/-- `csr_rw` with Sail's early returns (`SailME`). Extra lemmas go in the brackets. -/
syntax "dev_rw" " [" Lean.Parser.Tactic.simpArg,* "]" : tactic
macro_rules
  | `(tactic| dev_rw [$args,*]) => `(tactic| simp only [bindR_apply, bindR_ok, bindR_error, bindR_ite,
      csr_map_apply, csr_pure_apply, Sail.readReg, Sail.writeReg, writeReg_eq, Sail.SailME.run, PreSail.PreSailME.run,
      ExceptT.run_bind, ExceptT.run_pure, ExceptT.run_mk, ExceptT.run_throw, liftM, monadLift, MonadLift.monadLift,
      MonadLiftT.monadLift, ExceptT.lift, ↓csr_ite_apply, ↓dev_ite_run, get_config_print_platform, get_config_rvfi,
      Bool.false_eq_true, ite_false, ite_true, ↓reduceIte, $args,*])

/-- `RV64_Arch_Model`'s result of a memory access as Sail's (its exception through `excToSail`). -/
def resultToSail {α : Type} : RV64_Arch_Model.Result α RV64_Arch_Model.ExceptionType → Sail.Result α ExceptionType
  | .Ok v => .Ok v
  | .Err e => .Err (excToSail e)

theorem excOfSail_excToSail (e : RV64_Arch_Model.ExceptionType) : excOfSail (excToSail e) = e := by
  cases e <;> rfl

variable {a : RV64_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-! ## Reads -/

theorem addInt_four64 (b : BitVec 64) : Sail.BitVec.addInt b 4 = b + 4#64 := rfl

theorem readReg_apply64 (r : Register) (s : St) :
    (PreSail.readReg r : SailM (RegisterType r)) s =
      match s.regs.get? r with
      | some v => .ok v s
      | none => .error Sail.Error.Unreachable s := readReg_eq r s

/-- Sail's `htif_load` of a 4-byte data read is `RV64_Arch_Model`'s, for every address, once HTIF is enabled. -/
theorem Rel.htif_load (h : Rel a s) (p base : BitVec 64) (hb : a.htif.tohost_base = some base) :
    LeanRV64IMAC.Functions.htif_load (AccessType.Read Data) (.Physaddr p) 4 s =
      .ok (resultToSail (RV64_Arch_Model.htif_load a .Read p 4)) s := by
  have hbr := h.readReg .htif_tohost_base _ rfl
  simp only [expect, hb] at hbr
  dev_rw [LeanRV64IMAC.Functions.htif_load, hbr, h.readReg .htif_tohost _ rfl]
  simp only [addInt_four64]
  unfold RV64_Arch_Model.htif_load
  simp only [hb, Option.getD_some, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

/-- In HTIF's window, HTIF is enabled. -/
theorem htif_base_of {p : BitVec 64} {w : Nat} (hw : RV64_Arch_Model.within_htif_writable a p w = true) :
    ∃ base, a.htif.tohost_base = some base := by
  unfold RV64_Arch_Model.within_htif_writable at hw
  cases hb : a.htif.tohost_base with
  | none => rw [hb] at hw; simp at hw
  | some base => exact ⟨base, rfl⟩

/-- An access the bridge covers in HTIF's window: 4 bytes, outside the CLINT. -/
structure HtifOK (a : RV64_Arch_Model.Machine) (x : BitVec 64) (n : Nat) : Prop where
  w4 : n = 4
  clint : RV64_Arch_Model.within_clint x 4 = false
  htif : RV64_Arch_Model.within_htif_writable a x 4 = true

theorem HtifOK.mmio_r {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) : RV64_Arch_Model.within_mmio_readable a x 4 = true := by
  simp [RV64_Arch_Model.within_mmio_readable, RV64_Arch_Model.within_htif_readable, hh.htif]

theorem HtifOK.mmio_w {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) : RV64_Arch_Model.within_mmio_writable a x 4 = true := by
  simp [RV64_Arch_Model.within_mmio_writable, hh.htif]

/-- Sail's `mmio_read` of a 4-byte data read in HTIF's window is `RV64_Arch_Model`'s. -/
theorem Rel.mmio_read_htif (h : Rel a s) {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) :
    LeanRV64IMAC.Functions.mmio_read (AccessType.Read Data) (.Physaddr x) 4 s =
      .ok (resultToSail (RV64_Arch_Model.mmio_read a .Read x 4)) s := by
  have hr : RV64_Arch_Model.within_htif_readable a x 4 = true := hh.htif
  obtain ⟨base, hb⟩ := htif_base_of (a := a) hh.htif
  unfold RV64_Arch_Model.mmio_read
  simp only [hh.clint, hr, Bool.false_eq_true, ite_false, ite_true]
  dev_rw [LeanRV64IMAC.Functions.mmio_read, h.within_clint, hh.clint, h.within_htif_readable, hr,
    h.htif_load x base hb]

/-- **A 4-byte data read in HTIF's window**: Sail's `mem_read` gives `RV64_Arch_Model.mmio_read`'s result and leaves the
state alone. -/
theorem Rel.mem_read_htif (h : Rel a s) {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) :
    LeanRV64IMAC.Functions.mem_read (AccessType.Read Data) (.Physaddr x) 4 false false false s =
      .ok (resultToSail (RV64_Arch_Model.mmio_read a .Read x 4)) s := by
  dev_rw [LeanRV64IMAC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_readable, hh.mmio_r, h.mmio_read_htif hh, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]
  cases RV64_Arch_Model.mmio_read a .Read x 4 <;> rfl

/-! ## Writes -/

/-- `expect` after an HTIF update differs only at the five HTIF registers a store writes (`tohost_base` is kept). -/
theorem expect_setHtif (a : RV64_Arch_Model.Machine) (h' : RV64_Arch_Model.Htif) (hb : h'.tohost_base = a.htif.tohost_base)
    (r : Register) (h1 : r ≠ .htif_tohost) (h2 : r ≠ .htif_done) (h3 : r ≠ .htif_exit_code)
    (h4 : r ≠ .htif_cmd_write) (h5 : r ≠ .htif_payload_writes) : expect { a with htif := h' } r = expect a r := by
  cases r <;> first | rfl | contradiction | (simp only [expect, hb])

/-- **An HTIF update keeps `Rel`.** If `s'` differs from `s` only in the five HTIF registers a store writes, which
hold the new record `h'` (its `tohost_base` unchanged), and not in memory, then `s'` holds `RV64_Arch_Model`'s machine
with HTIF `h'`. -/
theorem Rel.setHtif (h : Rel a s) (h' : RV64_Arch_Model.Htif) (s' : St) (hb : h'.tohost_base = a.htif.tohost_base)
    (hm : s'.mem = s.mem)
    (hfr : ∀ r, r ≠ .htif_tohost → r ≠ .htif_done → r ≠ .htif_exit_code → r ≠ .htif_cmd_write →
      r ≠ .htif_payload_writes → s'.regs.get? r = s.regs.get? r)
    (h1 : s'.regs.get? .htif_tohost = some h'.tohost) (h2 : s'.regs.get? .htif_done = some h'.done)
    (h3 : s'.regs.get? .htif_exit_code = some h'.exit_code) (h4 : s'.regs.get? .htif_cmd_write = some h'.cmd_write)
    (h5 : s'.regs.get? .htif_payload_writes = some h'.payload_writes) :
    Rel { a with htif := h' } s' := by
  have hx : ∀ r : Register, xidx r ≠ 0 → s'.regs.get? r = s.regs.get? r := fun r hr =>
    hfr r (by rintro rfl; exact hr rfl) (by rintro rfl; exact hr rfl) (by rintro rfl; exact hr rfl)
      (by rintro rfl; exact hr rfl) (by rintro rfl; exact hr rfl)
  refine ⟨fun i hi => ?_, fun r v hv => ?_, fun k hk => ?_, h.inv.congr rfl rfl rfl rfl rfl rfl h.inv.pc0⟩
  · have := h.x i hi
    simp only [xget] at this ⊢
    rw [hx _ (by rw [xidx_xregN i.val i.isLt]; exact hi)]
    exact this
  · by_cases e1 : r = .htif_tohost
    · subst e1; simp only [expect, Option.some.injEq] at hv; rw [h1, hv]
    by_cases e2 : r = .htif_done
    · subst e2; simp only [expect, Option.some.injEq] at hv; rw [h2, hv]
    by_cases e3 : r = .htif_exit_code
    · subst e3; simp only [expect, Option.some.injEq] at hv; rw [h3, hv]
    by_cases e4 : r = .htif_cmd_write
    · subst e4; simp only [expect, Option.some.injEq] at hv; rw [h4, hv]
    by_cases e5 : r = .htif_payload_writes
    · subst e5; simp only [expect, Option.some.injEq] at hv; rw [h5, hv]
    rw [hfr r e1 e2 e3 e4 e5]
    exact h.o r v (by rw [← hv, expect_setHtif a h' hb r e1 e2 e3 e4 e5])
  · rw [hm]; exact h.mem k hk

theorem beq_four_eight : ((4 : Nat) == 8) = false := rfl
theorem beq_four_four : ((4 : Nat) == 4) = true := by decide
theorem addInt_one4 (b : BitVec 4) : Sail.BitVec.addInt b 1 = b + 1#4 := by
  simp only [Sail.BitVec.addInt]; rfl
theorem toNatInt_gt0 {n : Nat} (x : BitVec n) : (decide (Sail.BitVec.toNatInt x > 0)) = decide (x.toNat > 0) := by
  simp only [Sail.BitVec.toNatInt, Int.ofNat_eq_natCast, gt_iff_lt, decide_eq_decide]; omega
theorem toNatInt_gt2 {n : Nat} (x : BitVec n) : (decide (Sail.BitVec.toNatInt x > 2)) = decide (x.toNat > 2) := by
  simp only [Sail.BitVec.toNatInt, Int.ofNat_eq_natCast, gt_iff_lt, decide_eq_decide]; omega
theorem one_beq_one : ((1#1 : BitVec 1) == 1#1) = true := by decide
theorem one_ne_zero8 : ((1#8 : BitVec 8) = 0#8) = False := by decide

/-- Sail's `htif_store` of 4 bytes is `RV64_Arch_Model`'s, for every address, once HTIF is enabled: the result, and a state
related to `RV64_Arch_Model`'s machine. -/
theorem Rel.htif_store (h : Rel a s) (p base : BitVec 64) (hb : a.htif.tohost_base = some base) (d : BitVec (8 * 4)) :
    ∃ s', LeanRV64IMAC.Functions.htif_store (.Physaddr p) 4 d s = .ok (resultToSail (RV64_Arch_Model.htif_store a p 4 d).1) s' ∧
      Rel (RV64_Arch_Model.htif_store a p 4 d).2 s' := by
  have g0 := h.o .htif_tohost_base _ rfl
  have g1 := h.o .htif_tohost _ rfl
  have g2 := h.o .htif_done _ rfl
  have g3 := h.o .htif_exit_code _ rfl
  have g4 := h.o .htif_cmd_write _ rfl
  have g5 := h.o .htif_payload_writes _ rfl
  simp only [expect, hb] at g0 g1 g2 g3 g4 g5
  dev_rw [LeanRV64IMAC.Functions.htif_store, readReg_apply64, g0, g1, g2, g3, g4, g5, setReg_get_same,
    setReg_get_ne, ne_eq, reduceCtorEq, not_false_eq_true, LeanRV64IMAC.Functions.reset_htif, plat_term_write,
    Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe]
  repeat' (split <;> try dev_rw [readReg_apply64, g0, g1, g2, g3, g4, g5, setReg_get_same,
    setReg_get_ne, ne_eq, reduceCtorEq, not_false_eq_true, LeanRV64IMAC.Functions.reset_htif, plat_term_write,
    Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe])
  all_goals (simp only [beq_four_eight, beq_four_four, Bool.false_and, Bool.true_and, Bool.false_eq_true,
    addInt_four64, addInt_one4, one_beq_one, _get_htif_cmd_device, _get_htif_cmd_payload, _get_htif_cmd_cmd,
    Mk_htif_cmd, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb, Sail.BitVec.access, Sail.shiftr,
    updateSubrange_eq, Nat.reduceSub, Nat.reduceAdd, beq_iff_eq, toNatInt_gt0, toNatInt_gt2] at *)
  all_goals subst_vars
  all_goals (simp only [RV64_Arch_Model.htif_store, hb, Option.getD_some, beq_four_eight, beq_four_four, Bool.false_and,
    Bool.true_and, Bool.false_eq_true, beq_iff_eq, resultToSail, ↓reduceIte, RV64_Arch_Model.access, RV64_Arch_Model.reset_htif,
    one_ne_zero8, BitVec.reduceEq, *])
  all_goals (repeat' (split <;> first | contradiction | (simp only [↓reduceIte, *] at *) | skip))
  all_goals first
    | exact ⟨s, rfl, h⟩
    | (refine ⟨_, rfl, Rel.setHtif h _ _ (by simp only [hb]) rfl ?_ ?_ ?_ ?_ ?_ ?_⟩
       · intro r e1 e2 e3 e4 e5
         simp only [setReg_get_ne, e1.symm, e2.symm, e3.symm, e4.symm, e5.symm, ne_eq, not_false_eq_true]
       all_goals (simp only [setReg_get_same, setReg_get_ne, ne_eq, reduceCtorEq, not_false_eq_true, g1, g2, g3,
         g4, g5] <;> rfl))

/-- Sail's `mmio_write` of 4 bytes in HTIF's window is `RV64_Arch_Model`'s. -/
theorem Rel.mmio_write_htif (h : Rel a s) {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) (d : BitVec (8 * 4)) :
    ∃ s', LeanRV64IMAC.Functions.mmio_write (.Physaddr x) 4 d s = .ok (resultToSail (RV64_Arch_Model.mmio_write a x 4 d).1) s' ∧
      Rel (RV64_Arch_Model.mmio_write a x 4 d).2 s' := by
  obtain ⟨base, hb⟩ := htif_base_of (a := a) hh.htif
  obtain ⟨s', e, hr⟩ := h.htif_store x base hb d
  unfold RV64_Arch_Model.mmio_write
  simp only [hh.clint, hh.htif, Bool.false_eq_true, ite_false, ite_true]
  refine ⟨s', ?_, hr⟩
  dev_rw [LeanRV64IMAC.Functions.mmio_write, h.within_clint, hh.clint, h.within_htif_writable, hh.htif, e]

/-- **A 4-byte data write in HTIF's window**: Sail's `mem_write_value` gives `RV64_Arch_Model.mmio_write`'s result and a
state related to `RV64_Arch_Model.mmio_write`'s machine (no memory byte changes). -/
theorem Rel.mem_write_value_htif (h : Rel a s) {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) (d : BitVec (8 * 4)) :
    ∃ s', LeanRV64IMAC.Functions.mem_write_value (.Physaddr x) 4 d false false false s =
        .ok (resultToSail (RV64_Arch_Model.mmio_write a x 4 d).1) s' ∧
      Rel (RV64_Arch_Model.mmio_write a x 4 d).2 s' := by
  obtain ⟨s', e, hr⟩ := h.mmio_write_htif hh d
  refine ⟨s', ?_, hr⟩
  dev_rw [LeanRV64IMAC.Functions.mem_write_value, mem_write_value_meta, h.readReg .mstatus _ rfl,
    h.readReg .cur_privilege _ rfl, h.effectivePrivilege, mem_write_value_priv_meta, checked_mem_write,
    phys_access_check, LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_writable, hh.mmio_w, e, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]

/-- `RV64_Arch_Model`'s read of a 4-byte access in HTIF's window: the device's. -/
theorem arch_mem_read_htif {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) :
    RV64_Arch_Model.mem_read a .Read x 4 = RV64_Arch_Model.mmio_read a .Read x 4 := by
  simp only [RV64_Arch_Model.mem_read, RV64_Arch_Model.checked_mem_read, hh.mmio_r, ite_true]

/-- `RV64_Arch_Model`'s write of a 4-byte access in HTIF's window: the device's. -/
theorem arch_mem_write_htif {x : BitVec 64} {n : Nat} (hh : HtifOK a x n) (d : BitVec (8 * 4)) :
    RV64_Arch_Model.mem_write_value a x 4 d = RV64_Arch_Model.mmio_write a x 4 d := by
  simp only [RV64_Arch_Model.mem_write_value, RV64_Arch_Model.checked_mem_write, hh.mmio_w, ite_true]

end LIFTRV64Sail.Sail_Bridge
