/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the CLINT, HTIF at every width, and the access fault

`Device.lean` shows HTIF's 4-byte accesses equal under `Rel`. Here every data access of 1, 2, 4 or 8 bytes outside RAM
that a program can make and the bridge can follow (`DevOK`):
- **the CLINT** (`msip`, `mtimecmp`, `mtime`): Sail's `clint_load` is `RV64_Arch_Model`'s at each width
  (`Rel.clint_load1` ... `Rel.clint_load8`), and so is `clint_store`, with a state related to `RV64_Arch_Model`'s machine
  after it (`Rel.clint_store1` ... `Rel.clint_store8`: the register written, then `clint_dispatch`'s `mip.MTI`,
  `Rel.dispatch_mip`, `Rel.dispatch_mtimecmp`, `Rel.dispatch_mtime`);
- **HTIF at the other widths**: `Rel.htif_load1`, `Rel.htif_load2`, `Rel.htif_load8` and `Rel.htif_store1`,
  `Rel.htif_store2`, `Rel.htif_store8` (an 8-byte write of `tohost` is a whole command, as the `-v-` riscv-tests'
  kernel writes it);
- the windows together: `Rel.mmio_read_w` and `Rel.mmio_write_w` (Sail's `mmio_read` and `mmio_write` at every address,
  for every width `Width`);
- **the access fault**: a read or write outside RAM, ROM and the windows faults in both, the state kept
  (`Rel.mem_read_fault`, `Rel.mem_write_fault`), and so does a fetch (`Rel.mem_fetch_fault`);
- **`DevOK`** (an access in a window, or outside every memory and window) and its physical accesses under `Rel`:
  `Rel.mem_read_dev` (Sail's `mem_read` gives `RV64_Arch_Model.mem_read`'s result, the state kept) and
  `Rel.mem_write_value_dev` (Sail's `mem_write_value` gives `RV64_Arch_Model.mem_write_value`'s result, in a related
  state); with `Arch_Facts/Mmio.lean` (a read faults only with the load access fault, a write gives `Ok true` or the
  store/AMO access fault), what Sail's reading asks of a physical access (`MemNT`, `WrNT`, `Exec.lean`).
