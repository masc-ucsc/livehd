/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 2: the expression language of an instruction-level abstraction

Route 2 (`pass/ISA/RISCV/RTL_Derived_ILA_Simulator`) derives an instruction-level abstraction (ILA) from
a core's certificate: for each instruction class, the next pc, the register write and the bus
requests as expressions over the architectural state before the instruction, its instruction word
and the bus answers. `IExpr w` is that expression language at width `w`, and `IExpr.eval` its
meaning. The extraction (symbolic execution of the certificate) and its checker come with
milestones A-M1 to A-M4.
-/

namespace LIFTRVIla

/-- What an ILA expression reads: the state before the instruction, its word, the bus answers. -/
structure Env where
  pc   : BitVec 32
  x    : Fin 32 → BitVec 32
  word : BitVec 32
  ans  : Nat → BitVec 32

/-- An ILA expression of width `w`. -/
inductive IExpr : Nat → Type where
  | pc : IExpr 32
  | x (i : Fin 32) : IExpr 32
  | word : IExpr 32
  | ans (k : Nat) : IExpr 32
  | const {w : Nat} (v : BitVec w) : IExpr w
  | add {w : Nat} (a b : IExpr w) : IExpr w
  | sub {w : Nat} (a b : IExpr w) : IExpr w
  | and {w : Nat} (a b : IExpr w) : IExpr w
  | or {w : Nat} (a b : IExpr w) : IExpr w
  | xor {w : Nat} (a b : IExpr w) : IExpr w
  | ite {w : Nat} (c : IExpr 1) (a b : IExpr w) : IExpr w

/-- The meaning of an ILA expression in an environment. -/
def IExpr.eval (e : Env) : {w : Nat} → IExpr w → BitVec w
  | _, .pc => e.pc
  | _, .x i => if i = 0 then 0 else e.x i
  | _, .word => e.word
  | _, .ans k => e.ans k
  | _, .const v => v
  | _, .add a b => a.eval e + b.eval e
  | _, .sub a b => a.eval e - b.eval e
  | _, .and a b => a.eval e &&& b.eval e
  | _, .or a b => a.eval e ||| b.eval e
  | _, .xor a b => a.eval e ^^^ b.eval e
  | _, .ite c a b => if c.eval e = 1#1 then a.eval e else b.eval e

/-- Register `x0` reads 0, as in `LIFTRV.State.readX`. -/
theorem IExpr.eval_x_zero (e : Env) : (IExpr.x 0).eval e = 0 := by
  simp [IExpr.eval]

end LIFTRVIla
