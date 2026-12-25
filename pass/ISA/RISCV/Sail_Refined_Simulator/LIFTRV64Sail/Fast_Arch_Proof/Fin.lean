/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: the end of a fast step

`fin_rspec`: the end of a step on the fast path (`Fast_Engine.fin`: `minstret` when `mincB`, and every second step
the tick of `mcycle` when `mcycB`, `mtime` and `mip.MTI`) is `RV64_Arch_Model`'s `finish` (`Fast_Arch_Proof/Retire.lean`),
from the machine the instruction left (`afterExec`: the new pc in `nextPC`, the new registers and memory). The fast
path's flags are `hotOf`'s, by the invariant. The timer bit of `mip` is `mip_tick64`.
-/
import LIFTRV64Sail.Fast_Arch_Proof.Retire

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV RV64_Arch_Model LIFTRV32Sail.Fast_Engine LIFTRV32Sail.Fast_Arch_Proof

theorem u64_add_one (v : UInt64) : (v + 1).toBitVec = v.toBitVec + 1#64 := by
  rw [UInt64.toBitVec_add]; rfl

theorem le_toNat_decide (a b : UInt64) : decide (a.toBitVec.toNat ≤ b.toBitVec.toNat) = decide (a ≤ b) := by
  simp [UInt64.le_iff_toNat_le]

/-- Sail's update of `mip`'s timer bit is the fast path's or / and. -/
theorem mip_tick64 (mip : UInt64) (c : Bool) :
    updateSubrange mip.toBitVec 7 7 (bool_to_bits c) =
      (if c then mip ||| 0x80 else mip &&& 0xFFFFFFFFFFFFFF7F).toBitVec := by
  unfold updateSubrange bool_to_bits
  have e1 : ~~~((BitVec.allOnes (7 - 7 + 1)).zeroExtend 64 <<< 7) = 0xFFFFFFFFFFFFFF7F#64 := by decide
  have hb : ∀ i < 64, (0xFFFFFFFFFFFFFF7F#64).getLsbD i = !decide (i = 7) := by decide
  have hb8 : ∀ i < 64, (0x80#64).getLsbD i = decide (i = 7) := by decide
  rw [e1]
  cases c
  · have e2 : (0#1 : BitVec (7 - 7 + 1)).zeroExtend 64 <<< 7 = 0#64 := by decide
    simp only [Bool.false_eq_true, ↓reduceIte, e2, BitVec.or_zero, UInt64.toBitVec_and]
    rfl
  · have e2 : (1#1 : BitVec (7 - 7 + 1)).zeroExtend 64 <<< 7 = 0x80#64 := by decide
    simp only [↓reduceIte, e2, UInt64.toBitVec_or]
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    have e3 : (0x80 : UInt64).toBitVec = 0x80#64 := rfl
    simp only [BitVec.getLsbD_or, BitVec.getLsbD_and, hb i hi, e3, hb8 i hi]
    by_cases h7 : i = 7 <;> simp [h7]

/-- `clint_dispatch` after the tick of `mtime`, on the fast path's words. -/
theorem mip_cmp (mip t : UInt64) (c : BitVec 64) :
    updateSubrange mip.toBitVec 7 7 (bool_to_bits (decide (c.toNat ≤ (t.toBitVec + 1#64).toNat))) =
      (if (⟨c⟩ : UInt64) ≤ t + 1 then mip ||| 0x80 else mip &&& 0xFFFFFFFFFFFFFF7F).toBitVec := by
  rw [← u64_add_one, show c = (⟨c⟩ : UInt64).toBitVec from rfl, le_toNat_decide, mip_tick64]
  simp only [decide_eq_true_eq]

/-- **The machine an instruction of the fast path leaves**, before `tick_pc`: `minstret_increment` set at the step's
start, the next pc in `nextPC`, the new registers and memory (the pages below 2^32, the machine's above). -/
def afterExec (a : Machine) (pc' : UInt64) (x' : Regs) (pages' : Pages) : Machine :=
  { a with minstret_increment := should_inc_minstret a a.priv, nextPC := pc'.toBitVec, x := viewX x',
           mem := viewMem64 pages' a.mem }

/-- **The end of a step on the fast path is `RV64_Arch_Model`'s `finish`**, from the machine the instruction left. -/
theorem fin_rspec (m : M) (h : Inv m) (pc' : UInt64) (x' : Regs) (pages' : Pages)
    (hx0 : rget x' 0 = 0) (hp : PagesOK pages')
    (hd : (driverStep (view m).1 (view m).2).2 = finish (afterExec (view m).1 pc' x' pages') (view m).2) :
    RSpec m (fin pc' x' pages' m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  obtain ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ := m
  have hk : k.hot = hotOf k.a := h.hot
  unfold fin
  simp only [hk]
  cases cnt
  · refine ⟨⟨hx0, hp, hk⟩, ?_⟩
    rw [hd]
    simp only [finish, afterExec, view, hotOf, tick_pc, Machine.setCsr, plat_insns_per_tick, should_inc_minstret,
      Bool.false_eq_true, ↓reduceIte, viewMem64_viewMem64, show (0 + 1 == 2) = false from rfl]
    split <;> rename_i hb <;> simp only [hb, u64_add_one, ↓reduceIte, Bool.false_eq_true]
  · refine ⟨⟨hx0, hp, hk⟩, ?_⟩
    rw [hd]
    simp only [finish, afterExec, view, hotOf, tick_pc, Machine.setCsr, plat_insns_per_tick, should_inc_minstret,
      Bool.false_eq_true, ↓reduceIte, viewMem64_viewMem64, show (1 + 1 == 2) = true from rfl, tick_clock,
      clint_dispatch, should_inc_mcycle]
    split <;> rename_i hb <;> simp only [hb, u64_add_one, ↓reduceIte, Bool.false_eq_true] <;>
      split <;> rename_i hc <;> simp only [hc, u64_add_one, ↓reduceIte, Bool.false_eq_true, mip_cmp]
    all_goals rfl

end LIFTRV64Sail.Fast_Arch_Proof