The simulation (`Sim.lean`) covers `DevOK` beside RAM (`memOK64`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Device
import LIFTRV64Sail.Sail_Bridge.Clock
import LIFTRV64Sail.Arch_Facts.Mmio
import LIFTRV64Sail.Arch_Facts.Xlat

set_option linter.unusedSimpArgs false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

variable {a : RV64_Arch_Model.Machine} {s : St}

/-- The CLINT's register offsets, in Sail's spelling and in `RV64_Arch_Model`'s. -/
theorem clint_consts : LeanRV64IMAC.Functions.MSIP_BASE = RV64_Arch_Model.MSIP_BASE ∧
    LeanRV64IMAC.Functions.MTIMECMP_BASE = RV64_Arch_Model.MTIMECMP_BASE ∧
    LeanRV64IMAC.Functions.MTIMECMP_BASE_HI = RV64_Arch_Model.MTIMECMP_BASE_HI ∧
    LeanRV64IMAC.Functions.MTIME_BASE = RV64_Arch_Model.MTIME_BASE ∧
    LeanRV64IMAC.Functions.MTIME_BASE_HI = RV64_Arch_Model.MTIME_BASE_HI := by
  refine ⟨?_, ?_, ?_, ?_, ?_⟩ <;> decide

theorem Rel.setMtimecmp (h : Rel a s) (v : BitVec 64) :
    Rel (a.setCsr { a.csr with mtimecmp := v }) (s.setReg .mtimecmp v) :=
  h.setReg .mtimecmp v rfl (by expect_ne) rfl rfl (h.inv.congr rfl rfl rfl rfl rfl rfl h.inv.pc0)

theorem Rel.dispatch_mip (h : Rel a s) (v : BitVec 64) :
    LeanRV64IMAC.Functions.clint_dispatch () (s.setReg .mip v) =
      .ok () ((s.setReg .mip v).setReg .mip (clintMip (a.setCsr { a.csr with mip := v }))) :=
  (h.setMip v).clint_dispatch

theorem Rel.dispatch_mtimecmp (h : Rel a s) (v : BitVec 64) :
    LeanRV64IMAC.Functions.clint_dispatch () (s.setReg .mtimecmp v) =
      .ok () ((s.setReg .mtimecmp v).setReg .mip (clintMip (a.setCsr { a.csr with mtimecmp := v }))) :=
  (h.setMtimecmp v).clint_dispatch

theorem Rel.dispatch_mtime (h : Rel a s) (v : BitVec 64) :
    LeanRV64IMAC.Functions.clint_dispatch () (s.setReg .mtime v) =
      .ok () ((s.setReg .mtime v).setReg .mip (clintMip (a.setCsr { a.csr with mtime := v }))) :=
  (h.setMtime v).clint_dispatch

theorem getElem!_bv {w : Nat} (d : BitVec w) (i : Nat) : d[i]! = d.getLsbD i := by
  by_cases hi : i < w
  · simp [getElem!_pos d i hi, BitVec.getLsbD_eq_getElem hi]
  · rw [getElem!_neg d i hi, BitVec.getLsbD_of_ge d i (by omega)]; rfl

theorem join1_access {w : Nat} (d : BitVec w) (i : Nat) :
    Sail.BitVec.join1 [Sail.BitVec.access d i] = RV64_Arch_Model.access d i := by
  simp only [Sail.BitVec.join1, Sail.BitVec.access, RV64_Arch_Model.access]
  rw [getElem!_bv]
  generalize d.getLsbD i = b
  cases b <;> first | rfl | (apply BitVec.eq_of_toNat_eq; rfl) | simp [BitVec.ofBoolListBE]

theorem beq_eight_eight : ((8 : Nat) == 8) = true := rfl
theorem beq_eight_four : ((8 : Nat) == 4) = false := rfl

theorem Rel.clint_base (h : Rel a s) :
    (PreSail.readReg Register.plat_clint_base : SailM (BitVec 64)) s =
      .ok (BitVec.ofNat 64 RV64_Arch_Model.plat_clint_base) s := h.readReg .plat_clint_base _ rfl

theorem Rel.clint_store8 (h : Rel a s) (p : BitVec 64) (d : BitVec (8 * 8)) :
    ∃ s', LeanRV64IMAC.Functions.clint_store (.Physaddr p) 8 d s =
        .ok (resultToSail (RV64_Arch_Model.clint_store a p 8 d).1) s' ∧
      Rel (RV64_Arch_Model.clint_store a p 8 d).2 s' := by
  obtain ⟨c1, c2, c3, c4, c5⟩ := clint_consts
  have b88 : ((8 : Nat) == 8) = true := rfl
  have b84 : ((8 : Nat) == 4) = false := rfl
  unfold RV64_Arch_Model.clint_store
  simp only [b88, b84, Bool.or_false, Bool.and_true, Bool.and_false, Bool.false_eq_true, ite_false]
  by_cases e1 : (p - BitVec.ofNat 64 RV64_Arch_Model.plat_clint_base == RV64_Arch_Model.MSIP_BASE) = true
  · simp only [e1, ite_true]
    refine ⟨_, ?_, (h.setMip _).clint_dispatch_rel⟩
    dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, c1, e1, b88, b84, Bool.true_or, Bool.and_true,
      h.readReg .mip _ rfl, h.dispatch_mip, updateSubrange_eq, join1_access]
    rfl
  · simp only [Bool.not_eq_true] at e1
    simp only [e1, Bool.false_eq_true, ite_false]
    by_cases e2 : (p - BitVec.ofNat 64 RV64_Arch_Model.plat_clint_base == RV64_Arch_Model.MTIMECMP_BASE) = true
    · simp only [e2, ite_true]
      refine ⟨_, ?_, (h.setMtimecmp _).clint_dispatch_rel⟩
      dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, c1, c2, e1, e2, b88, b84, Bool.true_or,
        Bool.and_true, Bool.false_and, h.dispatch_mtimecmp, zero_extend, Sail.BitVec.zeroExtend]
      rfl
    · simp only [Bool.not_eq_true] at e2
      simp only [e2, Bool.false_eq_true, ite_false]
      by_cases e3 : (p - BitVec.ofNat 64 RV64_Arch_Model.plat_clint_base == RV64_Arch_Model.MTIME_BASE) = true
      · simp only [e3, ite_true]
        refine ⟨_, ?_, (h.setMtime _).clint_dispatch_rel⟩
        dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, c1, c2, c3, c4, e1, e2, e3, b88, b84,
          Bool.true_or, Bool.and_true, Bool.false_and, Bool.and_false, h.dispatch_mtime]
        rfl
      · simp only [Bool.not_eq_true] at e3
        simp only [e3, Bool.false_eq_true, ite_false]
        refine ⟨s, ?_, h⟩
        dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, c1, c2, c3, c4, c5, e1, e2, e3, b88, b84,
          Bool.true_or, Bool.and_true, Bool.false_and, Bool.and_false]
        rfl


