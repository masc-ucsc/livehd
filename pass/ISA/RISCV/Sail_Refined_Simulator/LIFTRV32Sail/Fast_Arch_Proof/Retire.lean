/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine` refines `RV32_Arch_Model`: an instruction that retires

`driverStep_retire`: `RV32_Arch_Model`'s driver step when no interrupt is taken, the fetch gives a 32-bit
word, and its instruction retires, is `finish` of the machine the instruction left (`tick_pc`,
`minstret`, the clock every second step).
-/
import LIFTRV32Sail.Fast_Arch_Proof.Slow
namespace LIFTRV32Sail.Fast_Arch_Proof
open LIFTRV32Sail Fast_Engine LIFTRV RV32_Arch_Model

/-- The end of `RV32_Arch_Model`'s driver step after an instruction retired with machine `a1`: `tick_pc`,
`minstret`, and the clock every second step. -/
def finish (a1 : Machine) (n : Nat) : Option (Machine × Nat) :=
  let a2 := tick_pc a1
  let a3 := if a2.minstret_increment then a2.setCsr { a2.csr with minstret := a2.csr.minstret + 1#64 } else a2
  if n + 1 == plat_insns_per_tick then some (tick_clock a3, 0) else some (a3, n + 1)

theorem dispatchInterrupt_minc (a : Machine) (b : Bool) (p) :
    dispatchInterrupt { a with minstret_increment := b } p = dispatchInterrupt a p := rfl

/-- `RV32_Arch_Model`'s driver step when no interrupt is taken, the fetch gives a 32-bit word, and its
instruction retires. -/
theorem driverStep_retire (a : Machine) (n : Nat) (w : BitVec 32) (a1 : Machine)
    (hirq : dispatchInterrupt a a.priv = none) (hf : fetch a = .F_Base w)
    (hx : execute (set_next_pc { a with minstret_increment := should_inc_minstret a a.priv } (a.pc + 4#32))
            (ext_decode a w) = (.Retire_Success, a1)) :
    driverStep a n = finish a1 n := by
  unfold driverStep try_step run_hart_active
  simp only [dispatchInterrupt_minc, hirq, fetch_minc, hf, ext_decode_minc, hx]
  rfl

end LIFTRV32Sail.Fast_Arch_Proof
