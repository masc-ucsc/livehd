/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `Arch_Model`: the end of a fast step

`fin_rspec`: the end of a step on the fast path (`Fast_Engine.fin`: `minstret`, and every second step the
tick of `mcycle`, `mtime` and `mip.MTI`) is `Arch_Model`'s `finish`. The single-bit facts it needs
(`mcountinhibit.IR` and `.CY`, the timer bit of `mip`) are proved here.
-/
import LIFTRVSail.Fast_Arch_Proof.Retire
namespace LIFTRVSail.Fast_Arch_Proof
open LIFTRVSail Fast_Engine LIFTRV Arch_Model

/-! ## Single bits -/

theorem bit_test (c : UInt32) (b : Nat) (hb : b < 32) :
    (c &&& (UInt32.ofNat (2 ^ b)) == 0) = !c.toBitVec.getLsbD b := by
  have h4 : (2 ^ b : Nat) < 2 ^ 32 := Nat.pow_lt_pow_right (by decide) hb
  have e : (UInt32.ofNat (2 ^ b)).toBitVec = BitVec.twoPow 32 b := by
    apply BitVec.eq_of_toNat_eq; simp [BitVec.toNat_twoPow, Nat.mod_eq_of_lt h4]
  rw [Bool.eq_iff_iff]
  simp only [beq_iff_eq, Bool.not_eq_true']
  rw [← UInt32.toBitVec_inj, UInt32.toBitVec_and, e]
  constructor
  · intro h; have := congrArg (·.getLsbD b) h; simpa [BitVec.getLsbD_and, BitVec.getLsbD_twoPow, hb] using this
  · intro h; apply BitVec.eq_of_getLsbD_eq; intro i hi
    simp only [BitVec.getLsbD_and, BitVec.getLsbD_twoPow]
    by_cases hbi : b = i
    · subst hbi; simp [h]
    · simp [hbi]

theorem extract1_eq_zero {w : Nat} (v : BitVec w) (b : Nat) :
    (v.extractLsb' b 1 == 0#1) = !v.getLsbD b := by
  rw [Bool.eq_iff_iff]
  simp only [beq_iff_eq, Bool.not_eq_true']
  constructor
  · intro h; have := congrArg (fun y : BitVec 1 => y.getLsbD 0) h; simpa [BitVec.getLsbD_extractLsb'] using this
  · intro h; apply BitVec.eq_of_getLsbD_eq; intro i hi
    have : i = 0 := by omega
    subst this; simp [h]

theorem priv_filter (p : Priv) : (counter_priv_filter_bit 0#64 p == 0#1) = true := by
  cases p <;> decide

theorem should_inc_minstret_eq (a : Machine) (c : UInt32) (h : a.csr.mcountinhibit = c.toBitVec) :
    should_inc_minstret a a.priv = (c &&& 4 == 0) := by
  unfold should_inc_minstret _get_Counterin_IR
  rw [priv_filter, Bool.and_true, h]; erw [extract1_eq_zero]
  exact (bit_test c 2 (by decide)).symm

theorem should_inc_mcycle_eq (a : Machine) (c : UInt32) (h : a.csr.mcountinhibit = c.toBitVec) :
    should_inc_mcycle a a.priv = (c &&& 1 == 0) := by
  unfold should_inc_mcycle _get_Counterin_CY
  rw [priv_filter, Bool.and_true, h]; erw [extract1_eq_zero]
  exact (bit_test c 0 (by decide)).symm

theorem should_inc_mcycle_bit (a : Machine) (p : Priv) :
    should_inc_mcycle a p = !a.csr.mcountinhibit.getLsbD 0 := by
  unfold should_inc_mcycle _get_Counterin_CY
  rw [priv_filter, Bool.and_true]; erw [extract1_eq_zero]

theorem bit0_test (c : UInt32) : (c &&& 1 == 0) = !c.toBitVec.getLsbD 0 := bit_test c 0 (by decide)
theorem bit2_test (c : UInt32) : (c &&& 4 == 0) = !c.toBitVec.getLsbD 2 := bit_test c 2 (by decide)

theorem le_toNat_decide (a b : UInt64) : decide (a.toBitVec.toNat ≤ b.toBitVec.toNat) = decide (a ≤ b) := by
  simp [UInt64.le_iff_toNat_le]

theorem u64_add_one (v : UInt64) : (v + 1).toBitVec = v.toBitVec + 1#64 := by
  rw [UInt64.toBitVec_add]; rfl

theorem le_add_one (a b : UInt64) : (a.toBitVec.toNat ≤ (b.toBitVec + 1#64).toNat) = (a ≤ b + 1) := by
  rw [← u64_add_one]; simp [UInt64.le_iff_toNat_le]

theorem mip_tick (mip : UInt32) (c : Bool) :
    updateSubrange mip.toBitVec 7 7 (bool_to_bits c) = (if c then mip ||| 0x80 else mip &&& 0xFFFFFF7F).toBitVec := by
  unfold updateSubrange bool_to_bits
  have e1 : ~~~((BitVec.allOnes (7 - 7 + 1)).zeroExtend 32 <<< 7) = 0xFFFFFF7F#32 := by decide
  have hb : ∀ i < 32, (0xFFFFFF7F#32).getLsbD i = !decide (i = 7) := by decide
  have hb8 : ∀ i < 32, (0x80#32).getLsbD i = decide (i = 7) := by decide
  rw [e1]
  cases c
  · have e2 : (0#1 : BitVec (7 - 7 + 1)).zeroExtend 32 <<< 7 = 0#32 := by decide
    simp only [Bool.false_eq_true, ↓reduceIte, e2, BitVec.or_zero, UInt32.toBitVec_and]
    rfl
  · have e2 : (1#1 : BitVec (7 - 7 + 1)).zeroExtend 32 <<< 7 = 0x80#32 := by decide
    simp only [↓reduceIte, e2, UInt32.toBitVec_or]
    apply BitVec.eq_of_getLsbD_eq; intro i hi
    have e3 : (0x80 : UInt32).toBitVec = 0x80#32 := rfl
    simp only [BitVec.getLsbD_or, BitVec.getLsbD_and, hb i hi, e3, hb8 i hi]
    by_cases h7 : i = 7 <;> simp [h7]

/-- The machine an instruction of the fast path leaves, before `tick_pc`: `minstret_increment` set
at the step's start, the next pc in `nextPC`, the new registers and memory. -/
def afterExec (a : Machine) (pc' : UInt32) (x' : Array UInt32) (pages' : Pages) : Machine :=
  { a with minstret_increment := should_inc_minstret a a.priv, nextPC := pc'.toBitVec, x := viewX x',
           mem := viewMem pages' }

/-- `afterExec` with `minstret_increment` given. -/
def afterExec' (a : Machine) (b : Bool) (pc' : UInt32) (x' : Array UInt32) (pages' : Pages) : Machine :=
  { a with minstret_increment := b, nextPC := pc'.toBitVec, x := viewX x', mem := viewMem pages' }

theorem afterExec_minc (m : M) (pc' : UInt32) (x' : Array UInt32) (pages' : Pages) :
    afterExec (view m).1 pc' x' pages' = afterExec' (view m).1 (m.k.mcountinhibit &&& 4 == 0) pc' x' pages' := by
  unfold afterExec afterExec'; rw [should_inc_minstret_eq _ m.k.mcountinhibit rfl]

/-- The end of a step on the fast path is `Arch_Model`'s `finish`, from the machine the instruction left
(the new pc in `nextPC`, the new registers and memory). -/
theorem fin_rspec (m : M) (h : Inv m) (pc' : UInt32) (x' : Array UInt32) (pages' : Pages)
    (hx1 : x'.size = 33) (hx2 : x'[0]? = some 0) (hp : PagesOK pages')
    (hd : Arch_Model.driverStep (view m).1 (view m).2 =
      finish (afterExec (view m).1 pc' x' pages') (view m).2) :
    RSpec m (fin pc' x' pages' m.minstret m.mcycle m.mtime m.mip m.cnt m.k) := by
  rw [afterExec_minc] at hd
  obtain ⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩ := m
  unfold fin
  cases cnt
  · refine ⟨⟨hx1, hx2, hp, h.hb⟩, ?_⟩
    rw [hd]
    simp only [finish, afterExec', view, Bool.false_eq_true, ↓reduceIte, plat_insns_per_tick]
    cases (k.mcountinhibit &&& 4 == 0) <;> simp [tick_pc, Machine.setCsr, viewCsr]
  · refine ⟨⟨hx1, hx2, hp, h.hb⟩, ?_⟩
    rw [hd]
    simp only [finish, afterExec', view, ↓reduceIte, plat_insns_per_tick]
    simp only [tick_clock, clint_dispatch, should_inc_mcycle_bit]
    cases (k.mcountinhibit &&& 4 == 0) <;>
      simp only [tick_pc, Machine.setCsr, viewCsr, bit0_test, Bool.false_eq_true, ↓reduceIte] <;>
      cases hc0 : k.mcountinhibit.toBitVec.getLsbD 0 <;>
      simp only [Bool.not_false, Bool.not_true, Bool.false_eq_true, ↓reduceIte, mip_tick,
        show (1 + 1 == 2) = true from rfl, decide_eq_true_eq] <;>
      simp only [u64_add_one, le_add_one]

end LIFTRVSail.Fast_Arch_Proof