theorem Rel.clint_store4 (h : Rel a s) (p : BitVec 64) (d : BitVec (8 * 4)) :
    ∃ s', LeanRV64IMAC.Functions.clint_store (.Physaddr p) 4 d s =
        .ok (resultToSail (RV64_Arch_Model.clint_store a p 4 d).1) s' ∧
      Rel (RV64_Arch_Model.clint_store a p 4 d).2 s' := by
  obtain ⟨c1, c2, c3, c4, c5⟩ := clint_consts
  have b48 : ((4 : Nat) == 8) = false := rfl
  have b44 : ((4 : Nat) == 4) = true := rfl
  unfold RV64_Arch_Model.clint_store
  simp only [b48, b44, Bool.or_true, Bool.false_or, Bool.and_true, Bool.and_false, Bool.false_eq_true, ite_false]
  generalize hA : p - BitVec.ofNat 64 RV64_Arch_Model.plat_clint_base = A
  by_cases e1 : (A == RV64_Arch_Model.MSIP_BASE) = true
  · simp only [e1, ite_true]
    refine ⟨_, ?_, (h.setMip _).clint_dispatch_rel⟩
    dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, hA, c1, e1, b48, b44, Bool.or_true, Bool.and_true,
      h.readReg .mip _ rfl, h.dispatch_mip, updateSubrange_eq, join1_access]
    rfl
  · simp only [Bool.not_eq_true] at e1
    simp only [e1, Bool.false_eq_true, ite_false]
    by_cases e2 : (A == RV64_Arch_Model.MTIMECMP_BASE) = true
    · simp only [e2, ite_true]
      refine ⟨_, ?_, (h.setMtimecmp _).clint_dispatch_rel⟩
      dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, hA, c1, c2, e1, e2, b48, b44, Bool.or_true,
        Bool.and_true, Bool.and_false, Bool.false_and, h.readReg .mtimecmp _ rfl, h.dispatch_mtimecmp, updateSubrange_eq,
        zero_extend, Sail.BitVec.zeroExtend]
      rfl
    · simp only [Bool.not_eq_true] at e2
      simp only [e2, Bool.false_eq_true, ite_false]
      by_cases e3 : (A == RV64_Arch_Model.MTIMECMP_BASE_HI) = true
      · simp only [e3, ite_true]
        refine ⟨_, ?_, (h.setMtimecmp _).clint_dispatch_rel⟩
        dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, hA, c1, c2, c3, e1, e2, e3, b48, b44, Bool.or_true,
          Bool.and_true, Bool.and_false, Bool.false_and, h.readReg .mtimecmp _ rfl, h.dispatch_mtimecmp,
          updateSubrange_eq, zero_extend, Sail.BitVec.zeroExtend]
        rfl
      · simp only [Bool.not_eq_true] at e3
        simp only [e3, Bool.false_eq_true, ite_false]
        by_cases e4 : (A == RV64_Arch_Model.MTIME_BASE) = true
        · simp only [e4, ite_true]
          refine ⟨_, ?_, (h.setMtime _).clint_dispatch_rel⟩
          dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, hA, c1, c2, c3, c4, e1, e2, e3, e4, b48, b44,
            Bool.or_true, Bool.and_true, Bool.and_false, Bool.false_and, h.readReg .mtime _ rfl, h.dispatch_mtime,
            updateSubrange_eq]
          rfl
        · simp only [Bool.not_eq_true] at e4
          simp only [e4, Bool.false_eq_true, ite_false]
          by_cases e5 : (A == RV64_Arch_Model.MTIME_BASE_HI) = true
          · simp only [e5, ite_true]
            refine ⟨_, ?_, (h.setMtime _).clint_dispatch_rel⟩
            dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, hA, c1, c2, c3, c4, c5, e1, e2, e3, e4, e5, b48,
              b44, Bool.or_true, Bool.and_true, Bool.and_false, Bool.false_and, h.readReg .mtime _ rfl,
              h.dispatch_mtime, updateSubrange_eq]
            rfl
          · simp only [Bool.not_eq_true] at e5
            simp only [e5, Bool.false_eq_true, ite_false]
            refine ⟨s, ?_, h⟩
            dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, hA, c1, c2, c3, c4, c5, e1, e2, e3, e4, e5, b48,
              b44, Bool.or_true, Bool.and_true, Bool.and_false, Bool.false_and]
            rfl

theorem Rel.clint_store1 (h : Rel a s) (p : BitVec 64) (d : BitVec (8 * 1)) :
    ∃ s', LeanRV64IMAC.Functions.clint_store (.Physaddr p) 1 d s =
        .ok (resultToSail (RV64_Arch_Model.clint_store a p 1 d).1) s' ∧
      Rel (RV64_Arch_Model.clint_store a p 1 d).2 s' := by
  have b18 : ((1 : Nat) == 8) = false := rfl
  have b14 : ((1 : Nat) == 4) = false := rfl
  unfold RV64_Arch_Model.clint_store
  simp only [b18, b14, Bool.or_false, Bool.and_false, Bool.false_eq_true, ite_false]
  refine ⟨s, ?_, h⟩
  dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, b18, b14, Bool.or_false, Bool.and_false]
  rfl

