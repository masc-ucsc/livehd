/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine` refines `RV64_Arch_Model`: an instruction that retires

`driverStep_retire`: `RV64_Arch_Model`'s driver step when no interrupt is taken, the fetch gives a 32-bit word and leaves
the machine unchanged (no TLB fill), and the word's instruction retires with machine `a1`, is `finish a1`: `tick_pc`,
the `minstret` update, and the clock every second step. `driverStep_retire_fst`: the step's result is then
`Step_Execute Retire_Success` of the word (what the commit log reads).
-/
import LIFTRV64Sail.Fast_Arch_Proof.Slow

namespace LIFTRV64Sail.Fast_Arch_Proof

open LIFTRV64Sail Fast_Engine LIFTRV RV64_Arch_Model

/-- **The end of `RV64_Arch_Model`'s driver step** after an instruction retired with machine `a1`: `tick_pc`, `minstret`,
and the clock every second step; the machine and the new tick count. -/
def finish (a1 : Machine) (n : Nat) : Machine × Nat :=
  let a2 := tick_pc a1
  let a3 := if a2.minstret_increment then a2.setCsr { a2.csr with minstret := a2.csr.minstret + 1#64 } else a2
  if n + 1 == plat_insns_per_tick then (tick_clock a3, 0) else (a3, n + 1)

theorem dispatchInterrupt_minc (a : Machine) (b : Bool) (p : Priv) :
    dispatchInterrupt { a with minstret_increment := b } p = dispatchInterrupt a p := rfl

theorem ext_decode_minc (a : Machine) (b : Bool) (w : BitVec 32) :
    ext_decode { a with minstret_increment := b } w = ext_decode a w := rfl

/-- **`RV64_Arch_Model`'s driver step when the instruction retires**: no interrupt is taken, the fetch gives the 32-bit word
`w` and leaves the machine unchanged, and `w`'s instruction, run on the machine after `set_next_pc`, retires with
`a1`. -/
theorem driverStep_retire (a : Machine) (n : Nat) (w : BitVec 32) (a1 : Machine)
    (hirq : dispatchInterrupt a a.priv = none) (hf : fetch a = (.F_Base w, a))
    (hx : execute (set_next_pc { a with minstret_increment := should_inc_minstret a a.priv } (a.pc + 4#64))
            (ext_decode a w) = (.Retire_Success, a1)) :
    (driverStep a n).2 = finish a1 n := by
  unfold driverStep try_step run_hart_active
  simp only [dispatchInterrupt_minc, hirq, Sail_Bridge.fetch_inc, hf, ext_decode_minc, hx, Bool.true_and]
  unfold finish
  by_cases hc : (n + 1 == plat_insns_per_tick) = true
  · rw [ite_eq_left hc, ite_eq_left hc]
  · rw [ite_eq_right hc, ite_eq_right hc]

/-- The same step's result: the word retired. -/
theorem driverStep_retire_fst (a : Machine) (n : Nat) (w : BitVec 32) (a1 : Machine)
    (hirq : dispatchInterrupt a a.priv = none) (hf : fetch a = (.F_Base w, a))
    (hx : execute (set_next_pc { a with minstret_increment := should_inc_minstret a a.priv } (a.pc + 4#64))
            (ext_decode a w) = (.Retire_Success, a1)) :
    (driverStep a n).1 = .Step_Execute .Retire_Success w := by
  rw [Sail_Bridge.driverStep_fst]
  unfold try_step run_hart_active
  simp only [dispatchInterrupt_minc, hirq, Sail_Bridge.fetch_inc, hf, ext_decode_minc, hx]

end LIFTRV64Sail.Fast_Arch_Proof
