/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 2: the ILA's expressions are `ISem` expressions

`IExpr` (`Expr.lean`), route 2's expression language, is a fragment of `ISem`'s (`LIFT.ISem.Expr`,
`pass/ISA/Shared/LIFT/ISem.lean`). `ISem` grew from it: the same operators at any width, plus
typed variables, a Boolean sort, the other operators of RV32I and M, and statements.

`IExpr.toISem` maps each node to the same `ISem` node. The two leaves `ISem` has no node for are
given by the caller: the instruction word (in `ISem`, a field of the instruction) and the bus
answers (in `ISem`, the values of loads). An `IExpr` condition (a one-bit value) becomes the test
"equals 1".

`IExpr.toISem_eval`: on any `ISem` state whose pc and registers are those of the ILA's
environment (with `x0` reading 0), and with the word and answers given as expressions of the same
values, the `ISem` expression has the ILA expression's value. So an ILA class extracted from the RTL
can be stated as an `ISem` term, and compiled by the same back end as route 1's.
-/
import LIFTRVIla.Expr
import LIFTRV.ISem

namespace LIFTRVIla

open LIFT.ISem (Ty Iface)

/-- Route 2's expression as an `ISem` expression; `word` and `ans k` stand for the instruction
word and the `k`-th bus answer. -/
def IExpr.toISem {Γ : List Ty} (word : LIFT.ISem.Expr LIFTRV.isemSig Γ (.bv 32))
    (ans : Nat → LIFT.ISem.Expr LIFTRV.isemSig Γ (.bv 32)) :
    {w : Nat} → IExpr w → LIFT.ISem.Expr LIFTRV.isemSig Γ (.bv w)
  | _, .pc => .pc
  | _, .x i => .reg (.const (BitVec.ofNat 5 i.val))
  | _, .word => word
  | _, .ans k => ans k
  | _, .const v => .const v
  | _, .add a b => .add (a.toISem word ans) (b.toISem word ans)
  | _, .sub a b => .sub (a.toISem word ans) (b.toISem word ans)
  | _, .and a b => .and (a.toISem word ans) (b.toISem word ans)
  | _, .or a b => .or (a.toISem word ans) (b.toISem word ans)
  | _, .xor a b => .xor (a.toISem word ans) (b.toISem word ans)
  | _, .ite c a b => .ite (.eq (c.toISem word ans) (.const 1#1)) (a.toISem word ans) (b.toISem word ans)

/-- The embedding keeps the value: on an `ISem` state that agrees with the ILA's environment `ε`
(pc and registers, `x0` reading 0), with `word` and `ans` evaluating to `ε`'s word and answers. -/
theorem IExpr.toISem_eval {C σ : Type} (I : Iface LIFTRV.isemSig C σ) {Γ : List Ty}
    (env : LIFT.ISem.Env Γ) (s : σ) (ε : Env)
    (word : LIFT.ISem.Expr LIFTRV.isemSig Γ (.bv 32)) (ans : Nat → LIFT.ISem.Expr LIFTRV.isemSig Γ (.bv 32))
    (hpc : I.pc s = ε.pc)
    (hx : ∀ i : Fin 32, I.rdReg s (BitVec.ofNat 5 i.val) = if i = 0 then 0 else ε.x i)
    (hword : word.eval I env s = ε.word)
    (hans : ∀ k, (ans k).eval I env s = ε.ans k) :
    ∀ {w : Nat} (e : IExpr w), (e.toISem word ans).eval I env s = e.eval ε := by
  intro w e
  induction e with
  | pc => exact hpc
  | x i => exact hx i
  | word => exact hword
  | ans k => exact hans k
  | const v => rfl
  | add a b iha ihb => simp only [IExpr.toISem, LIFT.ISem.Expr.eval, IExpr.eval, iha, ihb]
  | sub a b iha ihb => simp only [IExpr.toISem, LIFT.ISem.Expr.eval, IExpr.eval, iha, ihb]
  | and a b iha ihb => simp only [IExpr.toISem, LIFT.ISem.Expr.eval, IExpr.eval, iha, ihb]
  | or a b iha ihb => simp only [IExpr.toISem, LIFT.ISem.Expr.eval, IExpr.eval, iha, ihb]
  | xor a b iha ihb => simp only [IExpr.toISem, LIFT.ISem.Expr.eval, IExpr.eval, iha, ihb]
  | ite c a b ihc iha ihb =>
    simp only [IExpr.toISem, LIFT.ISem.Expr.eval, IExpr.eval, ihc, iha, ihb, beq_iff_eq]

end LIFTRVIla