theorem Rel.htif_store8 (h : Rel a s) (p base : BitVec 64) (hb : a.htif.tohost_base = some base) (d : BitVec (8 * 8)) :
    ∃ s', LeanRV64IMAC.Functions.htif_store (.Physaddr p) 8 d s = .ok (resultToSail (RV64_Arch_Model.htif_store a p 8 d).1) s' ∧
      Rel (RV64_Arch_Model.htif_store a p 8 d).2 s' := by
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
  all_goals (simp only [beq_eight_eight, beq_eight_four, beq_four_eight, beq_four_four, Bool.false_and, Bool.true_and, Bool.false_eq_true,
    addInt_four64, addInt_one4, one_beq_one, _get_htif_cmd_device, _get_htif_cmd_payload, _get_htif_cmd_cmd,
    Mk_htif_cmd, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb, Sail.BitVec.access, Sail.shiftr,
    updateSubrange_eq, Nat.reduceSub, Nat.reduceAdd, beq_iff_eq, toNatInt_gt0, toNatInt_gt2] at *)
  all_goals subst_vars
  all_goals (simp only [RV64_Arch_Model.htif_store, hb, Option.getD_some, beq_eight_eight, beq_eight_four, Bool.false_and,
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

theorem beq_1_8 : ((1 : Nat) == 8) = false := rfl
theorem beq_1_4 : ((1 : Nat) == 4) = false := rfl
theorem beq_2_8 : ((2 : Nat) == 8) = false := rfl
theorem beq_2_4 : ((2 : Nat) == 4) = false := rfl

theorem Rel.clint_load2 (h : Rel a s) (p : BitVec 64) :
    LeanRV64IMAC.Functions.clint_load (AccessType.Read Data) (.Physaddr p) 2 s =
      .ok (resultToSail (RV64_Arch_Model.clint_load a .Read p 2)) s := by
  obtain ⟨c1, c2, c3, c4, c5⟩ := clint_consts
  dev_rw [LeanRV64IMAC.Functions.clint_load, h.readReg .plat_clint_base _ rfl, h.readReg .mip _ rfl,
    h.readReg .mtimecmp _ rfl, h.readReg .mtime _ rfl, c1, c2, c3, c4, c5]
  unfold RV64_Arch_Model.clint_load
  simp only [zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

theorem Rel.clint_store2 (h : Rel a s) (p : BitVec 64) (d : BitVec (8 * 2)) :
    ∃ s', LeanRV64IMAC.Functions.clint_store (.Physaddr p) 2 d s =
        .ok (resultToSail (RV64_Arch_Model.clint_store a p 2 d).1) s' ∧
      Rel (RV64_Arch_Model.clint_store a p 2 d).2 s' := by
  have b18 : ((2 : Nat) == 8) = false := rfl
  have b14 : ((2 : Nat) == 4) = false := rfl
  unfold RV64_Arch_Model.clint_store
  simp only [b18, b14, Bool.or_false, Bool.and_false, Bool.false_eq_true, ite_false]
  refine ⟨s, ?_, h⟩
  dev_rw [LeanRV64IMAC.Functions.clint_store, h.clint_base, b18, b14, Bool.or_false, Bool.and_false]
  rfl

theorem Rel.htif_load1 (h : Rel a s) (p base : BitVec 64) (hb : a.htif.tohost_base = some base) :
    LeanRV64IMAC.Functions.htif_load (AccessType.Read Data) (.Physaddr p) 1 s =
      .ok (resultToSail (RV64_Arch_Model.htif_load a .Read p 1)) s := by
  have hbr := h.readReg .htif_tohost_base _ rfl
  simp only [expect, hb] at hbr
  dev_rw [LeanRV64IMAC.Functions.htif_load, hbr, h.readReg .htif_tohost _ rfl]
  simp only [addInt_four64]
  unfold RV64_Arch_Model.htif_load
  simp only [hb, Option.getD_some, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

theorem Rel.htif_load2 (h : Rel a s) (p base : BitVec 64) (hb : a.htif.tohost_base = some base) :
    LeanRV64IMAC.Functions.htif_load (AccessType.Read Data) (.Physaddr p) 2 s =
      .ok (resultToSail (RV64_Arch_Model.htif_load a .Read p 2)) s := by
  have hbr := h.readReg .htif_tohost_base _ rfl
  simp only [expect, hb] at hbr
  dev_rw [LeanRV64IMAC.Functions.htif_load, hbr, h.readReg .htif_tohost _ rfl]
  simp only [addInt_four64]
  unfold RV64_Arch_Model.htif_load
  simp only [hb, Option.getD_some, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

theorem Rel.htif_store1 (h : Rel a s) (p base : BitVec 64) (hb : a.htif.tohost_base = some base) (d : BitVec (8 * 1)) :
    ∃ s', LeanRV64IMAC.Functions.htif_store (.Physaddr p) 1 d s = .ok (resultToSail (RV64_Arch_Model.htif_store a p 1 d).1) s' ∧
      Rel (RV64_Arch_Model.htif_store a p 1 d).2 s' := by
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
  all_goals (simp only [beq_1_8, beq_1_4, beq_four_eight, beq_four_four, Bool.false_and, Bool.true_and, Bool.false_eq_true,
    addInt_four64, addInt_one4, one_beq_one, _get_htif_cmd_device, _get_htif_cmd_payload, _get_htif_cmd_cmd,
    Mk_htif_cmd, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb, Sail.BitVec.access, Sail.shiftr,
    updateSubrange_eq, Nat.reduceSub, Nat.reduceAdd, beq_iff_eq, toNatInt_gt0, toNatInt_gt2] at *)
  all_goals subst_vars
  all_goals (simp only [RV64_Arch_Model.htif_store, hb, Option.getD_some, beq_1_8, beq_1_4, Bool.false_and,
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

theorem Rel.htif_store2 (h : Rel a s) (p base : BitVec 64) (hb : a.htif.tohost_base = some base) (d : BitVec (8 * 2)) :
    ∃ s', LeanRV64IMAC.Functions.htif_store (.Physaddr p) 2 d s = .ok (resultToSail (RV64_Arch_Model.htif_store a p 2 d).1) s' ∧
      Rel (RV64_Arch_Model.htif_store a p 2 d).2 s' := by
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
  all_goals (simp only [beq_2_8, beq_2_4, beq_four_eight, beq_four_four, Bool.false_and, Bool.true_and, Bool.false_eq_true,
    addInt_four64, addInt_one4, one_beq_one, _get_htif_cmd_device, _get_htif_cmd_payload, _get_htif_cmd_cmd,
    Mk_htif_cmd, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb, Sail.BitVec.access, Sail.shiftr,
    updateSubrange_eq, Nat.reduceSub, Nat.reduceAdd, beq_iff_eq, toNatInt_gt0, toNatInt_gt2] at *)
  all_goals subst_vars
  all_goals (simp only [RV64_Arch_Model.htif_store, hb, Option.getD_some, beq_2_8, beq_2_4, Bool.false_and,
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

theorem Rel.clint_load8 (h : Rel a s) (p : BitVec 64) :
    LeanRV64IMAC.Functions.clint_load (AccessType.Read Data) (.Physaddr p) 8 s =
      .ok (resultToSail (RV64_Arch_Model.clint_load a .Read p 8)) s := by
  obtain ⟨c1, c2, c3, c4, c5⟩ := clint_consts
  dev_rw [LeanRV64IMAC.Functions.clint_load, h.readReg .plat_clint_base _ rfl, h.readReg .mip _ rfl,
    h.readReg .mtimecmp _ rfl, h.readReg .mtime _ rfl, c1, c2, c3, c4, c5]
  unfold RV64_Arch_Model.clint_load
  simp only [zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

theorem Rel.clint_load4 (h : Rel a s) (p : BitVec 64) :
    LeanRV64IMAC.Functions.clint_load (AccessType.Read Data) (.Physaddr p) 4 s =
      .ok (resultToSail (RV64_Arch_Model.clint_load a .Read p 4)) s := by
  obtain ⟨c1, c2, c3, c4, c5⟩ := clint_consts
  dev_rw [LeanRV64IMAC.Functions.clint_load, h.readReg .plat_clint_base _ rfl, h.readReg .mip _ rfl,
    h.readReg .mtimecmp _ rfl, h.readReg .mtime _ rfl, c1, c2, c3, c4, c5]
  unfold RV64_Arch_Model.clint_load
  simp only [zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

theorem Rel.clint_load1 (h : Rel a s) (p : BitVec 64) :
    LeanRV64IMAC.Functions.clint_load (AccessType.Read Data) (.Physaddr p) 1 s =
      .ok (resultToSail (RV64_Arch_Model.clint_load a .Read p 1)) s := by
  obtain ⟨c1, c2, c3, c4, c5⟩ := clint_consts
  dev_rw [LeanRV64IMAC.Functions.clint_load, h.readReg .plat_clint_base _ rfl, h.readReg .mip _ rfl,
    h.readReg .mtimecmp _ rfl, h.readReg .mtime _ rfl, c1, c2, c3, c4, c5]
  unfold RV64_Arch_Model.clint_load
  simp only [zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

theorem Rel.htif_load8 (h : Rel a s) (p base : BitVec 64) (hb : a.htif.tohost_base = some base) :
    LeanRV64IMAC.Functions.htif_load (AccessType.Read Data) (.Physaddr p) 8 s =
      .ok (resultToSail (RV64_Arch_Model.htif_load a .Read p 8)) s := by
  have hbr := h.readReg .htif_tohost_base _ rfl
  simp only [expect, hb] at hbr
  dev_rw [LeanRV64IMAC.Functions.htif_load, hbr, h.readReg .htif_tohost _ rfl]
  simp only [addInt_four64]
  unfold RV64_Arch_Model.htif_load
  simp only [hb, Option.getD_some, zero_extend, Sail.BitVec.zeroExtend, Sail.BitVec.extractLsb]
  repeat' (first | rfl | (split <;> rename_i hc <;> try simp only [hc, ↓reduceIte, resultToSail]))

/-- A read outside RAM, ROM and the MMIO windows: Sail's `mem_read` faults with the access fault, the state kept. -/
theorem Rel.mem_read_fault (h : Rel a s) (p : BitVec 64) (w : Nat)
    (hm : RV64_Arch_Model.within_mmio_readable a p w = false) (hp : RV64_Arch_Model.within_phys_mem p w = false) :
    LeanRV64IMAC.Functions.mem_read (AccessType.Read Data) (.Physaddr p) w false false false s =
      .ok (.Err (.E_Load_Access_Fault ())) s := by
  have hw := h.within_phys_mem p w
  rw [hp] at hw
  dev_rw [LeanRV64IMAC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_readable, hm, hw, MemoryOpResult_drop_meta,
    mem_exception_callback, Bool.false_or, Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]

theorem Rel.mem_fetch_fault (h : Rel a s) (p : BitVec 64) (w : Nat)
    (hm : RV64_Arch_Model.within_mmio_readable a p w = false) (hp : RV64_Arch_Model.within_phys_mem p w = false) :
    LeanRV64IMAC.Functions.mem_read (AccessType.InstructionFetch ()) (.Physaddr p) w false false false s =
      .ok (.Err (.E_Fetch_Access_Fault ())) s := by
  have hw := h.within_phys_mem p w
  rw [hp] at hw
  dev_rw [LeanRV64IMAC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
    h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_readable, hm, hw, MemoryOpResult_drop_meta,
    mem_exception_callback, Bool.false_or, Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]

theorem Rel.mem_write_fault (h : Rel a s) (p : BitVec 64) (w : Nat) (d : BitVec (8 * w))
    (hm : RV64_Arch_Model.within_mmio_writable a p w = false) (hp : RV64_Arch_Model.within_phys_mem p w = false) :
    LeanRV64IMAC.Functions.mem_write_value (.Physaddr p) w d false false false s =
      .ok (.Err (.E_SAMO_Access_Fault ())) s := by
  have hw := h.within_phys_mem p w
  rw [hp] at hw
  dev_rw [LeanRV64IMAC.Functions.mem_write_value, mem_write_value_meta, h.readReg .mstatus _ rfl,
    h.readReg .cur_privilege _ rfl, h.effectivePrivilege, mem_write_value_priv_meta, checked_mem_write,
    phys_access_check, LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_writable, hm, hw, Bool.false_or,
    Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true, mem_exception_callback]


/-- The widths of a data access: 1, 2, 4 or 8 bytes. -/
def Width (n : Nat) : Prop := n = 1 ∨ n = 2 ∨ n = 4 ∨ n = 8

theorem Rel.clint_load_w (h : Rel a s) {n : Nat} (hn : Width n) (p : BitVec 64) :
    LeanRV64IMAC.Functions.clint_load (AccessType.Read Data) (.Physaddr p) n s =
      .ok (resultToSail (RV64_Arch_Model.clint_load a .Read p n)) s := by
  rcases hn with rfl | rfl | rfl | rfl
  · exact h.clint_load1 p
  · exact h.clint_load2 p
  · exact h.clint_load4 p
  · exact h.clint_load8 p

theorem Rel.htif_load_w (h : Rel a s) {n : Nat} (hn : Width n) (p base : BitVec 64)
    (hb : a.htif.tohost_base = some base) :
    LeanRV64IMAC.Functions.htif_load (AccessType.Read Data) (.Physaddr p) n s =
      .ok (resultToSail (RV64_Arch_Model.htif_load a .Read p n)) s := by
  rcases hn with rfl | rfl | rfl | rfl
  · exact h.htif_load1 p base hb
  · exact h.htif_load2 p base hb
  · exact h.htif_load p base hb
  · exact h.htif_load8 p base hb

theorem Rel.clint_store_w (h : Rel a s) {n : Nat} (hn : Width n) (p : BitVec 64) (d : BitVec (8 * n)) :
    ∃ s', LeanRV64IMAC.Functions.clint_store (.Physaddr p) n d s =
        .ok (resultToSail (RV64_Arch_Model.clint_store a p n d).1) s' ∧
      Rel (RV64_Arch_Model.clint_store a p n d).2 s' := by
  rcases hn with rfl | rfl | rfl | rfl
  · exact h.clint_store1 p d
  · exact h.clint_store2 p d
  · exact h.clint_store4 p d
  · exact h.clint_store8 p d

theorem Rel.htif_store_w (h : Rel a s) {n : Nat} (hn : Width n) (p base : BitVec 64)
    (hb : a.htif.tohost_base = some base) (d : BitVec (8 * n)) :
    ∃ s', LeanRV64IMAC.Functions.htif_store (.Physaddr p) n d s =
        .ok (resultToSail (RV64_Arch_Model.htif_store a p n d).1) s' ∧
      Rel (RV64_Arch_Model.htif_store a p n d).2 s' := by
  rcases hn with rfl | rfl | rfl | rfl
  · exact h.htif_store1 p base hb d
  · exact h.htif_store2 p base hb d
  · exact h.htif_store p base hb d
  · exact h.htif_store8 p base hb d

/-- **Sail's `mmio_read` of a data read of 1, 2, 4 or 8 bytes is `RV64_Arch_Model`'s**, at every address. -/
theorem Rel.mmio_read_w (h : Rel a s) {n : Nat} (hn : Width n) (x : BitVec 64) :
    LeanRV64IMAC.Functions.mmio_read (AccessType.Read Data) (.Physaddr x) n s =
      .ok (resultToSail (RV64_Arch_Model.mmio_read a .Read x n)) s := by
  unfold RV64_Arch_Model.mmio_read
  cases hc : RV64_Arch_Model.within_clint x n
  · cases hr : RV64_Arch_Model.within_htif_readable a x n
    · simp only [Bool.false_eq_true, ite_false]
      dev_rw [LeanRV64IMAC.Functions.mmio_read, h.within_clint, hc, h.within_htif_readable, hr]
      rfl
    · obtain ⟨base, hb⟩ := htif_base_of (a := a) (p := x) (w := n) hr
      simp only [Bool.false_eq_true, ite_false, ite_true]
      dev_rw [LeanRV64IMAC.Functions.mmio_read, h.within_clint, hc, h.within_htif_readable, hr,
        h.htif_load_w hn x base hb]
  · simp only [ite_true]
    dev_rw [LeanRV64IMAC.Functions.mmio_read, h.within_clint, hc, h.clint_load_w hn x]

/-- **Sail's `mmio_write` of 1, 2, 4 or 8 bytes is `RV64_Arch_Model`'s**, at every address: the result, and a state
related to `RV64_Arch_Model`'s machine after it. -/
theorem Rel.mmio_write_w (h : Rel a s) {n : Nat} (hn : Width n) (x : BitVec 64) (d : BitVec (8 * n)) :
    ∃ s', LeanRV64IMAC.Functions.mmio_write (.Physaddr x) n d s =
        .ok (resultToSail (RV64_Arch_Model.mmio_write a x n d).1) s' ∧
      Rel (RV64_Arch_Model.mmio_write a x n d).2 s' := by
  unfold RV64_Arch_Model.mmio_write
  cases hc : RV64_Arch_Model.within_clint x n
  · cases hw : RV64_Arch_Model.within_htif_writable a x n
    · simp only [Bool.false_eq_true, ite_false]
      refine ⟨s, ?_, h⟩
      dev_rw [LeanRV64IMAC.Functions.mmio_write, h.within_clint, hc, h.within_htif_writable, hw]
      rfl
    · obtain ⟨base, hb⟩ := htif_base_of (a := a) hw
      obtain ⟨s', e, hr⟩ := h.htif_store_w hn x base hb d
      simp only [Bool.false_eq_true, ite_false, ite_true]
      refine ⟨s', ?_, hr⟩
      dev_rw [LeanRV64IMAC.Functions.mmio_write, h.within_clint, hc, h.within_htif_writable, hw, e]
  · obtain ⟨s', e, hr⟩ := h.clint_store_w hn x d
    simp only [ite_true]
    refine ⟨s', ?_, hr⟩
    dev_rw [LeanRV64IMAC.Functions.mmio_write, h.within_clint, hc, e]

/-- **A data access the bridge covers outside RAM**: 1, 2, 4 or 8 bytes, in an MMIO window (the CLINT, or HTIF's
window), where Sail's device code and `RV64_Arch_Model`'s are the same (`Rel.mmio_read_w`, `Rel.mmio_write_w`), or
outside RAM, ROM and both windows, where both take the access fault (`Rel.mem_read_fault`, `Rel.mem_write_fault`). -/
structure DevOK (a : RV64_Arch_Model.Machine) (x : BitVec 64) (n : Nat) : Prop where
  w : Width n
  dev : RV64_Arch_Model.within_mmio_readable a x n = true ∨
    (RV64_Arch_Model.within_mmio_readable a x n = false ∧ RV64_Arch_Model.within_phys_mem x n = false)

/-- At a width of 1 to 8 bytes, the MMIO windows a write sees are the ones a read sees. -/
theorem mmio_wr_rd {n : Nat} (hn : Width n) (x : BitVec 64) :
    RV64_Arch_Model.within_mmio_writable a x n = RV64_Arch_Model.within_mmio_readable a x n := by
  rcases hn with rfl | rfl | rfl | rfl <;>
    simp [RV64_Arch_Model.within_mmio_writable, RV64_Arch_Model.within_mmio_readable,
      RV64_Arch_Model.within_htif_readable]

/-- **A data read `DevOK` covers**: Sail's `mem_read` gives `RV64_Arch_Model.mem_read`'s result, the state kept. -/
theorem Rel.mem_read_dev (h : Rel a s) {x : BitVec 64} {n : Nat} (hd : DevOK a x n) :
    LeanRV64IMAC.Functions.mem_read (AccessType.Read Data) (.Physaddr x) n false false false s =
      .ok (resultToSail (RV64_Arch_Model.mem_read a .Read x n)) s := by
  rcases hd.dev with hm | ⟨hm, hp⟩
  · dev_rw [LeanRV64IMAC.Functions.mem_read, h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl,
      h.effectivePrivilege, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
      LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_readable, hm, h.mmio_read_w hd.w x, Bool.false_or,
      Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]
    simp only [RV64_Arch_Model.mem_read, RV64_Arch_Model.checked_mem_read, hm, ite_true]
    cases RV64_Arch_Model.mmio_read a .Read x n <;> rfl
  · rw [h.mem_read_fault x n hm hp]
    simp only [RV64_Arch_Model.mem_read, RV64_Arch_Model.checked_mem_read, hm, hp, Bool.false_eq_true, ite_false]
    rfl

/-- **A data write `DevOK` covers**: Sail's `mem_write_value` gives `RV64_Arch_Model.mem_write_value`'s result, in a state
related to its machine. -/
theorem Rel.mem_write_value_dev (h : Rel a s) {x : BitVec 64} {n : Nat} (hd : DevOK a x n) (d : BitVec (8 * n)) :
    ∃ s', LeanRV64IMAC.Functions.mem_write_value (.Physaddr x) n d false false false s =
        .ok (resultToSail (RV64_Arch_Model.mem_write_value a x n d).1) s' ∧
      Rel (RV64_Arch_Model.mem_write_value a x n d).2 s' := by
  have hrw := mmio_wr_rd (a := a) hd.w x
  rcases hd.dev with hm | ⟨hm, hp⟩
  · rw [← hrw] at hm
    obtain ⟨s', e, hr⟩ := h.mmio_write_w hd.w x d
    simp only [RV64_Arch_Model.mem_write_value, RV64_Arch_Model.checked_mem_write, hm, ite_true]
    refine ⟨s', ?_, hr⟩
    dev_rw [LeanRV64IMAC.Functions.mem_write_value, mem_write_value_meta, h.readReg .mstatus _ rfl,
      h.readReg .cur_privilege _ rfl, h.effectivePrivilege, mem_write_value_priv_meta, checked_mem_write,
      phys_access_check, LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_writable, hm, e, Bool.false_or,
      Bool.false_and, beq_self_eq_true, Int.reduceBEq, decide_true]
  · rw [← hrw] at hm
    simp only [RV64_Arch_Model.mem_write_value, RV64_Arch_Model.checked_mem_write, hm, hp, Bool.false_eq_true,
      ite_false]
    exact ⟨s, h.mem_write_fault x n d hm hp, h⟩

theorem DevOK.congr {m m' : RV64_Arch_Model.Machine} {x : BitVec 64} {n : Nat} (hd : DevOK m x n)
    (hh : m'.htif = m.htif) : DevOK m' x n := by
  have e : RV64_Arch_Model.within_mmio_readable m' x n = RV64_Arch_Model.within_mmio_readable m x n := by
    unfold RV64_Arch_Model.within_mmio_readable RV64_Arch_Model.within_htif_readable
      RV64_Arch_Model.within_htif_writable
    rw [hh]
  exact ⟨hd.w, by rw [e]; exact hd.dev⟩


/-- The MMIO windows a read sees depend on HTIF alone. -/
theorem mmio_r_congr {m m' : RV64_Arch_Model.Machine} (h : SameMHC m m') (x : BitVec 64) (n : Nat) :
    RV64_Arch_Model.within_mmio_readable m' x n = RV64_Arch_Model.within_mmio_readable m x n := by
  unfold RV64_Arch_Model.within_mmio_readable RV64_Arch_Model.within_htif_readable
    RV64_Arch_Model.within_htif_writable
  rw [h.htif]

theorem DevOK.congr_mhc {m m' : RV64_Arch_Model.Machine} (h : SameMHC m m') {x : BitVec 64} {n : Nat}
    (hd : DevOK m x n) : DevOK m' x n :=
  hd.congr h.htif

end LIFTRV64Sail.Sail_Bridge
